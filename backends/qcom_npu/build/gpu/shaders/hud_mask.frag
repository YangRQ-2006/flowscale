#version 300 es
/*
 * hud_mask.frag -- FlowScale HUD protection pass.
 *
 * Rectangular HUD regions (minimap, FPS counter, skill bar, ...) must keep the
 * ORIGINAL pixels of the current frame and never receive interpolated / SR
 * content (avoids ghosting and text smearing on top of UI).
 *
 * Inputs : uMid  : interpolated frame   (RGB16F texture)
 *          uBase : original current frame (RGB16F texture)
 *          uHud[16] : normalized rects x0,y0,x1,y1 in 0..1 (origin = image row 0)
 *          uHudCount: number of valid rects (0..16)
 * Output : inside any rect -> uBase pixel ; outside -> uMid pixel
 */
precision highp float;

uniform sampler2D uMid;
uniform sampler2D uBase;
uniform vec4 uHud[16];
uniform int  uHudCount;

in  vec2 vUv;
out vec4 oColor;

void main() {
    float m = 0.0;
    for (int i = 0; i < 16; i++) {
        if (i >= uHudCount) break;
        vec4 r = uHud[i];
        vec2 lo = min(r.xy, r.zw);
        vec2 hi = max(r.xy, r.zw);
        if (vUv.x >= lo.x && vUv.x <= hi.x && vUv.y >= lo.y && vUv.y <= hi.y) m = 1.0;
    }
    vec4 mid  = texture(uMid,  vUv);
    vec4 base = texture(uBase, vUv);
    oColor = vec4(mix(mid.rgb, base.rgb, m), 1.0);
}
