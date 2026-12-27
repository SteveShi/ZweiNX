#!/usr/bin/env python3
"""Build a Switch Update/Patch NSP (01005a5745492800) with BKTR RomFS redirection.

Supports two modes:
1. Fast ExeFS-only mode (default): builds an 80 KiB generation-zero BKTR
   passthrough section redirecting 100% of RomFS reads to the Base Program NCA.
2. Delta RomFS mode (--romfs-dir): builds an updated RomFS via hacPack, diffs
   files against the Base Program NCA RomFS, redirects unchanged byte ranges
   to Base storage 0, and packs only changed files/metadata into Patch storage 1.
"""

import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

NODE_SIZE = 0x4000
CHUNK_SIZE = 4 * 1024 * 1024
ROMFS_END = 0xFFFFFFFF
EXPECTED_BASE_TITLE_ID = 0x01005A5745492000
EXPECTED_PATCH_TITLE_ID = 0x01005A5745492800


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            block = f.read(CHUNK_SIZE)
            if not block:
                break
            h.update(block)
    return h.hexdigest()


def copy_region(src, dst, offset: int, size: int) -> None:
    src.seek(offset)
    remaining = size
    while remaining > 0:
        block = src.read(min(remaining, CHUNK_SIZE))
        if not block:
            raise ValueError("Truncated input region while copying")
        dst.write(block)
        remaining -= len(block)


def regions_equal(left, right, left_offset: int, right_offset: int, size: int) -> bool:
    left.seek(left_offset)
    right.seek(right_offset)
    remaining = size
    while remaining > 0:
        count = min(remaining, CHUNK_SIZE)
        a = left.read(count)
        b = right.read(count)
        if len(a) != count or a != b:
            return False
        remaining -= count
    return True


def unpack_nsp(path: Path, directory: Path) -> None:
    directory.mkdir(parents=True, exist_ok=True)
    with path.open("rb") as stream:
        magic, count, names_size, _ = struct.unpack("<4sIII", stream.read(16))
        if magic != b"PFS0" or count < 1:
            raise ValueError(f"Invalid NSP PFS0 header: {path}")
        entries = [struct.unpack("<QQI4x", stream.read(24)) for _ in range(count)]
        names = stream.read(names_size)
        data_start = stream.tell()
        for offset, size, name_offset in entries:
            end = names.index(0, name_offset)
            name = names[name_offset:end].decode("utf-8")
            if Path(name).name != name or not name.endswith(".nca"):
                raise ValueError(f"Unexpected NSP member: {name}")
            target = directory / name
            with target.open("wb") as out:
                copy_region(stream, out, data_start + offset, size)
            if sha256_file(target)[:32] != name[:32]:
                raise ValueError(f"NCA content ID mismatch for {name}")


def write_nsp(paths, output: Path) -> None:
    names = b""
    entries = []
    cursor = 0
    for path in paths:
        size = path.stat().st_size
        entries.append(struct.pack("<QQI4x", cursor, size, len(names)))
        names += path.name.encode("utf-8") + b"\0"
        cursor += size
    pad_len = (-(16 + 24 * len(paths) + len(names))) % 32
    names += bytes(pad_len)
    output.parent.mkdir(parents=True, exist_ok=True)
    with output.open("wb") as stream:
        stream.write(b"PFS0" + struct.pack("<III", len(paths), len(names), 0))
        stream.write(b"".join(entries) + names)
        for path in paths:
            with path.open("rb") as src:
                shutil.copyfileobj(src, stream, CHUNK_SIZE)


def build_bucket_tree(entries, total_size: int, entry_fmt: str) -> bytes:
    if not entries:
        raise ValueError("BucketTree requires at least one entry")
    entry_size = struct.calcsize(entry_fmt)
    max_per_leaf = (NODE_SIZE - 16) // entry_size
    max_offsets_l1 = (NODE_SIZE - 16) // 8
    chunks = [entries[i : i + max_per_leaf] for i in range(0, len(entries), max_per_leaf)]
    if len(chunks) > max_offsets_l1:
        raise ValueError(f"BucketTree exceeds single L1 node capacity ({len(chunks)} buckets)")

    root_parts = [struct.pack("<IIQ", 0, len(chunks), total_size)]
    for chunk in chunks:
        root_parts.append(struct.pack("<Q", chunk[0][0]))
    root = b"".join(root_parts).ljust(NODE_SIZE, b"\0")

    leaves = []
    for idx, chunk in enumerate(chunks):
        end_off = chunks[idx + 1][0][0] if idx + 1 < len(chunks) else total_size
        leaf = struct.pack("<IIQ", idx, len(chunk), end_off)
        leaf += b"".join(struct.pack(entry_fmt, *entry) for entry in chunk)
        leaves.append(leaf.ljust(NODE_SIZE, b"\0"))
    return root + b"".join(leaves)


def build_passthrough_bktr(base_header: bytes, work: Path):
    base_fs = base_header[0x600:0x800]
    if base_fs[:5] != bytes((2, 0, 0, 3, 3)) or base_fs[8:12] != b"IVFC":
        raise ValueError("Base Program NCA Section 1 is not an encrypted IVFC RomFS")
    sec1_start, sec1_end = struct.unpack_from("<II", base_header, 0x250)
    base_sec1_size = (sec1_end - sec1_start) * 0x200
    lvl5_off, lvl5_size = struct.unpack_from("<QQ", base_fs, 8 + 16 + 5 * 24)
    if base_sec1_size <= 0 or lvl5_off + lvl5_size > base_sec1_size:
        raise ValueError("Invalid Base Section 1 IVFC bounds")

    indirect_offset = NODE_SIZE
    indirect_tree = build_bucket_tree([(0, 0, 0)], base_sec1_size, "<QQI")
    aes_offset = indirect_offset + len(indirect_tree)
    aes_tree = build_bucket_tree([(0, 0, 0)], aes_offset, "<QII")

    section_path = work / "bktr.section"
    with section_path.open("wb") as out:
        out.write(bytes(indirect_offset))
        out.write(indirect_tree)
        out.write(aes_tree)

    fs = bytearray(base_fs)
    fs[4] = 4  # NcaFsHeader::EncryptionType::AesCtrEx / CRYPT_BKTR
    struct.pack_into("<QQ4sIII", fs, 0x100, indirect_offset, len(indirect_tree), b"BKTR", 1, 1, 0)
    struct.pack_into("<QQ4sIII", fs, 0x120, aes_offset, len(aes_tree), b"BKTR", 1, 1, 0)
    fs[0x140:0x200] = bytes(0xC0)
    (work / "bktr.fsheader").write_bytes(fs)

    return {
        "mode": "exefs-only-passthrough",
        "virtual_bytes": base_sec1_size,
        "base_bytes_reused": base_sec1_size,
        "patch_payload_bytes": indirect_offset,
        "section_bytes": section_path.stat().st_size,
        "indirect_entries": 1,
        "indirect_offset": indirect_offset,
        "indirect_size": len(indirect_tree),
        "aes_ctr_ex_entries": 1,
        "aes_ctr_ex_offset": aes_offset,
        "aes_ctr_ex_size": len(aes_tree),
    }


def parse_romfs_files(section: Path, header: bytes):
    fs = header[0x600:0x800]
    if fs[:5] != bytes((2, 0, 0, 3, 3)) or fs[8:12] != b"IVFC":
        raise ValueError("Expected complete AES-CTR IVFC RomFS in Section 1")
    root = struct.unpack_from("<Q", fs, 8 + 16 + 5 * 24)[0]
    with section.open("rb") as stream:
        stream.seek(root)
        fields = struct.unpack("<10Q", stream.read(80))
        if fields[0] != 80:
            raise ValueError("Invalid RomFS header size")
        stream.seek(root + fields[3])
        directories = stream.read(fields[4])
        stream.seek(root + fields[7])
        files = stream.read(fields[8])

    result = {}

    def walk(offset: int, prefix: str) -> None:
        _, _, child, file_off, _, length = struct.unpack_from("<6I", directories, offset)
        name = directories[offset + 24 : offset + 24 + length].decode("utf-8")
        folder = prefix + (name + "/" if name else "")
        while file_off != ROMFS_END:
            _, sibling, data_off, size, _, name_len = struct.unpack_from("<IIQQII", files, file_off)
            fname = files[file_off + 32 : file_off + 32 + name_len].decode("utf-8")
            result[folder + fname] = (root + fields[9] + data_off, size)
            file_off = sibling
        while child != ROMFS_END:
            walk(child, folder)
            child = struct.unpack_from("<I", directories, child + 4)[0]

    walk(0, "")
    return result


def build_delta_bktr(base_sec: Path, target_sec: Path, base_header: bytes, target_header: bytes, work: Path):
    original = parse_romfs_files(base_sec, base_header)
    updated = parse_romfs_files(target_sec, target_header)

    ranges = []
    unchanged_files = 0
    changed_files = []
    with base_sec.open("rb") as left, target_sec.open("rb") as right:
        for name, (offset, size) in sorted(updated.items(), key=lambda item: item[1][0]):
            if name not in original:
                changed_files.append(name)
                continue
            old_offset, old_size = original[name]
            if size != old_size or not regions_equal(left, right, old_offset, offset, size):
                changed_files.append(name)
                continue
            unchanged_files += 1
            length = (size + 15) & ~15
            if not regions_equal(left, right, old_offset, offset, length):
                length = size & ~15
            if length > 0:
                ranges.append((offset, old_offset, length))

    entries = []
    records = []
    cursor = 0
    reused = 0
    section_path = work / "bktr.section"
    target_size = target_sec.stat().st_size

    with target_sec.open("rb") as source, section_path.open("wb") as output:
        def add(virtual: int, physical: int, storage: int, length: int) -> None:
            if length <= 0:
                return
            if (
                records
                and records[-1]["storage"] == storage
                and records[-1]["virtual"] + records[-1]["bytes"] == virtual
                and records[-1]["physical"] + records[-1]["bytes"] == physical
            ):
                records[-1]["bytes"] += length
                return
            entries.append((virtual, physical, storage))
            records.append({"virtual": virtual, "physical": physical, "storage": storage, "bytes": length})

        for offset, old_offset, length in ranges:
            if offset < cursor:
                raise ValueError("Overlapping RomFS file ranges")
            gap = offset - cursor
            if gap > 0:
                add(cursor, output.tell(), 1, gap)
                copy_region(source, output, cursor, gap)
            add(offset, old_offset, 0, length)
            reused += length
            cursor = offset + length

        tail = target_size - cursor
        if tail > 0:
            add(cursor, output.tell(), 1, tail)
            copy_region(source, output, cursor, tail)

        payload = output.tell()
        if payload == 0:
            output.write(bytes(NODE_SIZE))
        else:
            output.write(bytes((-payload) % NODE_SIZE))
        indirect_offset = output.tell()
        indirect_tree = build_bucket_tree(entries, target_size, "<QQI")
        output.write(indirect_tree)
        aes_offset = output.tell()
        aes_tree = build_bucket_tree([(0, 0, 0)], aes_offset, "<QII")
        output.write(aes_tree)

    fs = bytearray(target_header[0x600:0x800])
    fs[4] = 4  # NcaFsHeader::EncryptionType::AesCtrEx / CRYPT_BKTR
    struct.pack_into("<QQ4sIII", fs, 0x100, indirect_offset, len(indirect_tree), b"BKTR", 1, len(entries), 0)
    struct.pack_into("<QQ4sIII", fs, 0x120, aes_offset, len(aes_tree), b"BKTR", 1, 1, 0)
    fs[0x140:0x200] = bytes(0xC0)
    (work / "bktr.fsheader").write_bytes(fs)

    return {
        "mode": "romfs-delta-bktr",
        "virtual_bytes": target_size,
        "base_files": len(original),
        "target_files": len(updated),
        "unchanged_files": unchanged_files,
        "changed_files": changed_files,
        "base_bytes_reused": reused,
        "patch_payload_bytes": payload,
        "section_bytes": section_path.stat().st_size,
        "indirect_entries": len(entries),
        "indirect_offset": indirect_offset,
        "indirect_size": len(indirect_tree),
        "aes_ctr_ex_entries": 1,
        "aes_ctr_ex_offset": aes_offset,
        "aes_ctr_ex_size": len(aes_tree),
    }


def build_patch_cnmt(base_cnmt: bytes, base_meta_nca: Path, contents, content_version: int):
    base_id, base_version, kind = struct.unpack_from("<QIB", base_cnmt, 0)
    ext_size, content_count = struct.unpack_from("<HH", base_cnmt, 14)
    if kind != 0x80 or ext_size != 16:
        raise ValueError("Expected Base Application (0x80) CNMT with 16-byte extended header")
    patch_id, required_system, _ = struct.unpack_from("<QII", base_cnmt, 32)
    if patch_id != base_id + 0x800:
        raise ValueError(f"Unexpected Base patch_title_id: {patch_id:016X}")

    # Convert Base PackagedContentInfo (56B) to ContentInfo (24B) + append Base Meta ContentInfo
    base_infos = [
        base_cnmt[32 + ext_size + i * 56 + 32 : 32 + ext_size + (i + 1) * 56]
        for i in range(content_count)
    ]
    meta_id = bytes.fromhex(sha256_file(base_meta_nca)[:32])
    base_infos.append(meta_id + base_meta_nca.stat().st_size.to_bytes(6, "little") + bytes((0, 0)))

    # PatchMetaExtendedDataHeader (28B) + PatchHistoryHeader (56B) + ContentInfo[] (24B each)
    history = struct.pack("<7I", 1, 0, 0, 0, len(base_infos), 0, 0)
    history += struct.pack("<QIB3x", base_id, base_version, kind) + base_cnmt[-32:]
    history += struct.pack("<H6x", len(base_infos)) + b"".join(base_infos)

    # PackagedContentMetaHeader (32B) + PatchMetaExtendedHeader (24B) + PackagedContentInfo[] + history + digest (32B)
    header = struct.pack(
        "<QIBBHHHBBBBI4x",
        patch_id,
        content_version,
        0x81,  # ContentMetaType::Patch
        0,
        24,  # sizeof(PatchMetaExtendedHeader)
        len(contents),
        0,
        0,
        0,
        0,
        0,
        0,
    )
    ext_header = struct.pack("<QII8x", base_id, required_system, len(history))
    records = bytearray()
    for content_type, path in contents:
        checksum = bytes.fromhex(sha256_file(path))
        records += checksum + checksum[:16] + path.stat().st_size.to_bytes(6, "little") + bytes((content_type, 0))

    cnmt_bytes = header + ext_header + bytes(records) + history + bytes(32)
    return cnmt_bytes, base_id, patch_id


def check_shader_drift(shaders_dir: Path, base_manifest: Path) -> None:
    manifest = json.loads(base_manifest.read_text())
    base_shaders = manifest.get("shaders", {})
    if not base_shaders:
        return
    current_shaders = {p.name: sha256_file(p) for p in sorted(shaders_dir.glob("*.dksh"))}
    if current_shaders != base_shaders:
        added = sorted(set(current_shaders) - set(base_shaders))
        removed = sorted(set(base_shaders) - set(current_shaders))
        modified = sorted(k for k in set(current_shaders) & set(base_shaders) if current_shaders[k] != base_shaders[k])
        raise ValueError(
            "Compiled shaders differ from Base NSP baseline "
            f"(added={added}, removed={removed}, modified={modified}). "
            "Pass --romfs-dir / --game-dir so updated shaders are included via delta BKTR."
        )


def run_self_test() -> None:
    with tempfile.TemporaryDirectory(prefix="zweinx_bktr_test_") as td:
        work = Path(td)

        # 1. Synthetic Base Program NCA header (3 KiB) with IVFC Section 1
        base_hdr = bytearray(0xC00)
        struct.pack_into("<II", base_hdr, 0x250, 0x100, 0x100 + 0x2000)  # 4 MiB RomFS section
        fs1 = bytearray(0x200)
        fs1[0:5] = bytes((2, 0, 0, 3, 3))
        fs1[8:12] = b"IVFC"
        struct.pack_into("<QQ", fs1, 8 + 16 + 5 * 24, 0x10000, 0x200000)
        base_hdr[0x600:0x800] = fs1

        plan = build_passthrough_bktr(bytes(base_hdr), work)
        assert plan["section_bytes"] == 0x14000, plan
        assert plan["indirect_offset"] == 0x4000 and plan["indirect_size"] == 0x8000
        assert plan["aes_ctr_ex_offset"] == 0xC000 and plan["aes_ctr_ex_size"] == 0x8000
        bktr_fs = (work / "bktr.fsheader").read_bytes()
        assert len(bktr_fs) == 0x200 and bktr_fs[4] == 4
        assert bktr_fs[0x100:0x120] == struct.pack("<QQ4sIII", 0x4000, 0x8000, b"BKTR", 1, 1, 0)
        assert bktr_fs[0x120:0x140] == struct.pack("<QQ4sIII", 0xC000, 0x8000, b"BKTR", 1, 1, 0)
        assert bktr_fs[0x140:0x148] == bytes(8)

        # 2. Multi-bucket BucketTree (>818 entries -> 2 leaf buckets)
        big_entries = [(i * 0x1000, i * 0x1000, 0) for i in range(900)]
        tree = build_bucket_tree(big_entries, 900 * 0x1000, "<QQI")
        assert len(tree) == 3 * NODE_SIZE
        idx, count, total = struct.unpack_from("<IIQ", tree, 0)
        assert (idx, count, total) == (0, 2, 900 * 0x1000)
        b0_off, b1_off = struct.unpack_from("<QQ", tree, 16)
        assert (b0_off, b1_off) == (0, 818 * 0x1000)

        # 3. Patch CNMT exact byte sizes matching Atmosphere ncm_content_meta.hpp
        fake_meta = work / ("aa" * 16 + ".cnmt.nca")
        fake_prog = work / ("bb" * 16 + ".nca")
        fake_ctrl = work / ("cc" * 16 + ".nca")
        fake_meta.write_bytes(b"meta")
        fake_prog.write_bytes(b"prog")
        fake_ctrl.write_bytes(b"ctrl")

        base_cnmt = bytearray()
        base_cnmt += struct.pack("<QIBBHHHBBBBI4x", EXPECTED_BASE_TITLE_ID, 0, 0x80, 0, 16, 2, 0, 0, 0, 0, 0, 0)
        base_cnmt += struct.pack("<QII", EXPECTED_PATCH_TITLE_ID, 0, 0)
        base_cnmt += bytes(56 * 2) + bytes(32)

        patch_cnmt_bytes, bid, pid = build_patch_cnmt(
            bytes(base_cnmt), fake_meta, [(1, fake_prog), (3, fake_ctrl)], 65536
        )
        assert bid == EXPECTED_BASE_TITLE_ID and pid == EXPECTED_PATCH_TITLE_ID
        expected_history_len = 28 + 56 + 3 * 24
        expected_total_len = 32 + 24 + 2 * 56 + expected_history_len + 32
        assert len(patch_cnmt_bytes) == expected_total_len
        assert struct.unpack_from("<I", patch_cnmt_bytes, 32 + 12)[0] == expected_history_len

        # 4. NSP PFS0 pack/unpack round-trip
        a_path = work / (hashlib.sha256(b"nca-a").hexdigest()[:32] + ".nca")
        b_path = work / (hashlib.sha256(b"nca-b").hexdigest()[:32] + ".nca")
        a_path.write_bytes(b"nca-a")
        b_path.write_bytes(b"nca-b")
        nsp_out = work / "test.nsp"
        write_nsp([a_path, b_path], nsp_out)
        unpacked = work / "unpacked"
        unpack_nsp(nsp_out, unpacked)
        assert (unpacked / a_path.name).read_bytes() == b"nca-a"
        assert (unpacked / b_path.name).read_bytes() == b"nca-b"

    print("build_update_nsp.py self-test: ALL PASS")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true", help="Run deterministic unit self-tests and exit")
    parser.add_argument("--base-nsp", type=Path)
    parser.add_argument("--exefs-dir", type=Path)
    parser.add_argument("--display-version", type=str)
    parser.add_argument("--content-version", type=int)
    parser.add_argument("--keyset", type=Path)
    parser.add_argument("--output", type=Path)
    parser.add_argument("--hacpack", type=Path)
    parser.add_argument("--hactool", type=Path, default=Path("/opt/devkitpro/tools/bin/hactool"))
    parser.add_argument("--workdir", type=Path)
    parser.add_argument("--romfs-dir", type=Path, default=None)
    parser.add_argument("--shaders-dir", type=Path, default=None)
    parser.add_argument("--base-manifest", type=Path, default=None)
    parser.add_argument("--skip-full-romfs-verify", action="store_true")
    args = parser.parse_args()

    if args.self_test:
        run_self_test()
        return

    for req_name in ("base_nsp", "exefs_dir", "display_version", "content_version", "keyset", "output", "hacpack", "workdir"):
        if getattr(args, req_name) is None:
            parser.error(f"--{req_name.replace('_', '-')} is required")

    ver_bytes = args.display_version.encode("utf-8")
    if not (1 <= len(ver_bytes) <= 15):
        raise ValueError(f"Display version must be 1..15 UTF-8 bytes: {args.display_version!r}")
    if args.content_version <= 0 or (args.content_version % 65536) != 0:
        raise ValueError(f"Switch Patch content_version must be a positive multiple of 65536: {args.content_version}")

    if args.romfs_dir is None and args.shaders_dir is not None and args.base_manifest is not None and args.base_manifest.is_file():
        check_shader_drift(args.shaders_dir, args.base_manifest)

    work = args.workdir.resolve()
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)

    def run_cmd(cmd, env=None, capture=False):
        if capture:
            return subprocess.run(list(map(str, cmd)), cwd=work, env=env, text=True, capture_output=True, check=True)
        with (work / "tools.log").open("ab") as log:
            proc = subprocess.run(list(map(str, cmd)), cwd=work, env=env, stdout=log, stderr=log)
            if proc.returncode != 0:
                tail = (work / "tools.log").read_text(errors="replace")[-4000:]
                raise RuntimeError(f"Command failed ({proc.returncode}): {cmd}\n{tail}")
            return None

    hac = [args.hactool.resolve(), "--suppresskeys", "--disablekeywarns", "-k", args.keyset.resolve(), "-x"]

    print(f"[1/6] Unpacking Base NSP: {args.base_nsp}", flush=True)
    base_dir = work / "base"
    unpack_nsp(args.base_nsp.resolve(), base_dir)
    base_ncas = {}
    for nca in sorted(base_dir.glob("*.nca")):
        hdr_path = nca.with_suffix(".header")
        run_cmd(hac + [f"--header={hdr_path}", nca])
        hdr = hdr_path.read_bytes()
        base_ncas[hdr[0x205]] = (nca, hdr)
    if set(base_ncas.keys()) != {0, 1, 2}:
        raise ValueError(f"Base NSP must contain Program(0), Meta(1), Control(2); found {sorted(base_ncas.keys())}")

    base_prog_nca, base_prog_hdr = base_ncas[0]
    base_meta_nca, _ = base_ncas[1]
    base_ctrl_nca, _ = base_ncas[2]

    base_meta_dir = work / "base_meta"
    base_meta_dir.mkdir()
    run_cmd(hac + [f"--section0dir={base_meta_dir}", base_meta_nca])
    base_cnmt = next(base_meta_dir.glob("*.cnmt")).read_bytes()
    base_id = struct.unpack_from("<Q", base_cnmt, 0)[0]
    prog_tid = struct.unpack_from("<Q", base_prog_hdr, 0x210)[0]
    if base_id != EXPECTED_BASE_TITLE_ID or prog_tid != EXPECTED_BASE_TITLE_ID:
        raise ValueError(f"Base NSP Title ID mismatch: cnmt={base_id:016X} program={prog_tid:016X}")

    exefs_dir = work / "exefs"
    exefs_dir.mkdir()
    shutil.copy2(args.exefs_dir / "main", exefs_dir / "main")
    shutil.copy2(args.exefs_dir / "main.npdm", exefs_dir / "main.npdm")

    control_dir = work / "control"
    control_dir.mkdir()
    run_cmd(hac + [f"--romfsdir={control_dir}", base_ctrl_nca])
    nacp_path = control_dir / "control.nacp"
    nacp = bytearray(nacp_path.read_bytes())
    nacp[0x3060:0x3070] = ver_bytes.ljust(16, b"\0")
    nacp_path.write_bytes(nacp)

    common = [
        args.hacpack.resolve(),
        "-k",
        args.keyset.resolve(),
        "--type",
        "nca",
        "--titleid",
        f"{base_id:016X}",
        "--tempdir",
        work / "hacpack_temp",
        "--backupdir",
        work / "hacpack_backup",
    ]

    if args.romfs_dir is None:
        print("[2/6] Building 80 KiB ExeFS-only BKTR passthrough section", flush=True)
        bktr_plan = build_passthrough_bktr(base_prog_hdr, work)
    else:
        print("[2/6] Building delta RomFS BKTR section against Base NSP", flush=True)
        run_cmd(hac + ["-r", f"--section1={work / 'base_romfs.section'}", base_prog_nca])
        target_tmp_out = work / "target_romfs_nca"
        target_tmp_out.mkdir()
        target_exefs_copy = work / "target_exefs_tmp"
        shutil.copytree(exefs_dir, target_exefs_copy)
        run_cmd(
            common
            + [
                "-o",
                target_tmp_out,
                "--ncatype",
                "program",
                "--exefsdir",
                target_exefs_copy,
                "--romfsdir",
                args.romfs_dir.resolve(),
            ]
        )
        target_prog_nca = next(target_tmp_out.glob("*.nca"))
        target_hdr_path = work / "target_prog.header"
        run_cmd(hac + [f"--header={target_hdr_path}", target_prog_nca])
        run_cmd(hac + ["-r", f"--section1={work / 'target_romfs.section'}", target_prog_nca])
        bktr_plan = build_delta_bktr(
            work / "base_romfs.section",
            work / "target_romfs.section",
            base_prog_hdr,
            target_hdr_path.read_bytes(),
            work,
        )

    ncas_out = work / "ncas"
    empty_romfs = work / "empty_romfs"
    ncas_out.mkdir()
    empty_romfs.mkdir()

    print(
        f"[3/6] Packing Patch Program NCA ({bktr_plan['section_bytes']:,} B BKTR section) + Control NCA",
        flush=True,
    )
    bktr_env = dict(
        os.environ,
        HACPACK_BKTR_DATA=str(work / "bktr.section"),
        HACPACK_BKTR_HEADER=str(work / "bktr.fsheader"),
    )
    run_cmd(
        common
        + [
            "-o",
            ncas_out,
            "--ncatype",
            "program",
            "--exefsdir",
            exefs_dir,
            "--romfsdir",
            empty_romfs,
        ],
        env=bktr_env,
    )
    patch_prog_nca = next(ncas_out.glob("*.nca"))

    run_cmd(common + ["-o", ncas_out, "--ncatype", "control", "--romfsdir", control_dir])
    patch_ctrl_nca = next(p for p in ncas_out.glob("*.nca") if p != patch_prog_nca)

    print(f"[4/6] Packing Patch Meta CNMT NCA (v{args.content_version}, display {args.display_version})", flush=True)
    patch_cnmt_bytes, _, patch_id = build_patch_cnmt(
        base_cnmt, base_meta_nca, [(1, patch_prog_nca), (3, patch_ctrl_nca)], args.content_version
    )
    cnmt_path = work / "patch.cnmt"
    cnmt_path.write_bytes(patch_cnmt_bytes)
    run_cmd(
        [
            args.hacpack.resolve(),
            "-k",
            args.keyset.resolve(),
            "--type",
            "nca",
            "--ncatype",
            "meta",
            "--titletype",
            "patch",
            "--titleid",
            f"{patch_id:016X}",
            "--cnmt",
            cnmt_path,
            "--tempdir",
            work / "hacpack_temp",
            "--backupdir",
            work / "hacpack_backup",
            "-o",
            ncas_out,
        ]
    )
    patch_meta_nca = next(p for p in ncas_out.glob("*.nca") if p not in (patch_prog_nca, patch_ctrl_nca))

    print("[5/6] Verifying Patch Program NCA with hactool --basenca", flush=True)
    verify_cmd = [
        args.hactool.resolve(),
        "--suppresskeys",
        "--disablekeywarns",
        "-k",
        args.keyset.resolve(),
        "-t",
        "nca",
        f"--basenca={base_prog_nca}",
        f"--header={work / 'verified_patch.header'}",
        "--listromfs",
    ]
    if not args.skip_full_romfs_verify:
        verify_cmd.append("-y")
    verify_cmd.append(patch_prog_nca)
    verify_proc = run_cmd(verify_cmd, capture=True)

    built_hdr = (work / "verified_patch.header").read_bytes()
    if built_hdr[0x600:0x800] != (work / "bktr.fsheader").read_bytes():
        raise RuntimeError("Built Patch Program NCA FS header does not match BKTR header (check hacpack-bktr.patch)")
    if "ZWEI2PDX9.exe" not in verify_proc.stdout:
        raise RuntimeError("BKTR RomFS listing verification did not resolve ZWEI2PDX9.exe from Base NCA")
    bad_hash_lines = [
        ln for ln in verify_proc.stdout.splitlines() if "(FAIL)" in ln and "Signature" not in ln
    ]
    if bad_hash_lines:
        raise RuntimeError("Patch Program NCA hash verification failed:\n" + "\n".join(bad_hash_lines))

    print(f"[6/6] Writing Update NSP: {args.output}", flush=True)
    out_path = args.output.resolve()
    write_nsp([patch_meta_nca, patch_prog_nca, patch_ctrl_nca], out_path)
    run_cmd([args.hactool.resolve(), "-t", "pfs0", out_path])

    nso_bytes = (args.exefs_dir / "main").read_bytes()
    nso_build_id = nso_bytes[0x40:0x60].rstrip(b"\x00").hex().upper()
    manifest = {
        "type": "switch-bktr-update",
        "application_id": f"{base_id:016X}",
        "patch_title_id": f"{patch_id:016X}",
        "display_version": args.display_version,
        "content_version": args.content_version,
        "nso_build_id": nso_build_id,
        "nso_sha256": sha256_file(args.exefs_dir / "main"),
        "base_nsp": args.base_nsp.name,
        "base_nsp_sha256": sha256_file(args.base_nsp.resolve()),
        "nsp_filename": out_path.name,
        "nsp_bytes": out_path.stat().st_size,
        "nsp_sha256": sha256_file(out_path),
        "bktr": bktr_plan,
        "contents": [
            {"type": ctype, "name": p.name, "bytes": p.stat().st_size, "sha256": sha256_file(p)}
            for ctype, p in [(0, patch_meta_nca), (1, patch_prog_nca), (3, patch_ctrl_nca)]
        ],
    }
    out_path.with_suffix(".json").write_text(json.dumps(manifest, indent=2) + "\n")
    print(
        f"OK: {out_path.name} ({manifest['nsp_bytes']:,} bytes, BuildID {nso_build_id}, "
        f"SHA256 {manifest['nsp_sha256'][:16]}...)"
    )


if __name__ == "__main__":
    main()
