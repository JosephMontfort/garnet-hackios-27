#!/system/bin/sh
MODDIR=${0%/*}
BIN="$MODDIR/system/bin/hakios-dualboot"
[ -x "$BIN" ] || BIN="/system/bin/hakios-dualboot"

echo "=========================================="
echo " HackiOS Garnet Dual-Boot Manager v1.0"
echo "=========================================="
"$BIN" status
echo "------------------------------------------"
echo "Volume Up   : Reboot to Recovery (HackiOS 27)"
echo "Volume Down : Save last iOS boot log"
echo "Wait 8s     : Save last iOS boot log & exit"
echo "------------------------------------------"

choice=""
end=$(( $(date +%s) + 8 ))
while [ "$(date +%s)" -lt "$end" ]; do
  ev=$(timeout 1 getevent -lqc 1 2>/dev/null || true)
  case "$ev" in
    *KEY_VOLUMEUP*DOWN*) choice="ios"; break ;;
    *KEY_VOLUMEDOWN*DOWN*) choice="log"; break ;;
  esac
done

case "$choice" in
  ios)
    echo ">> Rebooting to recovery (HackiOS 27)..."
    "$BIN" boot-ios
    ;;
  *)
    echo ">> Saving persistent dual-boot log..."
    "$BIN" save-log 2>/dev/null || true
    ;;
esac
