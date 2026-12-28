#version 450 core

layout(std140, binding = 1) uniform PsConstants {
    vec4 u_ps_c[20];
};

layout(location = 0) in vec2 vUv;
layout(location = 1) in vec4 vColor;
layout(location = 2) in vec4 vSpecular;

layout(binding = 0) uniform sampler2D uTex0;

layout(location = 0) out vec4 FragColor;

void main() {
    vec4 col = texture(uTex0, vUv) * vColor;
    if (col.a <= u_ps_c[19].y + 0.001) discard;
    col.rgb += vSpecular.rgb;
    FragColor = col;
}
