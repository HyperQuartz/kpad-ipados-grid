#!/system/bin/sh
# Enforce safe boot defaults and clean up any leftover HyperCeiler native engine binaries.
MODDIR=${0%/*}
LOG=/data/local/tmp/kpad_ipados_grid_boot.log
exec > "$LOG" 2>&1
echo "=== kpad_ipados_grid $(date) ==="

setprop debug.kpad.rows 5
setprop debug.kpad.rowsrestore 0

rm -f /data/app/*/com.miui.home-*/lib/arm64/libHyperCeilerNative.so \
      /data/local/tmp/libHyperCeilerNative.so \
      /data/local/tmp/kpad_hc_engine_path \
      /data/user_de/0/com.miui.home/libHyperCeilerNative.so 2>/dev/null

echo "=== done ==="
