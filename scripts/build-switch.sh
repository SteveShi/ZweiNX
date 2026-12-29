#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
IMAGE="docker.io/devkitpro/devkita64:latest"

DEBUG_FLAG="${ZWEINX_ENABLE_DEBUG:-OFF}"
PROFILE_FLAG="${ZWEINX_PROFILE_RECOMP:-OFF}"
VERSION_STR="${ZWEINX_VERSION:-$(tr -d '[:space:]' < "${ROOT_DIR}/VERSION")}"

container run --rm \
  -m 8G -c 4 \
  -e "ZWEINX_ENABLE_DEBUG=${DEBUG_FLAG}" \
  -e "ZWEINX_PROFILE_RECOMP=${PROFILE_FLAG}" \
  -e "ZWEINX_VERSION=${VERSION_STR}" \
  -v "${ROOT_DIR}:/work" \
  -w /work \
  "${IMAGE}" \
  bash -euo pipefail -c '
    export DEVKITPRO=/opt/devkitpro
    export PATH="${DEVKITPRO}/devkitA64/bin:${DEVKITPRO}/tools/bin:${PATH}"

    cmake -S /work -B /work/build-nx \
      -DCMAKE_TOOLCHAIN_FILE="${DEVKITPRO}/cmake/Switch.cmake" \
      -DNINTENDO_SWITCH=ON \
      -DZWEINX_ENABLE_DEBUG="${ZWEINX_ENABLE_DEBUG}" \
      -DZWEINX_PROFILE_RECOMP="${ZWEINX_PROFILE_RECOMP}"
    cmake --build /work/build-nx -j 4

    mkdir -p /work/build-nx/exefs /work/build-nx/shaders /work/build-nx/nro_romfs/shaders
    nacptool --create "Zwei: The Ilvard Insurrection" "Nihon Falcom / ZweiNX" "${ZWEINX_VERSION}" /work/build-nx/control.nacp --titleid=01005a5745492000

    uam -s vert /work/shaders/default_ui.vert -o /work/build-nx/shaders/default_ui_vsh.dksh
    uam -s frag /work/shaders/default_ui.frag -o /work/build-nx/shaders/default_ui_fsh.dksh
    uam -s frag /work/shaders/default_ui_opaque.frag -o /work/build-nx/shaders/default_ui_opaque_fsh.dksh
    uam -s frag /work/shaders/default_ui_fast_opaque.frag -o /work/build-nx/shaders/default_ui_fast_opaque_fsh.dksh
    uam -s frag /work/shaders/default_ui_fast_cutout.frag -o /work/build-nx/shaders/default_ui_fast_cutout_fsh.dksh
    uam -s frag /work/shaders/mesh_ff.frag -o /work/build-nx/shaders/mesh_ff_fsh.dksh
    uam -s frag /work/shaders/mesh_ff_opaque.frag -o /work/build-nx/shaders/mesh_ff_opaque_fsh.dksh
    uam -s frag /work/shaders/mesh_ff_fast_opaque.frag -o /work/build-nx/shaders/mesh_ff_fast_opaque_fsh.dksh
    uam -s frag /work/shaders/mesh_ff_fast_fog_opaque.frag -o /work/build-nx/shaders/mesh_ff_fast_fog_opaque_fsh.dksh
    uam -s frag /work/shaders/mesh_ff_fast_spec_opaque.frag -o /work/build-nx/shaders/mesh_ff_fast_spec_opaque_fsh.dksh
    uam -s frag /work/shaders/mesh_ff_fast_specfog_opaque.frag -o /work/build-nx/shaders/mesh_ff_fast_specfog_opaque_fsh.dksh
    uam -s frag /work/shaders/mesh_ff_fast_cutout.frag -o /work/build-nx/shaders/mesh_ff_fast_cutout_fsh.dksh
    uam -s vert /work/shaders/quad_4uv.vert -o /work/build-nx/shaders/quad_4uv_vsh.dksh

    if [ -d /work/extracted/shaders/glsl ]; then
      ok=0
      fail=0
      for f in /work/extracted/shaders/glsl/*.vert; do
        [ -e "$f" ] || continue
        base="$(basename "$f" .vert)"
        if uam -s vert "$f" -o "/work/build-nx/shaders/${base}_vsh.dksh"; then
          ok=$((ok + 1))
        else
          fail=$((fail + 1))
        fi
      done
      for f in /work/extracted/shaders/glsl/*.frag; do
        [ -e "$f" ] || continue
        base="$(basename "$f" .frag)"
        if uam -s frag "$f" -o "/work/build-nx/shaders/${base}_fsh.dksh"; then
          ok=$((ok + 1))
        else
          fail=$((fail + 1))
        fi
        # Also compile a no-discard opaque variant for fullscreen post-process passes when alpha-test is inactive.
        python3 - "$f" "/tmp/${base}_opaque.frag" <<'\''PYSH'\''
import re, sys
from pathlib import Path
src = Path(sys.argv[1]).read_text()
stripped = re.sub(r"\s*int afunc = int\(u_ps_c\[19\]\.x \+ 0\.5\);[\s\S]*?if \(!pass\) discard;\s*\}", "", src, count=1)
if "early_fragment_tests" not in stripped:
    stripped = re.sub(r"(#version[^\n]*\n)", r"\1layout(early_fragment_tests) in;\n", stripped, count=1)
Path(sys.argv[2]).write_text(stripped)
PYSH
        uam -s frag "/tmp/${base}_opaque.frag" -o "/work/build-nx/shaders/${base}_opaque_fsh.dksh" || true
        rm -f "/tmp/${base}_opaque.frag"
      done
      echo "uam compiled shaders: ok=${ok} fail=${fail}"
    fi

    cp -f /work/build-nx/shaders/*.dksh /work/build-nx/nro_romfs/shaders/
    NRO_ICON_ARGS=()
    if [ -f /work/assets/icon.jpg ]; then
      NRO_ICON_ARGS=(--icon=/work/assets/icon.jpg)
    fi
    elf2nro /work/build-nx/ZweiNX.elf /work/build-nx/ZweiNX.nro \
      "${NRO_ICON_ARGS[@]}" \
      --nacp=/work/build-nx/control.nacp \
      --romfsdir=/work/build-nx/nro_romfs
    elf2nso /work/build-nx/ZweiNX.elf /work/build-nx/exefs/main
    npdmtool /work/nx/ZweiNX.json /work/build-nx/exefs/main.npdm

    ls -lh /work/build-nx/ZweiNX.nro /work/build-nx/control.nacp /work/build-nx/exefs/main /work/build-nx/exefs/main.npdm
    python3 - <<'\''PYEOF'\''
import hashlib, os
from pathlib import Path
nso = Path("/work/build-nx/exefs/main").read_bytes()
bid = nso[0x40:0x60].rstrip(b"\x00").hex().upper()
ver = os.environ["ZWEINX_VERSION"]
print(f"ZweiNX v{ver} NSO Build ID: {bid}")
print(f"NSO SHA256: {hashlib.sha256(nso).hexdigest()}")
PYEOF
  '
