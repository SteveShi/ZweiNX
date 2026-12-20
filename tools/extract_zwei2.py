#!/usr/bin/env python3
"""Extract PE metadata and all 73 DX9 ASM shaders from ZWEI2PDX9.exe,
and translate every vs.1.1/ps.1.1 shader into GLSL 4.50 compatible with
both desktop OpenGL and Switch deko3d (uam)."""

import hashlib
import json
import os
import re
import struct
import sys
from pathlib import Path


def parse_pe_sections(data: bytes):
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    num_sec = struct.unpack_from("<H", data, pe_off + 6)[0]
    opt_sz = struct.unpack_from("<H", data, pe_off + 20)[0]
    opt_off = pe_off + 24
    ep_rva = struct.unpack_from("<I", data, opt_off + 16)[0]
    img_base = struct.unpack_from("<I", data, opt_off + 28)[0]
    img_size = struct.unpack_from("<I", data, opt_off + 56)[0]

    sections = []
    sec_off = opt_off + opt_sz
    for i in range(num_sec):
        name, vsz, vaddr, rsz, rptr, _, _, _, _, chars = struct.unpack_from("<8sIIIIIIHHI", data, sec_off + i * 40)
        sections.append({
            "name": name.rstrip(b"\x00").decode("ascii", errors="replace"),
            "va": img_base + vaddr,
            "virtual_size": vsz,
            "raw_offset": rptr,
            "raw_size": rsz,
            "characteristics": chars,
        })
    return {
        "image_base": img_base,
        "entry_point_va": img_base + ep_rva,
        "image_size": img_size,
        "sections": sections,
    }


def extract_ascii_shaders(data: bytes, pe_info: dict):
    rdata = next(s for s in pe_info["sections"] if s["name"] == ".rdata")
    blob = data[rdata["raw_offset"]:rdata["raw_offset"] + rdata["raw_size"]]
    shaders = []
    for m in re.finditer(rb"(?:vs|ps)\.[12]\.[014]\s*[\r\n][\x09\x0a\x0d\x20-\x7e]{10,}?\x00", blob):
        text = m.group()[:-1].decode("ascii")
        if any(tok in text for tok in ("oPos", "tex ", "texld", "dcl_", "mov ", "dp4 ", "m4x4 ")):
            va = rdata["va"] + m.start()
            stage = "vert" if text.lstrip().startswith("vs.") else "frag"
            digest = hashlib.sha256(text.encode("ascii")).hexdigest()[:12]
            shaders.append({
                "id": len(shaders),
                "va": hex(va),
                "stage": stage,
                "sha256_12": digest,
                "asm": text,
            })
    return shaders


def parse_swizzle_and_mod(token: str, const_arr: str = "u_c", def_map=None):
    token = token.strip()
    neg = False
    one_minus = False
    if token.startswith("1-"):
        one_minus = True
        token = token[2:].strip()
    elif token.startswith("-"):
        neg = True
        token = token[1:].strip()

    # Handle constant array indexing like c[a0.x + 8] or c[95].xxxy
    m = re.match(r"^c\[\s*a0\.x\s*\+\s*(\d+)\s*\](?:\.([xyzwrgba]+))?$", token)
    if m:
        base = int(m.group(1))
        swiz = m.group(2) or ""
        expr = f"{const_arr}[a0_x + {base}]"
    else:
        m = re.match(r"^c\[\s*(\d+)\s*\](?:\.([xyzwrgba]+))?$", token)
        if m:
            idx = int(m.group(1))
            swiz = m.group(2) or ""
            expr = f"def_c{idx}" if (def_map and idx in def_map) else f"{const_arr}[{idx}]"
        else:
            m = re.match(r"^([a-zA-Z_][a-zA-Z0-9_]*)(?:\.([xyzwrgba]+))?$", token)
            if not m:
                raise ValueError(f"Unsupported operand: {token}")
            reg = m.group(1)
            swiz = m.group(2) or ""
            if reg.startswith("c") and reg[1:].isdigit():
                idx = int(reg[1:])
                expr = f"def_c{idx}" if (def_map and idx in def_map) else f"{const_arr}[{idx}]"
            else:
                expr = reg

    swiz = swiz.replace("r", "x").replace("g", "y").replace("b", "z").replace("a", "w")
    if swiz:
        # D3D SM 1.1-3.0 replicates the final swizzle component to 4 lanes (e.g. .xy -> .xyyy).
        if len(swiz) < 4:
            swiz = swiz + swiz[-1] * (4 - len(swiz))
        expr = f"{expr}.{swiz}"
    if one_minus:
        expr = f"(1.0 - {expr})"
    elif neg:
        expr = f"(-{expr})"
    return expr, swiz


def fit_vec(expr: str, swiz: str, target_len: int):
    src_len = len(swiz) if swiz else 4
    if src_len == target_len:
        return expr
    if src_len == 1:
        return f"vec{target_len}({expr})" if target_len > 1 else expr
    if target_len == 1:
        return f"({expr}).x"
    if target_len == 2:
        return f"({expr}).xy"
    if target_len == 3:
        return f"({expr}).xyz"
    return expr


def translate_vs_to_glsl(asm_text: str) -> str:
    lines = [ln.split(";")[0].split("//")[0].strip() for ln in asm_text.splitlines()]
    lines = [ln for ln in lines if ln and not ln.startswith("vs.")]

    used_v = set()
    used_r = set()
    used_ot = set()
    uses_a0 = False
    uses_ofog = False

    for ln in lines:
        for m in re.finditer(r"\bv(\d+)\b", ln):
            used_v.add(int(m.group(1)))
        for m in re.finditer(r"\br(\d+)\b", ln):
            used_r.add(int(m.group(1)))
        for m in re.finditer(r"\boT(\d+)\b", ln):
            used_ot.add(int(m.group(1)))
        if "a0" in ln:
            uses_a0 = True
        if "oFog" in ln:
            uses_ofog = True

    out = [
        "#version 450",
        "layout(std140, binding = 0) uniform VsConstants {",
        "    vec4 u_c[97];",
        "};",
    ]
    for vi in sorted(used_v):
        out.append(f"layout(location = {vi}) in vec4 v{vi};")
    out.append("layout(location = 0) out vec4 v_oD0;")
    out.append("layout(location = 1) out vec4 v_oD1;")
    for ti in sorted(used_ot):
        out.append(f"layout(location = {2 + ti}) out vec4 v_oT{ti};")
    if uses_ofog:
        out.append("layout(location = 6) out float v_oFog;")

    out.append("void main() {")
    out.append("    vec4 oPos = vec4(0.0, 0.0, 0.0, 1.0);")
    out.append("    vec4 oD0 = vec4(1.0);")
    out.append("    vec4 oD1 = vec4(0.0);")
    for ti in sorted(used_ot):
        out.append(f"    vec4 oT{ti} = vec4(0.0);")
    if uses_ofog:
        out.append("    float oFog = 1.0;")
    if uses_a0:
        out.append("    int a0_x = 0;")
    for ri in sorted(used_r):
        out.append(f"    vec4 r{ri} = vec4(0.0);")

    for ln in lines:
        if ln.startswith("dcl_"):
            continue
        parts = ln.split(None, 1)
        op = parts[0].lower()
        args = [a.strip() for a in parts[1].split(",")] if len(parts) > 1 else []

        if op == "def":
            continue

        dst_raw = args[0]
        if dst_raw.startswith("a0"):
            s0, sw0 = parse_swizzle_and_mod(args[1])
            out.append(f"    a0_x = int(floor({fit_vec(s0, sw0, 1)} + 0.5));")
            continue

        dm = re.match(r"^([a-zA-Z_][a-zA-Z0-9_]*)(?:\.([xyzwrgba]+))?$", dst_raw)
        if not dm:
            raise ValueError(f"Unsupported dst: {dst_raw} in {ln}")
        dreg = dm.group(1)
        dmask = (dm.group(2) or "").replace("r", "x").replace("g", "y").replace("b", "z").replace("a", "w")
        dlen = 1 if dreg == "oFog" else (len(dmask) if dmask else 4)
        dlhs = f"{dreg}.{dmask}" if (dmask and dreg != "oFog") else dreg

        if op == "mov":
            s0, sw0 = parse_swizzle_and_mod(args[1])
            out.append(f"    {dlhs} = {fit_vec(s0, sw0, dlen)};")
        elif op in ("add", "sub", "mul", "min", "max"):
            s0, sw0 = parse_swizzle_and_mod(args[1])
            s1, sw1 = parse_swizzle_and_mod(args[2])
            a0, a1 = fit_vec(s0, sw0, dlen), fit_vec(s1, sw1, dlen)
            if op == "add":
                out.append(f"    {dlhs} = ({a0}) + ({a1});")
            elif op == "sub":
                out.append(f"    {dlhs} = ({a0}) - ({a1});")
            elif op == "mul":
                out.append(f"    {dlhs} = ({a0}) * ({a1});")
            elif op == "min":
                out.append(f"    {dlhs} = min({a0}, {a1});")
            elif op == "max":
                out.append(f"    {dlhs} = max({a0}, {a1});")
        elif op == "mad":
            s0, sw0 = parse_swizzle_and_mod(args[1])
            s1, sw1 = parse_swizzle_and_mod(args[2])
            s2, sw2 = parse_swizzle_and_mod(args[3])
            out.append(f"    {dlhs} = ({fit_vec(s0, sw0, dlen)}) * ({fit_vec(s1, sw1, dlen)}) + ({fit_vec(s2, sw2, dlen)});")
        elif op == "dp3":
            s0, sw0 = parse_swizzle_and_mod(args[1])
            s1, sw1 = parse_swizzle_and_mod(args[2])
            dot_expr = f"dot({fit_vec(s0, sw0, 3)}, {fit_vec(s1, sw1, 3)})"
            out.append(f"    {dlhs} = {fit_vec(dot_expr, 'x', dlen)};")
        elif op == "dp4":
            s0, sw0 = parse_swizzle_and_mod(args[1])
            s1, sw1 = parse_swizzle_and_mod(args[2])
            dot_expr = f"dot({fit_vec(s0, sw0, 4)}, {fit_vec(s1, sw1, 4)})"
            out.append(f"    {dlhs} = {fit_vec(dot_expr, 'x', dlen)};")
        elif op == "m4x4":
            s0, sw0 = parse_swizzle_and_mod(args[1])
            m = re.match(r"^c\[?\s*(\d+)\s*\]?$", args[2])
            if not m:
                raise ValueError(f"Unsupported m4x4 reg: {args[2]}")
            ci = int(m.group(1))
            v4 = fit_vec(s0, sw0, 4)
            out.append(f"    {dlhs} = vec4(dot({v4}, u_c[{ci}]), dot({v4}, u_c[{ci+1}]), dot({v4}, u_c[{ci+2}]), dot({v4}, u_c[{ci+3}]));")
        elif op == "m4x3":
            s0, sw0 = parse_swizzle_and_mod(args[1])
            m = re.match(r"^c\[?\s*(\d+)\s*\]?$", args[2])
            if not m:
                raise ValueError(f"Unsupported m4x3 reg: {args[2]}")
            ci = int(m.group(1))
            v4 = fit_vec(s0, sw0, 4)
            dst3 = f"{dreg}.xyz" if not dmask else dlhs
            out.append(f"    {dst3} = vec3(dot({v4}, u_c[{ci}]), dot({v4}, u_c[{ci+1}]), dot({v4}, u_c[{ci+2}]));")
        elif op == "m3x3":
            s0, sw0 = parse_swizzle_and_mod(args[1])
            m = re.match(r"^c\[?\s*(\d+)\s*\]?$", args[2])
            if not m:
                raise ValueError(f"Unsupported m3x3 reg: {args[2]}")
            ci = int(m.group(1))
            v3 = fit_vec(s0, sw0, 3)
            dst3 = f"{dreg}.xyz" if not dmask else dlhs
            out.append(f"    {dst3} = vec3(dot({v3}, u_c[{ci}].xyz), dot({v3}, u_c[{ci+1}].xyz), dot({v3}, u_c[{ci+2}].xyz));")
        elif op == "m3x4":
            s0, sw0 = parse_swizzle_and_mod(args[1])
            m = re.match(r"^c\[?\s*(\d+)\s*\]?$", args[2])
            if not m:
                raise ValueError(f"Unsupported m3x4 reg: {args[2]}")
            ci = int(m.group(1))
            v3 = fit_vec(s0, sw0, 3)
            out.append(f"    {dlhs} = vec4(dot({v3}, u_c[{ci}].xyz), dot({v3}, u_c[{ci+1}].xyz), dot({v3}, u_c[{ci+2}].xyz), dot({v3}, u_c[{ci+3}].xyz));")
        elif op == "expp":
            s0, sw0 = parse_swizzle_and_mod(args[1])
            out.append(f"    {dlhs} = {fit_vec('exp2(' + fit_vec(s0, sw0, 1) + ')', 'x', dlen)};")
        elif op == "logp":
            s0, sw0 = parse_swizzle_and_mod(args[1])
            out.append(f"    {dlhs} = {fit_vec('log2(max(abs(' + fit_vec(s0, sw0, 1) + '), 1e-12))', 'x', dlen)};")
        elif op == "rcp":
            s0, sw0 = parse_swizzle_and_mod(args[1])
            expr = f"(1.0 / ({fit_vec(s0, sw0, 1)}))"
            out.append(f"    {dlhs} = {fit_vec(expr, 'x', dlen)};")
        elif op == "rsq":
            s0, sw0 = parse_swizzle_and_mod(args[1])
            expr = f"inversesqrt(max(abs({fit_vec(s0, sw0, 1)}), 1e-12))"
            out.append(f"    {dlhs} = {fit_vec(expr, 'x', dlen)};")
        elif op == "sge":
            s0, sw0 = parse_swizzle_and_mod(args[1])
            s1, sw1 = parse_swizzle_and_mod(args[2])
            out.append(f"    {dlhs} = step({fit_vec(s1, sw1, dlen)}, {fit_vec(s0, sw0, dlen)});")
        elif op == "slt":
            s0, sw0 = parse_swizzle_and_mod(args[1])
            s1, sw1 = parse_swizzle_and_mod(args[2])
            out.append(f"    {dlhs} = 1.0 - step({fit_vec(s1, sw1, dlen)}, {fit_vec(s0, sw0, dlen)});")
        elif op == "frc":
            s0, sw0 = parse_swizzle_and_mod(args[1])
            out.append(f"    {dlhs} = fract({fit_vec(s0, sw0, dlen)});")
        elif op == "exp":
            s0, sw0 = parse_swizzle_and_mod(args[1])
            out.append(f"    {dlhs} = {fit_vec('exp2(' + fit_vec(s0, sw0, 1) + ')', 'x', dlen)};")
        elif op == "log":
            s0, sw0 = parse_swizzle_and_mod(args[1])
            out.append(f"    {dlhs} = {fit_vec('log2(max(abs(' + fit_vec(s0, sw0, 1) + '), 1e-12))', 'x', dlen)};")
        elif op == "lit":
            s0, sw0 = parse_swizzle_and_mod(args[1])
            v4 = fit_vec(s0, sw0, 4)
            out.append(f"    {dlhs} = vec4(1.0, max({v4}.x, 0.0), ({v4}.x > 0.0 && {v4}.y > 0.0) ? pow({v4}.y, clamp({v4}.w, -128.0, 128.0)) : 0.0, 1.0);")
        else:
            raise ValueError(f"Unsupported VS op: {op} ({ln})")

    out.append("    float yFlip = (u_c[96].x < 0.0) ? -1.0 : 1.0;")
    out.append("    gl_Position = vec4(oPos.x, oPos.y * yFlip, oPos.z * 2.0 - oPos.w, oPos.w);")
    # Direct3D 9 vs_1_1 hardware clamps oD0, oD1, and oFog to [0, 1] per vertex before interpolation.
    out.append("    v_oD0 = clamp(oD0, 0.0, 1.0);")
    out.append("    v_oD1 = clamp(oD1, 0.0, 1.0);")
    for ti in sorted(used_ot):
        out.append(f"    v_oT{ti} = oT{ti};")
    if uses_ofog:
        out.append("    v_oFog = clamp(oFog, 0.0, 1.0);")
    out.append("}")
    return "\n".join(out) + "\n"


def translate_ps_to_glsl(asm_text: str) -> str:
    lines = [ln.split(";")[0].split("//")[0].strip() for ln in asm_text.splitlines()]
    lines = [ln for ln in lines if ln and not ln.startswith("ps.")]

    defs = {}
    tex_stages = set()
    used_r = {0, 1}
    body_lines = []

    for ln in lines:
        parts = ln.split(None, 1)
        op = parts[0].lower()
        args = [a.strip() for a in parts[1].split(",")] if len(parts) > 1 else []
        if op == "def":
            ci = int(args[0][1:])
            vals = [float(v.rstrip("fF")) for v in args[1:5]]
            defs[ci] = vals
        elif op == "tex":
            ti = int(args[0][1:])
            tex_stages.add(ti)
        else:
            for m in re.finditer(r"\br(\d+)\b", ln):
                used_r.add(int(m.group(1)))
            body_lines.append((op, args, ln))

    out = [
        "#version 450",
        "layout(std140, binding = 1) uniform PsConstants {",
        "    vec4 u_ps_c[20];",
        "};",
    ]
    for ti in sorted(tex_stages):
        out.append(f"layout(binding = {ti}) uniform sampler2D u_tex{ti};")
    out.append("layout(location = 0) in vec4 v0;")
    out.append("layout(location = 1) in vec4 v1;")
    for ti in sorted(tex_stages):
        out.append(f"layout(location = {2 + ti}) in vec4 v_uv{ti};")
    out.append("layout(location = 0) out vec4 fragColor;")
    out.append("void main() {")
    for ci, vals in sorted(defs.items()):
        out.append(f"    const vec4 def_c{ci} = vec4({vals[0]}f, {vals[1]}f, {vals[2]}f, {vals[3]}f);")
    for ti in sorted(tex_stages):
        out.append(f"    vec4 t{ti} = texture(u_tex{ti}, v_uv{ti}.xy);")
    for ri in sorted(used_r):
        out.append(f"    vec4 r{ri} = vec4(0.0);")

    def ps_op(tok: str):
        return parse_swizzle_and_mod(tok, "u_ps_c", defs)

    for op_full, args, ln in body_lines:
        sat = "_sat" in op_full
        scale = 1.0
        if "_x2" in op_full:
            scale = 2.0
        elif "_x4" in op_full:
            scale = 4.0
        elif "_d2" in op_full:
            scale = 0.5
        op = op_full.split("_")[0]

        dm = re.match(r"^([a-zA-Z_][a-zA-Z0-9_]*)(?:\.([xyzwrgba]+))?$", args[0])
        dreg = dm.group(1)
        dmask = (dm.group(2) or "").replace("r", "x").replace("g", "y").replace("b", "z").replace("a", "w")
        dlen = len(dmask) if dmask else 4
        dlhs = f"{dreg}.{dmask}" if dmask else dreg

        if op == "mov":
            s0, sw0 = ps_op(args[1])
            rhs = fit_vec(s0, sw0, dlen)
        elif op == "add":
            s0, sw0 = ps_op(args[1])
            s1, sw1 = ps_op(args[2])
            rhs = f"({fit_vec(s0, sw0, dlen)}) + ({fit_vec(s1, sw1, dlen)})"
        elif op == "sub":
            s0, sw0 = ps_op(args[1])
            s1, sw1 = ps_op(args[2])
            rhs = f"({fit_vec(s0, sw0, dlen)}) - ({fit_vec(s1, sw1, dlen)})"
        elif op == "mul":
            s0, sw0 = ps_op(args[1])
            s1, sw1 = ps_op(args[2])
            rhs = f"({fit_vec(s0, sw0, dlen)}) * ({fit_vec(s1, sw1, dlen)})"
        elif op == "mad":
            s0, sw0 = ps_op(args[1])
            s1, sw1 = ps_op(args[2])
            s2, sw2 = ps_op(args[3])
            rhs = f"({fit_vec(s0, sw0, dlen)}) * ({fit_vec(s1, sw1, dlen)}) + ({fit_vec(s2, sw2, dlen)})"
        elif op == "lrp":
            s0, sw0 = ps_op(args[1])
            s1, sw1 = ps_op(args[2])
            s2, sw2 = ps_op(args[3])
            rhs = f"mix({fit_vec(s2, sw2, dlen)}, {fit_vec(s1, sw1, dlen)}, {fit_vec(s0, sw0, dlen)})"
        elif op == "texld":
            s1, sw1 = ps_op(args[1])
            ti = int(args[2][1:])
            rhs = f"texture(u_tex{ti}, ({fit_vec(s1, sw1, 2)}))"
        elif op == "cmp":
            s0, sw0 = ps_op(args[1])
            s1, sw1 = ps_op(args[2])
            s2, sw2 = ps_op(args[3])
            rhs = f"mix({fit_vec(s2, sw2, dlen)}, {fit_vec(s1, sw1, dlen)}, step(0.0, {fit_vec(s0, sw0, dlen)}))"
        elif op == "cnd":
            s0, sw0 = ps_op(args[1])
            s1, sw1 = ps_op(args[2])
            s2, sw2 = ps_op(args[3])
            rhs = f"mix({fit_vec(s2, sw2, dlen)}, {fit_vec(s1, sw1, dlen)}, step(0.5, {fit_vec(s0, sw0, dlen)}))"
        elif op == "dp3":
            s0, sw0 = ps_op(args[1])
            s1, sw1 = ps_op(args[2])
            rhs = fit_vec(f"dot({fit_vec(s0, sw0, 3)}, {fit_vec(s1, sw1, 3)})", "x", dlen)
        else:
            raise ValueError(f"Unsupported PS op: {op_full} ({ln})")

        if scale != 1.0:
            rhs = f"(({rhs}) * {scale}f)"
        if sat:
            rhs = f"clamp({rhs}, 0.0, 1.0)"
        out.append(f"    {dlhs} = {rhs};")

    out.extend([
        "    int afunc = int(u_ps_c[19].x + 0.5);",
        "    if (afunc > 0 && afunc < 8) {",
        "        float aref = u_ps_c[19].y;",
        "        bool pass = true;",
        "        if (afunc == 1) pass = false;",
        "        else if (afunc == 2) pass = (r0.a < aref - 0.001);",
        "        else if (afunc == 3) pass = (abs(r0.a - aref) <= 0.002);",
        "        else if (afunc == 4) pass = (r0.a <= aref + 0.001);",
        "        else if (afunc == 5) pass = (r0.a > aref + 0.001);",
        "        else if (afunc == 6) pass = (abs(r0.a - aref) > 0.002);",
        "        else if (afunc == 7) pass = (r0.a >= aref - 0.001);",
        "        if (!pass) discard;",
        "    }",
        "    fragColor = r0;",
        "}",
    ])
    return "\n".join(out) + "\n"


def main():
    if len(sys.argv) < 3:
        print(f"Usage: {sys.argv[0]} <ZWEI2PDX9.exe|game_dir> <out_dir>")
        sys.exit(1)

    exe_path = Path(sys.argv[1])
    if exe_path.is_dir():
        exe_path = exe_path / "ZWEI2PDX9.exe"
    out_dir = Path(sys.argv[2])
    asm_dir = out_dir / "shaders" / "dx9_asm"
    glsl_dir = out_dir / "shaders" / "glsl"
    asm_dir.mkdir(parents=True, exist_ok=True)
    glsl_dir.mkdir(parents=True, exist_ok=True)

    data = exe_path.read_bytes()
    pe_info = parse_pe_sections(data)
    pe_info["sha256"] = hashlib.sha256(data).hexdigest()
    (out_dir / "pe_layout.json").write_text(json.dumps(pe_info, indent=2), encoding="utf-8")

    shaders = extract_ascii_shaders(data, pe_info)
    manifest = []
    header_entries = []
    vs_count = ps_count = ok_count = 0
    for sh in shaders:
        stem = f"{sh['stage']}_{sh['id']:02d}_{sh['sha256_12']}"
        (asm_dir / f"{stem}.asm").write_text(sh["asm"], encoding="utf-8")
        if sh["stage"] == "vert":
            vs_count += 1
            glsl = translate_vs_to_glsl(sh["asm"])
            (glsl_dir / f"{stem}.vert").write_text(glsl, encoding="utf-8")
        else:
            ps_count += 1
            glsl = translate_ps_to_glsl(sh["asm"])
            (glsl_dir / f"{stem}.frag").write_text(glsl, encoding="utf-8")
        ok_count += 1
        # Normalized FNV1a-32 over non-whitespace bytes matches D3DXAssembleShader inputs regardless of CRLF.
        h = 2166136261
        for b in sh["asm"].encode("ascii", errors="ignore"):
            if b > 0x20:
                h ^= b
                h = (h * 16777619) & 0xFFFFFFFF
        manifest.append({"id": sh["id"], "va": sh["va"], "stage": sh["stage"], "stem": stem, "sha256_12": sh["sha256_12"], "norm_fnv1a": f"0x{h:08x}"})
        header_entries.append((sh["id"], h, sh["stage"] == "vert", stem, glsl))

    (out_dir / "shaders" / "manifest.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")
    hpp_lines = [
        "#pragma once",
        "#include <cstddef>",
        "#include <cstdint>",
        "",
        "namespace zweinx::shaders {",
        "struct EmbeddedShader {",
        "    uint32_t id;",
        "    uint32_t norm_fnv1a;",
        "    bool is_vert;",
        "    const char* stem;",
        "    const char* glsl;",
        "};",
        "inline constexpr EmbeddedShader kEmbeddedShaders[] = {",
    ]
    for sid, h, is_v, stem, glsl in header_entries:
        escaped = glsl.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n")
        hpp_lines.append(f'    {{{sid}u, 0x{h:08x}u, {"true" if is_v else "false"}, "{stem}", "{escaped}"}},')
    hpp_lines.append("};")
    hpp_lines.append("inline constexpr size_t kEmbeddedShaderCount = sizeof(kEmbeddedShaders) / sizeof(kEmbeddedShaders[0]);")
    hpp_lines.append("} // namespace zweinx::shaders")
    (out_dir / "shaders" / "shader_table.hpp").write_text("\n".join(hpp_lines) + "\n", encoding="utf-8")
    print(f"Extracted PE metadata + {ok_count} shaders (vs={vs_count}, ps={ps_count}) into {out_dir}")


if __name__ == "__main__":
    main()
