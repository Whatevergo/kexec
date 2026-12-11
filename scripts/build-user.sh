#!/usr/bin/env bash
# Static aarch64 loader; libfdt comes from AuxiliaryOS's dtc submodule.
set -euo pipefail
TOP="$(cd "$(dirname "$0")/.." && pwd)"
FDT="$TOP/src/AuxiliaryOS/libs/libfdt/upstream/libfdt"
OUT="$TOP/dist"
mkdir -p "$OUT"
aarch64-linux-gnu-gcc -static -O2 -Wall -Wextra -Wno-sign-compare -I"$FDT" \
  -o "$OUT/kexec-lkm" "$TOP/kexec-lkm/user/kexec-lkm.c" \
  "$FDT"/fdt.c "$FDT"/fdt_ro.c "$FDT"/fdt_rw.c "$FDT"/fdt_wip.c "$FDT"/fdt_strerror.c "$FDT"/fdt_sw.c "$FDT"/fdt_addresses.c
ls -la "$OUT/kexec-lkm"
