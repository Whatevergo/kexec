#!/usr/bin/env bash
# After an exec: wait for the vendor service to dump the previous boot's ramoops into
# /data/vendor/diag/last_kmsg, pull it and print the next OS's part (after "kexec_lkm: bye").
#   scripts/auxlog.sh [previous-dump-header]   -> tmp/auxlog-<time>/{last_kmsg,last_hyplog,aux.log}
set -euo pipefail
TOP="$(cd "$(dirname "$0")/.." && pwd)"
PHONE=${PHONE:-b784178b}; A="adb -s $PHONE"; D=/data/local/tmp/kexec
OLD=${1:-}
for i in $(seq 60); do
  h=$($A shell 'su -c "head -c 48 /data/vendor/diag/last_kmsg"' 2>/dev/null | tr -c '[:print:]' ' ' || true)
  [ -n "$h" ] && [ "$h" != "$OLD" ] && break; sleep 3
done
echo "dump: $h"
OUT="$TOP/tmp/auxlog-$(date +%m%d-%H%M%S)"; mkdir -p "$OUT"
$A shell "su -c 'rm -rf $D/dl; mkdir $D/dl; cp /data/vendor/diag/last_kmsg /data/vendor/diag/last_hyplog $D/dl/; chmod -R a+r $D/dl'"
$A pull $D/dl/. "$OUT/" >/dev/null
tr -c '[:print:]\n' '?' < "$OUT/last_kmsg" | awk '/kexec_lkm: bye/{p=1;next} p' | grep -av "INFO: prev:" > "$OUT/aux.log" || true
echo "$OUT: $(wc -l < "$OUT/aux.log") AuxiliaryOS lines"
tr -c '[:print:]\n' '?' < "$OUT/last_hyplog" | grep -a -E "WDT|Abort" | tail -3 || true
