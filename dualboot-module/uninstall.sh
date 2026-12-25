#!/system/bin/sh
# Preserve recovery*.orig.img and legacy boot_b.orig.img backups in /data/adb/hakios-dualboot unless manually removed.
rm -f /data/adb/hakios-dualboot/task.pid /data/adb/hakios-dualboot/task.rc /data/adb/hakios-dualboot/task.log
