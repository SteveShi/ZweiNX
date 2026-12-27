#!/usr/bin/env bash
set -euo pipefail

usage() {
  cat >&2 <<'EOF'
Usage:
  ./scripts/package-update-nsp.sh <display_version> <base_nsp> <prod_keys> [options]

Options:
  --content-version <int>   Switch Patch CNMT version (multiple of 65536; e.g. 65536 for 1.0.2, 131072 for 1.0.3)
  --game-dir <dir>          PC game directory (only required when shaders/*.dksh or RomFS changed)
  --out-dir <dir>           Output directory (default: dist)
  --base-manifest <path>    Base release manifest.json for shader drift check (auto-detected if present)
  --skip-full-romfs-verify  Skip full 2+ GB IVFC hash verification (still verifies BKTR & RomFS listing)
EOF
  exit 1
}

if [ "$#" -lt 3 ]; then
  usage
fi

DISPLAY_VERSION="$1"
BASE_NSP_ARG="$2"
KEYS_ARG="$3"
shift 3

ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
CONTENT_VERSION=""
GAME_DIR=""
OUT_DIR="${ROOT_DIR}/dist"
BASE_MANIFEST=""
SKIP_FULL_VERIFY="0"

while [ "$#" -gt 0 ]; do
  case "$1" in
    --content-version)
      CONTENT_VERSION="$2"
      shift 2
      ;;
    --game-dir)
      GAME_DIR="$2"
      shift 2
      ;;
    --out-dir)
      OUT_DIR="$2"
      shift 2
      ;;
    --base-manifest)
      BASE_MANIFEST="$2"
      shift 2
      ;;
    --skip-full-romfs-verify)
      SKIP_FULL_VERIFY="1"
      shift 1
      ;;
    *)
      echo "Unknown option: $1" >&2
      usage
      ;;
  esac
done

if [ -z "${CONTENT_VERSION}" ]; then
  if [[ "${DISPLAY_VERSION}" =~ ^1\.0\.([0-9]+)$ ]]; then
    PATCH_NUM="${BASH_REMATCH[1]}"
    if [ "${PATCH_NUM}" -ge 2 ]; then
      CONTENT_VERSION=$(( (PATCH_NUM - 1) * 65536 ))
    fi
  fi
fi

if [ -z "${CONTENT_VERSION}" ]; then
  echo "Provide --content-version <multiple_of_65536> for version '${DISPLAY_VERSION}'." >&2
  exit 1
fi

BASE_NSP_DIR="$(cd "$(dirname "${BASE_NSP_ARG}")" && pwd)"
BASE_NSP_NAME="$(basename "${BASE_NSP_ARG}")"
BASE_NSP_PATH="${BASE_NSP_DIR}/${BASE_NSP_NAME}"

KEYS_DIR="$(cd "$(dirname "${KEYS_ARG}")" && pwd)"
KEYS_NAME="$(basename "${KEYS_ARG}")"
KEYS_PATH="${KEYS_DIR}/${KEYS_NAME}"

mkdir -p "${OUT_DIR}"
OUT_DIR="$(cd "${OUT_DIR}" && pwd)"

if [ -z "${BASE_MANIFEST}" ] && [[ "${BASE_NSP_NAME}" =~ _v([0-9]+\.[0-9]+\.[0-9]+)\.nsp$ ]]; then
  CANDIDATE="${ROOT_DIR}/build-nx/releases/v${BASH_REMATCH[1]}/manifest.json"
  if [ -f "${CANDIDATE}" ]; then
    BASE_MANIFEST="${CANDIDATE}"
  fi
fi

for req in \
  "${ROOT_DIR}/build-nx/exefs/main" \
  "${ROOT_DIR}/build-nx/exefs/main.npdm" \
  "${ROOT_DIR}/tools/build_update_nsp.py" \
  "${ROOT_DIR}/tools/hacpack-bktr.patch" \
  "${BASE_NSP_PATH}" \
  "${KEYS_PATH}"; do
  if [ ! -e "${req}" ]; then
    echo "Missing required input: ${req}" >&2
    exit 1
  fi
done

PATCH_TITLE_ID="01005a5745492800"
IMAGE="docker.io/devkitpro/devkita64:latest"
WORK_TMP="${ROOT_DIR}/build-nx/update_nsp_work"
rm -rf "${WORK_TMP}"
mkdir -p "${WORK_TMP}"
trap 'rm -rf "${WORK_TMP}"' EXIT

EXTRA_MOUNTS=()
ROMFS_ARG=""
if [ -n "${GAME_DIR}" ]; then
  GAME_DIR="$(cd "${GAME_DIR}" && pwd)"
  for req in "${GAME_DIR}/ZWEI2PDX9.exe" "${GAME_DIR}/data" "${GAME_DIR}/bgm" "${GAME_DIR}/wav" "${GAME_DIR}/bin"; do
    if [ ! -e "${req}" ]; then
      echo "Missing required game asset: ${req}" >&2
      exit 1
    fi
  done
  mkdir -p "${WORK_TMP}/romfs_base/data" "${WORK_TMP}/romfs_base/bgm" "${WORK_TMP}/romfs_base/wav" "${WORK_TMP}/romfs_base/bin" "${WORK_TMP}/romfs_base/shaders"
  cp "${GAME_DIR}/ZWEI2PDX9.exe" "${WORK_TMP}/romfs_base/ZWEI2PDX9.exe"
  EXTRA_MOUNTS+=(
    -v "${WORK_TMP}/romfs_base:/romfs:ro"
    -v "${GAME_DIR}/data:/romfs/data:ro"
    -v "${GAME_DIR}/bgm:/romfs/bgm:ro"
    -v "${GAME_DIR}/wav:/romfs/wav:ro"
    -v "${GAME_DIR}/bin:/romfs/bin:ro"
    -v "${ROOT_DIR}/build-nx/shaders:/romfs/shaders:ro"
  )
  ROMFS_ARG="/romfs"
fi

BASE_MANIFEST_CONTAINER=""
if [ -n "${BASE_MANIFEST}" ] && [ -f "${BASE_MANIFEST}" ]; then
  cp "${BASE_MANIFEST}" "${WORK_TMP}/base_manifest.json"
  BASE_MANIFEST_CONTAINER="/work/build-nx/update_nsp_work/base_manifest.json"
fi

container run --rm \
  -m 4G -c 4 \
  -e "KEYS_NAME=${KEYS_NAME}" \
  -e "BASE_NSP_NAME=${BASE_NSP_NAME}" \
  -e "PATCH_TITLE_ID=${PATCH_TITLE_ID}" \
  -e "DISPLAY_VERSION=${DISPLAY_VERSION}" \
  -e "CONTENT_VERSION=${CONTENT_VERSION}" \
  -e "ROMFS_ARG=${ROMFS_ARG}" \
  -e "BASE_MANIFEST_CONTAINER=${BASE_MANIFEST_CONTAINER}" \
  -e "SKIP_FULL_VERIFY=${SKIP_FULL_VERIFY}" \
  -v "${ROOT_DIR}:/work" \
  -v "${OUT_DIR}:/out" \
  -v "${KEYS_DIR}:/keys_dir:ro" \
  -v "${BASE_NSP_DIR}:/base_dir:ro" \
  ${EXTRA_MOUNTS[@]+"${EXTRA_MOUNTS[@]}"} \
  -w /work \
  "${IMAGE}" \
  bash -euo pipefail -c '
    export DEVKITPRO=/opt/devkitpro
    export PATH="${DEVKITPRO}/tools/bin:${PATH}"
    KEYS_FILE="/keys_dir/${KEYS_NAME}"
    BASE_NSP_FILE="/base_dir/${BASE_NSP_NAME}"
    OUT_NSP="/out/ZweiNX_${PATCH_TITLE_ID}_v${DISPLAY_VERSION}.nsp"
    PATCH_STAMP="$(sha256sum /work/tools/hacpack-bktr.patch | awk "{print \$1}")"
    HACPACK_BIN="/work/build-nx/tools/hacpack"
    HACPACK_STAMP="/work/build-nx/tools/hacpack.bktr.sha256"

    mkdir -p /work/build-nx/tools
    if [ ! -x "${HACPACK_BIN}" ] || [ ! -f "${HACPACK_STAMP}" ] || [ "$(cat "${HACPACK_STAMP}")" != "${PATCH_STAMP}" ]; then
      rm -rf /tmp/hacPack
      git clone --depth 1 https://github.com/DarkMatterCore/hacPack.git /tmp/hacPack
      git -C /tmp/hacPack apply --ignore-whitespace /work/tools/hacpack-bktr.patch
      cp /tmp/hacPack/config.mk.template /tmp/hacPack/config.mk
      make -C /tmp/hacPack -j4
      cp /tmp/hacPack/hacpack "${HACPACK_BIN}"
      chmod +x "${HACPACK_BIN}"
      echo "${PATCH_STAMP}" > "${HACPACK_STAMP}"
    fi

    PY_ARGS=(
      /work/tools/build_update_nsp.py
      --base-nsp "${BASE_NSP_FILE}"
      --exefs-dir /work/build-nx/exefs
      --display-version "${DISPLAY_VERSION}"
      --content-version "${CONTENT_VERSION}"
      --keyset "${KEYS_FILE}"
      --output "${OUT_NSP}"
      --hacpack "${HACPACK_BIN}"
      --workdir /work/build-nx/update_nsp_work/py
      --shaders-dir /work/build-nx/shaders
    )
    if [ -n "${ROMFS_ARG}" ]; then
      PY_ARGS+=(--romfs-dir "${ROMFS_ARG}")
    fi
    if [ -n "${BASE_MANIFEST_CONTAINER}" ]; then
      PY_ARGS+=(--base-manifest "${BASE_MANIFEST_CONTAINER}")
    fi
    if [ "${SKIP_FULL_VERIFY}" = "1" ]; then
      PY_ARGS+=(--skip-full-romfs-verify)
    fi

    python3 "${PY_ARGS[@]}"
    ls -lh "${OUT_NSP}"
  '
