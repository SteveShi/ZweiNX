#version 450 core

layout(std140, binding = 1) uniform PsConstants {
    vec4 u_ps_c[20];
};

layout(location = 0) in vec2 vUv;
layout(location = 1) in vec4 vColor;
layout(location = 2) in vec4 vSpecular;

layout(binding = 0) uniform sampler2D uTex0;

layout(location = 0) out vec4 FragColor;

vec3 pick_rgb(int arg, vec4 tex, vec4 diff, vec4 tfac) {
    int src = arg & 15;
    if (src == 2) return tex.rgb;
    if (src == 3) return tfac.rgb;
    return diff.rgb;
}

float pick_alpha(int arg, vec4 tex, vec4 diff, vec4 tfac) {
    int src = arg & 15;
    if (src == 2) return tex.a;
    if (src == 3) return tfac.a;
    return diff.a;
}

void main() {
    vec4 tfac = u_ps_c[16];
    int s0_cop = int(u_ps_c[17].x + 0.5);
    int s0_aop = int(u_ps_c[17].y + 0.5);
    int s0_cpk = int(u_ps_c[17].z + 0.5);
    int s0_apk = int(u_ps_c[17].w + 0.5);

    vec4 tex = texture(uTex0, vUv);
    vec4 col = vColor;

    if (s0_cop > 1) {
        vec3 c1 = pick_rgb(s0_cpk & 15, tex, vColor, tfac);
        vec3 c2 = pick_rgb((s0_cpk >> 4) & 15, tex, vColor, tfac);
        if (s0_cop == 2) col.rgb = c1;
        else if (s0_cop == 3) col.rgb = c2;
        else if (s0_cop == 4) col.rgb = c1 * c2;
        else if (s0_cop == 5) col.rgb = clamp(c1 * c2 * 2.0, 0.0, 1.0);
        else if (s0_cop == 6) col.rgb = clamp(c1 * c2 * 4.0, 0.0, 1.0);
        else if (s0_cop == 7) col.rgb = clamp(c1 + c2, 0.0, 1.0);
        else if (s0_cop == 8) col.rgb = clamp(c1 + c2 - vec3(0.5), 0.0, 1.0);
        else if (s0_cop == 10) col.rgb = clamp(c1 - c2, 0.0, 1.0);
        else if (s0_cop == 13) col.rgb = mix(c2, c1, tex.a);
        else col.rgb = c1 * c2;
    }

    if (s0_aop > 1) {
        float a1 = pick_alpha(s0_apk & 15, tex, vColor, tfac);
        float a2 = pick_alpha((s0_apk >> 4) & 15, tex, vColor, tfac);
        if (s0_aop == 2) col.a = a1;
        else if (s0_aop == 3) col.a = a2;
        else if (s0_aop == 4) col.a = a1 * a2;
        else if (s0_aop == 5) col.a = clamp(a1 * a2 * 2.0, 0.0, 1.0);
        else if (s0_aop == 7) col.a = clamp(a1 + a2, 0.0, 1.0);
        else col.a = a1 * a2;
    }

    col.rgb += vSpecular.rgb;

    int afunc = int(u_ps_c[19].x + 0.5);
    if (afunc > 0 && afunc < 8) {
        float aref = u_ps_c[19].y;
        bool pass = true;
        if (afunc == 1) pass = false;
        else if (afunc == 2) pass = (col.a < aref - 0.001);
        else if (afunc == 3) pass = (abs(col.a - aref) <= 0.002);
        else if (afunc == 4) pass = (col.a <= aref + 0.001);
        else if (afunc == 5) pass = (col.a > aref + 0.001);
        else if (afunc == 6) pass = (abs(col.a - aref) > 0.002);
        else if (afunc == 7) pass = (col.a >= aref - 0.001);
        if (!pass) discard;
    }
    FragColor = col;
}
