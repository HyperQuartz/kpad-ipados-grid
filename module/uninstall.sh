#!/system/bin/sh
# Clean up staged HyperCeiler engine copies and caches on module uninstall.
# User layout databases (kpad_orient_layouts.db) are intentionally preserved.
for dir in /data/app/*/com.miui.home-*/lib/arm64; do
  [ -d "$dir" ] || continue
  rm -f "$dir/libHyperCeilerNative.so" 2>/dev/null
done
rm -f /data/local/tmp/libHyperCeilerNative.so \
      /data/local/tmp/kpad_hc_engine_path \
      /data/local/tmp/kpad_ipados_grid_boot.log \
      /data/local/tmp/kpad_ipados_grid_boot.log.prev \
      /data/user_de/0/com.miui.home/libHyperCeilerNative.so \
      /data/user_de/0/com.miui.home/files/kpad_va_cache.bin \
      /data/user_de/0/com.miui.home/kpad_hyos.log 2>/dev/null
exit 0
