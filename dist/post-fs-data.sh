#!/system/bin/sh
# post-fs-data.sh — 开机早期清理历史温度挂载（温度伪装功能已移除）
# 此时 /data 已挂载，sysfs 已就绪

MODDIR=${0%/*}
BIN="$MODDIR/bin/temp_charge_boost"

# 等待 sysfs 就绪（最多 15 秒）
i=0
while [ $i -lt 15 ]; do
  [ -d /sys/devices/virtual/thermal/thermal_zone0 ] && break
  sleep 1
  i=$((i+1))
done

[ -x "$BIN" ] || exit 0

# 应用伪装（幂等）
"$BIN" restore 2>/dev/null   # 温度伪装已移除：开机只清理历史挂载

exit 0