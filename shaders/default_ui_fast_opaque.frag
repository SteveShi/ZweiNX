#version 450 core

layout(early_fragment_tests) in;

layout(location = 0) in vec2 vUv;
layout(location = 1) in vec4 vColor;
layout(location = 2) in vec4 vSpecular;

layout(binding = 0) uniform sampler2D uTex0;

layout(location = 0) out vec4 FragColor;

void main() {
    vec4 col = texture(uTex0, vUv) * vColor;
    col.rgb += vSpecular.rgb;
    FragColor = col;
}
