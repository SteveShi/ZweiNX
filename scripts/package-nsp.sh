#!/usr/bin/env bash
set -euo pipefail

if [ "$#" -lt 2 ]; then
  echo "Usage: $0 <game_dir> <prod_keys_path> [output_dir]" >&2
  exit 1
fi

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
GAME_DIR="$(cd "$1" && pwd)"
KEYS_DIR="$(cd "$(dirname "$2")" && pwd)"
KEYS_NAME="$(basename "$2")"
KEYS_PATH="${KEYS_DIR}/${KEYS_NAME}"
OUT_DIR="${3:-${ROOT_DIR}/dist}"
mkdir -p "${OUT_DIR}"
OUT_DIR="$(cd "${OUT_DIR}" && pwd)"

TITLE_ID="01005a5745492000"
PATCH_TITLE_ID="01005a5745492800"
VERSION_STR="${ZWEINX_VERSION:-$(tr -d '[:space:]' < "${ROOT_DIR}/VERSION")}"
GIT_COMMIT="$(git -C "${ROOT_DIR}" rev-parse --short HEAD 2>/dev/null || echo unknown)"
GIT_DIRTY="$(git -C "${ROOT_DIR}" status --porcelain 2>/dev/null | wc -l | tr -d ' ')"
IMAGE="docker.io/devkitpro/devkita64:latest"

ICON_PATH="${ZWEINX_ICON_PATH:-${ROOT_DIR}/assets/icon.jpg}"

for req in \
  "${ROOT_DIR}/build-nx/exefs/main" \
  "${ROOT_DIR}/build-nx/exefs/main.npdm" \
  "${ROOT_DIR}/build-nx/shaders/default_ui_vsh.dksh" \
  "${ROOT_DIR}/build-nx/shaders/default_ui_fsh.dksh" \
  "${ICON_PATH}" \
  "${GAME_DIR}/ZWEI2PDX9.exe" \
  "${GAME_DIR}/data" \
  "${GAME_DIR}/bgm" \
  "${GAME_DIR}/wav" \
  "${GAME_DIR}/bin" \
  "${KEYS_PATH}"; do
  if [ ! -e "${req}" ]; then
    echo "Missing required input: ${req}" >&2
    if [ "${req}" = "${ICON_PATH}" ]; then
      echo "Provide a 256x256 baseline JPEG icon at assets/icon.jpg (or set ZWEINX_ICON_PATH)." >&2
    fi
    exit 1
  fi
done

WORK_TMP="${ROOT_DIR}/build-nx/nsp_work"
rm -rf "${WORK_TMP}"
mkdir -p "${WORK_TMP}/control" "${WORK_TMP}/nca" "${WORK_TMP}/temp" "${WORK_TMP}/backup" "${WORK_TMP}/exefs"
mkdir -p "${WORK_TMP}/romfs_base/data" "${WORK_TMP}/romfs_base/bgm" "${WORK_TMP}/romfs_base/wav" "${WORK_TMP}/romfs_base/bin" "${WORK_TMP}/romfs_base/shaders"
trap 'rm -rf "${WORK_TMP}"' EXIT

ASTC_ENABLED="${ZWEINX_ASTC_TEXTURES:-1}"
DATA_MOUNT_DIR="${GAME_DIR}/data"
if [ "${ASTC_ENABLED}" = "1" ]; then
  ASTC_CACHE_DIR="${ROOT_DIR}/build-nx/astc_cache/data"
  if [ -x "${ROOT_DIR}/build-nx/tools/iti2astc" ]; then
    "${ROOT_DIR}/build-nx/tools/iti2astc" "${GAME_DIR}/data" "${ASTC_CACHE_DIR}"
  elif [ ! -d "${ASTC_CACHE_DIR}" ]; then
    echo "Missing ${ROOT_DIR}/build-nx/tools/iti2astc and ${ASTC_CACHE_DIR}; set ZWEINX_ASTC_TEXTURES=0 or build tools/iti2astc." >&2
    exit 1
  fi
  DATA_MOUNT_DIR="${WORK_TMP}/romfs_data"
  python3 - "${GAME_DIR}/data" "${ASTC_CACHE_DIR}" "${DATA_MOUNT_DIR}" <<'PYMERGE'
import os
import shutil
import sys
from pathlib import Path

src_root, astc_root, dst_root = [Path(p) for p in sys.argv[1:4]]
astc_used = 0
orig_used = 0
for dirpath, _, filenames in os.walk(src_root):
    rel_dir = Path(dirpath).relative_to(src_root)
    out_dir = dst_root / rel_dir
    out_dir.mkdir(parents=True, exist_ok=True)
    for fn in filenames:
        rel = rel_dir / fn
        cand = astc_root / rel
        if cand.is_file():
            src = cand
            astc_used += 1
        else:
            src = src_root / rel
            orig_used += 1
        dst = out_dir / fn
        try:
            os.link(src, dst)
        except OSError:
            shutil.copy2(src, dst)
print(f"[package-nsp] Staged RomFS data: {astc_used} ASTC .iti + {orig_used} original files -> {dst_root}")
PYMERGE
fi

cp "${ROOT_DIR}/build-nx/exefs/main" "${WORK_TMP}/exefs/main"
cp "${ROOT_DIR}/build-nx/exefs/main.npdm" "${WORK_TMP}/exefs/main.npdm"
cp "${GAME_DIR}/ZWEI2PDX9.exe" "${WORK_TMP}/romfs_base/ZWEI2PDX9.exe"
cp "${ICON_PATH}" "${WORK_TMP}/control/icon_AmericanEnglish.dat"
cp "${ICON_PATH}" "${WORK_TMP}/control/icon_SimplifiedChinese.dat"
cp "${ICON_PATH}" "${WORK_TMP}/control/icon_TraditionalChinese.dat"
cp "${ICON_PATH}" "${WORK_TMP}/control/icon_Japanese.dat"

container run --rm \
  -m 4G -c 4 \
  -e "KEYS_NAME=${KEYS_NAME}" \
  -e "TITLE_ID=${TITLE_ID}" \
  -e "PATCH_TITLE_ID=${PATCH_TITLE_ID}" \
  -e "ZWEINX_VERSION=${VERSION_STR}" \
  -e "ZWEINX_ASTC_TEXTURES=${ASTC_ENABLED}" \
  -e "GIT_COMMIT=${GIT_COMMIT}" \
  -e "GIT_DIRTY=${GIT_DIRTY}" \
  -v "${ROOT_DIR}:/work" \
  -v "${OUT_DIR}:/out" \
  -v "${KEYS_DIR}:/keys_dir:ro" \
  -v "${WORK_TMP}/romfs_base:/romfs:ro" \
  -v "${DATA_MOUNT_DIR}:/romfs/data:ro" \
  -v "${GAME_DIR}/bgm:/romfs/bgm:ro" \
  -v "${GAME_DIR}/wav:/romfs/wav:ro" \
  -v "${GAME_DIR}/bin:/romfs/bin:ro" \
  -v "${ROOT_DIR}/build-nx/shaders:/romfs/shaders:ro" \
  -w /work \
  "${IMAGE}" \
  bash -euo pipefail -c '
    export DEVKITPRO=/opt/devkitpro
    export PATH="${DEVKITPRO}/tools/bin:${PATH}"
    KEYS_FILE="/keys_dir/${KEYS_NAME}"
    NSP_NAME="ZweiNX_${TITLE_ID}_v${ZWEINX_VERSION}.nsp"
    NSP_PATH="/out/${NSP_NAME}"
    RELEASE_DIR="/work/build-nx/releases/v${ZWEINX_VERSION}"

    mkdir -p /work/build-nx/tools
    if [ ! -x /work/build-nx/tools/hacbrewpack ]; then
      git clone --depth 1 https://github.com/rlaphoenix/hacBrewPack.git /tmp/hacBrewPack
      cp /tmp/hacBrewPack/config.mk.template /tmp/hacBrewPack/config.mk
      make -C /tmp/hacBrewPack -j4
      cp /tmp/hacBrewPack/hacbrewpack /work/build-nx/tools/hacbrewpack
      chmod +x /work/build-nx/tools/hacbrewpack
    fi

    nacptool --create \
      "Zwei: The Ilvard Insurrection" \
      "Nihon Falcom / ZweiNX" \
      "${ZWEINX_VERSION}" \
      /work/build-nx/nsp_work/control/control.nacp \
      --titleid="${TITLE_ID}"

    /work/build-nx/tools/hacbrewpack \
      -k "${KEYS_FILE}" \
      --titleid "${TITLE_ID}" \
      --titlename "Zwei: The Ilvard Insurrection" \
      --titlepublisher "Nihon Falcom / ZweiNX" \
      --nologo \
      --keepncadir \
      --exefsdir /work/build-nx/nsp_work/exefs \
      --romfsdir /romfs \
      --controldir /work/build-nx/nsp_work/control \
      --ncadir /work/build-nx/nsp_work/nca \
      --tempdir /work/build-nx/nsp_work/temp \
      --backupdir /work/build-nx/nsp_work/backup \
      --nspdir /out

    mv -f "/out/${TITLE_ID}.nsp" "${NSP_PATH}"
    ls -lh "${NSP_PATH}"
    hactool -t pfs0 "${NSP_PATH}" 2>/dev/null

    rm -rf "${RELEASE_DIR}"
    mkdir -p "${RELEASE_DIR}/exefs" "${RELEASE_DIR}/control"
    cp /work/build-nx/exefs/main "${RELEASE_DIR}/exefs/main"
    cp /work/build-nx/exefs/main.npdm "${RELEASE_DIR}/exefs/main.npdm"
    if [ -f /work/build-nx/ZweiNX.elf ]; then
      cp /work/build-nx/ZweiNX.elf "${RELEASE_DIR}/ZweiNX.elf"
    fi
    cp /work/build-nx/nsp_work/control/* "${RELEASE_DIR}/control/"

    python3 - "${KEYS_FILE}" "${NSP_PATH}" "/work/build-nx/nsp_work/nca" "${RELEASE_DIR}" <<'\''PYEOF'\''
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
from pathlib import Path

keys_file, nsp_path, nca_dir, release_dir = [Path(p) for p in sys.argv[1:5]]
hactool = "/opt/devkitpro/tools/bin/hactool"

def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(4 * 1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()

ncas = {}
for nca in sorted(nca_dir.glob("*.nca")):
    hdr_path = nca.with_suffix(".header")
    subprocess.run(
        [hactool, "--suppresskeys", "--disablekeywarns", "-k", str(keys_file), "-x", f"--header={hdr_path}", str(nca)],
        check=True,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    hdr = hdr_path.read_bytes()
    content_type = hdr[0x205]
    ncas[content_type] = (nca, hdr)

for req_type, label in [(0, "Program"), (1, "Meta"), (2, "Control")]:
    if req_type not in ncas:
        raise RuntimeError(f"Missing {label} NCA in {nca_dir}")

prog_nca, prog_hdr = ncas[0]
meta_nca, _ = ncas[1]
ctrl_nca, _ = ncas[2]

verify_proc = subprocess.run(
    [hactool, "--suppresskeys", "--disablekeywarns", "-k", str(keys_file), "-t", "nca", "-y", str(prog_nca)],
    check=True,
    text=True,
    capture_output=True,
)
if "(FAIL)" in verify_proc.stdout:
    bad_lines = [ln for ln in verify_proc.stdout.splitlines() if "(FAIL)" in ln and "Signature" not in ln]
    if bad_lines:
        raise RuntimeError("Program NCA hash verification failed:\n" + "\n".join(bad_lines))

(release_dir / "base_program.header").write_bytes(prog_hdr)
shutil.copy2(meta_nca, release_dir / "base_meta.nca")
meta_extract = nca_dir / "meta_extract"
meta_extract.mkdir(exist_ok=True)
subprocess.run(
    [hactool, "--suppresskeys", "--disablekeywarns", "-k", str(keys_file), "-x", f"--section0dir={meta_extract}", str(meta_nca)],
    check=True,
    stdout=subprocess.DEVNULL,
    stderr=subprocess.DEVNULL,
)
cnmt_src = next(meta_extract.glob("*.cnmt"))
shutil.copy2(cnmt_src, release_dir / "base_meta.cnmt")

sec1_start, sec1_end = struct.unpack_from("<II", prog_hdr, 0x250)
romfs_section_bytes = (sec1_end - sec1_start) * 0x200
nso_bytes = (release_dir / "exefs" / "main").read_bytes()
nso_build_id = nso_bytes[0x40:0x60].rstrip(b"\x00").hex().upper()

shaders_dir = Path("/work/build-nx/shaders")
shader_hashes = {p.name: sha256_file(p) for p in sorted(shaders_dir.glob("*.dksh"))}

manifest = {
    "version": os.environ["ZWEINX_VERSION"],
    "title_id": os.environ["TITLE_ID"].upper(),
    "patch_title_id": os.environ["PATCH_TITLE_ID"].upper(),
    "base_cnmt_version": 0,
    "git_commit": os.environ["GIT_COMMIT"],
    "git_dirty_files": int(os.environ["GIT_DIRTY"]),
    "nso_build_id": nso_build_id,
    "nso_sha256": sha256_file(release_dir / "exefs" / "main"),
    "npdm_sha256": sha256_file(release_dir / "exefs" / "main.npdm"),
    "nsp_filename": nsp_path.name,
    "nsp_bytes": nsp_path.stat().st_size,
    "nsp_sha256": sha256_file(nsp_path),
    "program_nca": {"name": prog_nca.name, "bytes": prog_nca.stat().st_size, "sha256": sha256_file(prog_nca)},
    "control_nca": {"name": ctrl_nca.name, "bytes": ctrl_nca.stat().st_size, "sha256": sha256_file(ctrl_nca)},
    "meta_nca": {"name": meta_nca.name, "bytes": meta_nca.stat().st_size, "sha256": sha256_file(meta_nca)},
    "romfs_section_bytes": romfs_section_bytes,
    "astc_textures": os.environ.get("ZWEINX_ASTC_TEXTURES", "0") == "1",
    "shader_count": len(shader_hashes),
    "shaders": shader_hashes,
}
(release_dir / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n")
nsp_sha = manifest["nsp_sha256"]
print(f"Verified Program NCA hashes and archived baseline to {release_dir}")
print(f"NSO Build ID: {nso_build_id}")
print(f"Base NSP SHA256: {nsp_sha}")
PYEOF
  '
