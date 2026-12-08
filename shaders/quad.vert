#version 450
layout(location = 0) in vec4 rect;
layout(location = 1) in vec4 uvr;
layout(location = 2) in uint color;
layout(location = 3) in uint mode;
layout(push_constant) uniform PC { vec2 vp; } pc;
layout(location = 0) out vec2 uv;
layout(location = 1) out vec4 col;
layout(location = 2) flat out uint m;
void main() {
    vec2 c = vec2(gl_VertexIndex & 1, gl_VertexIndex >> 1);
    vec2 p = rect.xy + c * rect.zw;
    if (mode == 6u) { /* free quad: corners TL, TR, BL, BR */
        int i = gl_VertexIndex & 3;
        p = i == 0 ? rect.xy : i == 1 ? rect.zw : i == 2 ? uvr.xy : uvr.zw;
    }
    gl_Position = vec4(p / pc.vp * 2.0 - 1.0, 0.0, 1.0);
    uv = mix(uvr.xy, uvr.zw, c);
    col = unpackUnorm4x8(color).zyxw; /* 0xAARRGGBB */
    m = mode;
}
