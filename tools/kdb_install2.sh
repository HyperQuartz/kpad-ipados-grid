#!/system/bin/sh
# Install the prepared grid database AND the shared-prefs copy that records the
# grid shape (desktop_cell_count_in_db=6x5), then leave home stopped so the next
# start loads them. Home is SIGKILLed and both files are rewritten until their
# digests have matched the sources for a full second; this shell's `am` cannot
# reach the activity service, so killing is the only lever available.
D=/data/user_de/0/com.miui.home
SDB=/sdcard/Download/kdb_new/launcher_rotatable6x4.db
SPF=/sdcard/Download/kprefs_new/launcher_sharedpreference.xml
FDB=$D/databases/launcher_rotatable6x4.db
FPF=$D/shared_prefs/launcher_sharedpreference.xml
L=/sdcard/Download/kdb_inst2.txt
: > "$L"
UDB=$(stat -c %u "$FDB" 2>>"$L")
GDB=$(stat -c %g "$FDB" 2>>"$L")
MDB=$(stat -c %a "$FDB" 2>>"$L")
UPF=$(stat -c %u "$FPF" 2>>"$L")
GPF=$(stat -c %g "$FPF" 2>>"$L")
MPF=$(stat -c %a "$FPF" 2>>"$L")
echo "db u=$UDB g=$GDB m=$MDB | prefs u=$UPF g=$GPF m=$MPF" >>"$L"
S1=$(md5sum "$SDB" | cut -d' ' -f1)
S2=$(md5sum "$SPF" | cut -d' ' -f1)
echo "src db=$S1 prefs=$S2" >>"$L"
n=0
ok=0
while [ $n -lt 15 ]; do
  p=$(pidof com.miui.home)
  [ -n "$p" ] && kill -9 $p 2>>"$L"
  cp "$SDB" "$FDB" >>"$L" 2>&1
  rm -f "$FDB-wal" "$FDB-shm" >>"$L" 2>&1
  cp "$SPF" "$FPF" >>"$L" 2>&1
  chown "$UDB:$GDB" "$FDB" >>"$L" 2>&1
  chmod "$MDB" "$FDB" >>"$L" 2>&1
  restorecon "$FDB" >>"$L" 2>&1
  chown "$UPF:$GPF" "$FPF" >>"$L" 2>&1
  chmod "$MPF" "$FPF" >>"$L" 2>&1
  restorecon "$FPF" >>"$L" 2>&1
  sleep 1
  M1=$(md5sum "$FDB" | cut -d' ' -f1)
  M2=$(md5sum "$FPF" | cut -d' ' -f1)
  if [ "$M1" = "$S1" ] && [ "$M2" = "$S2" ]; then
    ok=1
    break
  fi
  echo "try $n db=$M1 prefs=$M2 running=$(pidof com.miui.home)" >>"$L"
  n=$((n+1))
done
echo "stable=$ok tries=$n running=$(pidof com.miui.home)" >>"$L"
echo DONE >>"$L"
