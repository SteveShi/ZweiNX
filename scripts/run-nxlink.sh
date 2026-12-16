#!/usr/bin/env bash
set -euo pipefail

if [ "$#" -lt 1 ]; then
  echo "Usage: $0 <switch_ip> [--no-build]" >&2
  exit 1
fi

SWITCH_IP="$1"
NO_BUILD="${2:-}"
ROOT_DIR="$(cd "$(dirname "$0")/.." && pwd)"
NXLINK_BIN="${ROOT_DIR}/build/nxlink"

if [ "${NO_BUILD}" != "--no-build" ]; then
  "${ROOT_DIR}/scripts/build-switch.sh"
fi

if [ ! -f "${ROOT_DIR}/build-nx/ZweiNX.nro" ]; then
  echo "Missing ${ROOT_DIR}/build-nx/ZweiNX.nro" >&2
  exit 1
fi

if [ ! -x "${NXLINK_BIN}" ]; then
  mkdir -p "${ROOT_DIR}/build"
  TMP_C="$(mktemp /tmp/nxlink.XXXXXX.c)"
  curl -fsSL https://raw.githubusercontent.com/switchbrew/switch-tools/master/src/nxlink.c -o "${TMP_C}"
  cc -O2 -DPACKAGE_VERSION=\"1.0\" "${TMP_C}" -lz -o "${NXLINK_BIN}"
  rm -f "${TMP_C}"
fi

exec "${NXLINK_BIN}" -s -a "${SWITCH_IP}" "${ROOT_DIR}/build-nx/ZweiNX.nro"
