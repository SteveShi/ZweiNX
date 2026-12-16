#!/usr/bin/env python3
"""Prototype x86-32 (GPR + SSE2 scalar float) static lifter targeting ZWEI2PDX9.exe.
Disassembles a single PE32 function via host objdump and emits portable C20 code
operating on GuestCtx + GuestArena 32-bit linear memory."""

import re
import subprocess
import sys
from pathlib import Path

GPR32 = {"eax", "ebx", "ecx", "edx", "esi", "edi", "ebp", "esp"}


def disassemble_range(exe_path: Path, start_va: int, end_va: int):
    cmd = [
        "objdump", "-d", "--x86-asm-syntax=intel",
        f"--start-address={hex(start_va)}",
        f"--stop-address={hex(end_va)}",
        str(exe_path),
    ]
    res = subprocess.run(cmd, capture_output=True, text=True, check=True)
    insns = []
    for line in res.stdout.splitlines():
        m = re.match(r"^\s*([0-9a-fA-F]+):\s+(?:[0-9a-fA-F]{2}\s+)+([a-zA-Z0-9]+)(?:\s+(.*))?$", line)
        if m:
            va = int(m.group(1), 16)
            mnem = m.group(2).lower()
            ops = [o.strip() for o in (m.group(3) or "").split(",") if o.strip()]
            insns.append((va, mnem, ops))
    return insns


def operand_expr(op: str, is_float: bool = False) -> str:
    op = op.strip()
    if op in GPR32:
        return f"ctx->{op}"
    m = re.match(r"^xmm([0-7])$", op)
    if m:
        return f"ctx->xmm[{m.group(1)}]"
    if re.match(r"^-?0x[0-9a-fA-F]+$|^-?\d+$", op):
        return f"uint32_t({op})"
    m = re.match(r"^(?:dword|byte|word|qword|xmmword)\s+ptr\s+\[(.+)\]$", op)
    if m:
        inner = m.group(1).strip()
        addr = re.sub(r"\b(eax|ebx|ecx|edx|esi|edi|ebp|esp)\b", r"ctx->\1", inner)
        if is_float:
            return f"mem_f32(mem, ({addr}))"
        return f"mem_u32(mem, ({addr}))"
    return f"/* unhandled: {op} */ 0"


def lift_function(name: str, insns):
    out = [
        "#include <cstdint>",
        "#include <cstring>",
        "",
        "struct GuestCtx {",
        "    uint32_t eax, ebx, ecx, edx, esi, edi, ebp, esp;",
        "    float xmm[8];",
        "    bool zf, sf, cf;",
        "};",
        "",
        "static inline uint32_t& mem_u32(uint8_t* mem, uint32_t va) {",
        "    return *reinterpret_cast<uint32_t*>(mem + (va - 0x00400000u));",
        "}",
        "static inline float& mem_f32(uint8_t* mem, uint32_t va) {",
        "    return *reinterpret_cast<float*>(mem + (va - 0x00400000u));",
        "}",
        "",
        f"void {name}(GuestCtx* ctx, uint8_t* mem) {{",
    ]
    lifted = 0
    for va, mnem, ops in insns:
        out.append(f"L_{va:08x}:")
        if mnem == "mov" and len(ops) == 2:
            out.append(f"    {operand_expr(ops[0])} = {operand_expr(ops[1])};")
            lifted += 1
        elif mnem == "movss" and len(ops) == 2:
            out.append(f"    {operand_expr(ops[0], True)} = {operand_expr(ops[1], True)};")
            lifted += 1
        elif mnem == "addss" and len(ops) == 2:
            out.append(f"    {operand_expr(ops[0], True)} += {operand_expr(ops[1], True)};")
            lifted += 1
        elif mnem == "subss" and len(ops) == 2:
            out.append(f"    {operand_expr(ops[0], True)} -= {operand_expr(ops[1], True)};")
            lifted += 1
        elif mnem == "mulss" and len(ops) == 2:
            out.append(f"    {operand_expr(ops[0], True)} *= {operand_expr(ops[1], True)};")
            lifted += 1
        elif mnem == "divss" and len(ops) == 2:
            out.append(f"    {operand_expr(ops[0], True)} /= {operand_expr(ops[1], True)};")
            lifted += 1
        elif mnem == "cvtsi2ss" and len(ops) == 2:
            out.append(f"    {operand_expr(ops[0], True)} = static_cast<float>(static_cast<int32_t>({operand_expr(ops[1])}));")
            lifted += 1
        elif mnem == "add" and len(ops) == 2:
            out.append(f"    {operand_expr(ops[0])} += {operand_expr(ops[1])};")
            lifted += 1
        elif mnem == "sub" and len(ops) == 2:
            out.append(f"    {operand_expr(ops[0])} -= {operand_expr(ops[1])};")
            lifted += 1
        elif mnem == "xor" and len(ops) == 2:
            out.append(f"    {operand_expr(ops[0])} ^= {operand_expr(ops[1])};")
            lifted += 1
        elif mnem == "push" and len(ops) == 1:
            out.append(f"    ctx->esp -= 4; mem_u32(mem, ctx->esp) = {operand_expr(ops[0])};")
            lifted += 1
        elif mnem == "pop" and len(ops) == 1:
            out.append(f"    {operand_expr(ops[0])} = mem_u32(mem, ctx->esp); ctx->esp += 4;")
            lifted += 1
        elif mnem == "ret":
            out.append("    return;")
            lifted += 1
        else:
            out.append(f"    // TODO({mnem} {', '.join(ops)});")
    out.append("}")
    return "\n".join(out) + "\n", lifted, len(insns)


def main():
    if len(sys.argv) < 5:
        print(f"Usage: {sys.argv[0]} <ZWEI2PDX9.exe> <start_va_hex> <end_va_hex> <out.cpp>")
        sys.exit(1)
    exe_path = Path(sys.argv[1])
    start_va = int(sys.argv[2], 16)
    end_va = int(sys.argv[3], 16)
    out_cpp = Path(sys.argv[4])
    insns = disassemble_range(exe_path, start_va, end_va)
    code, lifted, total = lift_function(f"sub_{start_va:08x}", insns)
    out_cpp.parent.mkdir(parents=True, exist_ok=True)
    out_cpp.write_text(code, encoding="utf-8")
    print(f"Lifted {lifted}/{total} instructions from {hex(start_va)}..{hex(end_va)} -> {out_cpp}")


if __name__ == "__main__":
    main()
