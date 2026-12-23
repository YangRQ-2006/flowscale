/*
 * cfss_rt_jni.c -- native side of the FlowScale minimal real-time loop (round 8).
 *
 * Input: ImageReader frame -> Image.getHardwareBuffer()
 *   import "egl": AHardwareBuffer -> eglGetNativeClientBufferANDROID -> eglCreateImageKHR
 *                 -> glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES)   (samplerExternalOES)
 *   import "cpu": AHardwareBuffer_lock -> glTexSubImage2D(GL_TEXTURE_2D)     (sampler2D)
 *   -> fullscreen quad into an RGBA8 FBO (always, so --dump-frame works in every mode)
 *   -> present "swap": glBlitFramebuffer FBO -> default FB of the overlay EGL window surface -> eglSwapBuffers
 *      present "lock": glReadPixels -> ANativeWindow_lock / unlockAndPost on the overlay Surface
 *   Auto: start with egl+swap; on first EGLImage / glEGLImageTarget / eglSwapBuffers failure switch
 *   to the next path and log exactly what happened.  Failure counters are always reported.
 *
 * Built by build_rt.sh (NDK r27b): -lEGL -lGLESv3 -landroid -lnativewindow -llog -lm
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

static const char* FRAG_OES =
  "#version 300 es\n"
  "#extension GL_OES_EGL_image_external_essl3 : require\n"
  "precision mediump float;\n"
  "uniform samplerExternalOES uTex;\n"
  "in vec2 vUv;\n"
  "out vec4 oCol;\n"
  "void main() { oCol = texture(uTex, vUv); }\n";

static const char* FRAG_2D =
  "#version 300 es\n"
  "precision mediump float;\n"
  "uniform sampler2D uTex;\n"
  "in vec2 vUv;\n"
  "out vec4 oCol;\n"
  "void main() { oCol = texture(uTex, vUv); }\n";

static EGLDisplay g_dpy = EGL_NO_DISPLAY;
static EGLContext g_ctx = EGL_NO_CONTEXT;
static EGLSurface g_winsurf = EGL_NO_SURFACE;   /* overlay window surface (swap path) */
static EGLSurface g_pbuf = EGL_NO_SURFACE;      /* 16x16 pbuffer (always-available current surface) */
static EGLConfig  g_cfg;
static ANativeWindow* g_win = NULL;
static int g_w = 0, g_h = 0, g_flip = 0, g_dump_frame = -1;
static int g_import = 0;      /* 0 = auto(egl->cpu), 1 = egl, 2 = cpu */
static int g_present = 0;     /* 0 = auto(swap->lock), 1 = swap(egl window), 2 = lock(ANativeWindow_lock) */
static int g_use_win = 0;     /* window surface is current */
static int g_have_win = 0;    /* an overlay Surface was supplied */
static char g_dump_path[512] = {0};
static GLuint g_progOES = 0, g_prog2D = 0, g_texOES = 0, g_tex2D = 0, g_fbo = 0, g_coltex = 0, g_vao = 0, g_vbo = 0;
static GLint g_uFlipOES = -1, g_uTexOES = -1, g_uFlip2D = -1, g_uTex2D = -1;
static int g_fail_hb = 0, g_fail_cb = 0, g_fail_img = 0, g_fail_tex = 0, g_fail_swap = 0, g_fail_lock = 0, g_fail_lockpost = 0;
static int g_swap_switched = 0, g_import_switched = 0;
static int g_fail_hb_or_ctx_check = 0;

static GLuint compile(GLenum type, const char* src) {
  GLuint sh = glCreateShader(type);
  glShaderSource(sh, 1, &src, NULL);
  glCompileShader(sh);
  GLint ok = 0; glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[1024]; glGetShaderInfoLog(sh, sizeof(log), NULL, log);
    LOGI("shader compile failed: %s", log);
    glDeleteShader(sh); return 0;
  }
  return sh;
}

static GLuint link_prog(const char* frag, GLint* uTex, GLint* uFlip) {
  GLuint vs = compile(GL_VERTEX_SHADER, VERT_SRC);
  GLuint fs = compile(GL_FRAGMENT_SHADER, frag);
  if (!vs || !fs) return 0;
  GLuint p = glCreateProgram();
  glAttachShader(p, vs); glAttachShader(p, fs);
  glLinkProgram(p);
  GLint ok = 0; glGetProgramiv(p, GL_LINK_STATUS, &ok);
  if (!ok) {
    char log[1024]; glGetProgramInfoLog(p, sizeof(log), NULL, log);
    LOGI("program link failed: %s", log); return 0;
  }
  glDeleteShader(vs); glDeleteShader(fs);
  *uTex = glGetUniformLocation(p, "uTex");
  *uFlip = glGetUniformLocation(p, "uFlip");
  return p;
}

static void dump_egl_err(const char* where) {
  EGLint e = eglGetError();
  if (e != EGL_SUCCESS) LOGI("EGL error at %s: 0x%x", where, e);
}

static void clear_egl_err(void) { while (eglGetError() != EGL_SUCCESS) {} }

static int init_gl(void) {
  const char* ver = (const char*)glGetString(GL_VERSION);
  const char* rnd = (const char*)glGetString(GL_RENDERER);
  LOGI("GL_VERSION=%s GL_RENDERER=%s", ver ? ver : "?", rnd ? rnd : "?");
  g_progOES = link_prog(FRAG_OES, &g_uTexOES, &g_uFlipOES);
  g_prog2D  = link_prog(FRAG_2D,  &g_uTex2D,  &g_uFlip2D);
  if (!g_progOES || !g_prog2D) return -1;
  LOGI("programs: OES=%u 2D=%u", g_progOES, g_prog2D);

  static const float quad[] = { -1.f, -1.f,  1.f, -1.f,  -1.f, 1.f,  1.f, 1.f };
  glGenVertexArrays(1, &g_vao);
  glBindVertexArray(g_vao);
  glGenBuffers(1, &g_vbo);
  glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
  glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
  glEnableVertexAttribArray(0);
  glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), (const void*)0);
  glBindVertexArray(0);

  /* source textures */
  glGenTextures(1, &g_texOES);
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, g_texOES);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

  glGenTextures(1, &g_tex2D);
  glBindTexture(GL_TEXTURE_2D, g_tex2D);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, g_w, g_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);

  /* render target FBO (always used: dump + lock present + blit to window) */
  glGenTextures(1, &g_coltex);
  glBindTexture(GL_TEXTURE_2D, g_coltex);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, g_w, g_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glGenFramebuffers(1, &g_fbo);
  glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_coltex, 0);
  GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  if (st != GL_FRAMEBUFFER_COMPLETE) { LOGI("FBO incomplete 0x%x", st); return -2; }
  return 0;
}

static void write_ppm_rgba(const char* path, const unsigned char* px, int w, int h, int flip) {
  FILE* f = fopen(path, "wb");
  if (!f) { LOGI("cannot write %s: %s", path, strerror(errno)); return; }
  fprintf(f, "P6\n%d %d\n255\n", w, h);
  unsigned char* row = (unsigned char*)malloc((size_t)w * 3);
  for (int y = 0; y < h; y++) {
    int sy = flip ? (h - 1 - y) : y;   /* glReadPixels rows are bottom-up */
    const unsigned char* s = px + (size_t)sy * w * 4;
    for (int x = 0; x < w; x++) { row[x * 3] = s[x * 4]; row[x * 3 + 1] = s[x * 4 + 1]; row[x * 3 + 2] = s[x * 4 + 2]; }
    fwrite(row, 1, (size_t)w * 3, f);
  }
  free(row); fclose(f);
}

/* Bind the EGL context to the calling thread (EGL contexts are thread-local). */
static int attach_current(void) {
  if (g_dpy == EGL_NO_DISPLAY || g_ctx == EGL_NO_CONTEXT) return -1;
  if (eglGetCurrentContext() != EGL_NO_CONTEXT) return 1;
  EGLSurface s = (g_winsurf != EGL_NO_SURFACE && g_present != 2) ? g_winsurf : g_pbuf;
  if (s == EGL_NO_SURFACE) return -2;
  if (!eglMakeCurrent(g_dpy, s, s, g_ctx)) {
    LOGI("eglMakeCurrent(thread attach, %s) failed 0x%x", (s == g_winsurf ? "window" : "pbuffer"), eglGetError());
    return -3;
  }
  LOGI("thread attach: eglMakeCurrent(%s) ok ctx=%p", (s == g_winsurf ? "window" : "pbuffer"), (void*)g_ctx);
  return 0;
}

JNIEXPORT jint JNICALL Java_CfssRt_nativeAttach(JNIEnv* env, jclass clazz) {
  (void)env; (void)clazz;
  return attach_current();
}

JNIEXPORT jint JNICALL Java_CfssRt_nativeInit(JNIEnv* env, jclass clazz, jobject overlaySurface,
                                              jint w, jint h, jint mode, jint flip,
                                              jstring dumpPath, jint dumpFrame, jint importMode, jint presentMode) {
  (void)clazz; (void)mode;
  g_w = w; g_h = h; g_flip = flip; g_dump_frame = dumpFrame;
  g_import = importMode; g_present = presentMode;
  g_dump_path[0] = 0;
  if (dumpPath != NULL) {
    const char* s = (*env)->GetStringUTFChars(env, dumpPath, NULL);
    if (s) { snprintf(g_dump_path, sizeof(g_dump_path), "%s", s); (*env)->ReleaseStringUTFChars(env, dumpPath, s); }
  }
  g_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
  if (g_dpy == EGL_NO_DISPLAY) { LOGI("eglGetDisplay failed"); return -1; }
  EGLint maj = 0, min = 0;
  if (!eglInitialize(g_dpy, &maj, &min)) { LOGI("eglInitialize failed 0x%x", eglGetError()); return -1; }
  LOGI("EGL %d.%d vendor=%s", maj, min, eglQueryString(g_dpy, EGL_VENDOR) ? eglQueryString(g_dpy, EGL_VENDOR) : "?");
  eglBindAPI(EGL_OPENGL_ES_API);
  clear_egl_err();

  /* pbuffer surface first (always available as the current surface) */
  EGLint pb_cfg_attr[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                           EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE };
  EGLint ncfg = 0;
  if (!eglChooseConfig(g_dpy, pb_cfg_attr, &g_cfg, 1, &ncfg) || ncfg < 1) { LOGI("eglChooseConfig(pbuffer) failed 0x%x", eglGetError()); return -1; }
  EGLint pb[] = { EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE };
  g_pbuf = eglCreatePbufferSurface(g_dpy, g_cfg, pb);
  if (g_pbuf == EGL_NO_SURFACE) { LOGI("eglCreatePbufferSurface failed 0x%x", eglGetError()); return -1; }
  EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
  g_ctx = eglCreateContext(g_dpy, g_cfg, EGL_NO_CONTEXT, ctx_attr);
  if (g_ctx == EGL_NO_CONTEXT) { LOGI("eglCreateContext failed 0x%x", eglGetError()); return -1; }
  if (!eglMakeCurrent(g_dpy, g_pbuf, g_pbuf, g_ctx)) { LOGI("eglMakeCurrent(pbuffer) failed 0x%x", eglGetError()); return -1; }
  g_use_win = 0;

  /* overlay window surface: separate WINDOW-bit config, buffers geometry pinned to RGBA_8888 */
  if (overlaySurface != NULL) {
    g_win = ANativeWindow_fromSurface(env, overlaySurface);
    if (!g_win) { LOGI("ANativeWindow_fromSurface -> null (overlay disabled)"); }
  }
  g_have_win = (g_win != NULL);
  if (g_have_win) {
    ANativeWindow_setBuffersGeometry(g_win, g_w, g_h, WINDOW_FORMAT_RGBA_8888);
    clear_egl_err();
    EGLint win_cfg_attr[] = { EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                              EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE };
    EGLConfig wcfg; EGLint nw = 0;
    if (eglChooseConfig(g_dpy, win_cfg_attr, &wcfg, 1, &nw) && nw >= 1) {
      g_winsurf = eglCreateWindowSurface(g_dpy, wcfg, g_win, NULL);
      if (g_winsurf == EGL_NO_SURFACE) LOGI("eglCreateWindowSurface failed 0x%x", eglGetError());
    } else LOGI("eglChooseConfig(window) found no config (0x%x)", eglGetError());
    if (g_winsurf != EGL_NO_SURFACE) {
      EGLint sw = 0, sh = 0;
      eglQuerySurface(g_dpy, g_winsurf, EGL_WIDTH, &sw);
      eglQuerySurface(g_dpy, g_winsurf, EGL_HEIGHT, &sh);
      LOGI("EGL window(overlay) surface %dx%d created (config separate from pbuffer)", sw, sh);
      if (!eglMakeCurrent(g_dpy, g_winsurf, g_winsurf, g_ctx)) {
        LOGI("eglMakeCurrent(window) failed 0x%x -> staying on pbuffer", eglGetError());
        eglDestroySurface(g_dpy, g_winsurf); g_winsurf = EGL_NO_SURFACE;
      } else { g_use_win = 1; }
    }
  }
  if (init_gl() != 0) return -2;
  clear_egl_err();
  /* EGL contexts are thread-local: release the context on this (main) thread so the
   * worker thread can make it current in nativeAttach()/nativeFrame(). */
  eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  LOGI("nativeInit: context released on main thread (worker must nativeAttach)");
  LOGI("nativeInit ok: %dx%d flip=%d import=%d present=%d haveWin=%d useWin=%d dumpFrame=%d dump=%s",
       g_w, g_h, g_flip, g_import, g_present, g_have_win, g_use_win, g_dump_frame, g_dump_path[0] ? g_dump_path : "(none)");
  return 0;
}

static int import_egl(JNIEnv* env, jobject hbObj, EGLImageKHR* out_img) {
  AHardwareBuffer* hb = AHardwareBuffer_fromHardwareBuffer(env, hbObj);
  if (!hb) { if (g_fail_hb++ < 3) LOGI("AHardwareBuffer_fromHardwareBuffer -> null"); return -1; }
  EGLClientBuffer cb = eglGetNativeClientBufferANDROID(hb);
  if (!cb) { if (g_fail_cb++ < 3) LOGI("eglGetNativeClientBufferANDROID -> null (eglErr 0x%x)", eglGetError()); return -2; }
  const EGLint attrs[] = { EGL_IMAGE_PRESERVED_KHR, 1, EGL_NONE };
  EGLImageKHR img = eglCreateImageKHR(g_dpy, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, cb, attrs);
  if (img == EGL_NO_IMAGE_KHR) { if (g_fail_img++ < 3) LOGI("eglCreateImageKHR failed 0x%x", eglGetError()); return -3; }
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, g_texOES);
  glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, (GLeglImageOES)img);
  GLenum e = glGetError();
  if (e != GL_NO_ERROR) {
    if (g_fail_tex++ < 3) LOGI("glEGLImageTargetTexture2DOES error 0x%x", e);
    eglDestroyImageKHR(g_dpy, img);
    return -4;
  }
  *out_img = img;
  return 0;
}

static int import_cpu(JNIEnv* env, jobject hbObj) {
  AHardwareBuffer* hb = AHardwareBuffer_fromHardwareBuffer(env, hbObj);
  if (!hb) { if (g_fail_hb++ < 3) LOGI("AHardwareBuffer_fromHardwareBuffer -> null"); return -1; }
  AHardwareBuffer_Desc d;
  AHardwareBuffer_describe(hb, &d);
  void* vaddr = NULL;
  int rc = AHardwareBuffer_lock(hb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, NULL, &vaddr);
  if (rc != 0) { if (g_fail_lock++ < 3) LOGI("AHardwareBuffer_lock(CPU_READ) rc=%d", rc); return -5; }
  glBindTexture(GL_TEXTURE_2D, g_tex2D);
  glPixelStorei(GL_UNPACK_ROW_LENGTH, (GLint)d.stride);
  glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, g_w, g_h, GL_RGBA, GL_UNSIGNED_BYTE, vaddr);
  glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
  AHardwareBuffer_unlock(hb, NULL);
  GLenum e = glGetError();
  if (e != GL_NO_ERROR) { if (g_fail_tex++ < 3) LOGI("cpu import glTexSubImage2D error 0x%x", e); return -4; }
  return 0;
}

JNIEXPORT jlong JNICALL Java_CfssRt_nativeFrame(JNIEnv* env, jclass clazz, jobject hbObj, jlong ptsNs, jint idx) {
  (void)clazz; (void)ptsNs;
  double t0 = now_us();
  if (eglGetCurrentContext() == EGL_NO_CONTEXT) {
    if (g_fail_hb_or_ctx_check == 0) g_fail_hb_or_ctx_check = 1;
    LOGI("nativeFrame: NO CURRENT CONTEXT on calling thread -> attaching");
    int ar = attach_current();
    if (ar < 0) { LOGI("nativeFrame: attach failed rc=%d", ar); return -20; }
  }
  if (hbObj == NULL) return -1;
  EGLImageKHR img = EGL_NO_IMAGE_KHR;
  int use_egl = (g_import != 2);
  int rc = -1;
  if (use_egl) {
    rc = import_egl(env, hbObj, &img);
    if (rc != 0 && g_import == 0) {
      if (!g_import_switched) { g_import_switched = 1; LOGI("import: EGLImage path failed (rc=%d) -> switching to CPU import (AHardwareBuffer_lock)", rc); }
      g_import = 2; g_import_switched = 1; use_egl = 0;
    }
  }
  if (!use_egl) rc = import_cpu(env, hbObj);
  if (rc != 0) return -100 + rc;

  /* ---- draw source -> FBO ---- */
  glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
  glViewport(0, 0, g_w, g_h);
  glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST); glDisable(GL_SCISSOR_TEST);
  if (use_egl) {
    glUseProgram(g_progOES);
    glUniform1i(g_uTexOES, 0);
    glUniform1f(g_uFlipOES, (float)(g_flip ? 1 : 0));
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, g_texOES);
  } else {
    glUseProgram(g_prog2D);
    glUniform1i(g_uTex2D, 0);
    glUniform1f(g_uFlip2D, (float)(g_flip ? 1 : 0));
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, g_tex2D);
  }
  glBindVertexArray(g_vao);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  glBindVertexArray(0);
  glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
  glFinish();
  GLenum e = glGetError();
  if (e != GL_NO_ERROR) {
    g_fail_tex++;
    if (g_fail_tex <= 3) LOGI("draw glError 0x%x (frame %d, import=%s)", e, idx, use_egl ? "egl" : "cpu");
  }

  /* ---- dump from the FBO (works in every present mode) ---- */
  if (idx == g_dump_frame && g_dump_path[0]) {
    unsigned char* px = (unsigned char*)malloc((size_t)g_w * g_h * 4u);
    if (px) {
      glReadPixels(0, 0, g_w, g_h, GL_RGBA, GL_UNSIGNED_BYTE, px);
      unsigned long long sum = 0; int nz = 0;
      for (size_t i = 0; i < (size_t)g_w * g_h * 4u; i += 4u * 97u) { sum += px[i] + px[i + 1] + px[i + 2]; if (px[i] || px[i + 1] || px[i + 2]) nz++; }
      LOGI("dump frame %d: sampling sum=%llu nonzero=%d (readback from FBO)", idx, sum, nz);
      write_ppm_rgba(g_dump_path, px, g_w, g_h, 1);
    }
  }

  /* ---- present ---- */
  if (g_use_win && g_present != 2) {
    /* blit FBO texture -> window default framebuffer, then swap */
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g_fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    glBlitFramebuffer(0, 0, g_w, g_h, 0, 0, g_w, g_h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glFinish();
    GLenum se = glGetError();
    if (se != GL_NO_ERROR && g_fail_swap++ < 3) LOGI("blit glError 0x%x", se);
    clear_egl_err();
    if (!eglSwapBuffers(g_dpy, g_winsurf)) {
      EGLint ee = eglGetError();
      if (g_fail_swap++ < 3) LOGI("eglSwapBuffers failed 0x%x (frame %d)", ee, idx);
      if (g_present == 0 && !g_swap_switched) {
        g_swap_switched = 1; g_present = 2;
        LOGI("present: eglSwapBuffers failed -> switching to ANativeWindow_lock/unlockAndPost");
        /* drop the window EGL surface, go back to the pbuffer, then use the ANativeWindow directly */
        eglMakeCurrent(g_dpy, g_pbuf, g_pbuf, g_ctx);
        eglDestroySurface(g_dpy, g_winsurf); g_winsurf = EGL_NO_SURFACE; g_use_win = 0;
      }
    }
  }
  if (g_have_win && g_present == 2) {
    /* lock the overlay window buffer and copy the FBO pixels in (CPU present fallback) */
    unsigned char* px = (unsigned char*)malloc((size_t)g_w * g_h * 4u);
    ANativeWindow_Buffer buf;
    int lr = ANativeWindow_lock(g_win, &buf, NULL);
    if (lr != 0) { if (g_fail_lockpost++ < 3) LOGI("ANativeWindow_lock rc=%d", lr); }
    else if (px) {
      glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
      glReadPixels(0, 0, g_w, g_h, GL_RGBA, GL_UNSIGNED_BYTE, px);
      int ww = buf.width < g_w ? buf.width : g_w, hh = buf.height < g_h ? buf.height : g_h;
      for (int y = 0; y < hh; y++) {
        int sy = y;                                    /* already top-down in the window buffer */
        const unsigned char* s = px + (size_t)(g_h - 1 - sy) * g_w * 4;  /* GL readback is bottom-up */
        unsigned char* d = (unsigned char*)buf.bits + (size_t)y * buf.stride * 4;
        memcpy(d, s, (size_t)ww * 4);
      }
      if (ANativeWindow_unlockAndPost(g_win) != 0) { if (g_fail_lockpost++ < 3) LOGI("ANativeWindow_unlockAndPost failed"); }
    }
    if (px) free(px);
  }
  if (img != EGL_NO_IMAGE_KHR) eglDestroyImageKHR(g_dpy, img);
  return (jlong)(now_us() - t0);
}

JNIEXPORT jint JNICALL Java_CfssRt_nativeGetFailCounts(JNIEnv* env, jclass clazz, jintArray out) {
  (void)clazz;
  if (!out) return 0;
  jint v[9] = { g_fail_hb, g_fail_cb, g_fail_img, g_fail_tex, g_fail_swap, g_fail_lock, g_fail_lockpost,
                g_import_switched, g_swap_switched };
  (*env)->SetIntArrayRegion(env, out, 0, 9, v);
  return 0;
}

JNIEXPORT void JNICALL Java_CfssRt_nativeClose(JNIEnv* env, jclass clazz) {
  (void)env; (void)clazz;
  if (g_dpy != EGL_NO_DISPLAY) {
    eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (g_progOES) glDeleteProgram(g_progOES);
    if (g_prog2D) glDeleteProgram(g_prog2D);
    if (g_texOES) glDeleteTextures(1, &g_texOES);
    if (g_tex2D) glDeleteTextures(1, &g_tex2D);
    if (g_coltex) glDeleteTextures(1, &g_coltex);
    if (g_fbo) glDeleteFramebuffers(1, &g_fbo);
    if (g_ctx != EGL_NO_CONTEXT) eglDestroyContext(g_dpy, g_ctx);
    if (g_winsurf != EGL_NO_SURFACE) eglDestroySurface(g_dpy, g_winsurf);
    if (g_pbuf != EGL_NO_SURFACE) eglDestroySurface(g_dpy, g_pbuf);
    if (g_win) ANativeWindow_release(g_win);
    eglTerminate(g_dpy);
    g_dpy = EGL_NO_DISPLAY; g_ctx = EGL_NO_CONTEXT; g_winsurf = EGL_NO_SURFACE; g_pbuf = EGL_NO_SURFACE; g_win = NULL;
  }
  g_progOES = g_prog2D = g_texOES = g_tex2D = g_coltex = g_fbo = g_vao = g_vbo = 0;
  LOGI("nativeClose done");
}
