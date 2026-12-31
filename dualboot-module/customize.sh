#!/system/bin/sh
# Runs under Magisk, KernelSU, and APatch installers (updater-script is #MAGISK).
# Magisk's unzip strips POSIX +x bits, so set modes, owner, and SELinux context explicitly.
SKIPUNZIP=0

set_exec_perm() {
  [ -e "$1" ] || return 0
  if command -v set_perm >/dev/null 2>&1; then
    set_perm "$1" 0 0 0755 u:object_r:system_file:s0
  else
    chown 0:0 "$1" 2>/dev/null || true
    chmod 0755 "$1"
    chcon u:object_r:system_file:s0 "$1" 2>/dev/null || true
  fi
}

set_file_perm() {
  [ -e "$1" ] || return 0
  if command -v set_perm >/dev/null 2>&1; then
    set_perm "$1" 0 0 0644 u:object_r:system_file:s0
  else
    chown 0:0 "$1" 2>/dev/null || true
    chmod 0644 "$1"
    chcon u:object_r:system_file:s0 "$1" 2>/dev/null || true
  fi
}

if [ -d "$MODPATH/bin" ]; then
  chown 0:0 "$MODPATH/bin" 2>/dev/null || true
  chmod 0755 "$MODPATH/bin"
  chcon u:object_r:system_file:s0 "$MODPATH/bin" 2>/dev/null || true
fi
if [ -d "$MODPATH/webroot" ]; then
  chown 0:0 "$MODPATH/webroot" 2>/dev/null || true
  chmod 0755 "$MODPATH/webroot"
  chcon u:object_r:system_file:s0 "$MODPATH/webroot" 2>/dev/null || true
fi

set_exec_perm "$MODPATH/bin/hakios-dualboot"
set_exec_perm "$MODPATH/bin/hakios-dsu-direct"
set_exec_perm "$MODPATH/post-fs-data.sh"
set_exec_perm "$MODPATH/uninstall.sh"
set_file_perm "$MODPATH/module.prop"
set_file_perm "$MODPATH/webroot/index.html"
set_file_perm "$MODPATH/garnet-ios27-dualboot.img"
set_file_perm "$MODPATH/boot_img.epoch"
set_file_perm "$MODPATH/customize.sh"

ui_print "- HackiOS Garnet Dual-Boot Manager permissions set (0755 bin/post-fs-data/uninstall, 0644 assets)"
