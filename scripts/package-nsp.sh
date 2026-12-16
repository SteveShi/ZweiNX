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
IMAGE="docker.io/devkitpro/devkita64:latest"

for req in \
  "${ROOT_DIR}/build-nx/exefs/main" \
  "${ROOT_DIR}/build-nx/exefs/main.npdm" \
  "${ROOT_DIR}/build-nx/shaders/default_ui_vsh.dksh" \
  "${ROOT_DIR}/build-nx/shaders/default_ui_fsh.dksh" \
  "${ROOT_DIR}/assets/icon.jpg" \
  "${GAME_DIR}/ZWEI2PDX9.exe" \
  "${GAME_DIR}/data" \
  "${GAME_DIR}/bgm" \
  "${GAME_DIR}/wav" \
  "${GAME_DIR}/bin" \
  "${KEYS_PATH}"; do
  if [ ! -e "${req}" ]; then
    echo "Missing required input: ${req}" >&2
    exit 1
  fi
done

WORK_TMP="${ROOT_DIR}/build-nx/nsp_work"
rm -rf "${WORK_TMP}"
mkdir -p "${WORK_TMP}/control" "${WORK_TMP}/nca" "${WORK_TMP}/temp" "${WORK_TMP}/backup" "${WORK_TMP}/exefs"
mkdir -p "${WORK_TMP}/romfs_base/data" "${WORK_TMP}/romfs_base/bgm" "${WORK_TMP}/romfs_base/wav" "${WORK_TMP}/romfs_base/bin" "${WORK_TMP}/romfs_base/shaders"
trap 'rm -rf "${WORK_TMP}"' EXIT

cp "${ROOT_DIR}/build-nx/exefs/main" "${WORK_TMP}/exefs/main"
cp "${ROOT_DIR}/build-nx/exefs/main.npdm" "${WORK_TMP}/exefs/main.npdm"
cp "${GAME_DIR}/ZWEI2PDX9.exe" "${WORK_TMP}/romfs_base/ZWEI2PDX9.exe"
cp "${ROOT_DIR}/assets/icon.jpg" "${WORK_TMP}/control/icon_AmericanEnglish.dat"
cp "${ROOT_DIR}/assets/icon.jpg" "${WORK_TMP}/control/icon_SimplifiedChinese.dat"
cp "${ROOT_DIR}/assets/icon.jpg" "${WORK_TMP}/control/icon_TraditionalChinese.dat"
cp "${ROOT_DIR}/assets/icon.jpg" "${WORK_TMP}/control/icon_Japanese.dat"

container run --rm \
  -m 4G -c 4 \
  -e "KEYS_NAME=${KEYS_NAME}" \
  -v "${ROOT_DIR}:/work" \
  -v "${OUT_DIR}:/out" \
  -v "${KEYS_DIR}:/keys_dir:ro" \
  -v "${WORK_TMP}/romfs_base:/romfs:ro" \
  -v "${GAME_DIR}/data:/romfs/data:ro" \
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
      "0.1.0" \
      /work/build-nx/nsp_work/control/control.nacp \
      --titleid=01005a5745492000

    /work/build-nx/tools/hacbrewpack \
      -k "${KEYS_FILE}" \
      --titleid 01005a5745492000 \
      --titlename "Zwei: The Ilvard Insurrection" \
      --titlepublisher "Nihon Falcom / ZweiNX" \
      --nologo \
      --exefsdir /work/build-nx/nsp_work/exefs \
      --romfsdir /romfs \
      --controldir /work/build-nx/nsp_work/control \
      --ncadir /work/build-nx/nsp_work/nca \
      --tempdir /work/build-nx/nsp_work/temp \
      --backupdir /work/build-nx/nsp_work/backup \
      --nspdir /out

    mv -f /out/01005a5745492000.nsp /out/ZweiNX_01005a5745492000.nsp
    ls -lh /out/ZweiNX_01005a5745492000.nsp
    hactool -t pfs0 /out/ZweiNX_01005a5745492000.nsp 2>/dev/null
  '
