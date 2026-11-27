#!/system/bin/sh
# Stage HyperCeiler's native home engine for the late loader. The debug-property
# calibration stays OFF by default: setting debug.hyperceiler.layout.grid with a
# cell_x value while grid is disabled made the launcher reflow the home layout.
# Enable it only for a controlled experiment:
#   setprop debug.hyperceiler.layout.override 1
#   setprop debug.hyperceiler.layout.knobs "..."
setprop debug.hyperceiler.layout.override 0

# Grid calibration that must survive a reboot.
#   rows=5          the layout really builds five rows (config+0x23).
#   rowsrestore=0   the per-frame "write rows back to 4" hack is obsolete and
#                   actively harmful now that shared_prefs records the grid as
#                   6x5: it hides the fifth row. Keep it off.
# 6x5 also needs shared_prefs/launcher_sharedpreference.xml in the launcher's
# device-encrypted storage to say desktop_cell_count_in_db=6x5, otherwise rows
# whose cellY is 4 are dropped while the database is loaded.
setprop debug.kpad.rows 5
setprop debug.kpad.rowsrestore 0

SRC=/data/adb/modules/kpad_ipados_grid/system/lib64/libHyperCeilerNative.so

# Stage the engine in the launcher's own native library directory: that is the
# one place the app may both see and execute code from (apk_data_file).
for dir in /data/app/*/com.miui.home-*/lib/arm64; do
  [ -d "$dir" ] || continue
  cp "$SRC" "$dir/libHyperCeilerNative.so"
  chown 0:0 "$dir/libHyperCeilerNative.so" 2>/dev/null
  chmod 0644 "$dir/libHyperCeilerNative.so"
  printf '%s\n' "$dir/libHyperCeilerNative.so" > /data/local/tmp/kpad_hc_engine_path 2>/dev/null
  chmod 0644 /data/local/tmp/kpad_hc_engine_path 2>/dev/null
done

# Secondary staging points for diagnostics.
cp "$SRC" /data/local/tmp/libHyperCeilerNative.so 2>/dev/null
chmod 0644 /data/local/tmp/libHyperCeilerNative.so 2>/dev/null
cp "$SRC" /data/user_de/0/com.miui.home/libHyperCeilerNative.so 2>/dev/null
chown "$(stat -c %u:%g /data/user_de/0/com.miui.home 2>/dev/null)" \
    /data/user_de/0/com.miui.home/libHyperCeilerNative.so 2>/dev/null
chmod 0644 /data/user_de/0/com.miui.home/libHyperCeilerNative.so 2>/dev/null
