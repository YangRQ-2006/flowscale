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
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>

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

/* ---- round 14: CFTSR temporal SR (warp prev TSR with NPU flow + fuse + detail) ---- */
static const char* FRAG_TSR =
  "#version 300 es\n"
  "precision highp float;\n"
  "uniform sampler2D uSR;\n"
  "uniform sampler2D uPrev;\n"
  "uniform sampler2D uPrevVar;\n"
  "uniform sampler2D uFlow;\n"
  "uniform vec2  uSize;\n"
  "uniform vec2  uFlowSize;\n"
  "uniform float uTau;\n"
  "uniform float uAlphaMax;\n"
  "uniform float uDetailK;\n"
  "uniform int   uUseFlow;\n"
  "uniform int   uFirst;\n"
  "uniform vec4  uHud[16];\n"
  "uniform int   uHudCount;\n"
  "in  vec2 vUv;\n"
  "out vec4 oColor;\n"
  "out float oVar;\n"
  "void main() {\n"
  "  vec3 sr = texture(uSR, vUv).rgb;\n"
  "  if (uHudCount > 0) {\n"
  "    vec2 huv = vec2(vUv.x, 1.0 - vUv.y);\n"
  "    for (int i = 0; i < 16; i++) {\n"
  "      if (i >= uHudCount) break;\n"
  "      vec4 r = uHud[i];\n"
  "      if (huv.x >= r.x && huv.x <= r.z && huv.y >= r.y && huv.y <= r.w) { oColor = vec4(sr, 1.0); oVar = 0.0; return; }\n"
  "    }\n"
  "  }\n"
  "  vec2 px = 1.0 / uSize;\n"
  "  vec3 nl = texture(uSR, vUv + vec2(-px.x, 0.0)).rgb;\n"
  "  vec3 nr = texture(uSR, vUv + vec2( px.x, 0.0)).rgb;\n"
  "  vec3 nu = texture(uSR, vUv + vec2(0.0, -px.y)).rgb;\n"
  "  vec3 nd = texture(uSR, vUv + vec2(0.0,  px.y)).rgb;\n"
  "  vec3 blur = 0.25 * (nl + nr + nu + nd);\n"
  "  vec3 detail = sr - blur;\n"
  "  vec3 cmin = min(sr, min(min(nl, nr), min(nu, nd)));\n"
  "  vec3 cmax = max(sr, max(max(nl, nr), max(nu, nd)));\n"
  "  if (uFirst == 1 || uUseFlow == 0) {\n"
  "    oColor = vec4(clamp(sr + uDetailK * detail, 0.0, 1.0), 1.0);\n"
  "    oVar = 0.0;\n"
  "    return;\n"
  "  }\n"
  "  vec2 f = texture(uFlow, vUv).rg;\n"
  "  vec2 d = f * uSize / uFlowSize;\n"
  "  float dl = length(d);\n"
  "  if (dl > 64.0) d *= 64.0 / max(dl, 1e-6);\n"
  "  vec2 suv = vUv - d * px;\n"
  "  float valid = step(0.0, suv.x) * step(suv.x, 1.0) * step(0.0, suv.y) * step(suv.y, 1.0);\n"
  "  vec2 cuv = clamp(suv, 0.0, 1.0);\n"
  "  vec3 warped = texture(uPrev, cuv).rgb;\n"
  "  float wv = texture(uPrevVar, cuv).r;\n"
  "  vec3 diff = sr - warped;\n"
  "  float dm = abs(dot(diff, vec3(0.3333)));\n"
  "  float tau = uTau;\n"
  "  float w = uAlphaMax / (1.0 + (dm / tau) * (dm / tau)) / (1.0 + 0.5 * wv / (tau * tau));\n"
  "  w *= valid;\n"
  "  vec3 tsr = mix(sr, warped, w);\n"
  "  vec3 margin = vec3(0.02);\n"
  "  tsr = clamp(tsr, cmin - margin, cmax + margin);\n"
  "  float varCur = 0.85 * wv + 0.15 * dot(diff, diff) / 3.0;\n"
  "  tsr = tsr + uDetailK * detail;\n"
  "  oColor = vec4(clamp(tsr, 0.0, 1.0), 1.0);\n"
  "  oVar = clamp(varCur, 0.0, 1.0);\n"
  "}\n";

/* ---- round 17: SMAA-style post AA (LUT-free).
 * edge-aware directional blend; 2-pass variant = edge matte + 9-tap tangential blend.
 * HUD mask regions are never touched (uHud/uHudCount same convention as sr/tsr). */
static const char* FRAG_AA_LOW =
  "#version 300 es\n"
  "precision highp float;\n"
  "uniform sampler2D uAASrc;\n"
  "uniform vec2  uAATexel;\n"
  "uniform float uAAEdge;\n"
  "uniform vec4  uHud[16];\n"
  "uniform int   uHudCount;\n"
  "in  vec2 vUv;\n"
  "out vec4 oColor;\n"
  "float luma3(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }\n"
  "void main() {\n"
  "  vec3 c = texture(uAASrc, vUv).rgb;\n"
  "  if (uHudCount > 0) {\n"
  "    vec2 huv = vec2(vUv.x, 1.0 - vUv.y);\n"
  "    for (int i = 0; i < 16; i++) {\n"
  "      if (i >= uHudCount) break;\n"
  "      vec4 r = uHud[i];\n"
  "      if (huv.x >= r.x && huv.x <= r.z && huv.y >= r.y && huv.y <= r.w) { oColor = vec4(c, 1.0); return; }\n"
  "    }\n"
  "  }\n"
  "  vec2 t = uAATexel;\n"
  "  vec3 n = texture(uAASrc, vUv + vec2(0.0, -t.y)).rgb;\n"
  "  vec3 s = texture(uAASrc, vUv + vec2(0.0,  t.y)).rgb;\n"
  "  vec3 w = texture(uAASrc, vUv + vec2(-t.x, 0.0)).rgb;\n"
  "  vec3 e = texture(uAASrc, vUv + vec2( t.x, 0.0)).rgb;\n"
  "  float lc = luma3(c);\n"
  "  float lmin = min(lc, min(min(luma3(n), luma3(s)), min(luma3(w), luma3(e))));\n"
  "  float lmax = max(lc, max(max(luma3(n), luma3(s)), max(luma3(w), luma3(e))));\n"
  "  float rng = lmax - lmin;\n"
  "  if (rng < uAAEdge) { oColor = vec4(c, 1.0); return; }\n"
  "  vec2 g = vec2(luma3(e) - luma3(w), luma3(s) - luma3(n));\n"
  "  float gl = length(g);\n"
  "  if (gl < 1e-5) { oColor = vec4(c, 1.0); return; }\n"
  "  vec2 dir = vec2(-g.y, g.x) / gl;\n"
  "  vec2 o1 = dir * t;\n"
  "  vec3 acc = c * 2.0;\n"
  "  acc += texture(uAASrc, vUv + o1).rgb;\n"
  "  acc += texture(uAASrc, vUv - o1).rgb;\n"
  "  acc += texture(uAASrc, vUv + o1 * 2.0).rgb * 0.5;\n"
  "  acc += texture(uAASrc, vUv - o1 * 2.0).rgb * 0.5;\n"
  "  acc /= 5.0;\n"
  "  vec3 mn = min(c, min(min(n, s), min(w, e)));\n"
  "  vec3 mx = max(c, max(max(n, s), max(w, e)));\n"
  "  acc = clamp(acc, mn, mx);\n"
  "  float wgt = smoothstep(uAAEdge, uAAEdge * 3.0, rng) * 0.80;\n"
  "  oColor = vec4(mix(c, acc, wgt), 1.0);\n"
  "}\n";

static const char* FRAG_AA_EDGE =
  "#version 300 es\n"
  "precision highp float;\n"
  "uniform sampler2D uAASrc;\n"
  "uniform vec2  uAATexel;\n"
  "uniform float uAAEdge;\n"
  "uniform vec4  uHud[16];\n"
  "uniform int   uHudCount;\n"
  "in  vec2 vUv;\n"
  "out vec4 oColor;\n"
  "float luma3(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }\n"
  "void main() {\n"
  "  float lc = luma3(texture(uAASrc, vUv).rgb);\n"
  "  float ln = luma3(texture(uAASrc, vUv + vec2(0.0, -uAATexel.y)).rgb);\n"
  "  float ls = luma3(texture(uAASrc, vUv + vec2(0.0,  uAATexel.y)).rgb);\n"
  "  float lw = luma3(texture(uAASrc, vUv + vec2(-uAATexel.x, 0.0)).rgb);\n"
  "  float le = luma3(texture(uAASrc, vUv + vec2( uAATexel.x, 0.0)).rgb);\n"
  "  float eH = smoothstep(uAAEdge, 2.0 * uAAEdge, abs(ln - ls));\n"
  "  float eV = smoothstep(uAAEdge, 2.0 * uAAEdge, abs(lw - le));\n"
  "  vec2 huv = vec2(vUv.x, 1.0 - vUv.y);\n"
  "  for (int i = 0; i < 16; i++) {\n"
  "    if (i >= uHudCount) break;\n"
  "    vec4 r = uHud[i];\n"
  "    if (huv.x >= r.x && huv.x <= r.z && huv.y >= r.y && huv.y <= r.w) { eH = 0.0; eV = 0.0; }\n"
  "  }\n"
  "  oColor = vec4(eH, eV, lc, 1.0);\n"
  "}\n";

static const char* FRAG_AA_BLEND =
  "#version 300 es\n"
  "precision highp float;\n"
  "uniform sampler2D uAASrc;\n"
  "uniform sampler2D uAAEdgeTex;\n"
  "uniform vec2  uAATexel;\n"
  "uniform float uAAEdge;\n"
  "uniform vec4  uHud[16];\n"
  "uniform int   uHudCount;\n"
  "in  vec2 vUv;\n"
  "out vec4 oColor;\n"
  "float luma3(vec3 c) { return dot(c, vec3(0.299, 0.587, 0.114)); }\n"
  "void main() {\n"
  "  vec3 c = texture(uAASrc, vUv).rgb;\n"
  "  vec2 huv = vec2(vUv.x, 1.0 - vUv.y);\n"
  "  for (int i = 0; i < 16; i++) {\n"
  "    if (i >= uHudCount) break;\n"
  "    vec4 r = uHud[i];\n"
  "    if (huv.x >= r.x && huv.x <= r.z && huv.y >= r.y && huv.y <= r.w) { oColor = vec4(c, 1.0); return; }\n"
  "  }\n"
  "  vec4 em = texture(uAAEdgeTex, vUv);\n"
  "  float strength = clamp(max(em.r, em.g), 0.0, 1.0);\n"
  "  if (strength < 0.02) { oColor = vec4(c, 1.0); return; }\n"
  "  vec2 t = uAATexel;\n"
  "  float lw = luma3(texture(uAASrc, vUv + vec2(-t.x, 0.0)).rgb);\n"
  "  float le = luma3(texture(uAASrc, vUv + vec2( t.x, 0.0)).rgb);\n"
  "  float ln = luma3(texture(uAASrc, vUv + vec2(0.0, -t.y)).rgb);\n"
  "  float ls = luma3(texture(uAASrc, vUv + vec2(0.0,  t.y)).rgb);\n"
  "  vec2 g = vec2(le - lw, ls - ln);\n"
  "  float gl = length(g);\n"
  "  if (gl < 1e-5) { oColor = vec4(c, 1.0); return; }\n"
  "  vec2 dir = vec2(-g.y, g.x) / gl;\n"
  "  float reach = 0.75 + 1.75 * strength;\n"
  "  vec3 acc = c;\n"
  "  float wsum = 1.0;\n"
  "  for (int i = 1; i <= 4; i++) {\n"
  "    float off = float(i) * 0.5 * reach;\n"
  "    vec3 p = texture(uAASrc, vUv + dir * t * off).rgb;\n"
  "    vec3 q = texture(uAASrc, vUv - dir * t * off).rgb;\n"
  "    float wi = 1.0 / float(i);\n"
  "    acc += (p + q) * wi; wsum += 2.0 * wi;\n"
  "  }\n"
  "  acc /= wsum;\n"
  "  vec3 mn = c, mx = c;\n"
  "  for (int j = -1; j <= 1; j++) {\n"
  "    for (int k = -1; k <= 1; k++) {\n"
  "      vec3 s2 = texture(uAASrc, vUv + vec2(float(k), float(j)) * t).rgb;\n"
  "      mn = min(mn, s2); mx = max(mx, s2);\n"
  "    }\n"
  "  }\n"
  "  acc = clamp(acc, mn, mx);\n"
  "  oColor = vec4(mix(c, acc, strength * 0.85), 1.0);\n"
  "}\n";

/* ---- round 18: frame generation (mid-frame synthesis).
 * mid(x,y) = 0.5*prev(x + 0.5*d) + 0.5*cur(x - 0.5*d), d = flow (low-res px) upsampled to output px,
 * clamped to |d| <= uMaxFlow; same math as cfss_gpu/shaders/warp_blend.frag.
 * HUD regions pass cur through untouched (no warp -> no UI ghosting). */
static const char* FRAG_FG =
  "#version 300 es\n"
  "precision highp float;\n"
  "uniform sampler2D uPrev;\n"
  "uniform sampler2D uNext;\n"
  "uniform sampler2D uFlow;\n"
  "uniform vec2  uSize;\n"
  "uniform vec2  uFlowSize;\n"
  "uniform float uMaxFlow;\n"
  "uniform vec4  uHud[16];\n"
  "uniform int   uHudCount;\n"
  "in  vec2 vUv;\n"
  "out vec4 oColor;\n"
  "void main() {\n"
  "  vec3 cur = texture(uNext, vUv).rgb;\n"
  "  if (uHudCount > 0) {\n"
  "    vec2 huv = vec2(vUv.x, 1.0 - vUv.y);\n"
  "    for (int i = 0; i < 16; i++) {\n"
  "      if (i >= uHudCount) break;\n"
  "      vec4 r = uHud[i];\n"
  "      if (huv.x >= r.x && huv.x <= r.z && huv.y >= r.y && huv.y <= r.w) { oColor = vec4(cur, 1.0); return; }\n"
  "    }\n"
  "  }\n"
  "  vec2 f = texture(uFlow, vUv).rg;\n"
  "  vec2 d = f * uSize / uFlowSize;\n"
  "  float dl = length(d);\n"
  "  if (dl > uMaxFlow) d *= uMaxFlow / max(dl, 1e-6);\n"
  "  vec2 off = 0.5 * d / uSize;\n"
  /* flow = prev->next displacement d: cur(x) = prev(x - d), so mid(x) = 0.5*prev(x - 0.5d) + 0.5*cur(x + 0.5d)
   * (round 19: r18 followed warp_blend.frag's +off/-off, which is the reverse sign and produced ghosting) */
  "  vec3 a = texture(uPrev, vUv - off).rgb;\n"
  "  vec3 b = texture(uNext, vUv + off).rgb;\n"
  "  vec3 mid = 0.5 * a + 0.5 * b;\n"
  "  vec3 c1 = texture(uNext, vUv - off).rgb;\n"
  "  vec3 c2 = texture(uNext, vUv + off).rgb;\n"
  "  vec3 mn = min(min(cur, a), min(b, c1));\n"
  "  vec3 mx = max(max(cur, a), max(b, c1));\n"
  "  mid = clamp(mid, mn - 0.02, mx + 0.02);\n"
  "  oColor = vec4(clamp(mid, 0.0, 1.0), 1.0);\n"
  "}\n";

static int g_tsr_mode = 0;
static float g_tsr_tau = 0.030f, g_tsr_amax = 0.5f, g_tsr_detail = 0.5f;
static GLuint g_progTSR = 0, g_tsrTex[2] = {0,0}, g_tsrVar[2] = {0,0}, g_tsrFbo[2] = {0,0};
static int g_tsr_cur = 0, g_tsr_have_prev = 0;
static GLint g_uTSR_SR=-1, g_uTSR_Prev=-1, g_uTSR_Var=-1, g_uTSR_Flow=-1, g_uTSR_Size=-1, g_uTSR_FlowSize=-1;
static GLint g_uTSR_Tau=-1, g_uTSR_Amax=-1, g_uTSR_Detail=-1, g_uTSR_UseFlow=-1, g_uTSR_First=-1, g_uTSR_Hud=-1, g_uTSR_HudN=-1;
static double g_tsr_us_sum = 0.0; static int g_tsr_calls = 0;
static double g_flow_us_sum = 0.0; static int g_flow_calls = 0; static int g_flow_fail = 0;
/* round 16: TSR timing breakdown (per-pass averages; see nativeGetTsrBreakdown) */
static double g_grab_us_sum = 0.0; static int g_grab_calls = 0;
static double g_flowipc_us_sum = 0.0; static int g_flowipc_calls = 0;
static double g_flowup_us_sum = 0.0; static int g_flowup_calls = 0;
static double g_tsrgpu_us_sum = 0.0; static int g_tsrgpu_calls = 0;
static double g_copy_us_sum = 0.0; static int g_copy_calls = 0;

#define FLOW_FW 128   /* round 19 (A): flow grid 256x128 -> 128x64 (matches models/flow.bin) */
#define FLOW_FH 64
static int g_npu_fd = -1;
static char g_flow_shm_path[512] = {0};
static void* g_flow_map = NULL; static size_t g_flow_map_len = 0;
static float* g_lr_prev = NULL;
static float* g_lr_cur = NULL;
static float* g_flow_data = NULL;
static unsigned char* g_lr_bytes = NULL;
static int g_lr_have_prev = 0;
static GLuint g_flowTex = 0, g_lrTex = 0, g_lrFbo = 0;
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
/* round 17: SMAA 1x post AA (0 off, 1 = low 1-pass, 2 = high 2-pass) */
static int g_aa_mode = 0;
static float g_aa_edge = 0.10f;
static GLuint g_progAALow = 0, g_progAAEdge = 0, g_progAABlend = 0;
static GLuint g_aaTexA = 0, g_aaFboA = 0, g_aaTexE = 0, g_aaFboE = 0;
static GLint g_uAA_Src = -1, g_uAA_Texel = -1, g_uAA_Edge = -1, g_uAA_Hud = -1, g_uAA_HudN = -1;
static GLint g_uAE_Src = -1, g_uAE_Texel = -1, g_uAE_Edge = -1, g_uAE_Hud = -1, g_uAE_HudN = -1;
static GLint g_uAB_Src = -1, g_uAB_EdgeTex = -1, g_uAB_Texel = -1, g_uAB_Edge = -1, g_uAB_Hud = -1, g_uAB_HudN = -1;
static double g_aa_us_sum = 0.0; static int g_aa_calls = 0;
/* round 18: frame generation (mid-frame synthesis) */
static int g_fg_mode = 0;
static float g_fg_maxflow = 64.0f;
static GLuint g_progFG = 0, g_fgTexPrev = 0, g_fgTexCur = 0, g_fgTexMid = 0, g_fgFbo = 0, g_fgCurFbo = 0;
static GLint g_uFgPrev = -1, g_uFgNext = -1, g_uFgFlow = -1, g_uFgSize = -1, g_uFgFlowSize = -1, g_uFgMaxFlow = -1, g_uFgHud = -1, g_uFgHudN = -1;
static int g_fg_have_prev = 0;
static double g_fg_us_sum = 0.0; static int g_fg_calls = 0; static int g_fg_fail = 0;
static long g_fg_present = 0;   /* round 19: number of mid frames actually presented */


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

  if (g_tsr_mode) {
    GLint d1 = -1, d2 = -1;
    g_progTSR = link_prog(FRAG_TSR, &d1, &d2);
    if (!g_progTSR) { LOGI("tsr program failed"); return -4; }
    g_uTSR_SR  = glGetUniformLocation(g_progTSR, "uSR");
    g_uTSR_Prev= glGetUniformLocation(g_progTSR, "uPrev");
    g_uTSR_Var = glGetUniformLocation(g_progTSR, "uPrevVar");
    g_uTSR_Flow= glGetUniformLocation(g_progTSR, "uFlow");
    g_uTSR_Size= glGetUniformLocation(g_progTSR, "uSize");
    g_uTSR_FlowSize = glGetUniformLocation(g_progTSR, "uFlowSize");
    g_uTSR_Tau = glGetUniformLocation(g_progTSR, "uTau");
    g_uTSR_Amax= glGetUniformLocation(g_progTSR, "uAlphaMax");
    g_uTSR_Detail = glGetUniformLocation(g_progTSR, "uDetailK");
    g_uTSR_UseFlow= glGetUniformLocation(g_progTSR, "uUseFlow");
    g_uTSR_First = glGetUniformLocation(g_progTSR, "uFirst");
    g_uTSR_Hud = glGetUniformLocation(g_progTSR, "uHud[0]");
    if (g_uTSR_Hud < 0) g_uTSR_Hud = glGetUniformLocation(g_progTSR, "uHud");
    g_uTSR_HudN = glGetUniformLocation(g_progTSR, "uHudCount");
    LOGI("tsr uniforms: uSR=%d uPrev=%d uPrevVar=%d uFlow=%d uSize=%d uFlowSize=%d uTau=%d aMax=%d detail=%d useFlow=%d first=%d hud=%d hudN=%d",
         g_uTSR_SR, g_uTSR_Prev, g_uTSR_Var, g_uTSR_Flow, g_uTSR_Size, g_uTSR_FlowSize, g_uTSR_Tau, g_uTSR_Amax,
         g_uTSR_Detail, g_uTSR_UseFlow, g_uTSR_First, g_uTSR_Hud, g_uTSR_HudN);
    if (g_uTSR_SR < 0 || g_uTSR_Prev < 0 || g_uTSR_Size < 0 || g_uTSR_Flow < 0) { LOGI("tsr: MISSING uniform"); return -4; }
    for (int i = 0; i < 2; i++) {
      glGenTextures(1, &g_tsrTex[i]);
      glBindTexture(GL_TEXTURE_2D, g_tsrTex[i]);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, g_w, g_h, 0, GL_RGBA, GL_HALF_FLOAT, NULL);
      glGenTextures(1, &g_tsrVar[i]);
      glBindTexture(GL_TEXTURE_2D, g_tsrVar[i]);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_R16F, g_w, g_h, 0, GL_RED, GL_HALF_FLOAT, NULL);
      glGenFramebuffers(1, &g_tsrFbo[i]);
      glBindFramebuffer(GL_FRAMEBUFFER, g_tsrFbo[i]);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_tsrTex[i], 0);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, g_tsrVar[i], 0);
      GLenum bufs[2] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1 };
      glDrawBuffers(2, bufs);
      st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
      if (st != GL_FRAMEBUFFER_COMPLETE) { LOGI("tsr FBO[%d] incomplete 0x%x", i, st); glBindFramebuffer(GL_FRAMEBUFFER, 0); return -4; }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glGenTextures(1, &g_flowTex);
    glBindTexture(GL_TEXTURE_2D, g_flowTex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RG16F, FLOW_FW, FLOW_FH, 0, GL_RG, GL_FLOAT, NULL);
    glGenTextures(1, &g_lrTex);
    glBindTexture(GL_TEXTURE_2D, g_lrTex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, FLOW_FW, FLOW_FH, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &g_lrFbo);
    glBindFramebuffer(GL_FRAMEBUFFER, g_lrFbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_lrTex, 0);
    st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    if (st != GL_FRAMEBUFFER_COMPLETE) { LOGI("lr FBO incomplete 0x%x", st); return -4; }
    g_lr_prev = (float*)calloc((size_t)FLOW_FW * FLOW_FH * 3u, sizeof(float));
    g_lr_cur  = (float*)calloc((size_t)FLOW_FW * FLOW_FH * 3u, sizeof(float));
    g_flow_data = (float*)calloc((size_t)FLOW_FW * FLOW_FH * 2u, sizeof(float));
    g_lr_bytes = (unsigned char*)calloc((size_t)FLOW_FW * FLOW_FH * 4u, 1);
    if (!g_lr_prev || !g_lr_cur || !g_flow_data || !g_lr_bytes) { LOGI("tsr: OOM buffers"); return -4; }
    LOGI("tsr pass ready: tau=%.3f alphaMax=%.2f detail=%.2f flow=%dx%d npu=%s", g_tsr_tau, g_tsr_amax, g_tsr_detail,
         FLOW_FW, FLOW_FH, g_npu_fd >= 0 ? "connected" : "OFF (zero flow)");
  }

  if (g_aa_mode) {
    GLint d1 = -1, d2 = -1;
    if (g_aa_mode == 1) {
      g_progAALow = link_prog(FRAG_AA_LOW, &d1, &d2);
      if (!g_progAALow) { LOGI("aa: low program failed"); return -5; }
      g_uAA_Src   = glGetUniformLocation(g_progAALow, "uAASrc");
      g_uAA_Texel = glGetUniformLocation(g_progAALow, "uAATexel");
      g_uAA_Edge  = glGetUniformLocation(g_progAALow, "uAAEdge");
      g_uAA_Hud   = glGetUniformLocation(g_progAALow, "uHud[0]");
      if (g_uAA_Hud < 0) g_uAA_Hud = glGetUniformLocation(g_progAALow, "uHud");
      g_uAA_HudN  = glGetUniformLocation(g_progAALow, "uHudCount");
      LOGI("aa low uniforms: uAASrc=%d uAATexel=%d uAAEdge=%d uHud=%d uHudCount=%d",
           g_uAA_Src, g_uAA_Texel, g_uAA_Edge, g_uAA_Hud, g_uAA_HudN);
      if (g_uAA_Src < 0 || g_uAA_Texel < 0 || g_uAA_Edge < 0) { LOGI("aa low: MISSING uniform"); return -5; }
    } else {
      g_progAAEdge = link_prog(FRAG_AA_EDGE, &d1, &d2);
      if (!g_progAAEdge) { LOGI("aa: edge program failed"); return -5; }
      g_uAE_Src   = glGetUniformLocation(g_progAAEdge, "uAASrc");
      g_uAE_Texel = glGetUniformLocation(g_progAAEdge, "uAATexel");
      g_uAE_Edge  = glGetUniformLocation(g_progAAEdge, "uAAEdge");
      g_uAE_Hud   = glGetUniformLocation(g_progAAEdge, "uHud[0]");
      if (g_uAE_Hud < 0) g_uAE_Hud = glGetUniformLocation(g_progAAEdge, "uHud");
      g_uAE_HudN  = glGetUniformLocation(g_progAAEdge, "uHudCount");
      g_progAABlend = link_prog(FRAG_AA_BLEND, &d1, &d2);
      if (!g_progAABlend) { LOGI("aa: blend program failed"); return -5; }
      g_uAB_Src     = glGetUniformLocation(g_progAABlend, "uAASrc");
      g_uAB_EdgeTex = glGetUniformLocation(g_progAABlend, "uAAEdgeTex");
      g_uAB_Texel   = glGetUniformLocation(g_progAABlend, "uAATexel");
      g_uAB_Edge    = glGetUniformLocation(g_progAABlend, "uAAEdge");
      g_uAB_Hud     = glGetUniformLocation(g_progAABlend, "uHud[0]");
      if (g_uAB_Hud < 0) g_uAB_Hud = glGetUniformLocation(g_progAABlend, "uHud");
      g_uAB_HudN    = glGetUniformLocation(g_progAABlend, "uHudCount");
      LOGI("aa high uniforms: edge[uAASrc=%d uAATexel=%d uAAEdge=%d uHud=%d uHudN=%d] blend[uAASrc=%d uAAEdgeTex=%d uAATexel=%d uAAEdge=%d uHud=%d uHudN=%d]",
           g_uAE_Src, g_uAE_Texel, g_uAE_Edge, g_uAE_Hud, g_uAE_HudN,
           g_uAB_Src, g_uAB_EdgeTex, g_uAB_Texel, g_uAB_Edge, g_uAB_Hud, g_uAB_HudN);
      if (g_uAE_Src < 0 || g_uAE_Texel < 0 || g_uAE_Edge < 0 ||
          g_uAB_Src < 0 || g_uAB_EdgeTex < 0 || g_uAB_Texel < 0) { LOGI("aa high: MISSING uniform"); return -5; }
    }
    glGenTextures(1, &g_aaTexA);
    glBindTexture(GL_TEXTURE_2D, g_aaTexA);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, g_w, g_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glGenFramebuffers(1, &g_aaFboA);
    glBindFramebuffer(GL_FRAMEBUFFER, g_aaFboA);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_aaTexA, 0);
    st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (st != GL_FRAMEBUFFER_COMPLETE) { LOGI("aa A FBO incomplete 0x%x", st); glBindFramebuffer(GL_FRAMEBUFFER, 0); return -5; }
    if (g_aa_mode == 2) {
      glGenTextures(1, &g_aaTexE);
      glBindTexture(GL_TEXTURE_2D, g_aaTexE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, g_w, g_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
      glGenFramebuffers(1, &g_aaFboE);
      glBindFramebuffer(GL_FRAMEBUFFER, g_aaFboE);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_aaTexE, 0);
      st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
      if (st != GL_FRAMEBUFFER_COMPLETE) { LOGI("aa E FBO incomplete 0x%x", st); glBindFramebuffer(GL_FRAMEBUFFER, 0); return -5; }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    LOGI("aa pass ready: mode=%s edge=%.2f res=%dx%d", g_aa_mode == 2 ? "smaa/high" : "smaa/low", g_aa_edge, g_w, g_h);
  }

  if (g_fg_mode) {
    GLint d1 = -1, d2 = -1;
    g_progFG = link_prog(FRAG_FG, &d1, &d2);
    if (!g_progFG) { LOGI("fg: program failed"); return -6; }
    g_uFgPrev     = glGetUniformLocation(g_progFG, "uPrev");
    g_uFgNext     = glGetUniformLocation(g_progFG, "uNext");
    g_uFgFlow     = glGetUniformLocation(g_progFG, "uFlow");
    g_uFgSize     = glGetUniformLocation(g_progFG, "uSize");
    g_uFgFlowSize = glGetUniformLocation(g_progFG, "uFlowSize");
    g_uFgMaxFlow  = glGetUniformLocation(g_progFG, "uMaxFlow");
    g_uFgHud      = glGetUniformLocation(g_progFG, "uHud[0]");
    if (g_uFgHud < 0) g_uFgHud = glGetUniformLocation(g_progFG, "uHud");
    g_uFgHudN     = glGetUniformLocation(g_progFG, "uHudCount");
    LOGI("fg uniforms: uPrev=%d uNext=%d uFlow=%d uSize=%d uFlowSize=%d uMaxFlow=%d uHud=%d uHudN=%d",
         g_uFgPrev, g_uFgNext, g_uFgFlow, g_uFgSize, g_uFgFlowSize, g_uFgMaxFlow, g_uFgHud, g_uFgHudN);
    if (g_uFgPrev < 0 || g_uFgNext < 0 || g_uFgFlow < 0 || g_uFgSize < 0 || g_uFgFlowSize < 0 || g_uFgMaxFlow < 0) {
      LOGI("fg: MISSING uniform location(s) -> abort init");
      return -6;
    }
    GLuint t[3] = {0,0,0};
    glGenTextures(3, t);
    g_fgTexPrev = t[0]; g_fgTexCur = t[1]; g_fgTexMid = t[2];
    for (int i = 0; i < 3; i++) {
      glBindTexture(GL_TEXTURE_2D, t[i]);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, g_w, g_h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    }
    glGenFramebuffers(1, &g_fgFbo);
    glBindFramebuffer(GL_FRAMEBUFFER, g_fgFbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_fgTexMid, 0);
    st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (st != GL_FRAMEBUFFER_COMPLETE) { LOGI("fg Mid FBO incomplete 0x%x", st); glBindFramebuffer(GL_FRAMEBUFFER, 0); return -6; }
    glGenFramebuffers(1, &g_fgCurFbo);
    glBindFramebuffer(GL_FRAMEBUFFER, g_fgCurFbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_fgTexCur, 0);
    st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (st != GL_FRAMEBUFFER_COMPLETE) { LOGI("fg Cur FBO incomplete 0x%x", st); glBindFramebuffer(GL_FRAMEBUFFER, 0); return -6; }
    /* fg depends on the NPU flow path: make sure the flow texture + 256x128 lr buffers exist even when TSR is off */
    if (!g_flowTex) {
      glGenTextures(1, &g_flowTex);
      glBindTexture(GL_TEXTURE_2D, g_flowTex);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RG16F, FLOW_FW, FLOW_FH, 0, GL_RG, GL_FLOAT, NULL);
    }
    if (!g_lrFbo) {
      glGenTextures(1, &g_lrTex);
      glBindTexture(GL_TEXTURE_2D, g_lrTex);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, FLOW_FW, FLOW_FH, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
      glGenFramebuffers(1, &g_lrFbo);
      glBindFramebuffer(GL_FRAMEBUFFER, g_lrFbo);
      glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_lrTex, 0);
      st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
      if (st != GL_FRAMEBUFFER_COMPLETE) { LOGI("fg lr FBO incomplete 0x%x", st); glBindFramebuffer(GL_FRAMEBUFFER, 0); return -6; }
    }
    if (!g_lr_prev || !g_lr_cur || !g_flow_data || !g_lr_bytes) {
      if (!g_lr_prev)   g_lr_prev   = (float*)calloc((size_t)FLOW_FW * FLOW_FH * 3u, sizeof(float));
      if (!g_lr_cur)    g_lr_cur    = (float*)calloc((size_t)FLOW_FW * FLOW_FH * 3u, sizeof(float));
      if (!g_flow_data) g_flow_data = (float*)calloc((size_t)FLOW_FW * FLOW_FH * 2u, sizeof(float));
      if (!g_lr_bytes)  g_lr_bytes  = (unsigned char*)calloc((size_t)FLOW_FW * FLOW_FH * 4u, 1);
      if (!g_lr_prev || !g_lr_cur || !g_flow_data || !g_lr_bytes) { LOGI("fg: OOM buffers"); return -6; }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    LOGI("fg pass ready: mode=mid res=%dx%d maxflow=%.1f flow=%dx%d npu=%s", g_w, g_h, g_fg_maxflow,
         FLOW_FW, FLOW_FH, g_npu_fd >= 0 ? "connected" : "OFF");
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
                                              jint tsrMode, jfloat tsrTau, jfloat tsrAmax, jfloat tsrDetail,
                                              jfloatArray hudRects, jint hudN, jint aaMode, jfloat aaEdge,
                                              jint fgMode, jfloat fgMaxFlow) {
  (void)clazz; (void)mode;
  g_w = w; g_h = h; g_flip = flip; g_dump_frame = dumpFrame;
  g_aa_mode = aaMode; g_aa_edge = (aaEdge > 0.001f) ? aaEdge : 0.10f;
  g_fg_mode = fgMode ? 1 : 0; g_fg_maxflow = (fgMaxFlow > 1.0f) ? fgMaxFlow : 64.0f;
  g_import = importMode; g_present = presentMode;
  g_sr_mode = srMode; g_sr_quality = srQuality; g_sr_sharp = srSharp; g_sr_lo = srLo; g_sr_hi = srHi;
  g_sr_down = (srDown < 0.25f) ? 0.25f : (srDown > 1.0f ? 1.0f : srDown);
  g_swap_interval = swapInterval;
  g_tsr_mode = tsrMode; g_tsr_tau = tsrTau > 0 ? tsrTau : 0.030f; g_tsr_amax = tsrAmax; g_tsr_detail = tsrDetail;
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


/* ---- NPU flow client (qnn_runner unix socket: "flow_mem <shm>" -> "ok <ms>") ---- */
static int npu_recv_line(int fd, char* buf, size_t n) {
  size_t got = 0;
  while (got + 1 < n) {
    ssize_t r = recv(fd, buf + got, n - 1 - got, 0);
    if (r <= 0) { if (errno == EINTR) continue; return -1; }
    got += (size_t)r; buf[got] = 0;
    if (memchr(buf, '\n', got)) return 0;
  }
  return -1;
}

JNIEXPORT jint JNICALL Java_CfssRt_nativeNpuInit(JNIEnv* env, jclass clazz, jstring sockPath, jstring shmDir) {
  (void)clazz;
  const char* sp = (*env)->GetStringUTFChars(env, sockPath, NULL);
  const char* dp = (*env)->GetStringUTFChars(env, shmDir, NULL);
  int rc = -1;
  if (sp && dp && sp[0] && g_npu_fd < 0) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un addr; memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sp);
    if (fd >= 0 && connect(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0) {
      g_npu_fd = fd;
      snprintf(g_flow_shm_path, sizeof(g_flow_shm_path), "%s/cfss_rt_flow.bin", dp);
      size_t need = (size_t)(FLOW_FW * FLOW_FH * 6 + FLOW_FW * FLOW_FH * 2) * sizeof(float);
      int mf = open(g_flow_shm_path, O_RDWR | O_CREAT, 0666);
      if (mf >= 0) {
        if (ftruncate(mf, (off_t)need) != 0) { struct stat stt; if (fstat(mf, &stt) != 0 || (size_t)stt.st_size < need) { close(mf); mf = -1; } }
        if (mf >= 0) {
          void* m = mmap(NULL, need, PROT_READ | PROT_WRITE, MAP_SHARED, mf, 0);
          close(mf);
          if (m != MAP_FAILED) { g_flow_map = m; g_flow_map_len = need; rc = 0; }
        }
      }
      if (rc != 0) { close(g_npu_fd); g_npu_fd = -1; LOGI("npu: shm map %s failed: %s", g_flow_shm_path, strerror(errno)); }
    } else {
      if (fd >= 0) close(fd);
      LOGI("npu: connect %s failed: %s", sp, strerror(errno));
    }
  }
  if (sp) (*env)->ReleaseStringUTFChars(env, sockPath, sp);
  if (dp) (*env)->ReleaseStringUTFChars(env, shmDir, dp);
  LOGI("npu flow init: rc=%d shm=%s", rc, g_flow_shm_path);
  return rc;
}

static int tsr_grab_lowres(void) {
  glBindFramebuffer(GL_READ_FRAMEBUFFER, g_fbo);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_lrFbo);
  glBlitFramebuffer(0, 0, g_w, g_h, 0, 0, FLOW_FW, FLOW_FH, GL_COLOR_BUFFER_BIT, GL_LINEAR);
  GLenum e = glGetError();
  if (e != GL_NO_ERROR) { if (g_flow_fail++ < 3) LOGI("tsr grab blit glError 0x%x", e); return -1; }
  glBindFramebuffer(GL_FRAMEBUFFER, g_lrFbo);
  glReadPixels(0, 0, FLOW_FW, FLOW_FH, GL_RGBA, GL_UNSIGNED_BYTE, g_lr_bytes);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  if (glGetError() != GL_NO_ERROR) { if (g_flow_fail++ < 3) LOGI("tsr grab readPixels error"); return -2; }
  int n = FLOW_FW * FLOW_FH;
  for (int i = 0; i < n; i++) {
    g_lr_cur[i * 3 + 0] = (float)g_lr_bytes[i * 4 + 0] * (1.0f / 255.0f);
    g_lr_cur[i * 3 + 1] = (float)g_lr_bytes[i * 4 + 1] * (1.0f / 255.0f);
    g_lr_cur[i * 3 + 2] = (float)g_lr_bytes[i * 4 + 2] * (1.0f / 255.0f);
  }
  return 0;
}

static int tsr_run_flow(void) {
  int n = FLOW_FW * FLOW_FH;
  int ok = 0;
  if (g_npu_fd >= 0 && g_flow_map != NULL && g_lr_have_prev) {
    double t0 = now_us();
    float* in = (float*)g_flow_map;
    float* out = in + (size_t)n * 6u;
    for (int i = 0; i < n; i++) {
      in[i * 6 + 0] = g_lr_prev[i * 3 + 0]; in[i * 6 + 1] = g_lr_prev[i * 3 + 1]; in[i * 6 + 2] = g_lr_prev[i * 3 + 2];
      in[i * 6 + 3] = g_lr_cur[i * 3 + 0];  in[i * 6 + 4] = g_lr_cur[i * 3 + 1];  in[i * 6 + 5] = g_lr_cur[i * 3 + 2];
    }
    char line[600]; char resp[256]; resp[0] = 0;
    int ln = snprintf(line, sizeof(line), "flow_mem %s\n", g_flow_shm_path);
    double t_ipc0 = now_us();                 /* round 16: socket round-trip only */
    if (send(g_npu_fd, line, (size_t)ln, 0) == ln && npu_recv_line(g_npu_fd, resp, sizeof(resp)) == 0 && strncmp(resp, "ok", 2) == 0) {
      double t_ipc1 = now_us();
      g_flowipc_us_sum += (t_ipc1 - t_ipc0); g_flowipc_calls++;
      memcpy(g_flow_data, out, (size_t)n * 2u * sizeof(float));
      double t_up0 = now_us();                /* round 16: glTexSubImage2D upload only */
      glBindTexture(GL_TEXTURE_2D, g_flowTex);
      glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, FLOW_FW, FLOW_FH, GL_RG, GL_FLOAT, g_flow_data);
      g_flowup_us_sum += now_us() - t_up0; g_flowup_calls++;
      ok = 1;
      g_flow_us_sum += now_us() - t0; g_flow_calls++;
    } else {
      if (g_flow_fail++ < 3) LOGI("tsr flow_mem failed (resp=%s)", resp);
    }
  }
  memcpy(g_lr_prev, g_lr_cur, (size_t)n * 3u * sizeof(float));
  g_lr_have_prev = 1;
  return ok;
}

JNIEXPORT jdouble JNICALL Java_CfssRt_nativeGetTsrMs(JNIEnv* env, jclass clazz) {
  (void)env; (void)clazz;
  return g_tsr_calls > 0 ? (g_tsr_us_sum / (double)g_tsr_calls) / 1000.0 : 0.0;
}
JNIEXPORT jdouble JNICALL Java_CfssRt_nativeGetFlowMs(JNIEnv* env, jclass clazz) {
  (void)env; (void)clazz;
  return g_flow_calls > 0 ? (g_flow_us_sum / (double)g_flow_calls) / 1000.0 : 0.0;
}
/* round 16: [0]=grab_ms [1]=flow_ipc_ms [2]=flow_up_ms [3]=tsr_gpu_ms [4]=copy_ms ; returns tsr calls */
JNIEXPORT jint JNICALL Java_CfssRt_nativeGetTsrBreakdown(JNIEnv* env, jclass clazz, jdoubleArray out) {
  (void)clazz;
  if (!out) return 0;
  jdouble v[5];
  v[0] = g_grab_calls    > 0 ? (g_grab_us_sum    / (double)g_grab_calls)    / 1000.0 : 0.0;
  v[1] = g_flowipc_calls > 0 ? (g_flowipc_us_sum / (double)g_flowipc_calls) / 1000.0 : 0.0;
  v[2] = g_flowup_calls  > 0 ? (g_flowup_us_sum  / (double)g_flowup_calls)  / 1000.0 : 0.0;
  v[3] = g_tsrgpu_calls  > 0 ? (g_tsrgpu_us_sum  / (double)g_tsrgpu_calls)  / 1000.0 : 0.0;
  v[4] = g_copy_calls    > 0 ? (g_copy_us_sum    / (double)g_copy_calls)    / 1000.0 : 0.0;
  (*env)->SetDoubleArrayRegion(env, out, 0, 5, v);
  return g_tsr_calls;
}

/* round 16: runtime enable/disable of the CFTSR pass (auto-off guard below 45 fps) */
JNIEXPORT jint JNICALL Java_CfssRt_nativeSetTsrMode(JNIEnv* env, jclass clazz, jint mode) {
  (void)env; (void)clazz;
  int old = g_tsr_mode;
  g_tsr_mode = mode ? 1 : 0;
  g_tsr_have_prev = 0; g_lr_have_prev = 0;   /* restart temporal history when re-enabled */
  return old;
}
JNIEXPORT jint JNICALL Java_CfssRt_nativeGetFlowStats(JNIEnv* env, jclass clazz, jintArray out) {
  (void)env; (void)clazz;
  if (!out) return 0;
  jint v[2] = { g_flow_calls, g_flow_fail };
  (*env)->SetIntArrayRegion(env, out, 0, 2, v);
  return 0;
}

/* ---- round 18: frame generation helpers ---- */
static void fg_copy_to_cur(GLuint out_tex) {
  glBindFramebuffer(GL_FRAMEBUFFER, g_fgCurFbo);
  glViewport(0, 0, g_w, g_h);
  glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST); glDisable(GL_SCISSOR_TEST);
  glUseProgram(g_prog2D);
  glUniform1i(g_uTex2D, 0);
  glUniform1f(g_uFlip2D, 0.0f);
  glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, out_tex);
  glBindVertexArray(g_vao);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  glBindVertexArray(0);
  glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, 0);
  GLenum e = glGetError();
  if (e != GL_NO_ERROR) { if (g_fg_fail++ < 3) LOGI("fg copy_to_cur glError 0x%x", e); }
}

/* blit g_fgCurFbo -> 256x128 g_lrFbo, readPixels -> g_lr_cur (same as tsr_grab_lowres but from the fg cur tex) */
static int fg_grab_lowres_from_cur(void) {
  glBindFramebuffer(GL_READ_FRAMEBUFFER, g_fgCurFbo);
  glBindFramebuffer(GL_DRAW_FRAMEBUFFER, g_lrFbo);
  glBlitFramebuffer(0, 0, g_w, g_h, 0, 0, FLOW_FW, FLOW_FH, GL_COLOR_BUFFER_BIT, GL_LINEAR);
  GLenum e = glGetError();
  if (e != GL_NO_ERROR) { if (g_fg_fail++ < 3) LOGI("fg grab blit glError 0x%x", e); return -1; }
  glBindFramebuffer(GL_FRAMEBUFFER, g_lrFbo);
  glReadPixels(0, 0, FLOW_FW, FLOW_FH, GL_RGBA, GL_UNSIGNED_BYTE, g_lr_bytes);
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  if (glGetError() != GL_NO_ERROR) { if (g_fg_fail++ < 3) LOGI("fg grab readPixels error"); return -2; }
  int n = FLOW_FW * FLOW_FH;
  for (int i = 0; i < n; i++) {
    g_lr_cur[i * 3 + 0] = (float)g_lr_bytes[i * 4 + 0] * (1.0f / 255.0f);
    g_lr_cur[i * 3 + 1] = (float)g_lr_bytes[i * 4 + 1] * (1.0f / 255.0f);
    g_lr_cur[i * 3 + 2] = (float)g_lr_bytes[i * 4 + 2] * (1.0f / 255.0f);
  }
  return 0;
}

static void fg_render_mid(void) {
  glBindFramebuffer(GL_FRAMEBUFFER, g_fgFbo);
  glViewport(0, 0, g_w, g_h);
  glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST); glDisable(GL_SCISSOR_TEST);
  glUseProgram(g_progFG);
  glUniform1i(g_uFgPrev, 0); glUniform1i(g_uFgNext, 1); glUniform1i(g_uFgFlow, 2);
  glUniform2f(g_uFgSize, (float)g_w, (float)g_h);
  glUniform2f(g_uFgFlowSize, (float)FLOW_FW, (float)FLOW_FH);
  glUniform1f(g_uFgMaxFlow, g_fg_maxflow);
  if (g_uFgHudN >= 0) glUniform1i(g_uFgHudN, g_hud_n);
  if (g_hud_n > 0 && g_uFgHud >= 0) glUniform4fv(g_uFgHud, g_hud_n, g_hud);
  glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_2D, g_flowTex);
  glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, g_fgTexCur);
  glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, g_fgTexPrev);
  glBindVertexArray(g_vao);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  glBindVertexArray(0);
  glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_2D, 0);
  glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, 0);
  glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, 0);
  glFinish();
  GLenum e = glGetError();
  if (e != GL_NO_ERROR) { if (g_fg_fail++ < 3) LOGI("fg render_mid glError 0x%x", e); }
}

/* present the synthesized mid frame on the overlay window (swap path only) */
static int fg_present_mid(void) {
  if (!(g_use_win && g_present != 2 && g_winsurf != EGL_NO_SURFACE)) return 0;
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  glViewport(0, 0, g_w, g_h);
  glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST); glDisable(GL_SCISSOR_TEST);
  glUseProgram(g_prog2D);
  glUniform1i(g_uTex2D, 0);
  glUniform1f(g_uFlip2D, 0.0f);
  glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, g_fgTexMid);
  glBindVertexArray(g_vao);
  glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
  glBindVertexArray(0);
  glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, 0);
  glFinish();
  clear_egl_err();
  if (!eglSwapBuffers(g_dpy, g_winsurf)) {
    EGLint ee = eglGetError();
    if (g_fail_swap++ < 3) LOGI("fg mid eglSwapBuffers failed 0x%x", ee);
    return -1;
  }
  return 1;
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
  int win_direct = (g_use_win && g_present != 2);
  int aa_on = (g_aa_mode != 0);
  int fg_on = (g_fg_mode != 0);
  int direct_win = win_direct && !g_tsr_mode && !aa_on && !fg_on;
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

  /* ---- round 14: CFTSR temporal pass (NPU flow -> warp prev TSR -> fuse -> detail) ---- */
  if (g_tsr_mode) {
    double t_tsr0 = now_us();
    int use_flow = 0;
    int first = !g_tsr_have_prev;
    double t_grab0 = now_us();
    int grab = tsr_grab_lowres();
    g_grab_us_sum += now_us() - t_grab0; g_grab_calls++;
    if (grab == 0) use_flow = tsr_run_flow();
    else { g_lr_have_prev = 0; }
    int wsrc = g_sr_mode ? g_coltex2 : g_coltex;
    double t_gpu0 = now_us();
    glBindFramebuffer(GL_FRAMEBUFFER, g_tsrFbo[g_tsr_cur]);
    glDrawBuffers(2, (const GLenum[2]){ GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1 });
    glViewport(0, 0, g_w, g_h);
    glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST); glDisable(GL_SCISSOR_TEST);
    glUseProgram(g_progTSR);
    glUniform1i(g_uTSR_SR, 0); glUniform1i(g_uTSR_Prev, 1); glUniform1i(g_uTSR_Var, 2); glUniform1i(g_uTSR_Flow, 3);
    glUniform2f(g_uTSR_Size, (float)g_w, (float)g_h);
    glUniform2f(g_uTSR_FlowSize, (float)FLOW_FW, (float)FLOW_FH);
    glUniform1f(g_uTSR_Tau, g_tsr_tau);
    if (g_uTSR_Amax >= 0) glUniform1f(g_uTSR_Amax, g_tsr_amax);
    if (g_uTSR_Detail >= 0) glUniform1f(g_uTSR_Detail, g_tsr_detail);
    if (g_uTSR_UseFlow >= 0) glUniform1i(g_uTSR_UseFlow, use_flow);
    if (g_uTSR_First >= 0) glUniform1i(g_uTSR_First, first ? 1 : 0);
    if (g_uTSR_HudN >= 0) glUniform1i(g_uTSR_HudN, g_hud_n);
    if (g_hud_n > 0 && g_uTSR_Hud >= 0) glUniform4fv(g_uTSR_Hud, g_hud_n, g_hud);
    glActiveTexture(GL_TEXTURE3); glBindTexture(GL_TEXTURE_2D, g_flowTex);
    glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_2D, g_tsrVar[1 - g_tsr_cur]);
    glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, g_tsrTex[1 - g_tsr_cur]);
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, wsrc);
    glBindVertexArray(g_vao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);
    glActiveTexture(GL_TEXTURE3); glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture(GL_TEXTURE2); glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, 0);
    glFinish();                               /* round 16: end of warp+fuse pass (tsr_gpu_ms) */
    g_tsrgpu_us_sum += now_us() - t_gpu0; g_tsrgpu_calls++;
    /* copy tsrTex[cur] -> final output target (0 if window surface is current, else g_fbo) */
    double t_copy0 = now_us();
    out_fbo = (win_direct && !aa_on && !fg_on) ? 0 : g_fbo;
    glBindFramebuffer(GL_FRAMEBUFFER, out_fbo);
    glViewport(0, 0, g_w, g_h);
    glUseProgram(g_prog2D);
    glUniform1i(g_uTex2D, 0);
    glUniform1f(g_uFlip2D, 0.0f);
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, g_tsrTex[g_tsr_cur]);
    glBindVertexArray(g_vao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);
    glFinish();
    g_copy_us_sum += now_us() - t_copy0; g_copy_calls++;
    GLenum et = glGetError();
    if (et != GL_NO_ERROR) { g_fail_tex++; if (g_fail_tex <= 3) LOGI("tsr pass glError 0x%x (frame %d)", et, idx); }
    g_tsr_cur = 1 - g_tsr_cur; g_tsr_have_prev = 1;
    g_tsr_us_sum += now_us() - t_tsr0; g_tsr_calls++;
  }

  /* ---- round 17: SMAA-style post AA (edge matte + directional blend, LUT-free) ---- */
  if (aa_on) {
    double t_aa0 = now_us();
    GLuint src_tex = (out_fbo == (GLuint)g_fbo2) ? g_coltex2 : g_coltex;
    GLuint final_out = (win_direct && !fg_on) ? 0 : g_fbo;
    GLuint aa_dst = final_out;
    int aa_copy = 0;
    if (aa_dst == (GLuint)g_fbo && src_tex == g_coltex) { aa_dst = g_aaFboA; aa_copy = 1; }
    glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST); glDisable(GL_SCISSOR_TEST);
    glViewport(0, 0, g_w, g_h);
    float tw = 1.0f / (float)g_w, th = 1.0f / (float)g_h;
    if (g_aa_mode == 1) {
      glBindFramebuffer(GL_FRAMEBUFFER, aa_dst);
      glUseProgram(g_progAALow);
      glUniform1i(g_uAA_Src, 0);
      glUniform2f(g_uAA_Texel, tw, th);
      glUniform1f(g_uAA_Edge, g_aa_edge);
      glUniform1i(g_uAA_HudN, g_hud_n);
      if (g_hud_n > 0 && g_uAA_Hud >= 0) glUniform4fv(g_uAA_Hud, g_hud_n, g_hud);
      glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, src_tex);
      glBindVertexArray(g_vao);
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      glBindVertexArray(0);
      glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, 0);
    } else {
      /* pass 1: edge matte (RG = horizontal / vertical edge strength, B = luma) */
      glBindFramebuffer(GL_FRAMEBUFFER, g_aaFboE);
      glUseProgram(g_progAAEdge);
      glUniform1i(g_uAE_Src, 0);
      glUniform2f(g_uAE_Texel, tw, th);
      glUniform1f(g_uAE_Edge, g_aa_edge);
      glUniform1i(g_uAE_HudN, g_hud_n);
      if (g_hud_n > 0 && g_uAE_Hud >= 0) glUniform4fv(g_uAE_Hud, g_hud_n, g_hud);
      glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, src_tex);
      glBindVertexArray(g_vao);
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      glBindVertexArray(0);
      /* pass 2: 9-tap tangential blend into aa_dst */
      glBindFramebuffer(GL_FRAMEBUFFER, aa_dst);
      glUseProgram(g_progAABlend);
      glUniform1i(g_uAB_Src, 0);
      glUniform1i(g_uAB_EdgeTex, 1);
      glUniform2f(g_uAB_Texel, tw, th);
      glUniform1f(g_uAB_Edge, g_aa_edge);
      glUniform1i(g_uAB_HudN, g_hud_n);
      if (g_hud_n > 0 && g_uAB_Hud >= 0) glUniform4fv(g_uAB_Hud, g_hud_n, g_hud);
      glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, g_aaTexE);
      glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, src_tex);
      glBindVertexArray(g_vao);
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      glBindVertexArray(0);
      glActiveTexture(GL_TEXTURE1); glBindTexture(GL_TEXTURE_2D, 0);
      glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, 0);
    }
    if (aa_copy) {
      /* offscreen/lock path where src and dst would alias: copy AA result back to g_fbo */
      glBindFramebuffer(GL_FRAMEBUFFER, g_fbo);
      glUseProgram(g_prog2D);
      glUniform1i(g_uTex2D, 0);
      glUniform1f(g_uFlip2D, 0.0f);
      glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, g_aaTexA);
      glBindVertexArray(g_vao);
      glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
      glBindVertexArray(0);
      glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, 0);
    }
    GLenum ea = glGetError();
    if (ea != GL_NO_ERROR) { g_fail_tex++; if (g_fail_tex <= 3) LOGI("aa pass glError 0x%x (frame %d)", ea, idx); }
    out_fbo = final_out;
    g_aa_us_sum += now_us() - t_aa0; g_aa_calls++;
  }

  /* ---- round 18: frame generation (mid-frame synthesis via NPU flow prev->cur) ---- */
  if (fg_on) {
    double t_fg0 = now_us();
    GLuint fg_src_tex = (out_fbo == (GLuint)g_fbo2) ? g_coltex2 : g_coltex;
    fg_copy_to_cur(fg_src_tex);
    if (g_fg_have_prev) {
      int got = fg_grab_lowres_from_cur();
      if (got == 0) got = tsr_run_flow();
      else g_lr_have_prev = 0;
      if (got) {
        fg_render_mid();
        if (win_direct) { if (fg_present_mid() == 1) g_fg_present++; }
        /* swap prev <-> cur and rebind g_fgCurFbo to the new cur texture */
        GLuint tmp = g_fgTexPrev; g_fgTexPrev = g_fgTexCur; g_fgTexCur = tmp;
        glBindFramebuffer(GL_FRAMEBUFFER, g_fgCurFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, g_fgTexCur, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
      } else if (g_fg_fail++ < 3) {
        LOGI("fg: flow unavailable -> mid frame skipped (frame %d)", idx);
      }
    } else {
      /* first frame: just seed g_lr_prev with the current low-res frame */
      if (fg_grab_lowres_from_cur() == 0) {
        memcpy(g_lr_prev, g_lr_cur, (size_t)FLOW_FW * FLOW_FH * 3u * sizeof(float));
        g_lr_have_prev = 1;
      }
    }
    g_fg_have_prev = 1;
    g_fg_us_sum += now_us() - t_fg0; g_fg_calls++;
    out_fbo = (win_direct && out_fbo == (GLuint)g_fbo2) ? g_fbo2 : g_fbo;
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
  if (out_fbo == 0) {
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
  } else if (win_direct && out_fbo != 0) {
    /* round 18: fg (or any mode that keeps the final frame in an FBO while a window is current):
     * draw the final texture to the window default FB and swap. */
    GLuint ptex = (out_fbo == (GLuint)g_fbo2) ? g_coltex2 : g_coltex;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, g_w, g_h);
    glDisable(GL_BLEND); glDisable(GL_DEPTH_TEST); glDisable(GL_SCISSOR_TEST);
    glUseProgram(g_prog2D);
    glUniform1i(g_uTex2D, 0);
    glUniform1f(g_uFlip2D, 0.0f);
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, ptex);
    glBindVertexArray(g_vao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glBindVertexArray(0);
    glActiveTexture(GL_TEXTURE0); glBindTexture(GL_TEXTURE_2D, 0);
    clear_egl_err();
    if (!eglSwapBuffers(g_dpy, g_winsurf)) {
      EGLint ee = eglGetError();
      if (g_fail_swap++ < 3) LOGI("eglSwapBuffers (fbo->window) failed 0x%x (frame %d)", ee, idx);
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

JNIEXPORT jdouble JNICALL Java_CfssRt_nativeGetAaMs(JNIEnv* env, jclass clazz) {
  (void)env; (void)clazz;
  return g_aa_calls > 0 ? (g_aa_us_sum / (double)g_aa_calls) / 1000.0 : 0.0;
}

JNIEXPORT jdouble JNICALL Java_CfssRt_nativeGetFgMs(JNIEnv* env, jclass clazz) {
  (void)env; (void)clazz;
  return g_fg_calls > 0 ? (g_fg_us_sum / (double)g_fg_calls) / 1000.0 : 0.0;
}

JNIEXPORT jlong JNICALL Java_CfssRt_nativeGetFgCalls(JNIEnv* env, jclass clazz) {
  (void)env; (void)clazz;
  return (jlong)g_fg_calls;
}

/* round 19: mid frames that were actually presented (fg_present_mid() == 1) */
JNIEXPORT jlong JNICALL Java_CfssRt_nativeGetFgPresent(JNIEnv* env, jclass clazz) {
  (void)env; (void)clazz;
  return (jlong)g_fg_present;
}

/* round 19: runtime enable/disable of the fg pass (auto-off guard below --fg-off-if-slow fps) */
JNIEXPORT jint JNICALL Java_CfssRt_nativeSetFgMode(JNIEnv* env, jclass clazz, jint mode) {
  (void)env; (void)clazz;
  int old = g_fg_mode;
  g_fg_mode = mode ? 1 : 0;
  g_fg_have_prev = 0; g_lr_have_prev = 0;   /* restart temporal history when re-enabled */
  return old;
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
    if (g_progAALow) glDeleteProgram(g_progAALow);
    if (g_progAAEdge) glDeleteProgram(g_progAAEdge);
    if (g_progAABlend) glDeleteProgram(g_progAABlend);
    if (g_progFG) glDeleteProgram(g_progFG);
    if (g_fgTexPrev) glDeleteTextures(1, &g_fgTexPrev);
    if (g_fgTexCur) glDeleteTextures(1, &g_fgTexCur);
    if (g_fgTexMid) glDeleteTextures(1, &g_fgTexMid);
    if (g_fgFbo) glDeleteFramebuffers(1, &g_fgFbo);
    if (g_fgCurFbo) glDeleteFramebuffers(1, &g_fgCurFbo);
    if (g_flowTex) glDeleteTextures(1, &g_flowTex);
    if (g_lrTex) glDeleteTextures(1, &g_lrTex);
    if (g_lrFbo) glDeleteFramebuffers(1, &g_lrFbo);
    if (g_aaTexA) glDeleteTextures(1, &g_aaTexA);
    if (g_aaFboA) glDeleteFramebuffers(1, &g_aaFboA);
    if (g_aaTexE) glDeleteTextures(1, &g_aaTexE);
    if (g_aaFboE) glDeleteFramebuffers(1, &g_aaFboE);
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
