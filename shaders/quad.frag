#version 450
layout(set = 0, binding = 0) uniform sampler2D tex;
layout(location = 0) in vec2 uv;
layout(location = 1) in vec4 col;
layout(location = 2) flat in uint m;
layout(location = 0) out vec4 o;
void main() {
    if (m == 0u || m == 6u) {            /* solid rect / free quad */
        o = col;
    } else if (m == 1u) {                /* glyph coverage mask */
        o = vec4(col.rgb, col.a * texture(tex, uv).a);
    } else if (m == 2u || m == 3u) {     /* color glyph / image */
        vec4 t = texture(tex, uv);
        o = vec4(t.rgb, t.a * col.a);
    } else if (m == 4u) {                /* opaque video frame */
        o = vec4(texture(tex, uv).rgb, col.a);
    } else {                             /* curly underline: uv.x phase, uv.y 0..1 */
        float y = 0.5 + 0.32 * sin(uv.x);
        float d = abs(uv.y - y) / max(fwidth(uv.y), 1e-4);
        o = vec4(col.rgb, col.a * clamp(1.6 - d, 0.0, 1.0));
    }
}
