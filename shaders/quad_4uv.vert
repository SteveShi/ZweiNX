#version 450 core

layout(location = 0) in vec3 aPos;
layout(location = 1) in vec4 aColor;
layout(location = 2) in vec2 aUv0;
layout(location = 3) in vec2 aUv1;
layout(location = 4) in vec2 aUv2;
layout(location = 5) in vec2 aUv3;
layout(location = 6) in vec4 aSpecular;

layout(location = 0) out vec4 v0;
layout(location = 1) out vec4 v1;
layout(location = 2) out vec4 v_uv0;
layout(location = 3) out vec4 v_uv1;
layout(location = 4) out vec4 v_uv2;
layout(location = 5) out vec4 v_uv3;

void main() {
    gl_Position = vec4(aPos, 1.0);
    v0 = aColor;
    v1 = aSpecular;
    v_uv0 = vec4(aUv0, 0.0, 1.0);
    v_uv1 = vec4(aUv1, 0.0, 1.0);
    v_uv2 = vec4(aUv2, 0.0, 1.0);
    v_uv3 = vec4(aUv3, 0.0, 1.0);
}
