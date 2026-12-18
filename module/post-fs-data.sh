#!/system/bin/sh
# Enforce safe boot defaults, publish HyperQuartz suite linkage props, and clean up leftover HyperCeiler binaries.
MODDIR=${0%/*}
LOG=/data/local/tmp/kpad_ipados_grid_boot.log
if [ -f "$LOG" ] && [ "$(wc -c < "$LOG" 2>/dev/null || echo 0)" -gt 32768 ]; then
    mv -f "$LOG" "${LOG}.prev" 2>/dev/null
fi
exec > "$LOG" 2>&1
echo "=== kpad_ipados_grid $(date) ==="

SUITE_EN=$(getprop debug.kpad.suite.en)
[ -z "$SUITE_EN" ] && SUITE_EN=$(getprop persist.kpad.suite.en)
GRID_EN=$(getprop debug.kpad.grid.en)
[ -z "$GRID_EN" ] && GRID_EN=$(getprop persist.kpad.grid.en)

if [ "$SUITE_EN" = "0" ] || [ "$GRID_EN" = "0" ]; then
    echo "disabled by suite/grid switch (suite=${SUITE_EN:-1} grid=${GRID_EN:-1})"
    echo "=== done ==="
    exit 0
fi

setprop debug.kpad.rows 5
setprop debug.kpad.rowsrestore 0
MOD_VER=$(sed -n 's/^version=//p' "$MODDIR/module.prop" 2>/dev/null | head -n 1)
setprop debug.kpad.suite.grid "${MOD_VER:-v2.5.6}"
setprop debug.kpad.grid.layout "6x5:5x6"
setprop debug.kpad.grid.dock_radius 12
setprop debug.kpad.grid.dock_h 95.5
setprop debug.kpad.grid.pdock_h 78.0
setprop debug.kpad.grid.dock_bottom 6.5
setprop debug.kpad.grid.pdock_bottom 4.5
setprop debug.kpad.grid.hidegesture 1

for mod in kpad_ios_fonts kpad_ios_glass kpad_ios_statusbar kpad_wallpaper_crop; do
    if [ -f "/data/adb/modules/$mod/module.prop" ] && [ ! -f "/data/adb/modules/$mod/disable" ]; then
        mver=$(sed -n 's/^version=//p' "/data/adb/modules/$mod/module.prop" 2>/dev/null | head -n 1)
        echo "sibling active: $mod (${mver:-?})"
    else
        echo "sibling absent: $mod"
    fi
done

rm -f /data/app/*/com.miui.home-*/lib/arm64/libHyperCeilerNative.so \
      /data/local/tmp/libHyperCeilerNative.so \
      /data/local/tmp/kpad_hc_engine_path \
      /data/user_de/0/com.miui.home/libHyperCeilerNative.so 2>/dev/null

echo "=== done ==="
