#!/usr/bin/env python3
"""Full-binary x86-32 (GPR + SSE2 + x87) static recompiler for ZWEI2PDX9.exe.
Discovers function entries from PE entry point + direct calls, lifts functions
into modular C++20 translation units with IAT and indirect dispatch hooks."""

import argparse
import json
import re
import struct
import subprocess
import sys
from pathlib import Path

GPR32 = {"eax", "ebx", "ecx", "edx", "esi", "edi", "ebp", "esp"}
GPR16 = {"ax": "eax", "bx": "ebx", "cx": "ecx", "dx": "edx", "si": "esi", "di": "edi", "bp": "ebp", "sp": "esp"}
GPR8_LO = {"al": "eax", "bl": "ebx", "cl": "ecx", "dl": "edx"}
GPR8_HI = {"ah": "eax", "bh": "ebx", "ch": "ecx", "dh": "edx"}


def parse_pe_imports_and_ep(exe_bytes: bytes):
    pe_off = struct.unpack_from("<I", exe_bytes, 0x3C)[0]
    num_sec = struct.unpack_from("<H", exe_bytes, pe_off + 6)[0]
    opt_sz = struct.unpack_from("<H", exe_bytes, pe_off + 20)[0]
    opt_off = pe_off + 24
    ep_va = struct.unpack_from("<I", exe_bytes, opt_off + 16)[0] + 0x400000
    img_base = struct.unpack_from("<I", exe_bytes, opt_off + 28)[0]

    secs = []
    sec_off = opt_off + opt_sz
    for i in range(num_sec):
        name, vsz, vaddr, rsz, rptr = struct.unpack_from("<8sIIII", exe_bytes, sec_off + i * 40)
        secs.append((name.rstrip(b"\x00").decode("ascii", "ignore"), img_base + vaddr, vsz, rptr, rsz))

    def va_to_off(va: int):
        for _, sva, vsz, rptr, rsz in secs:
            if sva <= va < sva + rsz:
                return rptr + (va - sva)
        return None

    iat_vas = set()
    imp_rva = struct.unpack_from("<I", exe_bytes, opt_off + 96 + 8)[0]
    if imp_rva:
        off = va_to_off(img_base + imp_rva)
        while off is not None:
            ilt, _, _, name_rva, iat_rva = struct.unpack_from("<IIIII", exe_bytes, off)
            if ilt == 0 and name_rva == 0 and iat_rva == 0:
                break
            cur_rva = ilt if ilt else iat_rva
            slot_va = img_base + iat_rva
            while True:
                to = va_to_off(img_base + cur_rva)
                if to is None:
                    break
                val = struct.unpack_from("<I", exe_bytes, to)[0]
                if val == 0:
                    break
                iat_vas.add(slot_va)
                cur_rva += 4
                slot_va += 4
            off += 20

    dly_rva = struct.unpack_from("<I", exe_bytes, opt_off + 96 + 13 * 8)[0]
    if dly_rva:
        off = va_to_off(img_base + dly_rva)
        while off is not None:
            attrs, name_ref, _, iat_ref, int_ref = struct.unpack_from("<IIIII", exe_bytes, off)
            if name_ref == 0 and int_ref == 0:
                break
            is_rva = (attrs & 1) != 0
            int_va = (img_base + int_ref) if is_rva else int_ref
            slot_va = (img_base + iat_ref) if is_rva else iat_ref
            while True:
                to = va_to_off(int_va)
                if to is None:
                    break
                val = struct.unpack_from("<I", exe_bytes, to)[0]
                if val == 0:
                    break
                iat_vas.add(slot_va)
                int_va += 4
                slot_va += 4
            off += 32

    return ep_va, iat_vas


def disassemble_all(exe_path: Path):
    res = subprocess.run(
        ["objdump", "-d", "--x86-asm-syntax=intel", str(exe_path)],
        capture_output=True, text=True, check=True,
    )
    insns = []
    direct_calls = set()
    for line in res.stdout.splitlines():
        m = re.match(r"^\s*([0-9a-fA-F]+):\s+(?:[0-9a-fA-F]{2}\s+)+([a-zA-Z0-9]+)(?:\s+(.*))?$", line)
        if not m:
            continue
        va = int(m.group(1), 16)
        mnem = m.group(2).lower()
        ops_raw = (m.group(3) or "").strip()
        if mnem in ("rep", "repe", "repz", "repne", "repnz", "lock") and ops_raw:
            sub = ops_raw.split(None, 1)
            mnem = f"{mnem}_{sub[0].lower()}"
            ops_raw = sub[1].strip() if len(sub) > 1 else ""
        ops = [o.strip() for o in ops_raw.split(",") if o.strip()]
        insns.append((va, mnem, ops))
        if mnem == "call" and ops:
            tm = re.match(r"^0x([0-9a-fA-F]+)", ops[0])
            if tm:
                direct_calls.add(int(tm.group(1), 16))
    return insns, direct_calls


def addr_expr(inner: str) -> str:
    s = inner.strip()
    s = re.sub(r"\b(eax|ebx|ecx|edx|esi|edi|ebp|esp)\b", r"ctx->\1", s)
    return f"uint32_t({s})"


def parse_mem(op: str):
    m = re.match(r"^(?:(byte|word|dword|qword|xmmword|tbyte)\s+ptr\s+)?(?:(fs|gs|cs|ds|es|ss):)?\[(.+)\]$", op.strip())
    if not m:
        return None
    size = m.group(1) or "dword"
    seg = m.group(2)
    expr = addr_expr(m.group(3))
    return size, seg, expr


def read_op(op: str, width: int = 32) -> str:
    op = op.strip()
    if op in GPR32:
        return f"ctx->{op}"
    if op in GPR16:
        return f"uint16_t(ctx->{GPR16[op]} & 0xffffu)"
    if op in GPR8_LO:
        return f"uint8_t(ctx->{GPR8_LO[op]} & 0xffu)"
    if op in GPR8_HI:
        return f"uint8_t((ctx->{GPR8_HI[op]} >> 8) & 0xffu)"
    if re.match(r"^-?0x[0-9a-fA-F]+$|^-?\d+$", op):
        return f"uint32_t({op})"
    pm = parse_mem(op)
    if pm:
        sz, seg, expr = pm
        if seg == "fs":
            return "ctx->fs_seh"
        if sz == "byte" or width == 8:
            return f"mem_r8(mem, {expr})"
        if sz == "word" or width == 16:
            return f"mem_r16(mem, {expr})"
        return f"mem_r32(mem, {expr})"
    return "0u"


def write_op(op: str, val_expr: str, width: int = 32) -> str:
    op = op.strip()
    if op in GPR32:
        return f"ctx->{op} = uint32_t({val_expr});"
    if op in GPR16:
        r = GPR16[op]
        return f"ctx->{r} = (ctx->{r} & 0xffff0000u) | (uint32_t({val_expr}) & 0xffffu);"
    if op in GPR8_LO:
        r = GPR8_LO[op]
        return f"ctx->{r} = (ctx->{r} & 0xffffff00u) | (uint32_t({val_expr}) & 0xffu);"
    if op in GPR8_HI:
        r = GPR8_HI[op]
        return f"ctx->{r} = (ctx->{r} & 0xffff00ffu) | ((uint32_t({val_expr}) & 0xffu) << 8);"
    pm = parse_mem(op)
    if pm:
        sz, seg, expr = pm
        if seg == "fs":
            return f"ctx->fs_seh = uint32_t({val_expr});"
        if sz == "byte" or width == 8:
            return f"mem_w8(mem, {expr}, uint8_t({val_expr}));"
        if sz == "word" or width == 16:
            return f"mem_w16(mem, {expr}, uint16_t({val_expr}));"
        return f"mem_w32(mem, {expr}, uint32_t({val_expr}));"
    return f"/* unhandled write {op} */"


def read_f32(op: str) -> str:
    op = op.strip()
    m = re.match(r"^xmm([0-7])$", op)
    if m:
        return f"ctx->xmm[{m.group(1)}].f32[0]"
    pm = parse_mem(op)
    if pm:
        return f"mem_rf32(mem, {pm[2]})"
    return "0.0f"


def write_f32(op: str, val: str) -> str:
    op = op.strip()
    m = re.match(r"^xmm([0-7])$", op)
    if m:
        return f"ctx->xmm[{m.group(1)}].f32[0] = ({val});"
    pm = parse_mem(op)
    if pm:
        return f"mem_wf32(mem, {pm[2]}, ({val}));"
    return f"/* unhandled f32 write {op} */"


def read_f64(op: str) -> str:
    op = op.strip()
    m = re.match(r"^xmm([0-7])$", op)
    if m:
        return f"ctx->xmm[{m.group(1)}].f64[0]"
    pm = parse_mem(op)
    if pm:
        return f"mem_rf64(mem, {pm[2]})"
    return "0.0"


def write_f64(op: str, val: str) -> str:
    op = op.strip()
    m = re.match(r"^xmm([0-7])$", op)
    if m:
        return f"ctx->xmm[{m.group(1)}].f64[0] = ({val});"
    pm = parse_mem(op)
    if pm:
        return f"mem_wf64(mem, {pm[2]}, ({val}));"
    return f"/* unhandled f64 write {op} */"


def read_xmm(op: str) -> str:
    op = op.strip()
    m = re.match(r"^xmm([0-7])$", op)
    if m:
        return f"ctx->xmm[{m.group(1)}]"
    pm = parse_mem(op)
    if pm:
        return f"mem_rxmm(mem, {pm[2]})"
    return "XmmReg{}"


def write_xmm(op: str, val: str) -> str:
    op = op.strip()
    m = re.match(r"^xmm([0-7])$", op)
    if m:
        return f"ctx->xmm[{m.group(1)}] = ({val});"
    pm = parse_mem(op)
    if pm:
        return f"mem_wxmm(mem, {pm[2]}, ({val}));"
    return f"/* unhandled xmm write {op} */"


JCC_COND = {
    "je": "ctx->zf", "jz": "ctx->zf",
    "jne": "!ctx->zf", "jnz": "!ctx->zf",
    "jb": "ctx->cf", "jc": "ctx->cf", "jnae": "ctx->cf",
    "jae": "!ctx->cf", "jnb": "!ctx->cf", "jnc": "!ctx->cf",
    "jbe": "(ctx->cf || ctx->zf)", "jna": "(ctx->cf || ctx->zf)",
    "ja": "(!ctx->cf && !ctx->zf)", "jnbe": "(!ctx->cf && !ctx->zf)",
    "jl": "(ctx->sf != ctx->of)", "jnge": "(ctx->sf != ctx->of)",
    "jge": "(ctx->sf == ctx->of)", "jnl": "(ctx->sf == ctx->of)",
    "jle": "(ctx->zf || (ctx->sf != ctx->of))", "jng": "(ctx->zf || (ctx->sf != ctx->of))",
    "jg": "(!ctx->zf && (ctx->sf == ctx->of))", "jnle": "(!ctx->zf && (ctx->sf == ctx->of))",
    "js": "ctx->sf", "jns": "!ctx->sf",
    "jo": "ctx->of", "jno": "!ctx->of",
    "jp": "ctx->zf", "jnp": "!ctx->zf",
}


def lift_function_body(fn_va: int, fn_insns, local_vas: set, known_fns: set, iat_vas: set):
    lines = [f"void sub_{fn_va:08x}(GuestCtx* ctx, uint8_t* mem, HleDispatcher* hle) {{"]
    lifted = 0
    total = len(fn_insns)

    for va, mnem, ops in fn_insns:
        lines.append(f"L_{va:08x}:;")
        if mnem in ("nop", "int3", "wait", "fwait", "cld"):
            if mnem == "cld":
                lines.append("    ctx->df = false;")
            lifted += 1
        elif mnem == "mov" and len(ops) == 2:
            w = 8 if ops[0] in GPR8_LO or ops[0] in GPR8_HI or ops[1] in GPR8_LO or ops[1] in GPR8_HI else (16 if ops[0] in GPR16 or ops[1] in GPR16 else 32)
            lines.append(f"    {write_op(ops[0], read_op(ops[1], w), w)}")
            lifted += 1
        elif mnem == "lea" and len(ops) == 2:
            pm = parse_mem(ops[1])
            if pm:
                lines.append(f"    {write_op(ops[0], pm[2])}")
                lifted += 1
        elif mnem == "movzx" and len(ops) == 2:
            pm = parse_mem(ops[1])
            w = 8 if (ops[1] in GPR8_LO or ops[1] in GPR8_HI or (pm and pm[0] == "byte")) else 16
            lines.append(f"    {write_op(ops[0], f'uint32_t({read_op(ops[1], w)})')}")
            lifted += 1
        elif mnem == "movsx" and len(ops) == 2:
            pm = parse_mem(ops[1])
            w = 8 if (ops[1] in GPR8_LO or ops[1] in GPR8_HI or (pm and pm[0] == "byte")) else 16
            cast = "int8_t" if w == 8 else "int16_t"
            lines.append(f"    {write_op(ops[0], f'uint32_t(int32_t({cast}({read_op(ops[1], w)})))')}")
            lifted += 1
        elif mnem == "push" and len(ops) == 1:
            lines.append(f"    push32(ctx, mem, {read_op(ops[0])});")
            lifted += 1
        elif mnem == "pop" and len(ops) == 1:
            lines.append(f"    {write_op(ops[0], 'pop32(ctx, mem)')}")
            lifted += 1
        elif mnem == "add" and len(ops) == 2:
            lines.append(f"    {{ uint32_t a = {read_op(ops[0])}, b = {read_op(ops[1])}, r = a + b; {write_op(ops[0], 'r')} set_flags_add32(ctx, a, b, r); }}")
            lifted += 1
        elif mnem == "sub" and len(ops) == 2:
            lines.append(f"    {{ uint32_t a = {read_op(ops[0])}, b = {read_op(ops[1])}, r = a - b; {write_op(ops[0], 'r')} set_flags_sub32(ctx, a, b, r); }}")
            lifted += 1
        elif mnem == "cmp" and len(ops) == 2:
            lines.append(f"    {{ uint32_t a = {read_op(ops[0])}, b = {read_op(ops[1])}; set_flags_sub32(ctx, a, b, a - b); }}")
            lifted += 1
        elif mnem == "test" and len(ops) == 2:
            lines.append(f"    set_flags_logic32(ctx, ({read_op(ops[0])}) & ({read_op(ops[1])}));")
            lifted += 1
        elif mnem in ("and", "or", "xor") and len(ops) == 2:
            op_c = {"and": "&", "or": "|", "xor": "^"}[mnem]
            if mnem == "xor" and ops[0] == ops[1]:
                lines.append(f"    {write_op(ops[0], '0u')} set_flags_logic32(ctx, 0u);")
            else:
                lines.append(f"    {{ uint32_t r = ({read_op(ops[0])}) {op_c} ({read_op(ops[1])}); {write_op(ops[0], 'r')} set_flags_logic32(ctx, r); }}")
            lifted += 1
        elif mnem in ("inc", "dec") and len(ops) == 1:
            delta = "+ 1u" if mnem == "inc" else "- 1u"
            lines.append(f"    {{ uint32_t r = ({read_op(ops[0])}) {delta}; {write_op(ops[0], 'r')} ctx->zf = (r == 0); ctx->sf = (r & 0x80000000u) != 0; }}")
            lifted += 1
        elif mnem == "neg" and len(ops) == 1:
            lines.append(f"    {{ uint32_t a = {read_op(ops[0])}, r = 0u - a; {write_op(ops[0], 'r')} set_flags_sub32(ctx, 0u, a, r); }}")
            lifted += 1
        elif mnem == "not" and len(ops) == 1:
            lines.append(f"    {write_op(ops[0], f'~({read_op(ops[0])})')}")
            lifted += 1
        elif mnem in ("shl", "sal", "shr", "sar") and len(ops) == 2:
            sh = f"({read_op(ops[1], 8)} & 31u)"
            if mnem in ("shl", "sal"):
                expr = f"({read_op(ops[0])}) << {sh}"
            elif mnem == "shr":
                expr = f"({read_op(ops[0])}) >> {sh}"
            else:
                expr = f"uint32_t(int32_t({read_op(ops[0])}) >> {sh})"
            lines.append(f"    {{ uint32_t r = {expr}; {write_op(ops[0], 'r')} set_flags_logic32(ctx, r); }}")
            lifted += 1
        elif mnem == "imul":
            if len(ops) == 2:
                lines.append(f"    {write_op(ops[0], f'uint32_t(int32_t({read_op(ops[0])}) * int32_t({read_op(ops[1])}))')}")
                lifted += 1
            elif len(ops) == 3:
                lines.append(f"    {write_op(ops[0], f'uint32_t(int32_t({read_op(ops[1])}) * int32_t({read_op(ops[2])}))')}")
                lifted += 1
            elif len(ops) == 1:
                lines.append(f"    {{ int64_t p = int64_t(int32_t(ctx->eax)) * int64_t(int32_t({read_op(ops[0])})); ctx->eax = uint32_t(p); ctx->edx = uint32_t(uint64_t(p) >> 32); }}")
                lifted += 1
        elif mnem == "cdq":
            lines.append("    ctx->edx = (int32_t(ctx->eax) < 0) ? 0xffffffffu : 0u;")
            lifted += 1
        elif mnem == "idiv" and len(ops) == 1:
            lines.append(f"    {{ int64_t num = (int64_t(int32_t(ctx->edx)) << 32) | ctx->eax; int32_t d = int32_t({read_op(ops[0])}); if (d != 0) {{ ctx->eax = uint32_t(num / d); ctx->edx = uint32_t(num % d); }} }}")
            lifted += 1
        elif mnem == "div" and len(ops) == 1:
            lines.append(f"    {{ uint64_t num = (uint64_t(ctx->edx) << 32) | ctx->eax; uint32_t d = {read_op(ops[0])}; if (d != 0) {{ ctx->eax = uint32_t(num / d); ctx->edx = uint32_t(num % d); }} }}")
            lifted += 1
        elif mnem == "movss" and len(ops) == 2:
            lines.append(f"    {write_f32(ops[0], read_f32(ops[1]))}")
            lifted += 1
        elif mnem == "movsd" and len(ops) == 2:
            lines.append(f"    {write_f64(ops[0], read_f64(ops[1]))}")
            lifted += 1
        elif mnem in ("addss", "subss", "mulss", "divss") and len(ops) == 2:
            op_c = {"addss": "+", "subss": "-", "mulss": "*", "divss": "/"}[mnem]
            lines.append(f"    {write_f32(ops[0], f'({read_f32(ops[0])}) {op_c} ({read_f32(ops[1])})')}")
            lifted += 1
        elif mnem in ("addsd", "subsd", "mulsd", "divsd") and len(ops) == 2:
            op_c = {"addsd": "+", "subsd": "-", "mulsd": "*", "divsd": "/"}[mnem]
            lines.append(f"    {write_f64(ops[0], f'({read_f64(ops[0])}) {op_c} ({read_f64(ops[1])})')}")
            lifted += 1
        elif mnem in ("comiss", "ucomiss") and len(ops) == 2:
            lines.append(f"    set_flags_fcom(ctx, double({read_f32(ops[0])}), double({read_f32(ops[1])}));")
            lifted += 1
        elif mnem in ("comisd", "ucomisd") and len(ops) == 2:
            lines.append(f"    set_flags_fcom(ctx, {read_f64(ops[0])}, {read_f64(ops[1])});")
            lifted += 1
        elif mnem == "cvtsi2ss" and len(ops) == 2:
            lines.append(f"    {write_f32(ops[0], f'static_cast<float>(int32_t({read_op(ops[1])}))')}")
            lifted += 1
        elif mnem == "cvtsi2sd" and len(ops) == 2:
            lines.append(f"    {write_f64(ops[0], f'static_cast<double>(int32_t({read_op(ops[1])}))')}")
            lifted += 1
        elif mnem in ("cvttss2si", "cvtss2si") and len(ops) == 2:
            lines.append(f"    {write_op(ops[0], f'uint32_t(static_cast<int32_t>({read_f32(ops[1])}))')}")
            lifted += 1
        elif mnem in ("cvttsd2si", "cvtsd2si") and len(ops) == 2:
            lines.append(f"    {write_op(ops[0], f'uint32_t(static_cast<int32_t>({read_f64(ops[1])}))')}")
            lifted += 1
        elif mnem == "cvtss2sd" and len(ops) == 2:
            lines.append(f"    {write_f64(ops[0], f'static_cast<double>({read_f32(ops[1])})')}")
            lifted += 1
        elif mnem == "cvtsd2ss" and len(ops) == 2:
            lines.append(f"    {write_f32(ops[0], f'static_cast<float>({read_f64(ops[1])})')}")
            lifted += 1
        elif mnem in ("movaps", "movups", "movdqa", "movdqu", "movapd", "movupd") and len(ops) == 2:
            lines.append(f"    {write_xmm(ops[0], read_xmm(ops[1]))}")
            lifted += 1
        elif mnem in ("pxor", "xorps", "xorpd") and len(ops) == 2 and ops[0] == ops[1]:
            lines.append(f"    {write_xmm(ops[0], 'XmmReg{}')}")
            lifted += 1
        elif mnem == "movd" and len(ops) == 2:
            if ops[0].startswith("xmm"):
                lines.append(f"    {{ XmmReg t{{}}; t.u32[0] = {read_op(ops[1])}; {write_xmm(ops[0], 't')} }}")
            else:
                lines.append(f"    {write_op(ops[0], f'({read_xmm(ops[1])}).u32[0]')}")
            lifted += 1
        elif mnem == "fld" and len(ops) == 1:
            pm = parse_mem(ops[0])
            if pm:
                expr = f"double(mem_rf32(mem, {pm[2]}))" if pm[0] == "dword" else f"mem_rf64(mem, {pm[2]})"
                lines.append(f"    ctx->fpu_push({expr});")
                lifted += 1
        elif mnem == "fild" and len(ops) == 1:
            pm = parse_mem(ops[0])
            if pm:
                lines.append(f"    ctx->fpu_push(double(int32_t(mem_r32(mem, {pm[2]}))));")
                lifted += 1
        elif mnem in ("fst", "fstp") and len(ops) == 1:
            pm = parse_mem(ops[0])
            pop_call = "ctx->fpu_pop()" if mnem == "fstp" else "ctx->fpu_st(0)"
            if pm:
                if pm[0] == "dword":
                    lines.append(f"    mem_wf32(mem, {pm[2]}, static_cast<float>({pop_call}));")
                else:
                    lines.append(f"    mem_wf64(mem, {pm[2]}, {pop_call});")
                lifted += 1
            elif ops[0].startswith("st"):
                lines.append(f"    (void){pop_call};")
                lifted += 1
        elif mnem in ("fadd", "fsub", "fmul", "fdiv") and len(ops) == 1:
            pm = parse_mem(ops[0])
            op_c = {"fadd": "+", "fsub": "-", "fmul": "*", "fdiv": "/"}[mnem]
            if pm:
                v = f"double(mem_rf32(mem, {pm[2]}))" if pm[0] == "dword" else f"mem_rf64(mem, {pm[2]})"
                lines.append(f"    ctx->fpu_st(0) = ctx->fpu_st(0) {op_c} ({v});")
                lifted += 1
        elif mnem in ("faddp", "fsubp", "fmulp", "fdivp"):
            op_c = {"faddp": "+", "fsubp": "-", "fmulp": "*", "fdivp": "/"}[mnem]
            lines.append(f"    {{ double a = ctx->fpu_pop(); ctx->fpu_st(0) = ctx->fpu_st(0) {op_c} a; }}")
            lifted += 1
        elif mnem == "fldz":
            lines.append("    ctx->fpu_push(0.0);")
            lifted += 1
        elif mnem == "fld1":
            lines.append("    ctx->fpu_push(1.0);")
            lifted += 1
        elif mnem == "fchs":
            lines.append("    ctx->fpu_st(0) = -ctx->fpu_st(0);")
            lifted += 1
        elif mnem == "fabs":
            lines.append("    ctx->fpu_st(0) = std::fabs(ctx->fpu_st(0));")
            lifted += 1
        elif mnem in ("fcom", "fcomp") and len(ops) == 1:
            pm = parse_mem(ops[0])
            if pm:
                v = f"double(mem_rf32(mem, {pm[2]}))" if pm[0] == "dword" else f"mem_rf64(mem, {pm[2]})"
                lines.append(f"    set_flags_fcom(ctx, ctx->fpu_st(0), {v});" + (" ctx->fpu_pop();" if mnem == "fcomp" else ""))
                lifted += 1
        elif mnem in ("fnstsw", "fstsw") and len(ops) == 1:
            lines.append(f"    {write_op(ops[0], 'ctx->fpu_sw', 16)}")
            lifted += 1
        elif mnem in JCC_COND and len(ops) == 1:
            tm = re.match(r"^0x([0-9a-fA-F]+)", ops[0])
            if tm:
                tva = int(tm.group(1), 16)
                if tva in local_vas:
                    lines.append(f"    if ({JCC_COND[mnem]}) goto L_{tva:08x};")
                else:
                    lines.append(f"    if ({JCC_COND[mnem]}) {{ hle->dispatch_indirect(*ctx, 0x{tva:08x}u); return; }}")
                lifted += 1
        elif mnem == "jmp" and len(ops) == 1:
            tm = re.match(r"^0x([0-9a-fA-F]+)", ops[0])
            if tm:
                tva = int(tm.group(1), 16)
                if tva in local_vas:
                    lines.append(f"    goto L_{tva:08x};")
                elif tva in known_fns:
                    lines.append(f"    sub_{tva:08x}(ctx, mem, hle); return;")
                else:
                    lines.append(f"    hle->dispatch_indirect(*ctx, 0x{tva:08x}u); return;")
                lifted += 1
            else:
                lines.append(f"    hle->dispatch_indirect(*ctx, {read_op(ops[0])}); return;")
                lifted += 1
        elif mnem == "call" and len(ops) == 1:
            tm = re.match(r"^0x([0-9a-fA-F]+)", ops[0])
            if tm:
                tva = int(tm.group(1), 16)
                if tva in known_fns:
                    lines.append(f"    push32(ctx, mem, 0x{va:08x}u); sub_{tva:08x}(ctx, mem, hle);")
                else:
                    lines.append(f"    push32(ctx, mem, 0x{va:08x}u); hle->dispatch_indirect(*ctx, 0x{tva:08x}u);")
                lifted += 1
            else:
                pm = parse_mem(ops[0])
                if pm and re.match(r"^uint32_t\(0x[0-9a-fA-F]+\)$", pm[2]):
                    slot_va = int(pm[2][9:-1], 16)
                    if slot_va in iat_vas:
                        lines.append(f"    push32(ctx, mem, 0x{va:08x}u); hle->dispatch_import(*ctx, 0x{slot_va:08x}u);")
                    else:
                        lines.append(f"    push32(ctx, mem, 0x{va:08x}u); hle->dispatch_indirect(*ctx, mem_r32(mem, 0x{slot_va:08x}u));")
                else:
                    lines.append(f"    push32(ctx, mem, 0x{va:08x}u); hle->dispatch_indirect(*ctx, {read_op(ops[0])});")
                lifted += 1
        elif mnem == "ret":
            imm = int(ops[0], 16) if ops and ops[0].startswith("0x") else (int(ops[0]) if ops and ops[0].isdigit() else 0)
            lines.append(f"    (void)pop32(ctx, mem); ctx->esp += {imm}u; return;")
            lifted += 1
        elif mnem == "rep_movsd":
            lines.append("    while (ctx->ecx) { mem_w32(mem, ctx->edi, mem_r32(mem, ctx->esi)); ctx->esi += 4; ctx->edi += 4; --ctx->ecx; }")
            lifted += 1
        elif mnem == "rep_movsb":
            lines.append("    while (ctx->ecx) { mem_w8(mem, ctx->edi, mem_r8(mem, ctx->esi)); ctx->esi += 1; ctx->edi += 1; --ctx->ecx; }")
            lifted += 1
        elif mnem == "rep_stosd":
            lines.append("    while (ctx->ecx) { mem_w32(mem, ctx->edi, ctx->eax); ctx->edi += 4; --ctx->ecx; }")
            lifted += 1
        elif mnem == "rep_stosb":
            lines.append("    while (ctx->ecx) { mem_w8(mem, ctx->edi, uint8_t(ctx->eax)); ctx->edi += 1; --ctx->ecx; }")
            lifted += 1
        else:
            lines.append(f"    // UNLIFTED: {mnem} {', '.join(ops)}")

    lines.append("}")
    return "\n".join(lines) + "\n", lifted, total


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("exe", type=Path)
    ap.add_argument("out_dir", type=Path)
    ap.add_argument("--limit", type=int, default=0, help="Limit emitted functions (0 = all)")
    ap.add_argument("--chunk-size", type=int, default=200)
    args = ap.parse_args()

    exe_bytes = args.exe.read_bytes()
    ep_va, iat_vas = parse_pe_imports_and_ep(exe_bytes)
    insns, direct_calls = disassemble_all(args.exe)

    va_to_idx = {va: i for i, (va, _, _) in enumerate(insns)}
    fn_starts = sorted(v for v in (direct_calls | {ep_va}) if v in va_to_idx)
    if args.limit > 0:
        fn_starts = fn_starts[:args.limit]
    known_fns = set(fn_starts)

    args.out_dir.mkdir(parents=True, exist_ok=True)
    header_decls = [
        "#pragma once",
        '#include "runtime/guest_cpu.hpp"',
        "namespace zweinx::recomp {",
        "using namespace zweinx::runtime;",
        "void register_all_functions(HleDispatcher& hle);",
    ]
    for fva in fn_starts:
        header_decls.append(f"void sub_{fva:08x}(GuestCtx* ctx, uint8_t* mem, HleDispatcher* hle);")
    header_decls.append("} // namespace zweinx::recomp")
    (args.out_dir / "recomp_funcs.hpp").write_text("\n".join(header_decls) + "\n", encoding="utf-8")

    total_lifted = 0
    total_insns = 0
    chunk_files = []

    for ci in range(0, len(fn_starts), args.chunk_size):
        batch = fn_starts[ci:ci + args.chunk_size]
        body = [
            '#include "recomp_funcs.hpp"',
            "namespace zweinx::recomp {",
            "using namespace zweinx::runtime;",
        ]
        for bi, fva in enumerate(batch):
            start_i = va_to_idx[fva]
            global_i = ci + bi
            if global_i + 1 < len(fn_starts):
                end_i = va_to_idx[fn_starts[global_i + 1]]
            else:
                end_i = len(insns)
            end_i = min(end_i, start_i + 4096)
            fn_slice = insns[start_i:end_i]
            local_vas = {v for v, _, _ in fn_slice}
            code, lft, tot = lift_function_body(fva, fn_slice, local_vas, known_fns, iat_vas)
            body.append(code)
            total_lifted += lft
            total_insns += tot
        body.append("} // namespace zweinx::recomp")
        cname = f"recomp_chunk_{ci // args.chunk_size:02d}.cpp"
        (args.out_dir / cname).write_text("\n".join(body) + "\n", encoding="utf-8")
        chunk_files.append(cname)

    reg_lines = [
        '#include "recomp_funcs.hpp"',
        "namespace zweinx::recomp {",
        "void register_all_functions(HleDispatcher& hle) {",
    ]
    for fva in fn_starts:
        reg_lines.append(f"    hle.register_function(0x{fva:08x}u, &sub_{fva:08x});")
    reg_lines.append("}")
    reg_lines.append("} // namespace zweinx::recomp")
    (args.out_dir / "recomp_register.cpp").write_text("\n".join(reg_lines) + "\n", encoding="utf-8")

    stats = {
        "entry_point_va": hex(ep_va),
        "iat_slots": len(iat_vas),
        "functions_emitted": len(fn_starts),
        "chunks": len(chunk_files),
        "instructions_lifted": total_lifted,
        "instructions_total": total_insns,
        "coverage_pct": round(100.0 * total_lifted / max(1, total_insns), 2),
    }
    (args.out_dir / "recomp_stats.json").write_text(json.dumps(stats, indent=2), encoding="utf-8")
    print(json.dumps(stats))


if __name__ == "__main__":
    main()
