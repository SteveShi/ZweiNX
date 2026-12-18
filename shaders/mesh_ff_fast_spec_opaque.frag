#version 450 core

layout(early_fragment_tests) in;

layout(binding = 0) uniform sampler2D u_tex0;

layout(location = 0) in vec4 v_oD0;
layout(location = 1) in vec4 v_oD1;
layout(location = 2) in vec4 v_oT0;

layout(location = 0) out vec4 fragColor;

void main() {
    vec4 col = texture(u_tex0, v_oT0.xy) * v_oD0;
    col.rgb = clamp(col.rgb + clamp(v_oD1.rgb, 0.0, 1.0), 0.0, 1.0);
    fragColor = col;
}
