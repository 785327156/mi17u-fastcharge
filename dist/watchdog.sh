#!/system/bin/sh
# 温度伪装模块看门狗 (v2)
# 为什么需要：service.sh 只在开机跑一次，daemon 被 Android 后台回收后
# 没有任何东西拉起它（历史日志多次出现"守护不在"）。
# v2 改进：原来 alive() 要遍历 /proc 并对每个进程 fork 一次 tr，
# 在 ksu 域下实测单轮就要几十秒，导致 60s 周期被拉长、看起来"没反应"。
# 现在只核对 daemon.pid 这一个进程的 cmdline（防 PID 复用），开销恒定。

MODDIR=${0%/*}
BIN="$MODDIR/bin/temp_charge_boost"
WD=/data/adb/temp_charge_boost
LOCK="$WD/watchdog.pid"
PIDF="$WD/daemon.pid"
LOG="$WD/run.log"

log() { echo "$(date '+%m-%d %H:%M:%S') [wd] $*" >> "$LOG" 2>/dev/null; }

alive() {
  pid=$(cat "$PIDF" 2>/dev/null | tr -d ' \t\r\n')
  case "$pid" in ''|*[!0-9]*) return 1 ;; esac
  [ -r "/proc/$pid/cmdline" ] || return 1
  c=$(tr '\0' ' ' < "/proc/$pid/cmdline" 2>/dev/null)
  case "$c" in *temp_charge_boost*daemon*) return 0 ;; esac
  return 1
}

mkdir -p "$WD" 2>/dev/null

# 单实例：锁文件里的 PID 必须真的还在跑 watchdog.sh
if [ -f "$LOCK" ]; then
  old=$(cat "$LOCK" 2>/dev/null | tr -d ' \t\r\n')
  case "$old" in ''|*[!0-9]*) old="" ;; esac
  if [ -n "$old" ] && [ -r "/proc/$old/cmdline" ]; then
    c=$(tr '\0' ' ' < "/proc/$old/cmdline" 2>/dev/null)
    case "$c" in *watchdog.sh*) exit 0 ;; esac
  fi
fi
echo $$ > "$LOCK" 2>/dev/null
log "看门狗启动 pid=$$"

while true; do
  sleep 30
  if [ -f "$MODDIR/disable" ]; then continue; fi
  if [ -f "$MODDIR/remove" ]; then log "模块已卸载，看门狗退出"; rm -f "$LOCK"; exit 0; fi
  if ! alive; then
    log "daemon 不在（pid=${pid:-无}），重新拉起"
    rm -f "$PIDF" 2>/dev/null
    ( setsid "$BIN" daemon </dev/null >/dev/null 2>&1 & )
    sleep 8
  fi
  # 日志裁剪：run.log 超过 256KB 截半，避免长期运行无限膨胀
  if [ -f "$LOG" ]; then
    sz=$(wc -c < "$LOG" 2>/dev/null)
    case "$sz" in ''|*[!0-9]*) sz=0 ;; esac
    if [ "$sz" -gt 262144 ]; then
      tail -c 131072 "$LOG" > "$LOG.tmp" 2>/dev/null && mv "$LOG.tmp" "$LOG" 2>/dev/null
    fi
  fi
done
