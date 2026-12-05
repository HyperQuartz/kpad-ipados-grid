#!/system/bin/sh
# KernelSU extracts module files with mode 0644; boot/uninstall scripts must be executable.
chmod 0755 "$MODPATH/post-fs-data.sh" "$MODPATH/uninstall.sh" 2>/dev/null
