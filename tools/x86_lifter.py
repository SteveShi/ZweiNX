#!/usr/bin/env python3
"""Full-binary x86-32 (GPR + SSE2 + x87 + AVX) static recompiler for ZWEI2PDX9.exe.
Discovers function entries from PE entry point, direct calls, tail jumps, and
.rdata/.text vtable/callback code pointers; resolves intra-function switch jump
tables; lifts functions into modular C++20 translation units."""

import argparse
import json
import re
import struct
import subprocess
from pathlib import Path

GPR32 = {"eax", "ebx", "ecx", "edx", "esi", "edi", "ebp", "esp"}
GPR16 = {"ax": "eax", "bx": "ebx", "cx": "ecx", "dx": "edx", "si": "esi", "di": "edi", "bp": "ebp", "sp": "esp"}
GPR8_LO = {"al": "eax", "bl": "ebx", "cl": "ecx", "dl": "edx"}
GPR8_HI = {"ah": "eax", "bh": "ebx", "ch": "ecx", "dh": "edx"}


def parse_pe(exe_bytes: bytes):
    pe_off = struct.unpack_from("<I", exe_bytes, 0x3C)[0]
    num_sec = struct.unpack_from("<H", exe_bytes, pe_off + 6)[0]
    opt_sz = struct.unpack_from("<H", exe_bytes, pe_off + 20)[0]
    opt_off = pe_off + 24
    img_base = struct.unpack_from("<I", exe_bytes, opt_off + 28)[0]
    ep_va = struct.unpack_from("<I", exe_bytes, opt_off + 16)[0] + img_base

    secs = []
    sec_off = opt_off + opt_sz
    for i in range(num_sec):
        name, vsz, vaddr, rsz, rptr, _, _, _, _, chars = struct.unpack_from("<8sIIIIIIHHI", exe_bytes, sec_off + i * 40)
        secs.append({
            "name": name.rstrip(b"\x00").decode("ascii", "ignore"),
            "va": img_base + vaddr,
            "vsz": vsz,
            "rptr": rptr,
            "rsz": rsz,
            "exec": (chars & 0x20000000) != 0,
        })

    def va_to_off(va: int):
        for s in secs:
            if s["va"] <= va < s["va"] + s["rsz"]:
                return s["rptr"] + (va - s["va"])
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

    return ep_va, iat_vas, secs, va_to_off


def find_objdump_cmd():
    import shutil
    if shutil.which("llvm-objdump"):
        return ["llvm-objdump", "-d", "--x86-asm-syntax=intel"]
    probe = subprocess.run(["objdump", "--help"], capture_output=True, text=True)
    if "--x86-asm-syntax" in (probe.stdout + probe.stderr):
        return ["objdump", "-d", "--x86-asm-syntax=intel"]
    return ["objdump", "-d", "-M", "intel"]


def parse_objdump_lines(text: str):
    out = []
    for line in text.splitlines():
        m = re.match(r"^\s*([0-9a-fA-F]+):\s+(?:[0-9a-fA-F]{2}\s+)+([a-zA-Z0-9]+)(?:\s+(.*))?$", line)
        if not m:
            continue
        va = int(m.group(1), 16)
        mnem = m.group(2).lower()
        ops_raw = (m.group(3) or "").split("#", 1)[0]
        ops_raw = re.sub(r"\s*<[^>]*>", "", ops_raw).strip()
        if mnem in ("rep", "repe", "repz", "repne", "repnz", "lock") and ops_raw:
            sub = ops_raw.split(None, 1)
            mnem = f"{mnem}_{sub[0].lower()}"
            ops_raw = sub[1].strip() if len(sub) > 1 else ""
        ops = [o.strip().lower() for o in ops_raw.split(",") if o.strip()]
        out.append((va, mnem, ops))
    return out


def disassemble_all(exe_path: Path, exec_ranges, secs, exe_bytes: bytes, va_to_off):
    objdump_cmd = find_objdump_cmd()
    res = subprocess.run(
        objdump_cmd + [str(exe_path)],
        capture_output=True, text=True, check=True,
    )
    insns = parse_objdump_lines(res.stdout)
    va_map = {va: item for va, item in ((x[0], x) for x in insns)}

    direct_calls = set()
    direct_jmps = set()
    imm_refs = set()
    jt_targets = set()

    def in_exec(va: int) -> bool:
        return any(lo <= va < hi for lo, hi in exec_ranges)

    def scan_refs(items):
        for va, mnem, ops in items:
            if mnem == "call" and ops:
                tm = re.match(r"^0x([0-9a-fA-F]+)$", ops[0])
                if tm:
                    direct_calls.add(int(tm.group(1), 16))
            elif mnem == "jmp" and ops:
                tm = re.match(r"^0x([0-9a-fA-F]+)$", ops[0])
                if tm:
                    direct_jmps.add(int(tm.group(1), 16))
                else:
                    pm = parse_mem(ops[0])
                    if pm:
                        m = re.search(r"0x([0-9a-fA-F]{5,8})", pm[3])
                        if m:
                            off = va_to_off(int(m.group(1), 16))
                            if off is not None:
                                # Check negative offsets (-4..-1) used by MSVC memcpy/memmove tables.
                                for k in range(-4, 0):
                                    pos = off + k * 4
                                    if 0 <= pos and pos + 4 <= len(exe_bytes):
                                        t = struct.unpack_from("<I", exe_bytes, pos)[0]
                                        if in_exec(t) and abs(t - va) < 0x20000:
                                            jt_targets.add(t)
                                misses = 0
                                for k in range(256):
                                    pos = off + k * 4
                                    if pos + 4 > len(exe_bytes):
                                        break
                                    t = struct.unpack_from("<I", exe_bytes, pos)[0]
                                    if in_exec(t) and abs(t - va) < 0x40000:
                                        jt_targets.add(t)
                                        misses = 0
                                    else:
                                        misses += 1
                                        if (k >= 32 and misses >= 16) or misses >= 32:
                                            break
            elif mnem in ("push", "mov") and ops:
                tm = re.match(r"^0x([0-9a-fA-F]+)$", ops[-1])
                if tm:
                    imm_refs.add(int(tm.group(1), 16))

    scan_refs(insns)

    # Also detect non-exec data pointers & imm_refs (vtables/callbacks) swallowed by inline jump tables.
    data_ptr_cands = set()
    def maybe_add_cand(v: int):
        if v not in va_map and in_exec(v):
            fo = va_to_off(v)
            if fo is not None and fo + 4 <= len(exe_bytes):
                b0, b1, b2 = exe_bytes[fo], exe_bytes[fo + 1], exe_bytes[fo + 2]
                if (b0 == 0x55 and b1 == 0x8B and b2 == 0xEC) or \
                   (b0 == 0x8B and b1 == 0xFF and b2 == 0x55) or \
                   (b0 == 0x83 and b1 == 0xEC) or (b0 == 0x81 and b1 == 0xEC):
                    data_ptr_cands.add(v)
    for v in imm_refs:
        maybe_add_cand(v)
    for s in secs:
        if not s["exec"] and s["rsz"] >= 4:
            off = s["rptr"]
            end = off + s["rsz"] - 3
            for pos in range(off, end, 4):
                maybe_add_cand(struct.unpack_from("<I", exe_bytes, pos)[0])

    # Resync linear-sweep objdump at any call/jump/jump-table/vtable target swallowed by inline jump tables or NOPs.
    desynced = sorted(v for v in (direct_calls | direct_jmps | jt_targets | data_ptr_cands) if v not in va_map and in_exec(v))
    for target_va in desynced:
        r2 = subprocess.run(
            objdump_cmd + [
             f"--start-address=0x{target_va:x}", f"--stop-address=0x{target_va + 0x200:x}",
             str(exe_path)],
            capture_output=True, text=True, check=True,
        )
        extra = parse_objdump_lines(r2.stdout)
        if not extra:
            continue
        merged = []
        stop_va = extra[-1][0] + 1
        for item in extra:
            if item[0] in va_map and item[0] > target_va:
                stop_va = item[0]
                break
            merged.append(item)
        # Purge stale desynced instructions in [target_va, stop_va) before inserting resynced ones.
        for old_va in [k for k in va_map if target_va <= k < stop_va]:
            del va_map[old_va]
        for item in merged:
            va_map[item[0]] = item
        scan_refs(merged)

    insns = [va_map[va] for va in sorted(va_map.keys())]
    return insns, direct_calls, direct_jmps, imm_refs, data_ptr_cands


def is_padding_insn(insn) -> bool:
    _, mnem, ops = insn
    if mnem in ("int3", "nop", "ret", "rep_ret", "jmp"):
        return True
    if mnem == "lea" and len(ops) == 2 and "eiz" in ops[1]:
        return True
    return False


def looks_like_prologue(insns, idx: int) -> bool:
    va, mnem, ops = insns[idx]
    # Reject MSVC SEH __except handler funclets (`mov esp, [ebp - 0x18]`).
    if mnem == "mov" and len(ops) == 2 and ops[0] == "esp" and "ebp" in ops[1]:
        return False
    if mnem == "mov" and ops == ["edi", "edi"]:
        return True
    if mnem == "push" and ops == ["ebp"] and idx + 1 < len(insns):
        _, m2, o2 = insns[idx + 1]
        if m2 == "mov" and o2 == ["ebp", "esp"]:
            return True
    if idx > 0 and is_padding_insn(insns[idx - 1]):
        if mnem in ("push", "sub", "mov", "lea", "xor", "jmp", "call", "cmp", "test", "fld", "movss", "movsd"):
            return True
    if mnem == "sub" and len(ops) == 2 and ops[0] == "esp":
        return True
    if mnem == "push" and ops == ["-0x1"]:
        return True
    return False


def discover_functions(exe_bytes: bytes, secs, ep_va: int, insns, direct_calls: set, direct_jmps: set, imm_refs: set, data_ptr_cands: set):
    va_to_idx = {va: i for i, (va, _, _) in enumerate(insns)}
    exec_ranges = [(s["va"], s["va"] + s["vsz"]) for s in secs if s["exec"]]

    def in_exec(va: int) -> bool:
        return any(lo <= va < hi for lo, hi in exec_ranges)

    # Authoritative function entries (EP + direct call targets).
    call_fns = {v for v in (direct_calls | {ep_va}) if v in va_to_idx and in_exec(v)}
    extra_fns = {v for v in data_ptr_cands if v in va_to_idx and in_exec(v)}

    # Add tail-call jump targets that land on function boundaries / prologues (or far jumps > 4KB).
    for i, (va, mnem, ops) in enumerate(insns):
        if mnem == "jmp" and len(ops) == 1:
            tm = re.match(r"^0x([0-9a-fA-F]+)$", ops[0])
            if tm:
                tva = int(tm.group(1), 16)
                if tva in va_to_idx and in_exec(tva):
                    tidx = va_to_idx[tva]
                    if abs(tva - va) > 0x4000 or (tidx > 0 and is_padding_insn(insns[tidx - 1]) and looks_like_prologue(insns, tidx)):
                        extra_fns.add(tva)

    # Add immediate code references (callbacks, WndProc, atexit).
    for v in imm_refs:
        if v in va_to_idx and in_exec(v) and looks_like_prologue(insns, va_to_idx[v]):
            idx = va_to_idx[v]
            if idx == 0 or is_padding_insn(insns[idx - 1]):
                extra_fns.add(v)

    # Scan all non-executable data sections for 32-bit vtable / function pointer / CRT _initterm entries.
    for s in secs:
        if not s["exec"] and s["rsz"] >= 4:
            off = s["rptr"]
            end = off + s["rsz"] - 3
            for pos in range(off, end, 4):
                v = struct.unpack_from("<I", exe_bytes, pos)[0]
                if v in va_to_idx and in_exec(v) and looks_like_prologue(insns, va_to_idx[v]):
                    idx = va_to_idx[v]
                    if idx == 0 or is_padding_insn(insns[idx - 1]):
                        extra_fns.add(v)

    # Also detect MSVC hotpatch prologues (`mov edi, edi`) after padding/ret/jmp.
    for idx, (va, mnem, ops) in enumerate(insns):
        if mnem == "mov" and ops == ["edi", "edi"] and in_exec(va):
            if idx == 0 or is_padding_insn(insns[idx - 1]):
                extra_fns.add(va)

    # Remove any speculative extra_fn that is jumped OVER by a local branch inside a preceding function.
    all_fns = sorted(call_fns | extra_fns)
    spurious = set()
    for fi, fva in enumerate(all_fns):
        start_i = va_to_idx[fva]
        end_i = va_to_idx[all_fns[fi + 1]] if fi + 1 < len(all_fns) else len(insns)
        for j in range(start_i, min(end_i, start_i + 16384)):
            iva, m, o = insns[j]
            if (m == "jmp" or m in JCC_COND) and len(o) == 1:
                tm = re.match(r"^0x([0-9a-fA-F]+)$", o[0])
                if tm:
                    tva = int(tm.group(1), 16)
                    if iva < tva < fva + 0x4000:
                        k = fi + 1
                        while k < len(all_fns) and all_fns[k] <= tva:
                            if all_fns[k] not in call_fns:
                                spurious.add(all_fns[k])
                            k += 1

    fn_starts = [v for v in all_fns if v not in spurious]
    return fn_starts, va_to_idx


def addr_expr(inner: str) -> str:
    s = inner.strip()
    s = re.sub(r"\beiz\b", "0u", s)
    s = re.sub(r"\b(eax|ebx|ecx|edx|esi|edi|ebp|esp)\b", r"ctx->\1", s)
    return f"uint32_t({s})"


def parse_mem(op: str):
    m = re.match(r"^(?:(byte|word|dword|qword|xmmword|tbyte)\s+ptr\s+)?(?:(fs|gs|cs|ds|es|ss):)?\[(.+)\]$", op.strip())
    if not m:
        return None
    size = m.group(1) or "dword"
    seg = m.group(2)
    expr = addr_expr(m.group(3))
    return size, seg, expr, m.group(3).strip()


def op_width(op: str):
    op = op.strip()
    if op in GPR8_LO or op in GPR8_HI:
        return 8
    if op in GPR16:
        return 16
    if op in GPR32:
        return 32
    pm = parse_mem(op)
    if pm:
        return {"byte": 8, "word": 16, "dword": 32, "qword": 64, "xmmword": 128}.get(pm[0], 32)
    return None


def infer_width(ops) -> int:
    for o in ops:
        w = op_width(o)
        if w in (8, 16, 32):
            return w
    return 32


def u_type(w: int) -> str:
    return {8: "uint8_t", 16: "uint16_t", 32: "uint32_t"}[w]


def s_type(w: int) -> str:
    return {8: "int8_t", 16: "int16_t", 32: "int32_t"}[w]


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
        return f"{u_type(width)}({op})"
    pm = parse_mem(op)
    if pm:
        sz, seg, expr, _ = pm
        if seg == "fs":
            return f"mem_r32(mem, ctx->fs_base + ({expr}))"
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
        sz, seg, expr, _ = pm
        if seg == "fs":
            return f"mem_w32(mem, ctx->fs_base + ({expr}), uint32_t({val_expr}));"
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


def parse_st_idx(op: str):
    op = op.strip()
    if op == "st":
        return 0
    m = re.match(r"^st\(([0-7])\)$", op)
    return int(m.group(1)) if m else None


def parse_imm(op: str, default: int = 0) -> int:
    s = op.strip()
    try:
        return int(s, 0)
    except ValueError:
        return default


CC_EXPR = {
    "e": "ctx->zf", "z": "ctx->zf",
    "ne": "!ctx->zf", "nz": "!ctx->zf",
    "b": "ctx->cf", "c": "ctx->cf", "nae": "ctx->cf",
    "ae": "!ctx->cf", "nb": "!ctx->cf", "nc": "!ctx->cf",
    "be": "ctx->cf || ctx->zf", "na": "ctx->cf || ctx->zf",
    "a": "!ctx->cf && !ctx->zf", "nbe": "!ctx->cf && !ctx->zf",
    "l": "ctx->sf != ctx->of", "nge": "ctx->sf != ctx->of",
    "ge": "ctx->sf == ctx->of", "nl": "ctx->sf == ctx->of",
    "le": "ctx->zf || (ctx->sf != ctx->of)", "ng": "ctx->zf || (ctx->sf != ctx->of)",
    "g": "!ctx->zf && (ctx->sf == ctx->of)", "nle": "!ctx->zf && (ctx->sf == ctx->of)",
    "s": "ctx->sf", "ns": "!ctx->sf",
    "o": "ctx->of", "no": "!ctx->of",
    "p": "ctx->pf", "pe": "ctx->pf",
    "np": "!ctx->pf", "po": "!ctx->pf",
}

JCC_COND = {f"j{k}": v for k, v in CC_EXPR.items()}
SETCC_COND = {f"set{k}": v for k, v in CC_EXPR.items()}
CMOVCC_COND = {f"cmov{k}": v for k, v in CC_EXPR.items()}

SSE_CMP_PRED = {
    "eq": "a == b",
    "lt": "a < b",
    "le": "a <= b",
    "unord": "std::isnan(a) || std::isnan(b)",
    "neq": "a != b",
    "nlt": "!(a < b)",
    "nle": "!(a <= b)",
    "ord": "!std::isnan(a) && !std::isnan(b)",
}


def resolve_jump_table(raw_inner: str, valid_vas: set, exe_bytes: bytes, va_to_off, fn_va: int):
    m = re.search(r"0x([0-9a-fA-F]{5,8})", raw_inner)
    if not m:
        return []
    base_va = int(m.group(1), 16)
    off = va_to_off(base_va)
    if off is None:
        return []
    targets = []
    seen = set()
    for k in range(-4, 0):
        pos = off + k * 4
        if 0 <= pos and pos + 4 <= len(exe_bytes):
            t = struct.unpack_from("<I", exe_bytes, pos)[0]
            if t in valid_vas and fn_va <= t < fn_va + 0x40000 and t not in seen:
                seen.add(t)
                targets.append(t)
    misses = 0
    for i in range(256):
        pos = off + i * 4
        if pos + 4 > len(exe_bytes):
            break
        t = struct.unpack_from("<I", exe_bytes, pos)[0]
        if t in valid_vas and fn_va <= t < fn_va + 0x40000:
            if t not in seen:
                seen.add(t)
                targets.append(t)
            misses = 0
        else:
            misses += 1
            if targets and ((i >= 32 and misses >= 16) or misses >= 32):
                break
    return targets


def collect_function_insns(fva: int, insns, va_to_idx: dict, known_fns: set, exe_bytes: bytes, va_to_off):
    start_i = va_to_idx[fva]
    visited = set()
    work = [start_i]
    max_insns = 32768
    all_vas = va_to_idx.keys()

    while work and len(visited) < max_insns:
        i = work.pop()
        if i < 0 or i >= len(insns) or i in visited:
            continue
        visited.add(i)
        va, mnem, ops = insns[i]

        if mnem in JCC_COND and len(ops) == 1:
            tm = re.match(r"^0x([0-9a-fA-F]+)$", ops[0])
            if tm:
                tva = int(tm.group(1), 16)
                if tva in va_to_idx and tva not in known_fns and abs(tva - fva) < 0x40000:
                    work.append(va_to_idx[tva])
            if i + 1 < len(insns) and insns[i + 1][0] not in known_fns:
                work.append(i + 1)
        elif mnem == "jmp" and len(ops) == 1:
            tm = re.match(r"^0x([0-9a-fA-F]+)$", ops[0])
            if tm:
                tva = int(tm.group(1), 16)
                if tva in va_to_idx and tva not in known_fns and abs(tva - fva) < 0x40000:
                    work.append(va_to_idx[tva])
            else:
                pm = parse_mem(ops[0])
                if pm:
                    for jt in resolve_jump_table(pm[3], all_vas, exe_bytes, va_to_off, fva):
                        if jt in va_to_idx:
                            work.append(va_to_idx[jt])
        elif mnem in ("ret", "rep_ret", "repz_ret", "repe_ret", "ud2", "int3"):
            pass
        else:
            if i + 1 < len(insns) and insns[i + 1][0] not in known_fns:
                work.append(i + 1)

    ordered = sorted(visited)
    return ordered, [insns[i] for i in ordered]


def emit_xmm_binop_f32(dst: str, a_op: str, b_op: str, op_c: str) -> str:
    return (
        f"{{ XmmReg a = {read_xmm(a_op)}, b = {read_xmm(b_op)}, r{{}}; "
        f"for (int i = 0; i < 4; ++i) r.f32[i] = a.f32[i] {op_c} b.f32[i]; {write_xmm(dst, 'r')} }}"
    )


def emit_xmm_binop_f64(dst: str, a_op: str, b_op: str, op_c: str) -> str:
    return (
        f"{{ XmmReg a = {read_xmm(a_op)}, b = {read_xmm(b_op)}, r{{}}; "
        f"for (int i = 0; i < 2; ++i) r.f64[i] = a.f64[i] {op_c} b.f64[i]; {write_xmm(dst, 'r')} }}"
    )


def emit_xmm_bitwise(dst: str, a_op: str, b_op: str, kind: str) -> str:
    expr = {
        "and": "a.u64[i] & b.u64[i]",
        "andn": "(~a.u64[i]) & b.u64[i]",
        "or": "a.u64[i] | b.u64[i]",
        "xor": "a.u64[i] ^ b.u64[i]",
    }[kind]
    return (
        f"{{ XmmReg a = {read_xmm(a_op)}, b = {read_xmm(b_op)}, r{{}}; "
        f"for (int i = 0; i < 2; ++i) r.u64[i] = {expr}; {write_xmm(dst, 'r')} }}"
    )


FAST_HLE_FNS = {
    0x0042d990,  # Vec4 array zero memset
    0x0042da40,  # sinf -> FPU st0 wrapper
    0x0042da60,  # cosf -> FPU st0 wrapper
    0x004763d0,  # no-op destructor
    0x00477610,  # Vec4 zero init
    0x004779a0,  # Vec4 copy
    0x004779c0,  # Mat4 translation extract
    0x00477a20,  # Vec4 set from 4 floats
    0x00477a80,  # Vec3TransformCoord cdecl wrapper
    0x00477a8c,  # Vec3TransformCoord
    0x0046ff60,  # Vec4 scalar fill
    0x0046ff80,  # Triangle cross product (b-a) x (c-a)
    0x0046fde0,  # Vec4 + Vec4
    0x0046fe30,  # Vec4 - Vec4
    0x0046fe80,  # Vec4 * Vec4
    0x004704e0,  # Mat4 partial zero init
    0x00470c70,  # Vec3 normalize (thiscall)
    0x00471600,  # PlaneFromPoints
    0x004716e0,  # Plane point distance abs/norm
    0x004757e0,  # Vec3 * scalar
    0x00470dd0,  # Vec3 distSq
    0x00470e20,  # Vec3 lenSq
    0x00474fb0,  # Vec3 normalize cdecl wrapper
    0x00474fb8,  # Vec3 normalize
    0x00475900,  # Mat4 transpose
    0x00476c00,  # Mat4 * Mat4
    0x0055c390,  # CRT SSE2 powf
    0x0055cac0,  # CRT SSE2 sincos (f64)
    0x0055ccb0,  # CRT SSE2 sincosf (f32)
    0x0055ce80,  # CRT SSE2 sinf
    0x0055d040,  # CRT SSE2 cosf
    0x0055d200,  # CRT SSE2 tanf
    0x0055d4c0,  # CRT SSE2 acosf
    0x0055d6f0,  # CRT SSE2 atanf
    0x0055d910,  # CRT SSE2 cos (f64)
    0x0055dae0,  # CRT SSE2 sin (f64)
    0x00562ef0,  # CRT memcpy/memmove (alt)
    0x005771e0,  # CRT memset
    0x00577960,  # CRT memcpy/memmove
}

FULL_FLAG_KILL_MNEMS = {"add", "sub", "cmp", "and", "or", "xor", "test", "neg"}
PARTIAL_FLAG_WRITE_MNEMS = {"inc", "dec", "shl", "sal", "shr", "sar"}
FLAG_SAFE_PASSTHROUGH_MNEMS = {
    "mov", "lea", "movzx", "movsx", "push", "pop", "xchg", "bswap", "not",
    "cdq", "cwde", "cbw", "cwd", "leave", "nop", "imul",
    "movss", "vmovss", "movsd", "vmovsd", "movaps", "movups", "movdqa", "movdqu",
    "movd", "movq", "movlps", "movlpd", "movhps", "movhpd",
    "addss", "subss", "mulss", "divss", "addsd", "subsd", "mulsd", "divsd",
    "minss", "maxss", "minsd", "maxsd", "sqrtss", "sqrtsd", "rcpss", "rsqrtss",
    "addps", "subps", "mulps", "divps", "addpd", "subpd", "mulpd", "divpd",
    "cvtsi2ss", "cvtsi2sd", "cvttss2si", "cvtss2si", "cvttsd2si", "cvtsd2si",
    "cvtss2sd", "cvtsd2ss", "cvtps2pd", "cvtpd2ps", "cvtdq2ps", "cvttps2dq", "cvtps2dq",
    "xorps", "xorpd", "andps", "andpd", "andnps", "andnpd", "orps", "orpd",
    "pxor", "por", "pand", "pandn", "shufps", "shufpd", "pshufd",
    "unpcklps", "unpckhps", "unpcklpd", "unpckhpd",
    "packuswb", "packssdw", "packsswb",
    "fld", "fst", "fstp", "fild", "fist", "fistp", "fisttp",
    "fadd", "faddp", "fsub", "fsubp", "fsubr", "fsubrp",
    "fmul", "fmulp", "fdiv", "fdivp", "fdivr", "fdivrp",
    "fchs", "fabs", "fsqrt", "fsin", "fcos", "fxch", "fldz", "fld1", "fldpi",
    "fiadd", "fisub", "fisubr", "fimul", "fidiv", "fidivr",
}

_LABEL_REF_RE = re.compile(r"\bL_([0-9a-f]{8})\b")


def _strip_dead_flags(mnem: str, line: str) -> str:
    if mnem in ("add", "sub", "and", "or", "xor", "neg"):
        idx = line.find(" set_flags_")
        if idx != -1:
            end = line.find(";", idx)
            if end != -1:
                return line[:idx] + line[end + 1:]
    elif mnem in ("inc", "dec"):
        idx = line.find(" ctx->zf = ")
        if idx != -1:
            end = line.rfind("}")
            if end != -1:
                return line[:idx] + " }"
    elif mnem in ("shl", "sal", "shr", "sar"):
        idx = line.find("bool ncf = ")
        if idx != -1:
            semi = line.find("; ", idx)
            fidx = line.find(" set_flags_logic<", semi)
            if semi != -1 and fidx != -1:
                cend = line.find("ctx->cf = ncf;", fidx)
                if cend != -1:
                    return line[:idx] + line[semi + 2:fidx] + line[cend + len("ctx->cf = ncf;"):]
    return line


def lift_function_body(fn_va: int, ordered_indices, fn_insns, all_insns, local_vas: set, known_fns: set, iat_vas: set, exe_bytes: bytes, va_to_off, fn_id: int = 0):
    sig = f"void sub_{fn_va:08x}(GuestCtx* __restrict ctx, uint8_t* __restrict mem, HleDispatcher* __restrict hle) {{"
    if fn_va in FAST_HLE_FNS:
        body = f"{sig}\n    ZWEINX_PROF_SCOPE({fn_id}u, 0x{fn_va:08x}u);\n    (void)hle;\n    fast_sub_{fn_va:08x}(ctx, mem);\n}}\n"
        return body, len(fn_insns), len(fn_insns)

    entry_jump = f"    goto L_{fn_va:08x};" if (fn_insns and fn_insns[0][0] != fn_va) else None
    per_insn = []
    lifted = 0
    total = len(fn_insns)

    for pos_in_fn, (va, mnem, ops) in enumerate(fn_insns):
        lines = []
        prev_lifted = lifted
        # Strip AVX 'v' prefix for uniform 3-op / 2-op handling where applicable
        if mnem in ("nop", "int3", "wait", "fwait", "cld", "std", "clc", "stc", "pause", "mfence", "lfence", "sfence", "emms", "fninit", "finit", "fnclex", "fclex", "vzeroupper", "prefetchnta", "prefetcht0", "prefetcht1", "prefetcht2", "ud2"):
            if mnem == "cld":
                lines.append("    ctx->df = false;")
            elif mnem == "std":
                lines.append("    ctx->df = true;")
            elif mnem == "clc":
                lines.append("    ctx->cf = false;")
            elif mnem == "stc":
                lines.append("    ctx->cf = true;")
            lifted += 1
        elif mnem == "leave":
            lines.append("    ctx->esp = ctx->ebp; ctx->ebp = pop32(ctx, mem);")
            lifted += 1
        elif mnem == "mov" and len(ops) == 2:
            w = infer_width(ops)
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
        elif mnem == "pushfd":
            lines.append("    push32(ctx, mem, ctx->read_eflags());")
            lifted += 1
        elif mnem == "popfd":
            lines.append("    ctx->write_eflags(pop32(ctx, mem));")
            lifted += 1
        elif mnem == "sahf":
            lines.append("    { uint8_t ah = uint8_t((ctx->eax >> 8) & 0xffu); ctx->cf = (ah & 1u) != 0; ctx->pf = (ah & 4u) != 0; ctx->zf = (ah & 64u) != 0; ctx->sf = (ah & 128u) != 0; }")
            lifted += 1
        elif mnem == "lahf":
            lines.append("    { uint8_t ah = 0x02u | (ctx->cf ? 1u : 0u) | (ctx->pf ? 4u : 0u) | (ctx->zf ? 64u : 0u) | (ctx->sf ? 128u : 0u); ctx->eax = (ctx->eax & 0xffff00ffu) | (uint32_t(ah) << 8); }")
            lifted += 1
        elif mnem == "xchg" and len(ops) == 2:
            w = infer_width(ops)
            ut = u_type(w)
            lines.append(f"    {{ {ut} t = {read_op(ops[0], w)}; {write_op(ops[0], read_op(ops[1], w), w)} {write_op(ops[1], 't', w)} }}")
            lifted += 1
        elif mnem == "bswap" and len(ops) == 1:
            lines.append(f"    {{ uint32_t v = {read_op(ops[0])}; {write_op(ops[0], '((v>>24)&0xffu)|((v>>8)&0xff00u)|((v<<8)&0xff0000u)|((v<<24)&0xff000000u)')} }}")
            lifted += 1
        elif mnem in ("add", "sub", "adc", "sbb") and len(ops) == 2:
            w = infer_width(ops)
            ut = u_type(w)
            if mnem == "add":
                lines.append(f"    {{ {ut} a = {read_op(ops[0], w)}, b = {read_op(ops[1], w)}, r = {ut}(a + b); {write_op(ops[0], 'r', w)} set_flags_add<{ut}>(ctx, a, b, r); }}")
            elif mnem == "sub":
                lines.append(f"    {{ {ut} a = {read_op(ops[0], w)}, b = {read_op(ops[1], w)}, r = {ut}(a - b); {write_op(ops[0], 'r', w)} set_flags_sub<{ut}>(ctx, a, b, r); }}")
            elif mnem == "adc":
                lines.append(f"    {{ {ut} a = {read_op(ops[0], w)}, b = {read_op(ops[1], w)}; bool cin = ctx->cf; {ut} r = {ut}(a + b + (cin ? 1u : 0u)); {write_op(ops[0], 'r', w)} set_flags_adc<{ut}>(ctx, a, b, cin, r); }}")
            else:
                lines.append(f"    {{ {ut} a = {read_op(ops[0], w)}, b = {read_op(ops[1], w)}; bool cin = ctx->cf; {ut} r = {ut}(a - b - (cin ? 1u : 0u)); {write_op(ops[0], 'r', w)} set_flags_sbb<{ut}>(ctx, a, b, cin, r); }}")
            lifted += 1
        elif mnem == "cmp" and len(ops) == 2:
            w = infer_width(ops)
            ut = u_type(w)
            lines.append(f"    {{ {ut} a = {read_op(ops[0], w)}, b = {read_op(ops[1], w)}; set_flags_sub<{ut}>(ctx, a, b, {ut}(a - b)); }}")
            lifted += 1
        elif mnem == "test" and len(ops) == 2:
            w = infer_width(ops)
            ut = u_type(w)
            lines.append(f"    set_flags_logic<{ut}>(ctx, {ut}(({read_op(ops[0], w)}) & ({read_op(ops[1], w)})));")
            lifted += 1
        elif mnem in ("and", "or", "xor") and len(ops) == 2:
            w = infer_width(ops)
            ut = u_type(w)
            op_c = {"and": "&", "or": "|", "xor": "^"}[mnem]
            if mnem == "xor" and ops[0] == ops[1]:
                lines.append(f"    {write_op(ops[0], '0u', w)} set_flags_logic<{ut}>(ctx, 0u);")
            else:
                lines.append(f"    {{ {ut} r = {ut}(({read_op(ops[0], w)}) {op_c} ({read_op(ops[1], w)})); {write_op(ops[0], 'r', w)} set_flags_logic<{ut}>(ctx, r); }}")
            lifted += 1
        elif mnem in ("inc", "dec") and len(ops) == 1:
            w = infer_width(ops)
            ut = u_type(w)
            sign_hex = {8: "0x80u", 16: "0x8000u", 32: "0x80000000u"}[w]
            delta = "+ 1u" if mnem == "inc" else "- 1u"
            lines.append(f"    {{ {ut} a = {read_op(ops[0], w)}, r = {ut}(a {delta}); {write_op(ops[0], 'r', w)} ctx->zf = (r == 0); ctx->sf = (r & {sign_hex}) != 0; ctx->of = ({'r == ' + sign_hex if mnem == 'inc' else 'a == ' + sign_hex}); }}")
            lifted += 1
        elif mnem == "neg" and len(ops) == 1:
            w = infer_width(ops)
            ut = u_type(w)
            lines.append(f"    {{ {ut} a = {read_op(ops[0], w)}, r = {ut}(0u - a); {write_op(ops[0], 'r', w)} set_flags_sub<{ut}>(ctx, 0u, a, r); }}")
            lifted += 1
        elif mnem == "not" and len(ops) == 1:
            w = infer_width(ops)
            ut = u_type(w)
            lines.append(f"    {write_op(ops[0], f'{ut}(~({read_op(ops[0], w)}))', w)}")
            lifted += 1
        elif mnem in ("shl", "sal", "shr", "sar") and len(ops) in (1, 2):
            w = infer_width([ops[0]])
            ut = u_type(w)
            st = s_type(w)
            sh = "1u" if len(ops) == 1 else f"({read_op(ops[1], 8)} & 31u)"
            if mnem in ("shl", "sal"):
                expr = f"{ut}({read_op(ops[0], w)} << s)"
                cf_expr = f"(({read_op(ops[0], w)} >> ({w}u - s)) & 1u) != 0"
            elif mnem == "shr":
                expr = f"{ut}({read_op(ops[0], w)} >> s)"
                cf_expr = f"(({read_op(ops[0], w)} >> (s - 1u)) & 1u) != 0"
            else:
                expr = f"{ut}({st}({read_op(ops[0], w)}) >> s)"
                cf_expr = f"(({read_op(ops[0], w)} >> (s - 1u)) & 1u) != 0"
            lines.append(f"    {{ uint32_t s = {sh}; if (s) {{ bool ncf = {cf_expr}; {ut} r = {expr}; {write_op(ops[0], 'r', w)} set_flags_logic<{ut}>(ctx, r); ctx->cf = ncf; }} }}")
            lifted += 1
        elif mnem in ("rol", "ror", "rcr", "rcl") and len(ops) in (1, 2):
            sh = "1u" if len(ops) == 1 else f"({read_op(ops[1], 8)} & 31u)"
            if mnem == "rol":
                lines.append(f"    {{ uint32_t s = {sh}; if (s) {{ uint32_t r = rol32({read_op(ops[0])}, s); {write_op(ops[0], 'r')} ctx->cf = (r & 1u) != 0; }} }}")
            elif mnem == "ror":
                lines.append(f"    {{ uint32_t s = {sh}; if (s) {{ uint32_t r = ror32({read_op(ops[0])}, s); {write_op(ops[0], 'r')} ctx->cf = (r & 0x80000000u) != 0; }} }}")
            elif mnem == "rcr":
                lines.append(f"    {{ uint32_t a = {read_op(ops[0])}, s = {sh}; if (s) {{ uint64_t v = uint64_t(a) | (ctx->cf ? (1ull << 32) : 0ull); uint64_t rot = (v >> s) | (v << (33u - s)); ctx->cf = ((rot >> 32) & 1ull) != 0; uint32_t r = uint32_t(rot); {write_op(ops[0], 'r')} }} }}")
            else:
                lines.append(f"    {{ uint32_t a = {read_op(ops[0])}, s = {sh}; if (s) {{ uint64_t v = uint64_t(a) | (ctx->cf ? (1ull << 32) : 0ull); uint64_t rot = ((v << s) | (v >> (33u - s))) & ((1ull << 33) - 1ull); ctx->cf = ((rot >> 32) & 1ull) != 0; uint32_t r = uint32_t(rot); {write_op(ops[0], 'r')} }} }}")
            lifted += 1
        elif mnem in ("shld", "shrd") and len(ops) == 3:
            fn = "shld32" if mnem == "shld" else "shrd32"
            lines.append(f"    {{ uint32_t r = {fn}({read_op(ops[0])}, {read_op(ops[1])}, {read_op(ops[2], 8)}); {write_op(ops[0], 'r')} set_flags_logic32(ctx, r); }}")
            lifted += 1
        elif mnem == "bsf" and len(ops) == 2:
            lines.append(f"    {{ uint32_t r = bsf32(ctx, {read_op(ops[1])}); if (!ctx->zf) {{ {write_op(ops[0], 'r')} }} }}")
            lifted += 1
        elif mnem == "bsr" and len(ops) == 2:
            lines.append(f"    {{ uint32_t r = bsr32(ctx, {read_op(ops[1])}); if (!ctx->zf) {{ {write_op(ops[0], 'r')} }} }}")
            lifted += 1
        elif mnem in ("bt", "bts", "btr", "btc") and len(ops) == 2:
            lines.append(f"    {{ uint32_t a = {read_op(ops[0])}, b = ({read_op(ops[1])} & 31u); ctx->cf = ((a >> b) & 1u) != 0;")
            if mnem == "bts":
                lines[-1] += f" {write_op(ops[0], 'a | (1u << b)')} }}"
            elif mnem == "btr":
                lines[-1] += f" {write_op(ops[0], 'a & ~(1u << b)')} }}"
            elif mnem == "btc":
                lines[-1] += f" {write_op(ops[0], 'a ^ (1u << b)')} }}"
            else:
                lines[-1] += " }"
            lifted += 1
        elif mnem in SETCC_COND and len(ops) == 1:
            lines.append(f"    {write_op(ops[0], f'({SETCC_COND[mnem]}) ? 1u : 0u', 8)}")
            lifted += 1
        elif mnem in CMOVCC_COND and len(ops) == 2:
            w = infer_width(ops)
            lines.append(f"    if ({CMOVCC_COND[mnem]}) {{ {write_op(ops[0], read_op(ops[1], w), w)} }}")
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
        elif mnem == "mul" and len(ops) == 1:
            lines.append(f"    {{ uint64_t p = uint64_t(ctx->eax) * uint64_t({read_op(ops[0])}); ctx->eax = uint32_t(p); ctx->edx = uint32_t(p >> 32); ctx->cf = ctx->of = (ctx->edx != 0); }}")
            lifted += 1
        elif mnem == "cdq":
            lines.append("    ctx->edx = (int32_t(ctx->eax) < 0) ? 0xffffffffu : 0u;")
            lifted += 1
        elif mnem == "cwde":
            lines.append("    ctx->eax = uint32_t(int32_t(int16_t(ctx->eax & 0xffffu)));")
            lifted += 1
        elif mnem == "cbw":
            lines.append("    ctx->eax = (ctx->eax & 0xffff0000u) | (uint32_t(uint16_t(int16_t(int8_t(ctx->eax & 0xffu)))));")
            lifted += 1
        elif mnem == "cwd":
            lines.append("    ctx->edx = (ctx->edx & 0xffff0000u) | ((int16_t(ctx->eax & 0xffffu) < 0) ? 0xffffu : 0u);")
            lifted += 1
        elif mnem == "idiv" and len(ops) == 1:
            lines.append(f"    {{ int64_t num = (int64_t(int32_t(ctx->edx)) << 32) | ctx->eax; int32_t d = int32_t({read_op(ops[0])}); if (d != 0) {{ ctx->eax = uint32_t(num / d); ctx->edx = uint32_t(num % d); }} }}")
            lifted += 1
        elif mnem == "div" and len(ops) == 1:
            lines.append(f"    {{ uint64_t num = (uint64_t(ctx->edx) << 32) | ctx->eax; uint32_t d = {read_op(ops[0])}; if (d != 0) {{ ctx->eax = uint32_t(num / d); ctx->edx = uint32_t(num % d); }} }}")
            lifted += 1
        elif mnem == "cpuid":
            # Advertise SSE2-only CPU (no AVX) so MSVC CRT selects clean SSE2 math/memcpy paths.
            lines.append("    if (ctx->eax == 0u) { ctx->eax = 1u; ctx->ebx = 0x756e6547u; ctx->edx = 0x49656e69u; ctx->ecx = 0x6c65746eu; } else if (ctx->eax == 1u) { ctx->eax = 0x000006f6u; ctx->ebx = 0u; ctx->ecx = 0x00000001u; ctx->edx = 0x07800001u; } else { ctx->eax = ctx->ebx = ctx->ecx = ctx->edx = 0u; }")
            lifted += 1
        elif mnem == "rdtsc":
            lines.append("    ctx->eax += 1000u; ctx->edx = 0u;")
            lifted += 1
        elif mnem == "ldmxcsr" and len(ops) == 1:
            lines.append(f"    ctx->mxcsr = {read_op(ops[0])};")
            lifted += 1
        elif mnem == "stmxcsr" and len(ops) == 1:
            lines.append(f"    {write_op(ops[0], 'ctx->mxcsr')}")
            lifted += 1
        # --- SSE/SSE2/AVX scalar & packed ---
        elif mnem in ("movss", "vmovss") and len(ops) in (2, 3):
            if len(ops) == 2:
                if ops[0].startswith("xmm") and parse_mem(ops[1]):
                    lines.append(f"    {{ XmmReg t{{}}; t.f32[0] = {read_f32(ops[1])}; {write_xmm(ops[0], 't')} }}")
                else:
                    lines.append(f"    {write_f32(ops[0], read_f32(ops[1]))}")
            else:
                lines.append(f"    {{ XmmReg r = {read_xmm(ops[1])}; r.f32[0] = {read_f32(ops[2])}; {write_xmm(ops[0], 'r')} }}")
            lifted += 1
        elif mnem in ("movsd", "vmovsd") and len(ops) in (2, 3) and any(o.startswith("xmm") for o in ops):
            if len(ops) == 2:
                if ops[0].startswith("xmm") and parse_mem(ops[1]):
                    lines.append(f"    {{ XmmReg t{{}}; t.f64[0] = {read_f64(ops[1])}; {write_xmm(ops[0], 't')} }}")
                else:
                    lines.append(f"    {write_f64(ops[0], read_f64(ops[1]))}")
            else:
                lines.append(f"    {{ XmmReg r = {read_xmm(ops[1])}; r.f64[0] = {read_f64(ops[2])}; {write_xmm(ops[0], 'r')} }}")
            lifted += 1
        elif mnem in ("addss", "subss", "mulss", "divss", "vaddss", "vsubss", "vmulss", "vdivss") and len(ops) in (2, 3):
            base = mnem[1:] if mnem.startswith("v") else mnem
            op_c = {"addss": "+", "subss": "-", "mulss": "*", "divss": "/"}[base]
            a_op, b_op = (ops[0], ops[1]) if len(ops) == 2 else (ops[1], ops[2])
            lines.append(f"    {write_f32(ops[0], f'({read_f32(a_op)}) {op_c} ({read_f32(b_op)})')}")
            lifted += 1
        elif mnem in ("addsd", "subsd", "mulsd", "divsd", "vaddsd", "vsubsd", "vmulsd", "vdivsd") and len(ops) in (2, 3):
            base = mnem[1:] if mnem.startswith("v") else mnem
            op_c = {"addsd": "+", "subsd": "-", "mulsd": "*", "divsd": "/"}[base]
            a_op, b_op = (ops[0], ops[1]) if len(ops) == 2 else (ops[1], ops[2])
            lines.append(f"    {write_f64(ops[0], f'({read_f64(a_op)}) {op_c} ({read_f64(b_op)})')}")
            lifted += 1
        elif mnem in ("minss", "maxss", "vminss", "vmaxss") and len(ops) in (2, 3):
            fn = "std::fmin" if "min" in mnem else "std::fmax"
            a_op, b_op = (ops[0], ops[1]) if len(ops) == 2 else (ops[1], ops[2])
            lines.append(f"    {write_f32(ops[0], f'{fn}({read_f32(a_op)}, {read_f32(b_op)})')}")
            lifted += 1
        elif mnem in ("minsd", "maxsd", "vminsd", "vmaxsd") and len(ops) in (2, 3):
            fn = "std::fmin" if "min" in mnem else "std::fmax"
            a_op, b_op = (ops[0], ops[1]) if len(ops) == 2 else (ops[1], ops[2])
            lines.append(f"    {write_f64(ops[0], f'{fn}({read_f64(a_op)}, {read_f64(b_op)})')}")
            lifted += 1
        elif mnem in ("sqrtss", "vsqrtss") and len(ops) in (2, 3):
            src = ops[-1]
            lines.append(f"    {write_f32(ops[0], f'std::sqrt({read_f32(src)})')}")
            lifted += 1
        elif mnem in ("sqrtsd", "vsqrtsd") and len(ops) in (2, 3):
            src = ops[-1]
            lines.append(f"    {write_f64(ops[0], f'std::sqrt({read_f64(src)})')}")
            lifted += 1
        elif mnem in ("rcpss", "rsqrtss") and len(ops) == 2:
            expr = f"1.0f / ({read_f32(ops[1])})" if mnem == "rcpss" else f"1.0f / std::sqrt({read_f32(ops[1])})"
            lines.append(f"    {write_f32(ops[0], expr)}")
            lifted += 1
        elif mnem in ("addps", "subps", "mulps", "divps", "vaddps", "vsubps", "vmulps", "vdivps") and len(ops) in (2, 3):
            base = mnem[1:] if mnem.startswith("v") else mnem
            op_c = {"addps": "+", "subps": "-", "mulps": "*", "divps": "/"}[base]
            a_op, b_op = (ops[0], ops[1]) if len(ops) == 2 else (ops[1], ops[2])
            lines.append(f"    {emit_xmm_binop_f32(ops[0], a_op, b_op, op_c)}")
            lifted += 1
        elif mnem in ("addpd", "subpd", "mulpd", "divpd", "vaddpd", "vsubpd", "vmulpd", "vdivpd") and len(ops) in (2, 3):
            base = mnem[1:] if mnem.startswith("v") else mnem
            op_c = {"addpd": "+", "subpd": "-", "mulpd": "*", "divpd": "/"}[base]
            a_op, b_op = (ops[0], ops[1]) if len(ops) == 2 else (ops[1], ops[2])
            lines.append(f"    {emit_xmm_binop_f64(ops[0], a_op, b_op, op_c)}")
            lifted += 1
        elif mnem == "addsubps" and len(ops) == 2:
            lines.append(f"    {{ XmmReg a = {read_xmm(ops[0])}, b = {read_xmm(ops[1])}, r{{}}; r.f32[0]=a.f32[0]-b.f32[0]; r.f32[1]=a.f32[1]+b.f32[1]; r.f32[2]=a.f32[2]-b.f32[2]; r.f32[3]=a.f32[3]+b.f32[3]; {write_xmm(ops[0], 'r')} }}")
            lifted += 1
        elif mnem in ("comiss", "ucomiss", "vcomiss", "vucomiss") and len(ops) == 2:
            lines.append(f"    set_flags_fcom(ctx, double({read_f32(ops[0])}), double({read_f32(ops[1])}));")
            lifted += 1
        elif mnem in ("comisd", "ucomisd", "vcomisd", "vucomisd") and len(ops) == 2:
            lines.append(f"    set_flags_fcom(ctx, {read_f64(ops[0])}, {read_f64(ops[1])});")
            lifted += 1
        elif mnem.startswith("cmp") and (mnem.endswith("ss") or mnem.endswith("sd") or mnem.endswith("ps") or mnem.endswith("pd")) and len(ops) == 2:
            suf = mnem[-2:]
            pred = mnem[3:-2]
            if pred in SSE_CMP_PRED:
                cond = SSE_CMP_PRED[pred]
                if suf == "ss":
                    lines.append(f"    {{ float a = {read_f32(ops[0])}, b = {read_f32(ops[1])}; XmmReg r = {read_xmm(ops[0])}; r.u32[0] = ({cond}) ? 0xffffffffu : 0u; {write_xmm(ops[0], 'r')} }}")
                elif suf == "sd":
                    lines.append(f"    {{ double a = {read_f64(ops[0])}, b = {read_f64(ops[1])}; XmmReg r = {read_xmm(ops[0])}; r.u64[0] = ({cond}) ? 0xffffffffffffffffull : 0ull; {write_xmm(ops[0], 'r')} }}")
                elif suf == "ps":
                    lines.append(f"    {{ XmmReg va = {read_xmm(ops[0])}, vb = {read_xmm(ops[1])}, r{{}}; for (int i=0;i<4;++i){{ float a=va.f32[i], b=vb.f32[i]; r.u32[i]=({cond})?0xffffffffu:0u; }} {write_xmm(ops[0], 'r')} }}")
                else:
                    lines.append(f"    {{ XmmReg va = {read_xmm(ops[0])}, vb = {read_xmm(ops[1])}, r{{}}; for (int i=0;i<2;++i){{ double a=va.f64[i], b=vb.f64[i]; r.u64[i]=({cond})?0xffffffffffffffffull:0ull; }} {write_xmm(ops[0], 'r')} }}")
                lifted += 1
        elif mnem in ("cvtsi2ss", "vcvtsi2ss") and len(ops) in (2, 3):
            lines.append(f"    {write_f32(ops[0], f'static_cast<float>(int32_t({read_op(ops[-1])}))')}")
            lifted += 1
        elif mnem in ("cvtsi2sd", "vcvtsi2sd") and len(ops) in (2, 3):
            lines.append(f"    {write_f64(ops[0], f'static_cast<double>(int32_t({read_op(ops[-1])}))')}")
            lifted += 1
        elif mnem in ("cvttss2si", "vcvttss2si") and len(ops) == 2:
            lines.append(f"    {write_op(ops[0], f'uint32_t(x86_f64_to_i32_trunc(double({read_f32(ops[1])})))')}")
            lifted += 1
        elif mnem in ("cvtss2si", "vcvtss2si") and len(ops) == 2:
            lines.append(f"    {write_op(ops[0], f'uint32_t(x86_f64_to_i32_mxcsr(ctx, double({read_f32(ops[1])})))')}")
            lifted += 1
        elif mnem in ("cvttsd2si", "vcvttsd2si") and len(ops) == 2:
            lines.append(f"    {write_op(ops[0], f'uint32_t(x86_f64_to_i32_trunc({read_f64(ops[1])}))')}")
            lifted += 1
        elif mnem in ("cvtsd2si", "vcvtsd2si") and len(ops) == 2:
            lines.append(f"    {write_op(ops[0], f'uint32_t(x86_f64_to_i32_mxcsr(ctx, {read_f64(ops[1])}))')}")
            lifted += 1
        elif mnem in ("cvtss2sd", "vcvtss2sd") and len(ops) in (2, 3):
            lines.append(f"    {write_f64(ops[0], f'static_cast<double>({read_f32(ops[-1])})')}")
            lifted += 1
        elif mnem in ("cvtsd2ss", "vcvtsd2ss") and len(ops) in (2, 3):
            lines.append(f"    {write_f32(ops[0], f'static_cast<float>({read_f64(ops[-1])})')}")
            lifted += 1
        elif mnem in ("cvtps2pd", "vcvtps2pd") and len(ops) == 2:
            lines.append(f"    {{ XmmReg s = {read_xmm(ops[1])}, r{{}}; r.f64[0] = double(s.f32[0]); r.f64[1] = double(s.f32[1]); {write_xmm(ops[0], 'r')} }}")
            lifted += 1
        elif mnem in ("cvtpd2ps", "vcvtpd2ps") and len(ops) == 2:
            lines.append(f"    {{ XmmReg s = {read_xmm(ops[1])}, r{{}}; r.f32[0] = float(s.f64[0]); r.f32[1] = float(s.f64[1]); {write_xmm(ops[0], 'r')} }}")
            lifted += 1
        elif mnem in ("cvtdq2ps", "vcvtdq2ps") and len(ops) == 2:
            lines.append(f"    {{ XmmReg s = {read_xmm(ops[1])}, r{{}}; for(int i=0;i<4;++i) r.f32[i] = float(s.i32[i]); {write_xmm(ops[0], 'r')} }}")
            lifted += 1
        elif mnem in ("cvttps2dq", "vcvttps2dq") and len(ops) == 2:
            lines.append(f"    {{ XmmReg s = {read_xmm(ops[1])}, r{{}}; for(int i=0;i<4;++i) r.i32[i] = x86_f64_to_i32_trunc(double(s.f32[i])); {write_xmm(ops[0], 'r')} }}")
            lifted += 1
        elif mnem in ("cvtps2dq", "vcvtps2dq") and len(ops) == 2:
            lines.append(f"    {{ XmmReg s = {read_xmm(ops[1])}, r{{}}; for(int i=0;i<4;++i) r.i32[i] = x86_f64_to_i32_mxcsr(ctx, double(s.f32[i])); {write_xmm(ops[0], 'r')} }}")
            lifted += 1
        elif mnem in ("cvttpd2dq", "vcvttpd2dq") and len(ops) == 2:
            lines.append(f"    {{ XmmReg s = {read_xmm(ops[1])}, r{{}}; r.i32[0] = x86_f64_to_i32_trunc(s.f64[0]); r.i32[1] = x86_f64_to_i32_trunc(s.f64[1]); {write_xmm(ops[0], 'r')} }}")
            lifted += 1
        elif mnem in ("cvtpd2dq", "vcvtpd2dq") and len(ops) == 2:
            lines.append(f"    {{ XmmReg s = {read_xmm(ops[1])}, r{{}}; r.i32[0] = x86_f64_to_i32_mxcsr(ctx, s.f64[0]); r.i32[1] = x86_f64_to_i32_mxcsr(ctx, s.f64[1]); {write_xmm(ops[0], 'r')} }}")
            lifted += 1
        elif mnem in ("movaps", "movups", "movdqa", "movdqu", "movapd", "movupd", "movntdq", "movntps", "movntpd",
                      "vmovaps", "vmovups", "vmovdqa", "vmovdqu", "vmovapd", "vmovupd") and len(ops) == 2:
            lines.append(f"    {write_xmm(ops[0], read_xmm(ops[1]))}")
            lifted += 1
        elif mnem in ("movq", "vmovq") and len(ops) == 2:
            if ops[0].startswith("xmm"):
                pm = parse_mem(ops[1])
                if pm:
                    lines.append(f"    {{ XmmReg t{{}}; t.u64[0] = mem_r64(mem, {pm[2]}); {write_xmm(ops[0], 't')} }}")
                else:
                    lines.append(f"    {{ XmmReg t{{}}; t.u64[0] = ({read_xmm(ops[1])}).u64[0]; {write_xmm(ops[0], 't')} }}")
            else:
                pm = parse_mem(ops[0])
                if pm:
                    lines.append(f"    mem_w64(mem, {pm[2]}, ({read_xmm(ops[1])}).u64[0]);")
            lifted += 1
        elif mnem in ("movd", "vmovd") and len(ops) == 2:
            if ops[0].startswith("xmm"):
                lines.append(f"    {{ XmmReg t{{}}; t.u32[0] = {read_op(ops[1])}; {write_xmm(ops[0], 't')} }}")
            else:
                lines.append(f"    {write_op(ops[0], f'({read_xmm(ops[1])}).u32[0]')}")
            lifted += 1
        elif mnem in ("andps", "andpd", "pand", "vandps", "vandpd", "vpand",
                      "andnps", "andnpd", "pandn", "vandnps", "vandnpd", "vpandn",
                      "orps", "orpd", "por", "vorps", "vorpd", "vpor",
                      "xorps", "xorpd", "pxor", "vxorps", "vxorpd", "vpxor") and len(ops) in (2, 3):
            a_op, b_op = (ops[0], ops[1]) if len(ops) == 2 else (ops[1], ops[2])
            if "xor" in mnem and a_op == b_op:
                lines.append(f"    {write_xmm(ops[0], 'XmmReg{}')}")
            else:
                kind = "andn" if "andn" in mnem else ("and" if "and" in mnem else ("xor" if "xor" in mnem else "or"))
                lines.append(f"    {emit_xmm_bitwise(ops[0], a_op, b_op, kind)}")
            lifted += 1
        elif mnem in ("paddb", "paddw", "paddd", "paddq", "psubb", "psubw", "psubd", "psubq",
                      "vpaddd", "vpsubd", "vpmulld", "pmulld") and len(ops) in (2, 3):
            base = mnem[1:] if mnem.startswith("v") else mnem
            a_op, b_op = (ops[0], ops[1]) if len(ops) == 2 else (ops[1], ops[2])
            op_c = "+" if "add" in base else ("*" if "mul" in base else "-")
            suf = base[-1]
            fld, cnt = {"b": ("u8", 16), "w": ("u16", 8), "d": ("u32", 4), "q": ("u64", 2)}[suf]
            lines.append(f"    {{ XmmReg a = {read_xmm(a_op)}, b = {read_xmm(b_op)}, r{{}}; for(int i=0;i<{cnt};++i) r.{fld}[i] = a.{fld}[i] {op_c} b.{fld}[i]; {write_xmm(ops[0], 'r')} }}")
            lifted += 1
        elif mnem in ("pslld", "psrld", "psrad", "psllw", "psrlw", "psraw", "psllq", "psrlq",
                      "vpslld", "vpsrld", "vpsllq", "vpsrlq") and len(ops) in (2, 3):
            base = mnem[1:] if mnem.startswith("v") else mnem
            src_op, cnt_op = (ops[0], ops[1]) if len(ops) == 2 else (ops[1], ops[2])
            suf = base[-1]
            fld, n, bits = {"w": ("u16", 8, 16), "d": ("u32", 4, 32), "q": ("u64", 2, 64)}[suf]
            if cnt_op.startswith("xmm"):
                sh_expr = f"uint32_t(({read_xmm(cnt_op)}).u64[0])"
            else:
                sh_expr = f"uint32_t({parse_imm(cnt_op)})"
            if "ll" in base:
                lines.append(f"    {{ XmmReg a = {read_xmm(src_op)}, r{{}}; uint32_t s = {sh_expr}; if (s < {bits}u) for(int i=0;i<{n};++i) r.{fld}[i] = a.{fld}[i] << s; {write_xmm(ops[0], 'r')} }}")
            elif "rl" in base:
                lines.append(f"    {{ XmmReg a = {read_xmm(src_op)}, r{{}}; uint32_t s = {sh_expr}; if (s < {bits}u) for(int i=0;i<{n};++i) r.{fld}[i] = a.{fld}[i] >> s; {write_xmm(ops[0], 'r')} }}")
            else:
                ifld = "i16" if suf == "w" else "i32"
                lines.append(f"    {{ XmmReg a = {read_xmm(src_op)}, r{{}}; uint32_t s = {sh_expr}; if (s >= {bits}u) s = {bits - 1}u; for(int i=0;i<{n};++i) r.{ifld}[i] = a.{ifld}[i] >> s; {write_xmm(ops[0], 'r')} }}")
            lifted += 1
        elif mnem in ("psrldq", "pslldq") and len(ops) == 2:
            fn = "xmm_psrldq" if mnem == "psrldq" else "xmm_pslldq"
            lines.append(f"    {write_xmm(ops[0], f'{fn}({read_xmm(ops[0])}, {parse_imm(ops[1])}u)')}")
            lifted += 1
        elif mnem in ("pshufd", "vpshufd") and len(ops) == 3:
            lines.append(f"    {write_xmm(ops[0], f'xmm_pshufd({read_xmm(ops[1])}, {parse_imm(ops[2])}u)')}")
            lifted += 1
        elif mnem in ("shufps", "vshufps") and len(ops) in (3, 4):
            a_op, b_op, imm_op = (ops[0], ops[1], ops[2]) if len(ops) == 3 else (ops[1], ops[2], ops[3])
            lines.append(f"    {write_xmm(ops[0], f'xmm_shufps({read_xmm(a_op)}, {read_xmm(b_op)}, {parse_imm(imm_op)}u)')}")
            lifted += 1
        elif mnem in ("punpcklbw", "punpckhbw", "punpcklwd", "punpckhwd", "punpckldq", "punpckhdq",
                      "punpcklqdq", "punpckhqdq", "vpunpcklqdq", "unpcklps", "unpckhps", "unpcklpd", "unpckhpd",
                      "vunpcklps", "vunpckhps", "vunpcklpd", "vunpckhpd",
                      "packuswb", "packssdw", "packsswb") and len(ops) in (2, 3):
            base = mnem[1:] if mnem.startswith("v") else mnem
            fn_map = {
                "unpcklps": "xmm_punpckldq", "unpckhps": "xmm_punpckhdq",
                "unpcklpd": "xmm_punpcklqdq", "unpckhpd": "xmm_punpckhqdq",
            }
            fn = fn_map.get(base, f"xmm_{base}")
            a_op, b_op = (ops[0], ops[1]) if len(ops) == 2 else (ops[1], ops[2])
            lines.append(f"    {write_xmm(ops[0], f'{fn}({read_xmm(a_op)}, {read_xmm(b_op)})')}")
            lifted += 1
        elif mnem in ("addsubps", "vaddsubps") and len(ops) in (2, 3):
            a_op, b_op = (ops[0], ops[1]) if len(ops) == 2 else (ops[1], ops[2])
            lines.append(f"    {{ XmmReg a = {read_xmm(a_op)}, b = {read_xmm(b_op)}, r{{}}; r.f32[0]=a.f32[0]-b.f32[0]; r.f32[1]=a.f32[1]+b.f32[1]; r.f32[2]=a.f32[2]-b.f32[2]; r.f32[3]=a.f32[3]+b.f32[3]; {write_xmm(ops[0], 'r')} }}")
            lifted += 1
        elif mnem in ("cmpeqps", "cmpltps", "cmpleps", "cmpunordps", "cmpneqps", "cmpnltps", "cmpnleps", "cmpordps", "cmpgtps",
                      "vcmpeqps", "vcmpltps", "vcmpleps", "vcmpunordps", "vcmpneqps", "vcmpnltps", "vcmpnleps", "vcmpordps", "vcmpgtps") and len(ops) in (2, 3):
            base = mnem[1:] if mnem.startswith("v") else mnem
            a_op, b_op = (ops[0], ops[1]) if len(ops) == 2 else (ops[1], ops[2])
            pred = {
                "cmpeqps": "a.f32[i] == b.f32[i]",
                "cmpltps": "a.f32[i] < b.f32[i]",
                "cmpleps": "a.f32[i] <= b.f32[i]",
                "cmpunordps": "(std::isnan(a.f32[i]) || std::isnan(b.f32[i]))",
                "cmpneqps": "!(a.f32[i] == b.f32[i])",
                "cmpnltps": "!(a.f32[i] < b.f32[i])",
                "cmpnleps": "!(a.f32[i] <= b.f32[i])",
                "cmpordps": "(!std::isnan(a.f32[i]) && !std::isnan(b.f32[i]))",
                "cmpgtps": "a.f32[i] > b.f32[i]",
            }[base]
            lines.append(f"    {{ XmmReg a = {read_xmm(a_op)}, b = {read_xmm(b_op)}, r{{}}; for(int i=0;i<4;++i) r.u32[i] = ({pred}) ? 0xffffffffu : 0u; {write_xmm(ops[0], 'r')} }}")
            lifted += 1
        elif mnem in ("pcmpeqb", "pcmpeqw", "pcmpeqd", "pcmpgtb", "pcmpgtw", "pcmpgtd",
                      "vpcmpeqb", "vpcmpeqw", "vpcmpeqd", "vpcmpgtb", "vpcmpgtw", "vpcmpgtd") and len(ops) in (2, 3):
            base = mnem[1:] if mnem.startswith("v") else mnem
            suf = base[-1]
            is_eq = "eq" in base
            fld, cnt, mask = {"b": ("i8", 16, "0xffu"), "w": ("i16", 8, "0xffffu"), "d": ("i32", 4, "0xffffffffu")}[suf]
            ufld = "u" + fld[1:]
            cmp_op = "==" if is_eq else ">"
            a_op, b_op = (ops[0], ops[1]) if len(ops) == 2 else (ops[1], ops[2])
            lines.append(f"    {{ XmmReg a = {read_xmm(a_op)}, b = {read_xmm(b_op)}, r{{}}; for(int i=0;i<{cnt};++i) r.{ufld}[i] = (a.{fld}[i] {cmp_op} b.{fld}[i]) ? {mask} : 0u; {write_xmm(ops[0], 'r')} }}")
            lifted += 1
        elif mnem in ("pmovmskb", "vpmovmskb") and len(ops) == 2:
            lines.append(f"    {write_op(ops[0], f'xmm_pmovmskb({read_xmm(ops[1])})')}")
            lifted += 1
        elif mnem in ("movmskps", "vmovmskps") and len(ops) == 2:
            lines.append(f"    {write_op(ops[0], f'xmm_movmskps({read_xmm(ops[1])})')}")
            lifted += 1
        elif mnem in ("pextrw", "pextrd", "vpextrd", "vpextrw") and len(ops) == 3:
            idx = parse_imm(ops[2])
            if "w" in mnem:
                lines.append(f"    {write_op(ops[0], f'uint32_t(({read_xmm(ops[1])}).u16[{idx & 7}])')}")
            else:
                lines.append(f"    {write_op(ops[0], f'({read_xmm(ops[1])}).u32[{idx & 3}]')}")
            lifted += 1
        elif mnem in ("pinsrw", "vpinsrw") and len(ops) in (3, 4):
            sx, sr, simm = (ops[0], ops[1], ops[2]) if len(ops) == 3 else (ops[1], ops[2], ops[3])
            idx = parse_imm(simm) & 7
            lines.append(f"    {{ XmmReg r = {read_xmm(sx)}; r.u16[{idx}] = uint16_t({read_op(sr)} & 0xffffu); {write_xmm(ops[0], 'r')} }}")
            lifted += 1
        # --- x87 FPU ---
        elif mnem == "fld" and len(ops) == 1:
            st_i = parse_st_idx(ops[0])
            if st_i is not None:
                lines.append(f"    ctx->fpu_push(ctx->fpu_st({st_i}));")
                lifted += 1
            else:
                pm = parse_mem(ops[0])
                if pm:
                    expr = f"double(mem_rf32(mem, {pm[2]}))" if pm[0] == "dword" else f"mem_rf64(mem, {pm[2]})"
                    lines.append(f"    ctx->fpu_push({expr});")
                    lifted += 1
        elif mnem == "fild" and len(ops) == 1:
            pm = parse_mem(ops[0])
            if pm:
                if pm[0] == "word":
                    lines.append(f"    ctx->fpu_push(double(int16_t(mem_r16(mem, {pm[2]}))));")
                elif pm[0] == "qword":
                    lines.append(f"    ctx->fpu_push(double(int64_t(mem_r64(mem, {pm[2]}))));")
                else:
                    lines.append(f"    ctx->fpu_push(double(int32_t(mem_r32(mem, {pm[2]}))));")
                lifted += 1
        elif mnem in ("fist", "fistp") and len(ops) == 1:
            pm = parse_mem(ops[0])
            val_call = "ctx->fpu_pop()" if mnem == "fistp" else "ctx->fpu_st(0)"
            if pm:
                if pm[0] == "word":
                    lines.append(f"    mem_w16(mem, {pm[2]}, uint16_t(x86_fist16(ctx, {val_call})));")
                elif pm[0] == "qword":
                    lines.append(f"    mem_w64(mem, {pm[2]}, uint64_t(x86_fist64(ctx, {val_call})));")
                else:
                    lines.append(f"    mem_w32(mem, {pm[2]}, uint32_t(x86_fist32(ctx, {val_call})));")
                lifted += 1
        elif mnem == "fisttp" and len(ops) == 1:
            pm = parse_mem(ops[0])
            if pm:
                if pm[0] == "word":
                    lines.append(f"    mem_w16(mem, {pm[2]}, uint16_t(int16_t(ctx->fpu_pop())));")
                elif pm[0] == "qword":
                    lines.append(f"    mem_w64(mem, {pm[2]}, uint64_t(int64_t(ctx->fpu_pop())));")
                else:
                    lines.append(f"    mem_w32(mem, {pm[2]}, uint32_t(x86_f64_to_i32_trunc(ctx->fpu_pop())));")
                lifted += 1
        elif mnem in ("fst", "fstp") and len(ops) == 1:
            pm = parse_mem(ops[0])
            st_i = parse_st_idx(ops[0])
            if pm:
                pop_call = "ctx->fpu_pop()" if mnem == "fstp" else "ctx->fpu_st(0)"
                if pm[0] == "dword":
                    lines.append(f"    mem_wf32(mem, {pm[2]}, static_cast<float>({pop_call}));")
                else:
                    lines.append(f"    mem_wf64(mem, {pm[2]}, {pop_call});")
                lifted += 1
            elif st_i is not None:
                if mnem == "fstp":
                    lines.append(f"    {{ double v = ctx->fpu_st(0); ctx->fpu_st({st_i}) = v; (void)ctx->fpu_pop(); }}")
                else:
                    lines.append(f"    ctx->fpu_st({st_i}) = ctx->fpu_st(0);")
                lifted += 1
        elif mnem == "fxch":
            st_i = parse_st_idx(ops[0]) if ops else 1
            if st_i is None:
                st_i = 1
            lines.append(f"    {{ double t = ctx->fpu_st(0); ctx->fpu_st(0) = ctx->fpu_st({st_i}); ctx->fpu_st({st_i}) = t; }}")
            lifted += 1
        elif mnem in ("fadd", "fsub", "fsubr", "fmul", "fdiv", "fdivr"):
            if len(ops) == 1:
                pm = parse_mem(ops[0])
                if pm:
                    v = f"double(mem_rf32(mem, {pm[2]}))" if pm[0] == "dword" else f"mem_rf64(mem, {pm[2]})"
                    if mnem == "fsubr":
                        lines.append(f"    ctx->fpu_st(0) = ({v}) - ctx->fpu_st(0);")
                    elif mnem == "fdivr":
                        lines.append(f"    ctx->fpu_st(0) = ({v}) / ctx->fpu_st(0);")
                    else:
                        op_c = {"fadd": "+", "fsub": "-", "fmul": "*", "fdiv": "/"}[mnem]
                        lines.append(f"    ctx->fpu_st(0) = ctx->fpu_st(0) {op_c} ({v});")
                    lifted += 1
            elif len(ops) == 2:
                d_i, s_i = parse_st_idx(ops[0]), parse_st_idx(ops[1])
                if d_i is not None and s_i is not None:
                    if mnem == "fsubr":
                        lines.append(f"    ctx->fpu_st({d_i}) = ctx->fpu_st({s_i}) - ctx->fpu_st({d_i});")
                    elif mnem == "fdivr":
                        lines.append(f"    ctx->fpu_st({d_i}) = ctx->fpu_st({s_i}) / ctx->fpu_st({d_i});")
                    else:
                        op_c = {"fadd": "+", "fsub": "-", "fmul": "*", "fdiv": "/"}[mnem]
                        lines.append(f"    ctx->fpu_st({d_i}) = ctx->fpu_st({d_i}) {op_c} ctx->fpu_st({s_i});")
                    lifted += 1
        elif mnem in ("faddp", "fsubp", "fsubrp", "fmulp", "fdivp", "fdivrp"):
            d_i = parse_st_idx(ops[0]) if ops else 1
            if d_i is None:
                d_i = 1
            if mnem == "fsubrp":
                lines.append(f"    {{ double a = ctx->fpu_st(0); ctx->fpu_st({d_i}) = a - ctx->fpu_st({d_i}); (void)ctx->fpu_pop(); }}")
            elif mnem == "fdivrp":
                lines.append(f"    {{ double a = ctx->fpu_st(0); ctx->fpu_st({d_i}) = a / ctx->fpu_st({d_i}); (void)ctx->fpu_pop(); }}")
            else:
                op_c = {"faddp": "+", "fsubp": "-", "fmulp": "*", "fdivp": "/"}[mnem]
                lines.append(f"    {{ double a = ctx->fpu_st(0); ctx->fpu_st({d_i}) = ctx->fpu_st({d_i}) {op_c} a; (void)ctx->fpu_pop(); }}")
            lifted += 1
        elif mnem == "fldz":
            lines.append("    ctx->fpu_push(0.0);")
            lifted += 1
        elif mnem == "fld1":
            lines.append("    ctx->fpu_push(1.0);")
            lifted += 1
        elif mnem == "fldpi":
            lines.append("    ctx->fpu_push(3.14159265358979323846);")
            lifted += 1
        elif mnem == "fldln2":
            lines.append("    ctx->fpu_push(0.69314718055994530942);")
            lifted += 1
        elif mnem == "fldl2e":
            lines.append("    ctx->fpu_push(1.44269504088896340736);")
            lifted += 1
        elif mnem == "fldlg2":
            lines.append("    ctx->fpu_push(0.30102999566398119521);")
            lifted += 1
        elif mnem == "fldl2t":
            lines.append("    ctx->fpu_push(3.32192809488736234787);")
            lifted += 1
        elif mnem == "fchs":
            lines.append("    ctx->fpu_st(0) = -ctx->fpu_st(0);")
            lifted += 1
        elif mnem == "fabs":
            lines.append("    ctx->fpu_st(0) = std::fabs(ctx->fpu_st(0));")
            lifted += 1
        elif mnem == "fsqrt":
            lines.append("    ctx->fpu_st(0) = std::sqrt(ctx->fpu_st(0));")
            lifted += 1
        elif mnem == "fsin":
            lines.append("    ctx->fpu_st(0) = std::sin(ctx->fpu_st(0));")
            lifted += 1
        elif mnem == "fcos":
            lines.append("    ctx->fpu_st(0) = std::cos(ctx->fpu_st(0));")
            lifted += 1
        elif mnem == "fsincos":
            lines.append("    { double a = ctx->fpu_st(0); ctx->fpu_st(0) = std::sin(a); ctx->fpu_push(std::cos(a)); }")
            lifted += 1
        elif mnem == "fpatan":
            lines.append("    { double x = ctx->fpu_pop(); ctx->fpu_st(0) = std::atan2(ctx->fpu_st(0), x); }")
            lifted += 1
        elif mnem == "fptan":
            lines.append("    { ctx->fpu_st(0) = std::tan(ctx->fpu_st(0)); ctx->fpu_push(1.0); }")
            lifted += 1
        elif mnem == "fyl2x":
            lines.append("    { double x = ctx->fpu_pop(); ctx->fpu_st(0) = ctx->fpu_st(0) * std::log2(x); }")
            lifted += 1
        elif mnem == "f2xm1":
            lines.append("    ctx->fpu_st(0) = std::exp2(ctx->fpu_st(0)) - 1.0;")
            lifted += 1
        elif mnem == "fscale":
            lines.append("    ctx->fpu_st(0) = std::ldexp(ctx->fpu_st(0), int(std::trunc(ctx->fpu_st(1))));")
            lifted += 1
        elif mnem == "frndint":
            lines.append("    ctx->fpu_st(0) = x86_fpu_round(ctx, ctx->fpu_st(0));")
            lifted += 1
        elif mnem == "fprem":
            lines.append("    ctx->fpu_st(0) = x86_fprem(ctx, ctx->fpu_st(0), ctx->fpu_st(1), false);")
            lifted += 1
        elif mnem == "fprem1":
            lines.append("    ctx->fpu_st(0) = x86_fprem(ctx, ctx->fpu_st(0), ctx->fpu_st(1), true);")
            lifted += 1
        elif mnem == "ftst":
            lines.append("    set_flags_fcom(ctx, ctx->fpu_st(0), 0.0);")
            lifted += 1
        elif mnem in ("fcom", "fcomp", "fucom", "fucomp", "fcomi", "fcomip", "fucomi", "fucomip"):
            pop_s = " (void)ctx->fpu_pop();" if mnem.endswith("p") else ""
            if len(ops) == 0:
                lines.append(f"    set_flags_fcom(ctx, ctx->fpu_st(0), ctx->fpu_st(1));{pop_s}")
                lifted += 1
            elif len(ops) == 1:
                st_i = parse_st_idx(ops[0])
                pm = parse_mem(ops[0])
                if st_i is not None:
                    lines.append(f"    set_flags_fcom(ctx, ctx->fpu_st(0), ctx->fpu_st({st_i}));{pop_s}")
                    lifted += 1
                elif pm:
                    v = f"double(mem_rf32(mem, {pm[2]}))" if pm[0] == "dword" else f"mem_rf64(mem, {pm[2]})"
                    lines.append(f"    set_flags_fcom(ctx, ctx->fpu_st(0), {v});{pop_s}")
                    lifted += 1
            elif len(ops) == 2:
                st_i = parse_st_idx(ops[1])
                if st_i is not None:
                    lines.append(f"    set_flags_fcom(ctx, ctx->fpu_st(0), ctx->fpu_st({st_i}));{pop_s}")
                    lifted += 1
        elif mnem in ("fcompp", "fucompp"):
            lines.append("    set_flags_fcom(ctx, ctx->fpu_st(0), ctx->fpu_st(1)); (void)ctx->fpu_pop(); (void)ctx->fpu_pop();")
            lifted += 1
        elif mnem in ("fnstsw", "fstsw") and len(ops) == 1:
            lines.append(f"    {write_op(ops[0], 'ctx->fpu_sw', 16)}")
            lifted += 1
        elif mnem == "fldcw" and len(ops) == 1:
            lines.append(f"    ctx->fpu_cw = {read_op(ops[0], 16)};")
            lifted += 1
        elif mnem in ("fnstcw", "fstcw") and len(ops) == 1:
            lines.append(f"    {write_op(ops[0], 'ctx->fpu_cw', 16)}")
            lifted += 1
        # --- Control Flow ---
        elif mnem in JCC_COND and len(ops) == 1:
            tm = re.match(r"^0x([0-9a-fA-F]+)$", ops[0])
            if tm:
                tva = int(tm.group(1), 16)
                if tva in local_vas:
                    lines.append(f"    if ({JCC_COND[mnem]}) goto L_{tva:08x};")
                elif tva in FAST_HLE_FNS:
                    lines.append(f"    if ({JCC_COND[mnem]}) {{ fast_sub_{tva:08x}(ctx, mem); return; }}")
                elif tva in known_fns:
                    lines.append(f"    if ({JCC_COND[mnem]}) {{ sub_{tva:08x}(ctx, mem, hle); return; }}")
                else:
                    lines.append(f"    if ({JCC_COND[mnem]}) {{ ctx->tail_target = 0x{tva:08x}u; return; }}")
                lifted += 1
        elif mnem == "jmp" and len(ops) == 1:
            tm = re.match(r"^0x([0-9a-fA-F]+)$", ops[0])
            if tm:
                tva = int(tm.group(1), 16)
                if tva in local_vas:
                    lines.append(f"    goto L_{tva:08x};")
                elif tva in FAST_HLE_FNS:
                    lines.append(f"    fast_sub_{tva:08x}(ctx, mem); return;")
                elif tva in known_fns:
                    lines.append(f"    sub_{tva:08x}(ctx, mem, hle); return;")
                else:
                    lines.append(f"    ctx->tail_target = 0x{tva:08x}u; return;")
                lifted += 1
            else:
                pm = parse_mem(ops[0])
                if pm and re.match(r"^uint32_t\(0x[0-9a-fA-F]+\)$", pm[2]):
                    slot_va = int(pm[2][9:-1], 16)
                    if slot_va in iat_vas:
                        lines.append(f"    hle->dispatch_import(*ctx, 0x{slot_va:08x}u); return;")
                    else:
                        lines.append(f"    ctx->tail_target = mem_r32(mem, 0x{slot_va:08x}u); return;")
                elif pm:
                    jt_targets = resolve_jump_table(pm[3], local_vas, exe_bytes, va_to_off, fn_va)
                    if jt_targets:
                        cases = " ".join(f"case 0x{t:08x}u: goto L_{t:08x};" for t in jt_targets)
                        lines.append(f"    switch (uint32_t jt = {read_op(ops[0])}) {{ {cases} default: ctx->tail_target = jt; return; }}")
                    else:
                        lines.append(f"    ctx->tail_target = {read_op(ops[0])}; return;")
                else:
                    lines.append(f"    ctx->tail_target = {read_op(ops[0])}; return;")
                lifted += 1
        elif mnem == "call" and len(ops) == 1:
            tm = re.match(r"^0x([0-9a-fA-F]+)$", ops[0])
            if tm:
                tva = int(tm.group(1), 16)
                if tva in FAST_HLE_FNS:
                    if tva != 0x004763d0:
                        lines.append(f"    fast_inline_sub_{tva:08x}(ctx, mem);")
                elif tva == 0x004a8a6c:
                    lines.append(f"    if (mem_r32(mem, uint32_t((ctx->eax << 10) + 4u * ctx->edx + 0x2d6fe40u)) == ctx->ecx) {{ ctx->eax = 0u; ctx->ecx = ctx->esi; set_flags_logic<uint32_t>(ctx, 0u); }} else {{ push32(ctx, mem, 0x{va:08x}u); call_recomp(&sub_004a8a6c, ctx, mem, hle); if (ctx->halted) return; }}")
                elif tva == 0x004a8adc:
                    lines.append(f"    if (mem_r32(mem, uint32_t((ctx->eax << 10) + 4u * ctx->edx + 0x2d74040u)) == ctx->ecx) {{ ctx->eax = 0u; ctx->ecx = ctx->esi; set_flags_logic<uint32_t>(ctx, 0u); }} else {{ push32(ctx, mem, 0x{va:08x}u); call_recomp(&sub_004a8adc, ctx, mem, hle); if (ctx->halted) return; }}")
                elif tva == 0x004a8b78:
                    lines.append(f"    if (mem_r32(mem, uint32_t(4u * ctx->eax + 0x2d6fa40u)) == ctx->edx) {{ ctx->eax = 0u; ctx->ecx = ctx->esi; set_flags_logic<uint32_t>(ctx, 0u); }} else {{ push32(ctx, mem, 0x{va:08x}u); call_recomp(&sub_004a8b78, ctx, mem, hle); if (ctx->halted) return; }}")
                elif tva in known_fns:
                    lines.append(f"    push32(ctx, mem, 0x{va:08x}u); call_recomp(&sub_{tva:08x}, ctx, mem, hle); if (ctx->halted) return;")
                else:
                    lines.append(f"    push32(ctx, mem, 0x{va:08x}u); hle->dispatch_indirect(*ctx, 0x{tva:08x}u); if (ctx->halted) return;")
                lifted += 1
            else:
                pm = parse_mem(ops[0])
                if pm and re.match(r"^uint32_t\(0x[0-9a-fA-F]+\)$", pm[2]):
                    slot_va = int(pm[2][9:-1], 16)
                    if slot_va in iat_vas:
                        lines.append(f"    push32(ctx, mem, 0x{va:08x}u); hle->dispatch_import(*ctx, 0x{slot_va:08x}u); if (ctx->halted) return;")
                    else:
                        lines.append(f"    push32(ctx, mem, 0x{va:08x}u); hle->dispatch_indirect(*ctx, mem_r32(mem, 0x{slot_va:08x}u)); if (ctx->halted) return;")
                else:
                    # Evaluate target before push32 so call [esp + disp] reads pre-push stack slot.
                    lines.append(f"    {{ uint32_t ct = {read_op(ops[0])}; push32(ctx, mem, 0x{va:08x}u); hle->dispatch_indirect(*ctx, ct); if (ctx->halted) return; }}")
                lifted += 1
        elif mnem in ("ret", "rep_ret", "repz_ret", "repe_ret"):
            imm = parse_imm(ops[0]) if ops else 0
            lines.append(f"    (void)pop32(ctx, mem); ctx->esp += {imm}u; return;")
            lifted += 1
        elif mnem == "xgetbv":
            lines.append("    ctx->eax = 0u; ctx->edx = 0u;")
            lifted += 1
        elif mnem == "fxsave":
            lifted += 1
        elif mnem == "rcpps" and len(ops) == 2:
            lines.append(f"    {{ XmmReg s = {read_xmm(ops[1])}, r{{}}; for(int i=0;i<4;++i) r.f32[i] = 1.0f / s.f32[i]; {write_xmm(ops[0], 'r')} }}")
            lifted += 1
        elif mnem == "roundsd" and len(ops) == 3:
            lines.append(f"    {write_f64(ops[0], f'x86_round_imm(ctx, {read_f64(ops[1])}, {parse_imm(ops[2])}u)')}")
            lifted += 1
        elif mnem == "shufpd" and len(ops) == 3:
            imm = parse_imm(ops[2])
            lines.append(f"    {{ XmmReg a = {read_xmm(ops[0])}, b = {read_xmm(ops[1])}, r{{}}; r.f64[0] = a.f64[{imm & 1}]; r.f64[1] = b.f64[{(imm >> 1) & 1}]; {write_xmm(ops[0], 'r')} }}")
            lifted += 1
        elif mnem == "pshuflw" and len(ops) == 3:
            imm = parse_imm(ops[2])
            lines.append(f"    {{ XmmReg a = {read_xmm(ops[1])}, r = a; for(int i=0;i<4;++i) r.u16[i] = a.u16[({imm}u >> (i*2)) & 3u]; {write_xmm(ops[0], 'r')} }}")
            lifted += 1
        elif mnem == "pmaxsw" and len(ops) == 2:
            lines.append(f"    {{ XmmReg a = {read_xmm(ops[0])}, b = {read_xmm(ops[1])}, r{{}}; for(int i=0;i<8;++i) r.i16[i] = a.i16[i] > b.i16[i] ? a.i16[i] : b.i16[i]; {write_xmm(ops[0], 'r')} }}")
            lifted += 1
        elif mnem in ("repe_cmpsw", "repz_cmpsw", "rep_cmpsw"):
            lines.append("    { uint32_t d = ctx->df ? uint32_t(-2) : 2u; while (ctx->ecx) { uint16_t a = mem_r16(mem, ctx->esi), b = mem_r16(mem, ctx->edi); ctx->esi += d; ctx->edi += d; --ctx->ecx; set_flags_sub<uint16_t>(ctx, a, b, uint16_t(a - b)); if (!ctx->zf) break; } }")
            lifted += 1
        # --- String ops (DF-aware, block fast-path for forward non-self-overlapping ops) ---
        elif mnem == "rep_movsd":
            lines.append("    { uint32_t c = ctx->ecx; if (c) { uint64_t nb = uint64_t(c) * 4ull; if (!ctx->df && nb <= GuestArena::kArenaSize && guest_in_bounds(ctx->edi, uint32_t(nb)) && guest_in_bounds(ctx->esi, uint32_t(nb)) && (ctx->edi <= ctx->esi || uint64_t(ctx->edi) >= uint64_t(ctx->esi) + nb)) { std::memmove(guest_ptr(mem, ctx->edi), guest_ptr(mem, ctx->esi), size_t(nb)); ctx->esi += uint32_t(nb); ctx->edi += uint32_t(nb); ctx->ecx = 0u; } else { uint32_t d = ctx->df ? uint32_t(-4) : 4u; while (ctx->ecx) { mem_w32(mem, ctx->edi, mem_r32(mem, ctx->esi)); ctx->esi += d; ctx->edi += d; --ctx->ecx; } } } }")
            lifted += 1
        elif mnem == "rep_movsw":
            lines.append("    { uint32_t c = ctx->ecx; if (c) { uint64_t nb = uint64_t(c) * 2ull; if (!ctx->df && nb <= GuestArena::kArenaSize && guest_in_bounds(ctx->edi, uint32_t(nb)) && guest_in_bounds(ctx->esi, uint32_t(nb)) && (ctx->edi <= ctx->esi || uint64_t(ctx->edi) >= uint64_t(ctx->esi) + nb)) { std::memmove(guest_ptr(mem, ctx->edi), guest_ptr(mem, ctx->esi), size_t(nb)); ctx->esi += uint32_t(nb); ctx->edi += uint32_t(nb); ctx->ecx = 0u; } else { uint32_t d = ctx->df ? uint32_t(-2) : 2u; while (ctx->ecx) { mem_w16(mem, ctx->edi, mem_r16(mem, ctx->esi)); ctx->esi += d; ctx->edi += d; --ctx->ecx; } } } }")
            lifted += 1
        elif mnem == "rep_movsb":
            lines.append("    { uint32_t c = ctx->ecx; if (c) { if (!ctx->df && guest_in_bounds(ctx->edi, c) && guest_in_bounds(ctx->esi, c) && (ctx->edi <= ctx->esi || uint64_t(ctx->edi) >= uint64_t(ctx->esi) + c)) { std::memmove(guest_ptr(mem, ctx->edi), guest_ptr(mem, ctx->esi), size_t(c)); ctx->esi += c; ctx->edi += c; ctx->ecx = 0u; } else { uint32_t d = ctx->df ? uint32_t(-1) : 1u; while (ctx->ecx) { mem_w8(mem, ctx->edi, mem_r8(mem, ctx->esi)); ctx->esi += d; ctx->edi += d; --ctx->ecx; } } } }")
            lifted += 1
        elif mnem == "rep_stosd":
            lines.append("    { uint32_t c = ctx->ecx; if (c) { uint64_t nb = uint64_t(c) * 4ull; if (!ctx->df && nb <= GuestArena::kArenaSize && guest_in_bounds(ctx->edi, uint32_t(nb))) { uint8_t* p = guest_ptr(mem, ctx->edi); if (ctx->eax == 0u) { std::memset(p, 0, size_t(nb)); } else { uint32_t v = ctx->eax; for (uint32_t i = 0; i < c; ++i) std::memcpy(p + size_t(i) * 4u, &v, 4u); } ctx->edi += uint32_t(nb); ctx->ecx = 0u; } else { uint32_t d = ctx->df ? uint32_t(-4) : 4u; while (ctx->ecx) { mem_w32(mem, ctx->edi, ctx->eax); ctx->edi += d; --ctx->ecx; } } } }")
            lifted += 1
        elif mnem == "rep_stosw":
            lines.append("    { uint32_t c = ctx->ecx; if (c) { uint64_t nb = uint64_t(c) * 2ull; if (!ctx->df && nb <= GuestArena::kArenaSize && guest_in_bounds(ctx->edi, uint32_t(nb))) { uint8_t* p = guest_ptr(mem, ctx->edi); uint16_t v = uint16_t(ctx->eax); if (v == 0u) { std::memset(p, 0, size_t(nb)); } else { for (uint32_t i = 0; i < c; ++i) std::memcpy(p + size_t(i) * 2u, &v, 2u); } ctx->edi += uint32_t(nb); ctx->ecx = 0u; } else { uint32_t d = ctx->df ? uint32_t(-2) : 2u; while (ctx->ecx) { mem_w16(mem, ctx->edi, uint16_t(ctx->eax)); ctx->edi += d; --ctx->ecx; } } } }")
            lifted += 1
        elif mnem == "rep_stosb":
            lines.append("    { uint32_t c = ctx->ecx; if (c) { if (!ctx->df && guest_in_bounds(ctx->edi, c)) { std::memset(guest_ptr(mem, ctx->edi), uint8_t(ctx->eax), size_t(c)); ctx->edi += c; ctx->ecx = 0u; } else { uint32_t d = ctx->df ? uint32_t(-1) : 1u; while (ctx->ecx) { mem_w8(mem, ctx->edi, uint8_t(ctx->eax)); ctx->edi += d; --ctx->ecx; } } } }")
            lifted += 1
        elif mnem == "stosd":
            lines.append("    { mem_w32(mem, ctx->edi, ctx->eax); ctx->edi += ctx->df ? uint32_t(-4) : 4u; }")
            lifted += 1
        elif mnem == "stosb":
            lines.append("    { mem_w8(mem, ctx->edi, uint8_t(ctx->eax)); ctx->edi += ctx->df ? uint32_t(-1) : 1u; }")
            lifted += 1
        elif mnem == "movsd":
            lines.append("    { uint32_t d = ctx->df ? uint32_t(-4) : 4u; mem_w32(mem, ctx->edi, mem_r32(mem, ctx->esi)); ctx->esi += d; ctx->edi += d; }")
            lifted += 1
        elif mnem == "movsb":
            lines.append("    { uint32_t d = ctx->df ? uint32_t(-1) : 1u; mem_w8(mem, ctx->edi, mem_r8(mem, ctx->esi)); ctx->esi += d; ctx->edi += d; }")
            lifted += 1
        elif mnem in ("repne_scasb", "repnz_scasb"):
            lines.append("    { uint32_t d = ctx->df ? uint32_t(-1) : 1u; uint8_t al = uint8_t(ctx->eax); while (ctx->ecx) { uint8_t b = mem_r8(mem, ctx->edi); ctx->edi += d; --ctx->ecx; set_flags_sub<uint8_t>(ctx, al, b, uint8_t(al - b)); if (ctx->zf) break; } }")
            lifted += 1
        elif mnem in ("repe_cmpsb", "repz_cmpsb"):
            lines.append("    { uint32_t d = ctx->df ? uint32_t(-1) : 1u; while (ctx->ecx) { uint8_t a = mem_r8(mem, ctx->esi), b = mem_r8(mem, ctx->edi); ctx->esi += d; ctx->edi += d; --ctx->ecx; set_flags_sub<uint8_t>(ctx, a, b, uint8_t(a - b)); if (!ctx->zf) break; } }")
            lifted += 1
        elif mnem in ("fiadd", "fisub", "fisubr", "fimul", "fidiv", "fidivr") and len(ops) == 1:
            pm = parse_mem(ops[0])
            if pm:
                v = f"double(int16_t(mem_r16(mem, {pm[2]})))" if pm[0] == "word" else f"double(int32_t(mem_r32(mem, {pm[2]})))"
                if mnem == "fisubr":
                    lines.append(f"    ctx->fpu_st(0) = ({v}) - ctx->fpu_st(0);")
                elif mnem == "fidivr":
                    lines.append(f"    ctx->fpu_st(0) = ({v}) / ctx->fpu_st(0);")
                else:
                    op_c = {"fiadd": "+", "fisub": "-", "fimul": "*", "fidiv": "/"}[mnem]
                    lines.append(f"    ctx->fpu_st(0) = ctx->fpu_st(0) {op_c} ({v});")
                lifted += 1
        elif mnem in ("movlps", "movlpd") and len(ops) == 2:
            if ops[0].startswith("xmm"):
                pm = parse_mem(ops[1])
                if pm:
                    lines.append(f"    {{ XmmReg t = {read_xmm(ops[0])}; t.u64[0] = mem_r64(mem, {pm[2]}); {write_xmm(ops[0], 't')} }}")
                    lifted += 1
            else:
                pm = parse_mem(ops[0])
                if pm:
                    lines.append(f"    mem_w64(mem, {pm[2]}, ({read_xmm(ops[1])}).u64[0]);")
                    lifted += 1
        elif mnem in ("movhps", "movhpd") and len(ops) == 2:
            if ops[0].startswith("xmm"):
                pm = parse_mem(ops[1])
                if pm:
                    lines.append(f"    {{ XmmReg t = {read_xmm(ops[0])}; t.u64[1] = mem_r64(mem, {pm[2]}); {write_xmm(ops[0], 't')} }}")
                    lifted += 1
            else:
                pm = parse_mem(ops[0])
                if pm:
                    lines.append(f"    mem_w64(mem, {pm[2]}, ({read_xmm(ops[1])}).u64[1]);")
                    lifted += 1
        elif mnem == "stosw":
            lines.append("    { mem_w16(mem, ctx->edi, uint16_t(ctx->eax)); ctx->edi += ctx->df ? uint32_t(-2) : 2u; }")
            lifted += 1
        elif mnem == "movsw":
            lines.append("    { uint32_t d = ctx->df ? uint32_t(-2) : 2u; mem_w16(mem, ctx->edi, mem_r16(mem, ctx->esi)); ctx->esi += d; ctx->edi += d; }")
            lifted += 1

        if lifted == prev_lifted:
            lines.append(f"    // UNLIFTED: {mnem} {', '.join(ops)}")

        # If a non-terminating instruction sits at a discontinuity in ordered_indices, bridge fallthrough explicitly.
        if mnem not in ("ret", "rep_ret", "repz_ret", "repe_ret", "jmp", "ud2", "int3"):
            cur_global = ordered_indices[pos_in_fn]
            next_global = ordered_indices[pos_in_fn + 1] if pos_in_fn + 1 < len(ordered_indices) else -1
            if cur_global + 1 != next_global and cur_global + 1 < len(all_insns):
                nva = all_insns[cur_global + 1][0]
                if nva in local_vas:
                    lines.append(f"    goto L_{nva:08x};")
                elif nva in FAST_HLE_FNS:
                    lines.append(f"    fast_sub_{nva:08x}(ctx, mem); return;")
                elif nva in known_fns:
                    lines.append(f"    sub_{nva:08x}(ctx, mem, hle); return;")
                else:
                    lines.append(f"    ctx->tail_target = 0x{nva:08x}u; return;")

        per_insn.append((va, mnem, lines))

    # Collect actually referenced labels inside this function.
    ref_labels = set()
    if entry_jump is not None:
        ref_labels.add(fn_va)
    for _, _, ilines in per_insn:
        for ln in ilines:
            for m in _LABEL_REF_RE.finditer(ln):
                ref_labels.add(int(m.group(1), 16))

    # Conservative backward dead-flag liveness within each straight-line basic block.
    n = len(per_insn)
    flags_needed = [True] * n
    flags_live = True
    for i in range(n - 1, -1, -1):
        if i + 1 < n:
            if ordered_indices[i + 1] != ordered_indices[i] + 1:
                flags_live = True
            elif per_insn[i + 1][0] in ref_labels:
                flags_live = True
        va_i, mnem_i, ilines_i = per_insn[i]
        flags_needed[i] = flags_live
        if len(ilines_i) > 1:
            # Explicit discontinuity fallthrough appended -> conservative.
            flags_live = True
        elif mnem_i in FULL_FLAG_KILL_MNEMS:
            flags_live = False
        elif mnem_i in PARTIAL_FLAG_WRITE_MNEMS or mnem_i in FLAG_SAFE_PASSTHROUGH_MNEMS:
            pass
        else:
            flags_live = True

    has_tail_call = (fn_va in (0x0052807d, 0x00528130, 0x0052c2ce)) or any(
        ("(ctx, mem, hle); return;" in ln) for _, _, il in per_insn for ln in il
    )
    direct_replace_fns = {
        0x00465ac0: "    (void)hle;\n    fast_sub_00465ac0_dispatch(ctx, mem);",
        0x00474ae0: "    (void)hle;\n    fast_sub_00474ae0(ctx, mem);",
        0x00478850: "    (void)hle;\n    fast_sub_00478850(ctx, mem);",
        0x004a70dc: "    fast_sub_004a70dc(ctx, mem, hle);",
        0x004a8a6c: "    fast_sub_004a8a6c(ctx, mem, hle);",
        0x004a8adc: "    fast_sub_004a8adc(ctx, mem, hle);",
        0x004a8b40: "    fast_sub_004a8b40(ctx, mem, hle);",
        0x004a8b78: "    fast_sub_004a8b78(ctx, mem, hle);",
        0x004aa160: "    fast_sub_004aa160_dispatch(ctx, mem, hle, &sub_004a8c2c, &sub_00402410);",
        0x0053534c: "    fast_sub_0053534c_dispatch(ctx, mem, hle, &sub_0044db00);",
    }
    if fn_va in direct_replace_fns:
        return (
            f"{sig}\n    ZWEINX_PROF_SCOPE({fn_id}u, 0x{fn_va:08x}u);\n"
            f"{direct_replace_fns[fn_va]}\n}}\n",
            lifted,
            total,
        )
    if fn_va == 0x0045a600:
        out_lines = [sig.replace("void sub_0045a600(", "static void sub_0045a600_leaf(")]
    elif fn_va == 0x00452210:
        out_lines = [sig.replace("void sub_00452210(", "static void sub_00452210_leaf(")]
    elif fn_va == 0x00465b10:
        out_lines = [sig.replace("void sub_00465b10(", "static void sub_00465b10_leaf(")]
    elif fn_va == 0x00456bb0:
        out_lines = [
            sig,
            f"    ZWEINX_PROF_SCOPE({fn_id}u, 0x{fn_va:08x}u);",
            "    fast_sub_00456bb0_dispatch(ctx, mem, hle, &sub_00493e00, &sub_004aa160);",
            "    return;",
            "}",
            "",
            sig.replace("void sub_00456bb0(", "[[maybe_unused]] static void sub_00456bb0_orig_unused("),
        ]
    else:
        out_lines = [sig] if has_tail_call else [sig, f"    ZWEINX_PROF_SCOPE({fn_id}u, 0x{fn_va:08x}u);"]
    hook_labels = {
        0x0040f790: (0x0040fcd6, 0x0040fe19),
        0x00457960: (0x0045a0dc, 0x00458eee, 0x00458a09, 0x0045a0d1, 0x00459baa),
        0x00494d2c: (0x004a3d41, 0x004a4326, 0x004a4340, 0x004a4443, 0x004a5256, 0x004a5359, 0x004a6149),
        0x00530220: (0x0053032c, 0x005304cd),
        0x0055b1b0: (0x0055b1c3, 0x0055b22b),
    }
    ref_labels.update(hook_labels.get(fn_va, ()))
    if fn_va == 0x00483050:
        out_lines.append("    if (fast_d3d9_try_astc_00483050(ctx, mem, hle)) return;")
    if entry_jump is not None:
        out_lines.append(entry_jump)
    for i, (va_i, mnem_i, ilines_i) in enumerate(per_insn):
        prev3_va = per_insn[i - 3][0] if i >= 3 else None
        prev5_va = per_insn[i - 5][0] if i >= 5 else None
        if fn_va == 0x00457960 and prev3_va == 0x00458404:
            out_lines.append("L_fast_457960_hit_interior:;")
        elif fn_va == 0x00457960 and prev3_va == 0x004595a5:
            out_lines.append("L_fast_457960_nosph_hit_interior:;")
        elif fn_va == 0x0055b1b0 and prev5_va in (0x0055b1c7, 0x0055b22f):
            skip_label = 0x0055b1c3 if prev5_va == 0x0055b1c7 else 0x0055b22b
            out_lines.append(
                "    { const uint16_t sid = mem_r16(mem, uint32_t(ctx->esi + 0x4)); "
                f"if (!(sid > 0x3e8u || (sid >= 0x2acu && sid <= 0x2b0u))) goto L_{skip_label:08x}; }}"
            )
        if va_i in ref_labels:
            out_lines.append(f"L_{va_i:08x}:;")
        if fn_va == 0x00457960 and va_i == 0x00457e2c:
            out_lines.append("    if (fast_sub_00457960_skip_submeshes(ctx, mem)) goto L_0045a0dc;")
        elif fn_va == 0x00457960 and va_i == 0x00457ee0:
            out_lines.extend([
                "    switch (fast_sub_00457960_advance_to_hit(ctx, mem)) {",
                "        case 0: goto L_00458eee;",
                "        case 1: goto L_fast_457960_hit_interior;",
                "        case 2: goto L_00458a09;",
                "        default: break;",
                "    }",
            ])
        elif fn_va == 0x00457960 and va_i == 0x00458f23:
            out_lines.extend([
                "    switch (fast_sub_00457960_nosph_advance_to_hit(ctx, mem)) {",
                "        case 0: goto L_0045a0d1;",
                "        case 1: goto L_fast_457960_nosph_hit_interior;",
                "        case 2: goto L_00459baa;",
                "        default: break;",
                "    }",
            ])
        elif fn_va == 0x0040f790 and va_i == 0x0040fb59:
            out_lines.append("    if (fast_sub_0040f790_find_next_entity(ctx, mem)) goto L_0040fcd6;")
            out_lines.append("    goto L_0040fe19;")
        elif fn_va == 0x0045a600 and va_i == 0x0045b313:
            out_lines.extend([
                "    ctx->eax = 0xfffffffdu;",
                "    ctx->edi = uint32_t(mem_r32(mem, uint32_t(ctx->ebp - 0x2e0)));",
                "    ctx->esi = uint32_t(mem_r32(mem, uint32_t(ctx->ebp - 0x2dc)));",
                "    ctx->ecx = uint32_t(mem_r32(mem, uint32_t(ctx->ebp - 0xc)));",
                "    mem_w32(mem, ctx->fs_base + (uint32_t(0x0)), uint32_t(ctx->ecx));",
                "    ctx->esp = ctx->ebp; ctx->ebp = pop32(ctx, mem);",
                "    ctx->esp = uint32_t(ctx->ebx);",
                "    ctx->ebx = uint32_t(pop32(ctx, mem));",
                "    (void)pop32(ctx, mem); ctx->esp += 56u; return;",
            ])
        elif fn_va == 0x0045c890 and va_i == 0x0045cd11:
            out_lines.append("    if (fast_sub_0045c890_skip_spheres_neon(ctx, mem)) goto L_0045d5a0;")
        elif fn_va == 0x0044c3d0 and va_i == 0x0044c7f8:
            out_lines.append("    if (fast_sub_0044c3d0_skip_spheres_neon(ctx, mem)) goto L_0044d006;")
        elif fn_va == 0x00453d40 and va_i == 0x004540df:
            out_lines.append("    if (fast_sub_00453d40_skip_spheres(ctx, mem)) goto L_004545b4;")
        elif fn_va == 0x00454880 and va_i == 0x00454bc4:
            out_lines.append("    if (fast_sub_00454880_skip_spheres(ctx, mem)) goto L_00455099;")
        elif fn_va == 0x00494d2c and va_i == 0x004a3d41:
            out_lines.append("    if (fast_sub_00494d2c_cull_submeshes(ctx, mem) == 0) goto L_004a6149;")
            out_lines.append("    goto L_004a4326;")
        elif fn_va == 0x00494d2c and va_i == 0x004a4340:
            out_lines.append(
                "    fast_upload_8_bones_direct(mem, hle, mem_r32(mem, uint32_t(ctx->ebp - 0x39f4)), "
                "int32_t(mem_r32(mem, uint32_t(ctx->ebp - 0x39ec))), mem_r32(mem, uint32_t(ctx->ebx + 0x8)));"
            )
            out_lines.append("    goto L_004a4443;")
        elif fn_va == 0x00494d2c and va_i == 0x004a5256:
            out_lines.append(
                "    fast_upload_8_bones_direct(mem, hle, mem_r32(mem, uint32_t(ctx->ebp - 0x39f4)), "
                "int32_t(mem_r32(mem, uint32_t(ctx->ebp - 0x39ec))), mem_r32(mem, uint32_t(ctx->ebx + 0x8)));"
            )
            out_lines.append("    goto L_004a5359;")
        elif fn_va in (0x0052807d, 0x00528130) and va_i == 0x0052c201:
            out_lines.append("    normalize_30hz_subgate_0052c201(mem);")
        elif fn_va == 0x00530220 and va_i == 0x0053031f:
            out_lines.append("    if (allow_manual_camera_0053031f(mem)) goto L_0053032c;")
            out_lines.append("    goto L_005304cd;")
        if fn_va == 0x00531bc4 and ilines_i and "push32(ctx, mem, 0x00534ec7u); call_recomp(&sub_00418520" in ilines_i[0]:
            out_lines.append("    { PortableTvCameraGuard portable_tv_cam_guard(mem);")
        if fn_va == 0x00530220 and ilines_i and "mem_rf32(mem, uint32_t(0x34a22a4))" in ilines_i[0]:
            out_lines.append("    ctx->xmm[0].f32[0] = active_player_camera_reset_yaw_005303dd(mem);")
            out_lines.extend(ilines_i[1:])
        elif fn_va == 0x00465b10 and ilines_i and "call_recomp(&sub_005620c0" in ilines_i[0]:
            out_lines.append("    ctx->esp = uint32_t(ctx->esp - ctx->eax);")
            out_lines.extend(ilines_i[1:])
        elif fn_va == 0x00494d2c and ilines_i and "hle->dispatch_indirect(*ctx, ct);" in ilines_i[0]:
            ln0 = ilines_i[0]
            if "+ 0x178)" in ln0:
                out_lines.append("    fast_d3d9_com_set_vs_const_f(ctx, mem, hle);")
                out_lines.extend(ilines_i[1:])
            elif "+ 0xe8)" in ln0:
                out_lines.append("    fast_d3d9_com_get_rs(ctx, mem, hle);")
                out_lines.extend(ilines_i[1:])
            elif "+ 0xe4)" in ln0:
                out_lines.append("    fast_d3d9_com_set_rs(ctx, mem, hle);")
                out_lines.extend(ilines_i[1:])
            elif "+ 0x148)" in ln0:
                out_lines.append("    fast_d3d9_com_draw_indexed(ctx, mem, hle);")
                out_lines.extend(ilines_i[1:])
            else:
                out_lines.extend(ilines_i)
        elif not flags_needed[i] and ilines_i and (mnem_i in FULL_FLAG_KILL_MNEMS or mnem_i in PARTIAL_FLAG_WRITE_MNEMS):
            out_lines.append(_strip_dead_flags(mnem_i, ilines_i[0]))
            out_lines.extend(ilines_i[1:])
        else:
            out_lines.extend(ilines_i)
        if fn_va == 0x00531bc4 and ilines_i and "push32(ctx, mem, 0x00535068u); call_recomp(&sub_00406250" in ilines_i[0]:
            out_lines.append("    }")
    out_lines.append("}")
    if fn_va == 0x0045a600:
        out_lines.append("")
        out_lines.append(sig)
        out_lines.append(f"    ZWEINX_PROF_SCOPE({fn_id}u, 0x{fn_va:08x}u);")
        out_lines.append("    fast_sub_0045a600_dispatch(ctx, mem, hle, &sub_0045a600_leaf);")
        out_lines.append("}")
    elif fn_va == 0x00465b10:
        out_lines.append("")
        out_lines.append(sig)
        out_lines.append(f"    ZWEINX_PROF_SCOPE({fn_id}u, 0x{fn_va:08x}u);")
        out_lines.append("    fast_sub_00465b10_dispatch(ctx, mem, hle, &sub_00465b10_leaf);")
        out_lines.append("}")
    elif fn_va == 0x00452210:
        out_lines.append("")
        out_lines.append(sig)
        out_lines.append(f"    ZWEINX_PROF_SCOPE({fn_id}u, 0x{fn_va:08x}u);")
        out_lines.append(
            "    fast_sub_00452210_dispatch(ctx, mem, hle, &sub_00452210_leaf, "
            "&sub_00493e00, &sub_004ab6d0, &sub_004a70d0, &sub_00494ca0, &sub_004a92a0, &sub_004535fc);"
        )
        out_lines.append("}")
    return "\n".join(out_lines) + "\n", lifted, total


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("exe", type=Path)
    ap.add_argument("out_dir", type=Path)
    ap.add_argument("--limit", type=int, default=0, help="Limit emitted functions (0 = all)")
    ap.add_argument("--chunk-size", type=int, default=250)
    args = ap.parse_args()

    exe_bytes = args.exe.read_bytes()
    ep_va, iat_vas, secs, va_to_off = parse_pe(exe_bytes)
    exec_ranges = [(s["va"], s["va"] + s["vsz"]) for s in secs if s["exec"]]
    insns, direct_calls, direct_jmps, imm_refs, data_ptr_cands = disassemble_all(args.exe, exec_ranges, secs, exe_bytes, va_to_off)

    fn_starts, va_to_idx = discover_functions(exe_bytes, secs, ep_va, insns, direct_calls, direct_jmps, imm_refs, data_ptr_cands)
    if args.limit > 0:
        fn_starts = fn_starts[:args.limit]
    known_fns = set(fn_starts)

    args.out_dir.mkdir(parents=True, exist_ok=True)
    # Remove stale chunk files if chunk count shrinks.
    for old in args.out_dir.glob("recomp_chunk_*.cpp"):
        old.unlink()

    header_decls = [
        "#pragma once",
        '#include "runtime/guest_cpu.hpp"',
        '#include "runtime/recomp_fastmath.hpp"',
        '#include "runtime/recomp_fast_collision.hpp"',
        '#include "runtime/recomp_fast_draw.hpp"',
        '#include "runtime/recomp_fast_scene.hpp"',
        '#include "runtime/recomp_profiler.hpp"',
        "namespace zweinx::recomp {",
        "using namespace zweinx::runtime;",
        "void register_all_functions(HleDispatcher& hle);",
    ]
    for fva in fn_starts:
        header_decls.append(f"void sub_{fva:08x}(GuestCtx* __restrict ctx, uint8_t* __restrict mem, HleDispatcher* __restrict hle);")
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
            ordered, fn_slice = collect_function_insns(fva, insns, va_to_idx, known_fns, exe_bytes, va_to_off)
            local_vas = {v for v, _, _ in fn_slice}
            code, lft, tot = lift_function_body(fva, ordered, fn_slice, insns, local_vas, known_fns, iat_vas, exe_bytes, va_to_off, ci + bi)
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
    (args.out_dir / "recomp_stats.json").write_text(json.dumps(stats), encoding="utf-8")
    print(json.dumps(stats))


if __name__ == "__main__":
    main()
