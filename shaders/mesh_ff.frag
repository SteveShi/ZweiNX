#version 450 core

layout(std140, binding = 1) uniform PsConstants {
    vec4 u_ps_c[20];
};

layout(binding = 0) uniform sampler2D u_tex0;
layout(binding = 1) uniform sampler2D u_tex1;

layout(location = 0) in vec4 v_oD0;
layout(location = 1) in vec4 v_oD1;
layout(location = 2) in vec4 v_oT0;
layout(location = 3) in vec4 v_oT1;
layout(location = 6) in float v_oFog;

layout(location = 0) out vec4 fragColor;

vec3 pick_rgb(int arg, vec4 tex, vec4 diff, vec4 cur, vec4 tfac) {
    int src = arg & 15;
    vec3 v = diff.rgb;
    if (src == 1) v = cur.rgb;
    else if (src == 2) v = tex.rgb;
    else if (src == 3) v = tfac.rgb;
    return v;
}

float pick_alpha(int arg, vec4 tex, vec4 diff, vec4 cur, vec4 tfac) {
    int src = arg & 15;
    float v = diff.a;
    if (src == 1) v = cur.a;
    else if (src == 2) v = tex.a;
    else if (src == 3) v = tfac.a;
    return v;
}

void main() {
    int s0_cop = int(u_ps_c[17].x + 0.5);
    int s0_aop = int(u_ps_c[17].y + 0.5);
    int s0_cpk = int(u_ps_c[17].z + 0.5);
    int s0_apk = int(u_ps_c[17].w + 0.5);
    int s1_cop = int(u_ps_c[19].z + 0.5);

    vec4 tex0 = texture(u_tex0, v_oT0.xy);
    vec4 col;

    if (s0_cop == 4 && s0_cpk == 2 && s0_aop == 4 && s0_apk == 2 && s1_cop <= 1) {
        col = tex0 * v_oD0;
    } else {
        vec4 tfac = u_ps_c[16];
        col = v_oD0;
        if (s0_cop > 1) {
            vec3 c1 = pick_rgb(s0_cpk & 15, tex0, v_oD0, v_oD0, tfac);
            vec3 c2 = pick_rgb((s0_cpk >> 4) & 15, tex0, v_oD0, v_oD0, tfac);
            if (s0_cop == 2) col.rgb = c1;
            else if (s0_cop == 3) col.rgb = c2;
            else if (s0_cop == 4) col.rgb = c1 * c2;
            else if (s0_cop == 5) col.rgb = clamp(c1 * c2 * 2.0, 0.0, 1.0);
            else if (s0_cop == 6) col.rgb = clamp(c1 * c2 * 4.0, 0.0, 1.0);
            else if (s0_cop == 7) col.rgb = clamp(c1 + c2, 0.0, 1.0);
            else if (s0_cop == 8) col.rgb = clamp(c1 + c2 - vec3(0.5), 0.0, 1.0);
            else if (s0_cop == 10) col.rgb = clamp(c1 - c2, 0.0, 1.0);
            else if (s0_cop == 13) col.rgb = mix(c2, c1, tex0.a);
            else col.rgb = c1 * c2;
        }
        if (s0_aop > 1) {
            float a1 = pick_alpha(s0_apk & 15, tex0, v_oD0, v_oD0, tfac);
            float a2 = pick_alpha((s0_apk >> 4) & 15, tex0, v_oD0, v_oD0, tfac);
            if (s0_aop == 2) col.a = a1;
            else if (s0_aop == 3) col.a = a2;
            else if (s0_aop == 4) col.a = a1 * a2;
            else if (s0_aop == 5) col.a = clamp(a1 * a2 * 2.0, 0.0, 1.0);
            else if (s0_aop == 7) col.a = clamp(a1 + a2, 0.0, 1.0);
            else col.a = a1 * a2;
        }
        if (s1_cop > 1) {
            vec4 tex1 = texture(u_tex1, v_oT1.xy);
            if (s1_cop == 2) col.rgb = tex1.rgb;
            else if (s1_cop == 3) { /* keep current */ }
            else if (s1_cop == 4) col.rgb *= tex1.rgb;
            else if (s1_cop == 5) col.rgb = clamp(col.rgb * tex1.rgb * 2.0, 0.0, 1.0);
            else if (s1_cop == 6) col.rgb = clamp(col.rgb * tex1.rgb * 4.0, 0.0, 1.0);
            else if (s1_cop == 7) col.rgb = clamp(col.rgb + tex1.rgb, 0.0, 1.0);
            else if (s1_cop == 13) col.rgb = mix(col.rgb, tex1.rgb, tex1.a);
            int s1_aop = int(u_ps_c[18].w + 0.5);
            if (s1_aop == 2) col.a = tex1.a;
            else if (s1_aop == 4) col.a *= tex1.a;
            else if (s1_aop == 5) col.a = clamp(col.a * tex1.a * 2.0, 0.0, 1.0);
            else if (s1_aop == 7) col.a = clamp(col.a + tex1.a, 0.0, 1.0);
        }
    }

    int flags = int(u_ps_c[19].w + 0.5);
    if ((flags & 2) != 0) {
        col.rgb = clamp(col.rgb + clamp(v_oD1.rgb, 0.0, 1.0), 0.0, 1.0);
    }
    if ((flags & 1) != 0) {
        col.rgb = mix(u_ps_c[18].rgb, col.rgb, clamp(v_oFog, 0.0, 1.0));
    }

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
    fragColor = col;
}
