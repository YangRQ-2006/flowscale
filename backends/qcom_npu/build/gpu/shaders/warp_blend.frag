#version 300 es
/*
 * warp_blend.frag -- FlowScale GPU mid-frame synthesis (fragment shader pass).
 *
 * Inputs : uPrev / uNext  : RGB16F textures of two 256x256 frames (prev, next)
 *          uFlow          : RG16F texture 128x256, motion prev->next in
 *                           LOW-RES pixels (x: 0..flowW, y: 0..flowH)
 * Output : mid(x,y) = 0.5 * prev(x + 0.5*d) + 0.5 * next(x - 0.5*d)
 *          where d is the flow upsampled (bilinear) to output pixels and
 *          clamped to |d| <= uMaxFlow  (mid-res pixels).
 *
 * Must stay numerically identical to the CPU reference in cfss_offline.c:
 *   mid(x,y) = 0.5*sample(prev, x + 0.5*dx, y + 0.5*dy)
 *            + 0.5*sample(next, x - 0.5*dx, y - 0.5*dy)
 *   dx = flow.x * W / FW, dy = flow.y * H / FH
 */
precision highp float;

uniform sampler2D uPrev;
uniform sampler2D uNext;
uniform sampler2D uFlow;

uniform vec2  uSize;      // output size (W, H) in pixels, e.g. (256, 256)
uniform vec2  uFlowSize;  // low-res flow grid (FW, FH), e.g. (256, 128)
uniform float uMaxFlow;   // clamp on |d| in output pixels (default 64)
uniform float uBlend;     // weight of prev; 0.5 = symmetric mid frame (default 0.5)

in  vec2 vUv;             // 0..1, v = 0 is image row 0
out vec4 oColor;

void main() {
    vec2 f = texture(uFlow, vUv).rg;                           // low-res px
    vec2 d = f * vec2(uSize.x / uFlowSize.x, uSize.y / uFlowSize.y);  // output px
    float len = length(d);
    if (len > uMaxFlow) d *= uMaxFlow / max(len, 1e-6);
    vec2 off = 0.5 * d / uSize;                                // half-step in uv

    vec3 a = texture(uPrev, vUv + off).rgb;
    vec3 b = texture(uNext, vUv - off).rgb;
    oColor = vec4(mix(b, a, uBlend), 1.0);
}
