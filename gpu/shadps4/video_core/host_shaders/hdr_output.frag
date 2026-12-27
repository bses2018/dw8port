// SPDX-License-Identifier: GPL-2.0-or-later
// dw8port HDR output: the last pass, into the HDR10 swapchain image (BT.2020 primaries, SMPTE
// ST 2084 "PQ"). Input: the composed frame in linear light with 1.0 = paper white (BT.709),
// letterboxed into `rect`, and the port's own overlay (settings menu, FPS counter, notices),
// which is an SDR picture and is blended in at paper white before the encode.
#version 450
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;

layout(binding = 0) uniform sampler2D frame;
layout(binding = 1) uniform sampler2D overlay; // premultiplied, display-encoded

layout(push_constant) uniform Params {
    vec4 rect;        // the frame inside the output: offset xy, size zw (0..1)
    float paper;      // nits of 1.0
    float peak;       // nits, the display's peak
    uint has_overlay;
    uint view;        // test view 2: brightness map
} pc;

const mat3 BT709_TO_BT2020 = mat3(0.627404, 0.069097, 0.016391,  // column 0
                                  0.329283, 0.919540, 0.088013,  // column 1
                                  0.043313, 0.011362, 0.895595); // column 2

vec3 pq_encode(vec3 nits) {
    const float m1 = 0.1593017578125, m2 = 78.84375;
    const float c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    const vec3 p = pow(clamp(nits / 10000.0, 0.0, 1.0), vec3(m1));
    return pow((c1 + c2 * p) / (1.0 + c3 * p), vec3(m2));
}

// Test view: SDR range in grey, then blue (paper white) -> green -> yellow -> red (peak);
// magenta at 98 % of the peak and above.
vec3 brightness_map(vec3 c) {
    const float y = dot(c, vec3(0.2126, 0.7152, 0.0722));
    const float top = max(pc.peak / pc.paper, 1.0001);
    if (y <= 1.0) {
        return vec3(y * 0.6);
    }
    if (y >= top * 0.98) {
        return vec3(1.0, 0.0, 1.0);
    }
    const float t = log(y) / log(top);
    const vec3 stops[4] = vec3[4](vec3(0.0, 0.2, 1.0), vec3(0.0, 0.9, 0.2), vec3(1.0, 0.9, 0.0),
                                  vec3(1.0, 0.1, 0.0));
    const float s = clamp(t, 0.0, 1.0) * 3.0;
    const int i = min(int(s), 2);
    return mix(stops[i], stops[i + 1], s - float(i));
}

void main() {
    const vec2 q = (uv - pc.rect.xy) / pc.rect.zw;
    vec3 c = vec3(0.0);
    if (all(greaterThanEqual(q, vec2(0.0))) && all(lessThanEqual(q, vec2(1.0)))) {
        c = max(texture(frame, q).rgb, vec3(0.0));
        if (pc.view == 2u) {
            c = brightness_map(c);
        }
    }
    if (pc.has_overlay != 0u) {
        // Blended the way it is on an SDR screen: in display-encoded values.
        const vec4 o = texture(overlay, uv);
        const vec3 encoded = pow(c, vec3(1.0 / 2.2)) * (1.0 - o.a) + o.rgb;
        c = pow(max(encoded, vec3(0.0)), vec3(2.2));
    }
    const vec3 nits = min(c * pc.paper, vec3(pc.peak));
    color = vec4(pq_encode(BT709_TO_BT2020 * nits), 1.0);
}
