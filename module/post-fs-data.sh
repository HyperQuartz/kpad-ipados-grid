#!/system/bin/sh
# Stage HyperCeiler's native home engine for the late loader and enforce safe boot defaults.
MODDIR=${0%/*}
LOG=/data/local/tmp/kpad_ipados_grid_boot.log
exec > "$LOG" 2>&1
echo "=== kpad_ipados_grid $(date) ==="

setprop debug.hyperceiler.layout.override 0
setprop debug.kpad.rows 5
setprop debug.kpad.rowsrestore 0

SRC="$MODDIR/system/lib64/libHyperCeilerNative.so"
[ -f "$SRC" ] || { echo "missing engine: $SRC"; exit 0; }

stage_if_changed() {
    src="$1"
    dst="$2"
    if [ -f "$dst" ] && cmp -s "$src" "$dst"; then
        return 0
    fi
    rm -f "$dst"
    cp -f "$src" "$dst" || return 1
    chmod 0644 "$dst" 2>/dev/null
    return 0
}

for dir in /data/app/*/com.miui.home-*/lib/arm64; do
    [ -d "$dir" ] || continue
    if stage_if_changed "$SRC" "$dir/libHyperCeilerNative.so"; then
        chown 0:0 "$dir/libHyperCeilerNative.so" 2>/dev/null
        chcon u:object_r:apk_data_file:s0 "$dir/libHyperCeilerNative.so" 2>/dev/null
        printf '%s\n' "$dir/libHyperCeilerNative.so" > /data/local/tmp/kpad_hc_engine_path 2>/dev/null
        chmod 0644 /data/local/tmp/kpad_hc_engine_path 2>/dev/null
        echo "staged $dir/libHyperCeilerNative.so"
    fi
done

if stage_if_changed "$SRC" /data/local/tmp/libHyperCeilerNative.so; then
    echo "staged /data/local/tmp/libHyperCeilerNative.so"
fi

if [ -d /data/user_de/0/com.miui.home ]; then
    if stage_if_changed "$SRC" /data/user_de/0/com.miui.home/libHyperCeilerNative.so; then
        chown "$(stat -c %u:%g /data/user_de/0/com.miui.home 2>/dev/null)" \
            /data/user_de/0/com.miui.home/libHyperCeilerNative.so 2>/dev/null
        echo "staged /data/user_de/0/com.miui.home/libHyperCeilerNative.so"
    fi
fi

echo "=== done ==="
