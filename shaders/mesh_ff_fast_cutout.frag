#version 450 core

layout(std140, binding = 1) uniform PsConstants {
    vec4 u_ps_c[20];
};

layout(binding = 0) uniform sampler2D u_tex0;

layout(location = 0) in vec4 v_oD0;
layout(location = 1) in vec4 v_oD1;
layout(location = 2) in vec4 v_oT0;
layout(location = 6) in float v_oFog;

layout(location = 0) out vec4 fragColor;

void main() {
    vec4 col = texture(u_tex0, v_oT0.xy) * v_oD0;
    if (col.a <= u_ps_c[19].y + 0.001) discard;
    int flags = int(u_ps_c[19].w + 0.5);
    if ((flags & 2) != 0) {
        col.rgb = clamp(col.rgb + clamp(v_oD1.rgb, 0.0, 1.0), 0.0, 1.0);
    }
    if ((flags & 1) != 0) {
        col.rgb = mix(u_ps_c[18].rgb, col.rgb, clamp(v_oFog, 0.0, 1.0));
    }
    fragColor = col;
}
