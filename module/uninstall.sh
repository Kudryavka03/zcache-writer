#!/system/bin/sh
nsenter -t 1 -m -- /system/bin/umount -l /system/lib64/libz.so 2>/dev/null || umount -l /system/lib64/libz.so 2>/dev/null || true
nsenter -t 1 -m -- /system/bin/umount -l /vendor/lib64/libz.so 2>/dev/null || umount -l /vendor/lib64/libz.so 2>/dev/null || true
