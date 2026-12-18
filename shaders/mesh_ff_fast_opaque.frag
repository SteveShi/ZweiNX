#version 450 core

layout(early_fragment_tests) in;

layout(binding = 0) uniform sampler2D u_tex0;

layout(location = 0) in vec4 v_oD0;
layout(location = 2) in vec4 v_oT0;

layout(location = 0) out vec4 fragColor;

void main() {
    fragColor = texture(u_tex0, v_oT0.xy) * v_oD0;
}
