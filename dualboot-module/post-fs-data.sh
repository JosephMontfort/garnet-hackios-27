#!/system/bin/sh
MODDIR=${0%/*}
DOWNLOAD_DIR="/storage/emulated/0/Download"
AUTOLOG="/data/adb/hakios-dualboot/autolog.log"

log_msg() {
  local ts msg
  ts=$(date '+%Y-%m-%d %H:%M:%S' 2>/dev/null || date 2>/dev/null || echo "?")
  msg="$1"
  mkdir -p /data/adb/hakios-dualboot 2>/dev/null || true
  printf '[%s] %s\n' "$ts" "$msg" >> "$AUTOLOG" 2>/dev/null || true
  command -v log >/dev/null 2>&1 && log -t hakios-dualboot "$msg" 2>/dev/null || true
}

run_save_log() {
  local bin="$MODDIR/bin/hakios-dualboot"
  [ -x "$bin" ] || bin="$MODDIR/system/bin/hakios-dualboot"
  [ -x "$bin" ] || bin="/system/bin/hakios-dualboot"
  if [ -x "$bin" ]; then
    "$bin" save-log
  elif [ -f "$MODDIR/bin/hakios-dualboot" ]; then
    /system/bin/sh "$MODDIR/bin/hakios-dualboot" save-log
  else
    echo "hakios-dualboot not found under $MODDIR"
    return 127
  fi
}

# Detach immediately so post-fs-data never blocks or bootloops Android.
(
  # 1. Wait for Android boot completion (bounded: 180s).
  waited=0
  while [ "$(getprop sys.boot_completed 2>/dev/null)" != "1" ]; do
    if [ "$waited" -ge 180 ]; then
      log_msg "autolog aborted: sys.boot_completed != 1 after ${waited}s"
      exit 0
    fi
    sleep 2
    waited=$((waited + 2))
  done

  # 2. Wait for Download directory to be mounted and writable (bounded: 60s).
  dl_waited=0
  while [ ! -d "$DOWNLOAD_DIR" ] || [ ! -w "$DOWNLOAD_DIR" ]; do
    if [ "$dl_waited" -ge 60 ]; then
      log_msg "autolog aborted: $DOWNLOAD_DIR not writable after ${dl_waited}s"
      exit 0
    fi
    sleep 2
    dl_waited=$((dl_waited + 2))
  done

  # 3. Wait 8 seconds after boot completion before saving.
  sleep 8

  # 4. Invoke the exact same save-log flow as WebUI's "Save Boot Log" button.
  log_msg "autolog starting: save-log"
  out=$(run_save_log 2>&1)
  rc=$?
  summary=$(printf '%s' "$out" | tr '\n' ' ' | cut -c1-240)
  log_msg "autolog finished rc=$rc: $summary"
) </dev/null >/dev/null 2>&1 &

exit 0
