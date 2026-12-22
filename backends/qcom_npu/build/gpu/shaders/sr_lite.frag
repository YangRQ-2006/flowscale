#version 300 es
/*
 * sr_lite.frag -- GPU "CFSR-lite" 2x upscaler (Catmull-Rom + directional ramp
 * sharpening + dual-band anti-ringing).
 *
 * Pipeline (per output pixel of a 2W x 2H target):
 *   1. 4-tap Catmull-Rom (a.k.a. 4x4 kernel / bicubic) at source position
 *      sc = uv * srcSize - 0.5                      -> smooth base `c`
 *   2. directional ramp sharpening: local luminance gradient gives direction
 *      `dir`; the second derivative along `dir` (cr(sc+dir)+cr(sc-dir)-2c)
 *      measures edge curvature; s = c - uSharp * lap  (ramp = linear ramp
 *      sharpening controlled by uSharp, default 0.35)
 *   3. dual-band anti-ringing limiter (CFSR article values):
 *        inner band: |s - c| <= uRingLo * halfSpan   (uRingLo = 1.35)
 *        outer band: |s1 - mid| <= uRingHi * halfSpan (uRingHi = 2.35)
 *      with halfSpan = max(0.5*(localMax-localMin)) over the 2x2 nearest
 *      source texels, mid = 0.5*(localMax+localMin).  Hard clamp to [0,1].
 *
 * NOTE: skeleton / calibration baseline -- tune uSharp/uRingLo/uRingHi against
 * real gameplay frames (PSNR vs HR ref + visual ring check) on device.
 */
precision highp float;

uniform sampler2D uSrc;
uniform vec2  uSrcSize;   // source texture size in pixels
uniform float uSharp;     // directional ramp strength (default 0.35)
uniform float uRingLo;    // inner band gain (CFSR 1.35)
uniform float uRingHi;    // outer band gain (CFSR 2.35)

in  vec2 vUv;
out vec4 oColor;

float cr_w(float x) {
    x = abs(x);
    if (x <= 1.0) return 1.5 * x * x * x - 2.5 * x * x + 1.0;
    if (x < 2.0)  return -0.5 * x * x * x + 2.5 * x * x - 4.0 * x + 2.0;
    return 0.0;
}

vec3 cr_tap(vec2 p) {           // Catmull-Rom sample at source pixel coord p
    vec2 ip = floor(p);
    vec2 f  = p - ip;
    vec3 acc = vec3(0.0);
    for (int j = -1; j <= 2; j++) {
        for (int i = -1; i <= 2; i++) {
            vec2 o = vec2(float(i), float(j));
            vec2 uv = (ip + o + 0.5) / uSrcSize;
            acc += texture(uSrc, uv).rgb * cr_w(o.x - f.x) * cr_w(o.y - f.y);
        }
    }
    return acc;
}

void main() {
    vec2 sc = vUv * uSrcSize - 0.5;          // source coordinate (pixel centres at ints)

    vec3 c = cr_tap(sc);

    // ---- 2x2 nearest source texels: local range for anti-ringing bands ----
    vec2 ip = floor(sc);
    vec3 t00 = texture(uSrc, (ip + vec2(0.5, 0.5)) / uSrcSize).rgb;
    vec3 t10 = texture(uSrc, (ip + vec2(1.5, 0.5)) / uSrcSize).rgb;
    vec3 t01 = texture(uSrc, (ip + vec2(0.5, 1.5)) / uSrcSize).rgb;
    vec3 t11 = texture(uSrc, (ip + vec2(1.5, 1.5)) / uSrcSize).rgb;
    vec3 cmin = min(min(t00, t10), min(t01, t11));
    vec3 cmax = max(max(t00, t10), max(t01, t11));
    vec3 mid  = 0.5 * (cmin + cmax);
    vec3 halfSpan = max(0.5 * (cmax - cmin), vec3(1.0 / 512.0));

    // ---- directional ramp sharpening ----
    vec3 gx = cr_tap(sc + vec2(1.0, 0.0)) - cr_tap(sc - vec2(1.0, 0.0));
    vec3 gy = cr_tap(sc + vec2(0.0, 1.0)) - cr_tap(sc - vec2(0.0, 1.0));
    vec3 lumW = vec3(0.299, 0.587, 0.114);
    vec2 dir = vec2(dot(gx, lumW), dot(gy, lumW));
    float gl = length(dir);

    vec3 s = c;
    if (gl > 1e-5) {
        dir /= gl;
        vec3 cf = cr_tap(sc + dir);
        vec3 cb = cr_tap(sc - dir);
        vec3 lap = cf + cb - 2.0 * c;        // curvature along the edge normal
        s = c - uSharp * lap;

        // inner band: limit sharpening excursion around the CR base value
        vec3 limIn = uRingLo * halfSpan;
        s = c + clamp(s - c, -limIn, limIn);
        // outer band: limit total excursion from the local midpoint
        vec3 limOut = uRingHi * halfSpan;
        s = clamp(s, mid - limOut, mid + limOut);
    }
    oColor = vec4(clamp(s, 0.0, 1.0), 1.0);
}
