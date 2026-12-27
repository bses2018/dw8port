// SPDX-License-Identifier: GPL-2.0-or-later
// dw8port HDR output: the frame in linear light, 1.0 = paper white (BT.709 primaries). The
// game's finished 8-bit frame is the base, shown as an SDR display shows it; the highlight
// layer (hdr_scene.comp) is added where the scene is still visible, i.e. where the frame did not
// change after the composite pass (HUD, text, fades and menus are drawn after it).
#version 450
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;

layout(binding = 0) uniform sampler2D display;  // the display buffer (sRGB view: linear values)
layout(binding = 1) uniform sampler2D snapshot; // the display buffer right after the composite
layout(binding = 2) uniform sampler2D delta;    // the highlight layer; a = 1 where it was drawn

layout(push_constant) uniform Params {
    uint has_layer; // 0: no composite pass in this frame (menus, movies): the SDR frame alone
    uint gamma_22;  // 1: decode like a 2.2 gamma display, 0: piecewise sRGB
    uint view;      // test view: 1 split (left half without the layer), 3 the layer alone
    float protect;  // how fast a change after the composite removes the layer (HUD protection)
} pc;

vec3 srgb_encode(vec3 c) {
    return mix(1.055 * pow(max(c, 0.0), vec3(1.0 / 2.4)) - 0.055, c * 12.92,
               lessThan(c, vec3(0.0031308)));
}
// What an SDR monitor shows for the frame: most are 2.2 gamma displays, on which the piecewise
// sRGB decode would look raised in the shadows ("washed out").
vec3 sdr_look(vec3 c) {
    return pc.gamma_22 != 0u ? pow(srgb_encode(c), vec3(2.2)) : c;
}

void main() {
    const vec3 frame = texture(display, uv).rgb;
    vec3 result = sdr_look(frame);
    vec3 layer = vec3(0.0);
    if (pc.has_layer != 0u) {
        const vec4 d = texture(delta, uv);
        const vec3 before = texture(snapshot, uv).rgb;
        // The smallest opacity of whatever was drawn over the scene that explains the change,
        // per channel: darker needs at least (before - frame) / before, brighter at least
        // (frame - before) / (1 - before). Changes below about one 8-bit step are ignored.
        const vec3 down = (before - frame) / max(before, vec3(0.02));
        const vec3 up = (frame - before) / max(1.0 - before, vec3(0.05));
        const vec3 a3 = max(down, up);
        const vec3 step3 = abs(srgb_encode(frame) - srgb_encode(before));
        const float gate = smoothstep(0.75 / 255.0, 2.5 / 255.0, max(step3.r, max(step3.g, step3.b)));
        const float covered = clamp(max(a3.r, max(a3.g, a3.b)) * pc.protect, 0.0, 1.0) * gate;
        layer = d.rgb * d.a * (1.0 - covered);
        if (pc.view == 1u && uv.x < 0.5) {
            layer = vec3(0.0);
        }
        result += layer;
    }
    if (pc.view == 3u) {
        result = abs(layer);
    }
    if (pc.view == 1u && abs(uv.x - 0.5) < 0.0006) {
        result = vec3(0.25);
    }
    color = vec4(max(result, vec3(0.0)), 1.0);
}
