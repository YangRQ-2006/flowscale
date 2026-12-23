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


/* sr_lite.frag (cfss_gpu) + optional HUD mask mix with the original full-res frame */
static const char* FRAG_SR =
  "#version 300 es\n"
  "precision highp float;\n"
  "uniform sampler2D uSrc;\n"
  "uniform sampler2D uOrig;\n"
  "uniform vec2  uSrcSize;\n"
  "uniform float uSharp;\n"
  "uniform float uRingLo;\n"
  "uniform float uRingHi;\n"
  "uniform vec4  uHud[16];\n"
  "uniform int   uHudCount;\n"
  "in  vec2 vUv;\n"
  "out vec4 oColor;\n"
  "float cr_w(float x) {\n"
  "  x = abs(x);\n"
  "  if (x <= 1.0) return 1.5 * x * x * x - 2.5 * x * x + 1.0;\n"
  "  if (x < 2.0)  return -0.5 * x * x * x + 2.5 * x * x - 4.0 * x + 2.0;\n"
  "  return 0.0;\n"
  "}\n"
  "vec3 cr_tap(vec2 p) {\n"
  "  vec2 ip = floor(p);\n"
  "  vec2 f  = p - ip;\n"
  "  vec3 acc = vec3(0.0);\n"
  "  for (int j = -1; j <= 2; j++) {\n"
  "    for (int i = -1; i <= 2; i++) {\n"
  "      vec2 o = vec2(float(i), float(j));\n"
  "      vec2 uv = (ip + o + 0.5) / uSrcSize;\n"
  "      acc += texture(uSrc, uv).rgb * cr_w(o.x - f.x) * cr_w(o.y - f.y);\n"
  "    }\n"
  "  }\n"
  "  return acc;\n"
  "}\n"
  "void main() {\n"
  "  vec2 uv = vUv;\n"
  "  if (uHudCount > 0) {\n"
  "    vec2 huv = vec2(uv.x, 1.0 - uv.y);\n"     /* hud rects are normalised with row 0 = top */
  "    for (int i = 0; i < 16; i++) {\n"
  "      if (i >= uHudCount) break;\n"
  "      vec4 r = uHud[i];\n"
  "      if (huv.x >= r.x && huv.x <= r.z && huv.y >= r.y && huv.y <= r.w) {\n"
  "        oColor = vec4(texture(uOrig, uv).rgb, 1.0);\n"
  "        return;\n"
  "      }\n"
  "    }\n"
  "  }\n"
  "  vec2 sc = uv * uSrcSize - 0.5;\n"
  "  vec3 c = cr_tap(sc);\n"
  "  vec2 ip = floor(sc);\n"
  "  vec3 t00 = texture(uSrc, (ip + vec2(0.5, 0.5)) / uSrcSize).rgb;\n"
  "  vec3 t10 = texture(uSrc, (ip + vec2(1.5, 0.5)) / uSrcSize).rgb;\n"
  "  vec3 t01 = texture(uSrc, (ip + vec2(0.5, 1.5)) / uSrcSize).rgb;\n"
  "  vec3 t11 = texture(uSrc, (ip + vec2(1.5, 1.5)) / uSrcSize).rgb;\n"
  "  vec3 cmin = min(min(t00, t10), min(t01, t11));\n"
  "  vec3 cmax = max(max(t00, t10), max(t01, t11));\n"
  "  vec3 mid  = 0.5 * (cmin + cmax);\n"
  "  vec3 halfSpan = max(0.5 * (cmax - cmin), vec3(1.0 / 512.0));\n"
  "  vec3 gx = cr_tap(sc + vec2(1.0, 0.0)) - cr_tap(sc - vec2(1.0, 0.0));\n"
  "  vec3 gy = cr_tap(sc + vec2(0.0, 1.0)) - cr_tap(sc - vec2(0.0, 1.0));\n"
  "  vec3 lumW = vec3(0.299, 0.587, 0.114);\n"
  "  vec2 dir = vec2(dot(gx, lumW), dot(gy, lumW));\n"
  "  float gl = length(dir);\n"
  "  vec3 s = c;\n"
  "  if (gl > 1e-5) {\n"
  "    dir /= gl;\n"
  "    vec3 cf = cr_tap(sc + dir);\n"
  "    vec3 cb = cr_tap(sc - dir);\n"
  "    vec3 lap = cf + cb - 2.0 * c;\n"
  "    s = c - uSharp * lap;\n"
  "    vec3 limIn = uRingLo * halfSpan;\n"
  "    s = c + clamp(s - c, -limIn, limIn);\n"
  "    vec3 limOut = uRingHi * halfSpan;\n"
  "    s = clamp(s, mid - limOut, mid + limOut);\n"
  "  }\n"
  "  oColor = vec4(clamp(s, 0.0, 1.0), 1.0);\n"
  "}\n";


/* sr_lite fast path (round 12, --sr-quality low): 5 bilinear taps per output pixel
 * (center + 4 neighbours at +-1 source pixel), unsharp-mask sharpening + anti-ringing clamp.
 * Same uniforms as FRAG_SR (uRingLo used as the band gain; uRingHi unused). */
static const char* FRAG_SR_FAST =
  "#version 300 es\n"
  "precision highp float;\n"
  "uniform sampler2D uSrc;\n"
  "uniform sampler2D uOrig;\n"
  "uniform vec2  uSrcSize;\n"
  "uniform float uSharp;\n"
  "uniform float uRingLo;\n"
  "uniform float uRingHi;\n"
  "uniform vec4  uHud[16];\n"
  "uniform int   uHudCount;\n"
  "in  vec2 vUv;\n"
  "out vec4 oColor;\n"
  "void main() {\n"
  "  vec2 uv = vUv;\n"
  "  if (uHudCount > 0) {\n"
  "    vec2 huv = vec2(uv.x, 1.0 - uv.y);\n"
  "    for (int i = 0; i < 16; i++) {\n"
  "      if (i >= uHudCount) break;\n"
  "      vec4 r = uHud[i];\n"
  "      if (huv.x >= r.x && huv.x <= r.z && huv.y >= r.y && huv.y <= r.w) {\n"
  "        oColor = vec4(texture(uOrig, uv).rgb, 1.0);\n"
  "        return;\n"
  "      }\n"
  "    }\n"
  "  }\n"
  "  vec2 o = 1.0 / uSrcSize;\n"
  "  vec3 c = texture(uSrc, uv).rgb;\n"
  "  vec3 l = texture(uSrc, uv + vec2(-o.x, 0.0)).rgb;\n"
  "  vec3 r = texture(uSrc, uv + vec2( o.x, 0.0)).rgb;\n"
  "  vec3 u = texture(uSrc, uv + vec2(0.0, -o.y)).rgb;\n"
  "  vec3 d = texture(uSrc, uv + vec2(0.0,  o.y)).rgb;\n"
  "  vec3 avg = 0.25 * (l + r + u + d);\n"
  "  vec3 s = c + uSharp * 1.5 * (c - avg);\n"
  "  vec3 cmin = min(c, min(min(l, r), min(u, d)));\n"
  "  vec3 cmax = max(c, max(max(l, r), max(u, d)));\n"
  "  vec3 mid = 0.5 * (cmin + cmax);\n"
  "  vec3 halfSpan = max(0.5 * (cmax - cmin), vec3(1.0 / 512.0));\n"
  "  s = clamp(s, mid - uRingLo * halfSpan, mid + uRingLo * halfSpan);\n"
  "  oColor = vec4(clamp(s, 0.0, 1.0), 1.0);\n"
  "}\n";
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
/* round 10: GPU sr_lite pass (0.5x downsample -> sr_lite -> full-res FBO) */
static int g_sr_mode = 0;
static int g_sr_dw = 0, g_sr_dh = 0;
static int g_sr_quality = 0;
static float g_sr_down = 0.80f;      /* sr source scale vs full-res (0.5..1.0) */
static int g_swap_interval = 0;      /* eglSwapInterval (0 = don't block on vsync) */  /* 0 = low (5-tap fast), 1 = high (full Catmull-Rom sr_lite.frag) */
static float g_sr_sharp = 0.35f, g_sr_lo = 1.35f, g_sr_hi = 2.35f;
static float g_hud[64]; static int g_hud_n = 0;
static GLuint g_progSR = 0, g_coltex2 = 0, g_fbo2 = 0, g_srDownTex = 0, g_srDownFbo = 0;
static GLint g_uSrSrc = -1, g_uSrOrig = -1, g_uSrSize = -1, g_uSrSharp = -1, g_uSrLo = -1, g_uSrHi = -1, g_uSrHud = -1, g_uSrHudN = -1;
static int g_fail_hb = 0, g_fail_cb = 0, g_fail_img = 0, g_fail_tex = 0, g_fail_swap = 0, g_fail_lock = 0, g_fail_lockpost = 0;
static int g_swap_switched = 0, g_import_switched = 0;
static int g_fail_hb_or_ctx_check = 0;
static double g_sr_us_sum = 0.0; static int g_sr_calls = 0;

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

  if (g_sr_mode) {
    GLint dummy1 = -1, dummy2 = -1;
    g_progSR = link_prog(g_sr_quality ? FRAG_SR : FRAG_SR_FAST, &dummy1, &dummy2);
    if (!g_progSR) { LOGI("sr_lite program failed (quality=%s)", g_sr_quality ? "high" : "low"); return -3; }
    /* round 11: resolve every sr_lite uniform by its real name and log the locations */
    g_uSrSrc   = glGetUniformLocation(g_progSR, "uSrc");
    g_uSrSize  = glGetUniformLocation(g_progSR, "uSrcSize");
    g_uSrOrig  = glGetUniformLocation(g_progSR, "uOrig");
    g_uSrSharp = glGetUniformLocation(g_progSR, "uSharp");
    g_uSrLo    = glGetUniformLocation(g_progSR, "uRingLo");
    g_uSrHi    = glGetUniformLocation(g_progSR, "uRingHi");
    g_uSrHud   = glGetUniformLocation(g_progSR, "uHud[0]");
    if (g_uSrHud < 0) g_uSrHud = glGetUniformLocation(g_progSR, "uHud");
    g_uSrHudN  = glGetUniformLocation(g_progSR, "uHudCount");
    LOGI("sr_lite uniforms: uSrc=%d uSrcSize=%d uOrig=%d uSharp=%d uRingLo=%d uRingHi=%d uHud=%d uHudCount=%d",
         g_uSrSrc, g_uSrSize, g_uSrOrig, g_uSrSharp, g_uSrLo, g_uSrHi, g_uSrHud, g_uSrHudN);
    if (g_uSrSrc < 0 || g_uSrSize < 0 || g_uSrOrig < 0 || g_uSrSharp < 0 || g_uSrHudN < 0) {
      LOGI("sr_lite: MISSING uniform location(s) -> abort init");
      return -3;
    }
    LOGI("sr_lite quality=%s (%s)", g_sr_quality ? "high" : "low",
         g_sr_quality ? "Catmull-Rom 4x4 + directional sharpen (full)" : "5-tap bilinear + unsharp + anti-ring (fast)");
    int hw = (int)(g_w * g_sr_down + 0.5f), hh = (int)(g_h * g_sr_down + 0.5f);
    if (hw < 16) hw = 16; if (hh < 16) hh = 16;
    if (hw > g_w) hw = g_w; if (hh > g_h) hh = g_h;
    g_sr_dw = hw; g_sr_dh = hh;
    glGenTextures(1, &g_srDownTex);
    glBindTexture(GL_TEXTURE_2D, g_srDownTex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, hw, hh, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &g_srDownFbo);
    glBindFramebuffer(GL_FRAMEBUFFER, g_srDownFbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_srDownTex, 0);
    st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (st != GL_FRAMEBUFFER_COMPLETE) { LOGI("srDown FBO incomplete 0x%x", st); return -2; }
    glGenTextures(1, &g_coltex2);
    glBindTexture(GL_TEXTURE_2D, g_coltex2);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, g_w, g_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glGenFramebuffers(1, &g_fbo2);
    glBindFramebuffer(GL_FRAMEBUFFER, g_fbo2);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_coltex2, 0);
    st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (st != GL_FRAMEBUFFER_COMPLETE) { LOGI("srOut FBO incomplete 0x%x", st); return -2; }
    LOGI("sr_lite pass ready: src %dx%d (down=%.3f) -> out %dx%d sharp=%.2f ringLo=%.2f ringHi=%.2f hud=%d",
         hw, hh, g_sr_down, g_w, g_h, g_sr_sharp, g_sr_lo, g_sr_hi, g_hud_n);
  }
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
                                              jstring dumpPath, jint dumpFrame, jint importMode, jint presentMode,
                                              jint srMode, jint srQuality, jfloat srSharp, jfloat srLo, jfloat srHi,
                                              jfloat srDown, jint swapInterval,
                                              jfloatArray hudRects, jint hudN) {
  (void)clazz; (void)mode;
  g_w = w; g_h = h; g_flip = flip; g_dump_frame = dumpFrame;
  g_import = importMode; g_present = presentMode;
  g_sr_mode = srMode; g_sr_quality = srQuality; g_sr_sharp = srSharp; g_sr_lo = srLo; g_sr_hi = srHi;
  g_sr_down = (srDown < 0.25f) ? 0.25f : (srDown > 1.0f ? 1.0f : srDown);
  g_swap_interval = swapInterval;
  g_hud_n = 0;
  if (hudRects != NULL && hudN > 0) {
    jsize len = (*env)->GetArrayLength(env, hudRects);
    int take = hudN > 16 ? 16 : hudN;
    if (take * 4 > len) take = len / 4;
    (*env)->GetFloatArrayRegion(env, hudRects, 0, take * 4, g_hud);
    g_hud_n = take;
  }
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
      } else {
        g_use_win = 1;
        eglSwapInterval(g_dpy, g_swap_interval);
        EGLint got = -1; eglQuerySurface(g_dpy, g_winsurf, EGL_SWAP_BEHAVIOR, &got);
        LOGI("eglSwapInterval(%d) set on window surface (swap_behavior=0x%x)", g_swap_interval, got);
      }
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
      g_import = 2; use_egl = 0;
    }
  }
  if (!use_egl) rc = import_cpu(env, hbObj);
  if (rc != 0) return -100 + rc;

  /* round 13: when the overlay EGL window surface is current, render the FINAL pass straight into
   * the default framebuffer (0) -- no full-screen FBO -> window glBlitFramebuffer, no vsync wait
   * (eglSwapInterval(0)).  Lock-present / offscreen keep FBO targets for dump + readback. */
  int direct_win = (g_use_win && g_present != 2);
  GLuint draw_fbo = (!g_sr_mode && direct_win) ? 0 : g_fbo;

  /* ---- draw source -> FBO (g_coltex) or directly to window 0 ---- */
  glBindFramebuffer(GL_FRAMEBUFFER, draw_fbo);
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
  glFinish();
  GLenum e = glGetError();
  if (e != GL_NO_ERROR) {
    g_fail_tex++;
    if (g_fail_tex <= 3) LOGI("draw glError 0x%x (frame %d, import=%s)", e, idx, use_egl ? "egl" : "cpu");
  }

  GLuint out_fbo = draw_fbo;
  /* ---- optional GPU sr_lite pass: downsample by g_sr_down -> sharpen -> full res ---- */
  if (g_sr_mode) {
    double t_sr0 = now_us();
    int hw = g_sr_dw, hh = g_sr_dh;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, g_fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_srDownFbo);
    glBlitFramebuffer(0, 0, g_w, g_h, 0, 0, hw, hh, GL_COLOR_BUFFER_BIT, GL_LINEAR);
    { GLenum eb = glGetError(); if (eb != GL_NO_ERROR) { g_fail_tex++; if (g_fail_tex <= 3) LOGI("sr downsample blit glError 0x%x (frame %d)", eb, idx); } }
    out_fbo = direct_win ? 0 : g_fbo2;
    glBindFramebuffer(GL_FRAMEBUFFER, out_fbo);
    glViewport(0, 0, g_w, g_h);
    glUseProgram(g_progSR);
    glUniform1i(g_uSrSrc, 0);
    glUniform1i(g_uSrOrig, 1);
    glUniform2f(g_uSrSize, (float)hw, (float)hh);
    glUniform1f(g_uSrSharp, g_sr_sharp);
    if (g_uSrLo >= 0) glUniform1f(g_uSrLo, g_sr_lo);
    if (g_uSrHi >= 0) glUniform1f(g_uSrHi, g_sr_hi);
    glUniform1i(g_uSrHudN, g_hud_n);
    if (g_hud_n > 0) glUniform4fv(g_uSrHud, g_hud_n, g_hud);
    glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, g_coltex);
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, g_srDownTex);
    glBindVertexArray(g_vao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);
    glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, 0);
    glFinish();
    double tsr = now_us();
    g_sr_us_sum += (tsr - t_sr0); g_sr_calls++;
    GLenum e2 = glGetError();
    if (e2 != GL_NO_ERROR) { g_fail_tex++; if (g_fail_tex <= 3) LOGI("sr pass glError 0x%x (frame %d)", e2, idx); }
  }

  /* ---- dump from the output FBO (works in every present mode) ---- */
  if (idx == g_dump_frame && g_dump_path[0]) {
    glBindFramebuffer(GL_FRAMEBUFFER, out_fbo);
    unsigned char* px = (unsigned char*)malloc((size_t)g_w * g_h * 4u);
    if (px) {
      glReadPixels(0, 0, g_w, g_h, GL_RGBA, GL_UNSIGNED_BYTE, px);
      unsigned long long sum = 0; int nz = 0;
      for (size_t i = 0; i < (size_t)g_w * g_h * 4u; i += 4u * 97u) { sum += px[i] + px[i + 1] + px[i + 2]; if (px[i] || px[i + 1] || px[i + 2]) nz++; }
      LOGI("dump frame %d: sampling sum=%llu nonzero=%d (readback from FBO, sr=%d)", idx, sum, nz, g_sr_mode);
      write_ppm_rgba(g_dump_path, px, g_w, g_h, 1);
    }
  }

  /* ---- present ---- */
  if (direct_win) {
    /* final pass was rendered straight into the window default FB: just swap */
    clear_egl_err();
    if (!eglSwapBuffers(g_dpy, g_winsurf)) {
      EGLint ee = eglGetError();
      if (g_fail_swap++ < 3) LOGI("eglSwapBuffers failed 0x%x (frame %d)", ee, idx);
      if (g_present == 0 && !g_swap_switched) {
        g_swap_switched = 1; g_present = 2;
        LOGI("present: eglSwapBuffers failed -> switching to ANativeWindow_lock/unlockAndPost");
        eglMakeCurrent(g_dpy, g_pbuf, g_pbuf, g_ctx);
        eglDestroySurface(g_dpy, g_winsurf); g_winsurf = EGL_NO_SURFACE; g_use_win = 0;
      }
    }
  } else if (g_have_win && g_present == 2) {
    unsigned char* px = (unsigned char*)malloc((size_t)g_w * g_h * 4u);
    ANativeWindow_Buffer buf;
    int lr = ANativeWindow_lock(g_win, &buf, NULL);
    if (lr != 0) { if (g_fail_lockpost++ < 3) LOGI("ANativeWindow_lock rc=%d", lr); }
    else if (px) {
      glBindFramebuffer(GL_FRAMEBUFFER, out_fbo);
      glReadPixels(0, 0, g_w, g_h, GL_RGBA, GL_UNSIGNED_BYTE, px);
      int ww = buf.width < g_w ? buf.width : g_w, hh = buf.height < g_h ? buf.height : g_h;
      for (int y = 0; y < hh; y++) {
        const unsigned char* s2 = px + (size_t)(g_h - 1 - y) * g_w * 4;
        unsigned char* d = (unsigned char*)buf.bits + (size_t)y * buf.stride * 4;
        memcpy(d, s2, (size_t)ww * 4);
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

JNIEXPORT jdouble JNICALL Java_CfssRt_nativeGetSrMs(JNIEnv* env, jclass clazz) {
  (void)env; (void)clazz;
  return g_sr_calls > 0 ? (g_sr_us_sum / (double)g_sr_calls) / 1000.0 : 0.0;
}

JNIEXPORT jlong JNICALL Java_CfssRt_nativeGetSrCalls(JNIEnv* env, jclass clazz) {
  (void)env; (void)clazz;
  return (jlong)g_sr_calls;
}

JNIEXPORT void JNICALL Java_CfssRt_nativeClose(JNIEnv* env, jclass clazz) {
  (void)env; (void)clazz;
  if (g_dpy != EGL_NO_DISPLAY) {
    eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    if (g_progOES) glDeleteProgram(g_progOES);
    if (g_prog2D) glDeleteProgram(g_prog2D);
    if (g_progSR) glDeleteProgram(g_progSR);
    if (g_coltex2) glDeleteTextures(1, &g_coltex2);
    if (g_fbo2) glDeleteFramebuffers(1, &g_fbo2);
    if (g_srDownTex) glDeleteTextures(1, &g_srDownTex);
    if (g_srDownFbo) glDeleteFramebuffers(1, &g_srDownFbo);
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
