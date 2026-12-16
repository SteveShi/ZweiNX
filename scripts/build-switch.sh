#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
IMAGE="docker.io/devkitpro/devkita64:latest"

container run --rm \
  -m 6G -c 4 \
  -v "${ROOT_DIR}:/work" \
  -w /work \
  "${IMAGE}" \
  bash -euo pipefail -c '
    export DEVKITPRO=/opt/devkitpro
    export PATH="${DEVKITPRO}/devkitA64/bin:${DEVKITPRO}/tools/bin:${PATH}"

    cmake -S /work -B /work/build-nx \
      -DCMAKE_TOOLCHAIN_FILE="${DEVKITPRO}/cmake/Switch.cmake" \
      -DNINTENDO_SWITCH=ON
    cmake --build /work/build-nx -j 4

    mkdir -p /work/build-nx/exefs /work/build-nx/shaders /work/build-nx/nro_romfs/shaders
    nacptool --create "Zwei: The Ilvard Insurrection" "Nihon Falcom / ZweiNX" "0.1.0" /work/build-nx/control.nacp --titleid=01005a5745492000

    uam -s vert /work/shaders/default_ui.vert -o /work/build-nx/shaders/default_ui_vsh.dksh
    uam -s frag /work/shaders/default_ui.frag -o /work/build-nx/shaders/default_ui_fsh.dksh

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
      done
      echo "uam compiled shaders: ok=${ok} fail=${fail}"
    fi

    cp -f /work/build-nx/shaders/*.dksh /work/build-nx/nro_romfs/shaders/
    elf2nro /work/build-nx/ZweiNX.elf /work/build-nx/ZweiNX.nro \
      --icon=/work/assets/icon.jpg \
      --nacp=/work/build-nx/control.nacp \
      --romfsdir=/work/build-nx/nro_romfs
    elf2nso /work/build-nx/ZweiNX.elf /work/build-nx/exefs/main
    npdmtool /work/nx/ZweiNX.json /work/build-nx/exefs/main.npdm

    ls -lh /work/build-nx/ZweiNX.nro /work/build-nx/control.nacp /work/build-nx/exefs/main /work/build-nx/exefs/main.npdm
  '
