#!/system/bin/sh
# Starts the Shizuku server at boot the way "adb shell <starter>" does (Voidstrap on Android sets Roblox FFlags through Shizuku),
# so no USB/wireless debugging is needed. Runs as the shell user (hook.sh service gbos_shizuku). Does nothing without Shizuku.
p=$(pm path --user 10 moe.shizuku.privileged.api 2>/dev/null || pm path moe.shizuku.privileged.api 2>/dev/null)
p=${p%%
*}
p=${p#package:}
[ -n "$p" ] && exec "${p%/*}/lib/x86_64/libshizuku.so"
