#!/usr/bin/env bash
set -euo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
DIR="$(cd "${1:-$HERE}" && pwd)"
OUT="${2:-$DIR/garnet-ios27-dualboot.img}"
CMDLINE="${CMDLINE:-cpus=8 bootcpu=7 cpufreq=1 ddr=2 buttons=1 battery=1 adsp=1 touchscreen=1 launchd_unsecure_cache=1 gpu=1 metal=1 metal_defer=1 metal_gmem=1 metal_gmem_draws=24 metal_all=1 adreno_gmem_window=1 gpu_recover=1 adreno_speed=8 ufs=2}"

LOADER="$DIR/loader.efi"
KERNEL="$DIR/mach.development.bcm2837"
RAMDISK="$DIR/userland/root26-darwin.apfs"
IDENTITY="$DIR/userland/identity.blob"
MKPAYLOAD="$DIR/xnuloader/mkpayload.py"
MKXNUIMG="$DIR/mkxnuimg.py"

for f in "$LOADER" "$KERNEL" "$RAMDISK" "$IDENTITY" "$MKPAYLOAD" "$MKXNUIMG"; do
    if [ ! -f "$f" ]; then
        echo "mkdualboot.sh: missing required file: $f" >&2
        exit 1
    fi
done

TMP_PAYLOAD="$(mktemp "${TMPDIR:-/tmp}/garnet-dualboot-payload.XXXXXX.bin")"
trap 'rm -f "$TMP_PAYLOAD"' EXIT

python3 "$MKPAYLOAD" -o "$TMP_PAYLOAD" \
    "loader.efi=$LOADER" \
    "kernel=$KERNEL" \
    "ramdisk=$RAMDISK" \
    "identity=$IDENTITY" \
    --cmdline "$CMDLINE"

(cd "$DIR" && python3 "$MKXNUIMG" -d garnet -p "$TMP_PAYLOAD" -o "$OUT")
ls -lh "$OUT"
sha256sum "$OUT"
