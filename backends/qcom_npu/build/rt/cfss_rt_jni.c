/*
 * cfss_rt_jni.c -- native side of the FlowScale minimal real-time loop (round 7).
 *
 * Path: ImageReader frame -> Image.getHardwareBuffer() (Java)
 *       -> AHardwareBuffer_fromHardwareBuffer()
 *       -> eglGetNativeClientBufferANDROID -> eglCreateImageKHR(EGL_NATIVE_BUFFER_ANDROID)
 *       -> glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES)
 *       -> GLES3 fullscreen blit into the overlay EGL window surface (SurfaceControl layer)
 *       -> eglSwapBuffers
 *
 * This is stage 0 ("blit only") of the P2 loop: it proves the HardwareBuffer ->
 * EGLImage -> GL texture -> overlay path end to end and measures latency.
 * The GL program is a plain samplerExternalOES blit; warp_blend/sr_lite come next.
 *
 * Built by build_rt.sh (NDK r27b): -lEGL -lGLESv3 -landroid -llog -lm
 */
#include <jni.h>
#define EGL_EGLEXT_PROTOTYPES 1
#define GL_GLEXT_PROTOTYPES 1
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <android/hardware_buffer.h>
#include <android/hardware_buffer_jni.h>
#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define LOGI(...) do { fprintf(stderr, "[cfss_rt] " __VA_ARGS__); fputc('\n', stderr); } while (0)

static double now_us(void) {
  struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1e6 + (double)ts.tv_nsec / 1e3;
}

static const char* VERT_SRC =
  "#version 300 es\n"
  "layout(location = 0) in vec2 aPos;\n"
  "uniform float uFlip;\n"
  "out vec2 vUv;\n"
  "void main() {\n"
  "  float u = aPos.x * 0.5 + 0.5;\n"
  "  float v = aPos.y * 0.5 + 0.5;\n"
  "  vUv = vec2(u, mix(v, 1.0 - v, uFlip));\n"
  "  gl_Position = vec4(aPos, 0.0, 1.0);\n"
  "}\n";

static const char* FRAG_SRC =
  "#version 300 es\n"
  "#extension GL_OES_EGL_image_external_essl3 : require\n"
  "precision mediump float;\n"
  "uniform samplerExternalOES uTex;\n"
  "in vec2 vUv;\n"
  "out vec4 oCol;\n"
  "void main() { oCol = texture(uTex, vUv); }\n";

static EGLDisplay g_dpy = EGL_NO_DISPLAY;
static EGLContext g_ctx = EGL_NO_CONTEXT;
static EGLSurface g_surf = EGL_NO_SURFACE;
static EGLConfig  g_cfg;
static ANativeWindow* g_win = NULL;
static int g_w = 0, g_h = 0, g_mode = 0, g_flip = 0, g_dump_frame = -1;
static int g_have_window = 0;
static char g_dump_path[512] = {0};
static GLuint g_prog = 0, g_tex = 0, g_fbo = 0, g_coltex = 0, g_vao = 0, g_vbo = 0;
static GLint g_uFlip = -1, g_uTex = -1;
static int g_fail_img = 0, g_fail_teximg = 0, g_fail_cb = 0, g_fail_hb = 0;
static int g_gl_err_logged = 0;

static GLuint compile(GLenum type, const char* src) {
  GLuint sh = glCreateShader(type);
  glShaderSource(sh, 1, &src, NULL);
  glCompileShader(sh);
  GLint ok = 0; glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[1024]; glGetShaderInfoLog(sh, sizeof(log), NULL, log);
    LOGI("shader compile failed: %s", log);
    glDeleteShader(sh);
    return 0;
  }
  return sh;
}

static int init_gl(void) {
  const char* ver = (const char*)glGetString(GL_VERSION);
  const char* rnd = (const char*)glGetString(GL_RENDERER);
  LOGI("GL_VERSION=%s GL_RENDERER=%s", ver ? ver : "?", rnd ? rnd : "?");
  GLuint vs = compile(GL_VERTEX_SHADER, VERT_SRC);
  GLuint fs = compile(GL_FRAGMENT_SHADER, FRAG_SRC);
  if (!vs || !fs) return -1;
  g_prog = glCreateProgram();
  glAttachShader(g_prog, vs); glAttachShader(g_prog, fs);
  glLinkProgram(g_prog);
  GLint ok = 0; glGetProgramiv(g_prog, GL_LINK_STATUS, &ok);
  if (!ok) {
    char log[1024]; glGetProgramInfoLog(g_prog, sizeof(log), NULL, log);
    LOGI("program link failed: %s", log);
    return -1;
  }
  glDeleteShader(vs); glDeleteShader(fs);
  g_uTex = glGetUniformLocation(g_prog, "uTex");
  g_uFlip = glGetUniformLocation(g_prog, "uFlip");

  static const float quad[] = { -1.f, -1.f,  1.f, -1.f,  -1.f, 1.f,  1.f, 1.f };
  glGenVertexArrays(1, &g_vao);
  glBindVertexArray(g_vao);
  glGenBuffers(1, &g_vbo);
  glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
  glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
  glEnableVertexAttribArray(0);
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), (const void*)0);
  glBindVertexArray(0);

  glGenTextures(1, &g_tex);
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, g_tex);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
  return 0;
}

static void write_ppm_rgba(const char* path, const unsigned char* px, int w, int h, int flip) {
  FILE* f = fopen(path, "wb");
  if (!f) { LOGI("cannot write %s: %s", path, strerror(errno)); return; }
  fprintf(f, "P6\n%d %d\n255\n", w, h);
  unsigned char* row = (unsigned char*)malloc((size_t)w * 3);
  for (int y = 0; y < h; y++) {
    int sy = flip ? (h - 1 - y) : y;   /* glReadPixels is bottom-up */
    const unsigned char* s = px + (size_t)sy * w * 4;
    for (int x = 0; x < w; x++) { row[x * 3] = s[x * 4]; row[x * 3 + 1] = s[x * 4 + 1]; row[x * 3 + 2] = s[x * 4 + 2]; }
    fwrite(row, 1, (size_t)w * 3, f);
  }
  free(row); fclose(f);
  LOGI("dumped %s (%dx%d)", path, w, h);
}

static int setup_egl(jobject overlaySurface, JNIEnv* env) {
  g_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
  if (g_dpy == EGL_NO_DISPLAY) { LOGI("eglGetDisplay failed"); return -1; }
  EGLint maj = 0, min = 0;
  if (!eglInitialize(g_dpy, &maj, &min)) { LOGI("eglInitialize failed 0x%x", eglGetError()); return -1; }
  LOGI("EGL %d.%d vendor=%s", maj, min, eglQueryString(g_dpy, EGL_VENDOR) ? eglQueryString(g_dpy, EGL_VENDOR) : "?");
  eglBindAPI(EGL_OPENGL_ES_API);

  EGLint cfg_attr[] = {
    EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
    EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
    EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
    EGL_NONE
  };
  EGLint ncfg = 0;
  if (!eglChooseConfig(g_dpy, cfg_attr, &g_cfg, 1, &ncfg) || ncfg < 1) {
    LOGI("eglChooseConfig failed 0x%x", eglGetError());
    return -1;
  }
  if (overlaySurface != NULL) {
    g_win = ANativeWindow_fromSurface(env, overlaySurface);
    if (!g_win) { LOGI("ANativeWindow_fromSurface -> null"); return -1; }
    g_surf = eglCreateWindowSurface(g_dpy, g_cfg, g_win, NULL);
    if (g_surf == EGL_NO_SURFACE) { LOGI("eglCreateWindowSurface failed 0x%x", eglGetError()); return -1; }
    g_have_window = 1;
  } else {
    EGLint pb[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
    g_surf = eglCreatePbufferSurface(g_dpy, g_cfg, pb);
    if (g_surf == EGL_NO_SURFACE) { LOGI("eglCreatePbufferSurface failed 0x%x", eglGetError()); return -1; }
    g_have_window = 0;
  }
  EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
  g_ctx = eglCreateContext(g_dpy, g_cfg, EGL_NO_CONTEXT, ctx_attr);
  if (g_ctx == EGL_NO_CONTEXT) { LOGI("eglCreateContext failed 0x%x", eglGetError()); return -1; }
  if (!eglMakeCurrent(g_dpy, g_surf, g_surf, g_ctx)) { LOGI("eglMakeCurrent failed 0x%x", eglGetError()); return -1; }
  EGLint sw = 0, sh = 0;
  eglQuerySurface(g_dpy, g_surf, EGL_WIDTH, &sw);
  eglQuerySurface(g_dpy, g_surf, EGL_HEIGHT, &sh);
  LOGI("EGL surface %s %dx%d", g_have_window ? "window(overlay)" : "pbuffer(offscreen)", sw, sh);
  return 0;
}

JNIEXPORT jint JNICALL Java_CfssRt_nativeInit(JNIEnv* env, jclass clazz, jobject overlaySurface,
                                              jint w, jint h, jint mode, jint flip,
                                              jstring dumpPath, jint dumpFrame) {
  (void)clazz;
  g_w = w; g_h = h; g_mode = mode; g_flip = flip; g_dump_frame = dumpFrame;
  g_dump_path[0] = 0;
  if (dumpPath != NULL) {
    const char* s = (*env)->GetStringUTFChars(env, dumpPath, NULL);
    if (s) { snprintf(g_dump_path, sizeof(g_dump_path), "%s", s); (*env)->ReleaseStringUTFChars(env, dumpPath, s); }
  }
  if (setup_egl(overlaySurface, env) != 0) return -1;
  if (init_gl() != 0) return -2;
  if (!g_have_window) {
    /* offscreen: render into an FBO so --dump-frame works without an overlay */
    glGenTextures(1, &g_coltex);
    glBindTexture(GL_TEXTURE_2D, g_coltex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, g_w, g_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glGenFramebuffers(1, &g_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_coltex, 0);
    GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (st != GL_FRAMEBUFFER_COMPLETE) { LOGI("FBO incomplete 0x%x", st); return -3; }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
  }
  LOGI("nativeInit ok: %dx%d mode=%d flip=%d window=%d dumpFrame=%d dump=%s",
       g_w, g_h, g_mode, g_flip, g_have_window, g_dump_frame, g_dump_path[0] ? g_dump_path : "(none)");
  return 0;
}

JNIEXPORT jlong JNICALL Java_CfssRt_nativeFrame(JNIEnv* env, jclass clazz, jobject hbObj, jlong ptsNs, jint idx) {
  (void)clazz; (void)ptsNs;
  double t0 = now_us();
  if (hbObj == NULL) return -1;
  AHardwareBuffer* hb = AHardwareBuffer_fromHardwareBuffer(env, hbObj);
  if (!hb) { if (g_fail_hb++ < 3) LOGI("AHardwareBuffer_fromHardwareBuffer -> null"); return -2; }
  EGLClientBuffer cb = eglGetNativeClientBufferANDROID(hb);
  if (!cb) { if (g_fail_cb++ < 3) LOGI("eglGetNativeClientBufferANDROID -> null (eglErr 0x%x)", eglGetError()); return -3; }
  const EGLint attrs[] = { EGL_IMAGE_PRESERVED_KHR, 1, EGL_NONE };
  EGLImageKHR img = eglCreateImageKHR(g_dpy, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, cb, attrs);
  if (img == EGL_NO_IMAGE_KHR) { if (g_fail_img++ < 3) LOGI("eglCreateImageKHR failed 0x%x", eglGetError()); return -4; }

  glBindTexture(GL_TEXTURE_EXTERNAL_OES, g_tex);
  glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, (GLeglImageOES)img);
  GLenum e = glGetError();
  if (e != GL_NO_ERROR) { if (g_fail_teximg++ < 3) LOGI("glEGLImageTargetTexture2DOES error 0x%x", e); }

  if (g_have_window) glBindFramebuffer(GL_FRAMEBUFFER, 0);
  else glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
  glViewport(0, 0, g_w, g_h);
  glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST); glDisable(GL_SCISSOR_TEST);
  glUseProgram(g_prog);
  glUniform1i(g_uTex, 0);
  glUniform1f(g_uFlip, (float)(g_flip ? 1 : 0));
  glActiveTexture(GL_TEXTURE0);
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, g_tex);
  glBindVertexArray(g_vao);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  glBindVertexArray(0);
  glFinish();
  e = glGetError();
  if (e != GL_NO_ERROR && g_gl_err_logged++ < 3) LOGI("draw glError 0x%x (frame %d)", e, idx);

  if (idx == g_dump_frame && g_dump_path[0]) {
    unsigned char* px = (unsigned char*)malloc((size_t)g_w * g_h * 4u);
    if (px) {
      glReadPixels(0, 0, g_w, g_h, GL_RGBA, GL_UNSIGNED_BYTE, px);
      write_ppm_rgba(g_dump_path, px, g_w, g_h, 1);
      free(px);
    }
  }
  if (g_have_window) {
    if (!eglSwapBuffers(g_dpy, g_surf)) { if (g_fail_img++ < 1) LOGI("eglSwapBuffers failed 0x%x", eglGetError()); }
  }
  eglDestroyImageKHR(g_dpy, img);
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
  return (jlong)(now_us() - t0);
}

JNIEXPORT jint JNICALL Java_CfssRt_nativeGetFailCounts(JNIEnv* env, jclass clazz, jintArray out) {
  (void)clazz;
  if (!out) return 0;
  jint v[5] = { g_fail_hb, g_fail_cb, g_fail_img, g_fail_teximg, g_gl_err_logged };
  (*env)->SetIntArrayRegion(env, out, 0, 5, v);
  return 0;
}

JNIEXPORT void JNICALL Java_CfssRt_nativeClose(JNIEnv* env, jclass clazz) {
  (void)env; (void)clazz;
  if (g_dpy != EGL_NO_DISPLAY) {
    eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (g_prog) glDeleteProgram(g_prog);
    if (g_tex) glDeleteTextures(1, &g_tex);
    if (g_coltex) glDeleteTextures(1, &g_coltex);
    if (g_fbo) glDeleteFramebuffers(1, &g_fbo);
    if (g_ctx != EGL_NO_CONTEXT) eglDestroyContext(g_dpy, g_ctx);
    if (g_surf != EGL_NO_SURFACE) eglDestroySurface(g_dpy, g_surf);
    if (g_win) ANativeWindow_release(g_win);
    eglTerminate(g_dpy);
    g_dpy = EGL_NO_DISPLAY; g_ctx = EGL_NO_CONTEXT; g_surf = EGL_NO_SURFACE; g_win = NULL;
  }
  g_prog = g_tex = g_coltex = g_fbo = g_vao = g_vbo = 0;
  LOGI("nativeClose done");
}
