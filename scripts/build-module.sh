#!/usr/bin/env bash
# Build kexec_lkm.ko for android15-6.6 with the same DDK image gunyah_host_mod uses.
# Output: dist/android15-6.6/kexec_lkm.ko
set -euo pipefail
TOP="$(cd "$(dirname "$0")/.." && pwd)"
IMG=${IMG:-ghcr.io/ylarod/ddk-min:android15-6.6}
OUT="$TOP/dist/android15-6.6"
mkdir -p "$OUT"
rm -f "$OUT/kexec_lkm.ko"
docker run --rm -v "$TOP/kexec-lkm/kernel:/src:ro" -v "$OUT:/out" "$IMG" bash -lc '
  set -e
  K=/opt/ddk/kdir/$(ls /opt/ddk/kdir)
  export PATH=$(ls -d /opt/ddk/clang/clang-*)/bin:$PATH
  B=/tmp/build; mkdir -p "$B"; cp /src/* "$B/"
  make -C "$K" -j"$(nproc)" M="$B" ARCH=arm64 LLVM=1 LLVM_IAS=1 modules
  llvm-strip -d "$B/kexec_lkm.ko"
  cp "$B/kexec_lkm.ko" /out/
'
[ -f "$OUT/kexec_lkm.ko" ] || { echo "FAIL: no kexec_lkm.ko" >&2; exit 1; }
ls -la "$OUT/kexec_lkm.ko"
