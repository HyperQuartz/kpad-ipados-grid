#!/system/bin/sh
# One-shot: put the 14:09 prefs snapshot back while the launcher is kept dead
# (MT is foreground, so home does not respawn until we press HOME). The key
# value that matters is is_vertical_data_in_db_on_desktop_mode=false.
D=/data/user_de/0/com.miui.home/shared_prefs
S=/sdcard/Download/kprefs_new/launcher_sharedpreference.xml
F=$D/launcher_sharedpreference.xml
L=/sdcard/Download/pf_fix.txt
: > "$L"
U=$(stat -c %u "$F"); G=$(stat -c %g "$F"); M=$(stat -c %a "$F")
echo "mode u=$U g=$G m=$M" >>"$L"
for i in 1 2 3 4 5; do
  p=$(pidof com.miui.home)
  [ -n "$p" ] && kill -9 $p 2>>"$L"
  cp "$S" "$F" >>"$L" 2>&1
  chown "$U:$G" "$F" >>"$L" 2>&1
  chmod "$M" "$F" >>"$L" 2>&1
  restorecon "$F" >>"$L" 2>&1
  sleep 1
  A=$(md5sum "$F" | cut -d' ' -f1)
  B=$(md5sum "$S" | cut -d' ' -f1)
  echo "try $i file=$A src=$B running=$(pidof com.miui.home)" >>"$L"
  [ "$A" = "$B" ] && break
done
echo DONE >>"$L"
