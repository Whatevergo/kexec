#!/usr/bin/env bash
# Build AuxiliaryOS for warsaw kexec: sm8750_defconfig minus MMC/charger, UFS read-only (configs/warsaw-kexec_defconfig).
# Output: src/AuxiliaryOS/build-warsaw/{kernel.kern,initramfs.cpio}
# NODISP=1: same without the MSM display driver, into build-warsaw-nodisp (A/B for display bring-up).
set -euo pipefail
TOP="$(cd "$(dirname "$0")/.." && pwd)"
SRC="$TOP/src/AuxiliaryOS"
O="$SRC/build-warsaw${NODISP:+-nodisp}"
DEFCONFIG="$TOP/configs/warsaw-kexec_defconfig"
mkdir -p "$O"
if [ -n "${NODISP:-}" ]; then
  sed 's/^CONFIG_DISPLAY_MSM=y$/# CONFIG_DISPLAY_MSM is not set/' "$DEFCONFIG" > "$O/warsaw-kexec-nodisp_defconfig"
  DEFCONFIG="$O/warsaw-kexec-nodisp_defconfig"
fi
cd "$SRC"
# kconfig only accepts its fixed defconfig goals; build conf once, then feed our file directly.
make O="$O" ARCH=arm64 sm8750_defconfig >/dev/null
ARCH=arm64 srctree="$SRC" KCONFIG_CONFIG="$O/.config" "$O/scripts/kconfig/conf" --defconfig="$DEFCONFIG" "$SRC/Kconfig"
for s in MMC CHARGER_SC96231 BATTERY_BQ27XXX QCOM_FASTRPC; do
  if grep -q "^CONFIG_$s=y" "$O/.config"; then echo "FAIL: CONFIG_$s still enabled" >&2; exit 1; fi
done
# Everything else from sm8750_defconfig must survive (an unset ARCH silently drops all ARM64 deps).
for s in UFS QCOM_SOC SERIAL_QCOM WATCHDOG_QCOM PINCTRL_QCOM ${NODISP:+_}DISPLAY_MSM; do
  [ "$s" = _DISPLAY_MSM ] && continue
  grep -q "^CONFIG_$s=y" "$O/.config" || { echo "FAIL: CONFIG_$s missing" >&2; exit 1; }
done
if [ -n "${NODISP:-}" ] && grep -q "^CONFIG_DISPLAY_MSM=y" "$O/.config"; then echo "FAIL: DISPLAY_MSM still enabled" >&2; exit 1; fi
# gcc 15 makes -Wformat-security an error; upstream builds with an older toolchain.
make O="$O" ARCH=arm64 LTO=0 CFLAGS="-Wno-error=format-security" -j"$(nproc)" "$@"
ls -la "$O/kernel.kern" "$O/initramfs.cpio"
