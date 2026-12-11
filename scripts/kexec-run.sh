#!/usr/bin/env bash
# Push kexec-lkm + an image to the phone, load it into a sandbox and (with --exec) jump.
#   scripts/kexec-run.sh hello              # P2: bare payload, writes pstore console then PSCI reset
#   scripts/kexec-run.sh auxos [--exec]     # P4: AuxiliaryOS (storage drivers compiled out)
#   scripts/kexec-run.sh pstore             # after the phone is back: dump pstore
#   MODARGS="exec_reason=2 wdt_bite_ms=0" scripts/kexec-run.sh hang|reset --exec   # E1/E2
#   EXECFLAGS=2: skip device_shutdown (KEXEC_LKM_F_NO_DEV_SHUTDOWN, debug)
#   RECLAIM=0: no probe list, AuxiliaryOS gets the page-precise /memory only
#   SCREENOFF=1: turn the display off before exec (stops MDP DMA)
#   KEEPDISPLAY=0: let Android's msm_drm shut the display down before exec. Default 1 keeps
#     msm_drm's shutdown hook skipped (module keep_drivers=msm_drm), which now works both
#     screen-on and screen-off with AuxiliaryOS's novatek,vis-display analog-bypass driver
#     (docs/issues.md 5); KEEPDISPLAY=0 while awake can hit a DPU pipe 0 frame timeout after
#     msm_pdev_shutdown().
# Without --exec it only loads and verifies (P1). Executing ends Android: the DroidVM
# must already be stopped and the user must have agreed.
set -euo pipefail
TOP="$(cd "$(dirname "$0")/.." && pwd)"
PHONE=${PHONE:-b784178b}   # USB serial over usbip (needs ~/.local/bin/adb), or 192.168.1.203:5555
A="adb -s $PHONE"
D=/data/local/tmp/kexec
what=${1:?hello|auxos|pstore}; shift || true
EXEC=0; [ "${1:-}" = "--exec" ] && EXEC=1
KEEPARG=""; [ "${KEEPDISPLAY:-1}" = 1 ] && KEEPARG="keep_drivers=msm_drm"
# RECLAIM=1 (default, auxos): pass the pages kept out of /memory as a probe list
# (module probe_list=1) and let AuxiliaryOS take back the clean ones (fmreclaim=1).
RECLAIM=${RECLAIM:-1}

if [ "$what" = pstore ]; then
  # Full copies go to tmp/pstore-<time>/ (the console zone is up to 2 MiB).
  OUT="$TOP/tmp/pstore-$(date +%m%d-%H%M%S)"; mkdir -p "$OUT"
  $A shell "su -c 'ls -la /sys/fs/pstore; rm -rf $D/pstore; mkdir -p $D/pstore; cp /sys/fs/pstore/* $D/pstore/ 2>/dev/null; chmod -R a+r $D/pstore'"
  $A pull $D/pstore/. "$OUT/" >/dev/null 2>&1 || true
  ls -la "$OUT"; for f in "$OUT"/*; do [ -f "$f" ] && { echo "== $f"; tail -c 3000 "$f"; echo; }; done
  exit 0
fi

$A shell "mkdir -p $D"
$A push "$TOP/dist/android15-6.6/kexec_lkm.ko" "$TOP/dist/kexec-lkm" $D/ >/dev/null
case "$what" in
  hello|hang|reset)
    # hang/reset: E1/E2 payloads (see docs/progress.md "fastboot 通道")
    $A push "$TOP/dist/$what.Image" $D/ >/dev/null
    LOAD="--kernel $D/$what.Image ${MEM:+--mem $MEM} --max-chunk ${MAXCHUNK:-32}" ;;
  auxos)
    # AUXBUILD=build-warsaw-nodisp for the display-less A/B kernel (NODISP=1 build-auxos.sh).
    # Skip the push when the phone copy already matches. Large pushes over usbipd-win need
    # ~/.local/bin/adb (splits 512-aligned bulk writes, usbipd-win #1005) or they hang.
    B=${AUXBUILD:-build-warsaw}; O="$TOP/src/AuxiliaryOS/$B"; K=$D/$B.kern
    if [ "$($A shell "md5sum $K 2>/dev/null" | cut -d' ' -f1)" != "$(md5sum "$O/kernel.kern" | cut -d' ' -f1)" ]; then
      $A push "$O/kernel.kern" $K >/dev/null
    fi
    $A push "$O/initramfs.cpio" $D/ >/dev/null
    LOAD="--kernel $K --initrd $D/initramfs.cpio ${MEM:+--mem $MEM} --max-chunk ${MAXCHUNK:-64}"
    AUXAPP="panic=${PANIC:-10} qcom_scm.download_mode=mini bootserial=ramoops display_no_firmware_fb qcom_ufs.readonly=1 ${AUXARGS:-}"
    [ "$RECLAIM" = 1 ] && { KEEPARG="$KEEPARG probe_list=1"; AUXAPP="$AUXAPP fmreclaim=1"; } ;;
  *) echo "unknown $what" >&2; exit 2 ;;
esac

if [ "$what" = auxos ]; then
  LOADLINE="./kexec-lkm load $LOAD --append \"$AUXAPP\" --dump-dtb $D/next.dtb"
else
  LOADLINE="./kexec-lkm load $LOAD --dump-dtb $D/next.dtb"
fi

$A shell "su -c 'cd $D && chmod 755 kexec-lkm && (! grep -q ^kexec_lkm /proc/modules || rmmod kexec_lkm) && insmod kexec_lkm.ko ${MODARGS:-} $KEEPARG &&
  sync && echo 3 > /proc/sys/vm/drop_caches && echo 1 > /proc/sys/vm/compact_memory &&
  $LOADLINE'"

if [ $EXEC = 1 ]; then
  # pmsg zone is separate from the console zone: if this marker survives the reset,
  # DDR (ramoops) is retained, so a missing payload text really means the jump failed.
  # mtdoops (Xiaomi) dumps the kernel log to the "oops" partition on reboot
  # notifiers and on panic; unload it so nothing on this path writes a partition.
  $A shell "su -c 'if grep -q ^mtdoops /proc/modules; then rmmod mtdoops || exit 1; fi; ! grep -q ^mtdoops /proc/modules'" ||
    { echo "cannot unload mtdoops, refusing to exec" >&2; exit 1; }
  # SCREENOFF=1: blank the panel first so MDP stops scanning out through apps-smmu
  # (its handoff stream faults once the next OS cleans the SMMU); a wake lock keeps
  # Android from suspending in the gap.
  if [ "${SCREENOFF:-0}" = 1 ]; then
    $A shell "su -c 'echo kexec-lkm > /sys/power/wake_lock; input keyevent 223; sleep 3; dumpsys power | grep -m1 mWakefulness='"
  fi
  $A shell "su -c 'echo kexec-lkm-marker-\$(date +%s) > /dev/pmsg0; cd $D && setsid nohup ./kexec-lkm exec ${EXECFLAGS:+--flags $EXECFLAGS} > $D/exec.log 2>&1 < /dev/null &'" || true
  echo "exec issued; wait for the phone to come back, then: $0 pstore"
fi
