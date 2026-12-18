// ============================================================
// temp_charge_boost v3.0 —— 干净重写版
// 只做三件事：
//   1) 充电温度墙：真实 NTC 分段控流（100/90/70/45/20%）
//   2) 虚拟温控：只把策略注入点 fake_temp 报低 6℃（clamp 32~42），骗过系统 jeita-hot
//   3) 充电提速：wired_ctrl_limit=0 / fake_pps_ptf=1 / wired_thermal_remove
// 另外提供 dump / hist / status / wall / log / restore 命令
// ============================================================
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdarg>
#include <string>
#include <vector>
#include <map>
#include <sys/mount.h>
#include <algorithm>
#include <dirent.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <time.h>

#define WORK        "/data/adb/temp_charge_boost"
#define ZROOT       "/sys/devices/virtual/thermal"
#define WALL_CONF   WORK "/wall.conf"
#define HIST_CSV    WORK "/hist.csv"
#define THERMAL_CSV WORK "/thermal.csv"
#define ENV_CONF    WORK "/env_temp.conf"
#define TURBO_CONF  WORK "/turbo.conf"
#define MASK_CONF   WORK "/mask.conf"    // 1 = 伪装电池类传感器读数   // 1 = 极速模式：模块完全让路（55℃ 兜底）   // 充电启动温度（环境代理，季节补偿用）
#define FIXED_WALL_C 52000   // 触发温度定死 52.0℃（不随配置文件/UI 变化）
#define LOG_FILE    WORK "/run.log"
#define PID_FILE    WORK "/daemon.pid"
#define LOCK_FILE   WORK "/daemon.lock"

static const char *N_FAKE  = "/sys/class/xm_power/fuelgauge/strategy_fg/fake_temp";
static const char *N_CTRL  = "/sys/class/xm_power/charger/charger_thermal/wired_ctrl_limit";
static const char *N_CURR  = "/sys/class/xm_power/charger/charger_thermal/wired_chg_curr";
static const char *N_RM    = "/sys/class/xm_power/charger/charger_thermal/wired_thermal_remove";
static const char *N_PPS   = "/sys/class/xm_power/charger/quick_charge/fake_pps_ptf";
static const char *N_BTEMP = "/sys/class/power_supply/battery/temp";
static const char *N_BSTAT = "/sys/class/power_supply/battery/status";
static const char *N_BCAP  = "/sys/class/power_supply/battery/capacity";
static const char *N_BVOLT = "/sys/class/power_supply/battery/voltage_now";
static const char *N_BCURR = "/sys/class/power_supply/battery/current_now";
static const char *N_UVOLT = "/sys/class/power_supply/usb/voltage_now";
static const char *N_UCURR = "/sys/class/power_supply/usb/current_now";
static const char *N_UON   = "/sys/class/power_supply/usb/online";

static const int DEF_CAP   = 18400000;   // 默认电流上限 18.4A
static const int MIN_CURR  = 3000000;    // 压流下限 3A
static const int VT_OFFSET = 60;         // 虚拟温控：减 6℃（0.1℃ 单位）
static const int VT_MIN    = 320;        // 虚拟下限 32.0℃
static const int VT_MAX    = 430;        // 虚拟上限 43.0℃（jeita-hot 约 45℃，留 2℃ 余量）
static const int VT_GIVEUP = 57000;      // 真实 ≥57℃ 放弃虚拟温控

static int g_cap_cfg = 0;
static int g_ic_tier = 4;

// ---------- 基础 ----------
static long mono_ms() { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L; }

static void logf(const char *fmt, ...) {
    char buf[512];
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    time_t t = time(nullptr);
    struct tm tm; localtime_r(&t, &tm);
    char ts[32]; strftime(ts, sizeof(ts), "%m-%d %H:%M:%S", &tm);
    mkdir(WORK, 0755);
    int fd = open(LOG_FILE, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd >= 0) {
        char line[600];
        int n = snprintf(line, sizeof(line), "%s %s\n", ts, buf);
        ssize_t w = write(fd, line, n); (void)w;
        close(fd);
    }
}

static bool read_int(const char *p, int *o) {
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char b[64]; ssize_t n = read(fd, b, sizeof(b) - 1);
    close(fd);
    if (n <= 0) return false;
    b[n] = 0; *o = atoi(b);
    return true;
}

static bool write_int(const char *p, int v) {
    int fd = open(p, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char b[32]; int n = snprintf(b, sizeof(b), "%d", v);
    ssize_t w = write(fd, b, n);
    close(fd);
    return w == n;
}

static bool read_str(const char *p, std::string &o) {
    int fd = open(p, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    char b[128]; ssize_t n = read(fd, b, sizeof(b) - 1);
    close(fd);
    if (n <= 0) return false;
    b[n] = 0;
    o = b;
    while (!o.empty() && (o.back() == '\n' || o.back() == '\r')) o.pop_back();
    return true;
}

static bool is_charging() {
    int on = 0;
    if (read_int(N_UON, &on) && on == 1) return true;
    std::string st;
    if (read_str(N_BSTAT, st)) return st == "Charging" || st == "Full";
    return false;
}

// ---------- 温度墙配置 ----------
static void load_wall_cfg(int *en, int *c, int *cap, int *ic) {
    *en = 1; *c = FIXED_WALL_C; *cap = DEF_CAP; *ic = 4;
    FILE *fp = fopen(WALL_CONF, "r");
    if (!fp) return;
    int e = 1, wc = 52000, f = 0, cp = 0, it = 4;
    int n = fscanf(fp, "%d %d %d %d %d", &e, &wc, &f, &cp, &it);
    fclose(fp);
    if (n >= 1) *en = e;
    // 阈值定死：忽略配置文件第 2 字段，只认 FIXED_WALL_C
    (void)wc; *c = FIXED_WALL_C;
    if (n >= 4 && cp >= 3000000 && cp <= 30000000) *cap = cp;
    if (n >= 5 && it >= 1 && it <= 8) *ic = it;
    g_cap_cfg = (n >= 4) ? cp : 0;
    g_ic_tier = *ic;
}

// ---------- zone 扫描 ----------
struct Zone { long num; std::string type; int temp; };
static std::vector<Zone> scan_zones() {
    std::vector<Zone> out;
    DIR *d = opendir(ZROOT);
    if (!d) return out;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, "thermal_zone", 12) != 0) continue;
        long num = atol(e->d_name + 12);
        std::string base = std::string(ZROOT) + "/" + e->d_name;
        std::string t;
        if (!read_str((base + "/type").c_str(), t)) continue;
        int v = 0;
        if (!read_int((base + "/temp").c_str(), &v)) continue;
        out.push_back({num, t, v});
    }
    closedir(d);
    return out;
}

static int zone_temp_by_type(const std::vector<Zone> &zs, const char *type) {
    for (auto &z : zs) if (z.type == type) return z.temp;
    return 0;
}

static int batt_real_temp(const std::vector<Zone> &zs) {
    // batt_therm 是独立电芯 NTC（本机 = thermal_zone86，44~53℃ 实测区间）
    // 有效性校验：0 < x < 120℃，防止节点瞬时返回 0 / -273 时误判
    int v = zone_temp_by_type(zs, "batt_therm");
    if (v > 0 && v < 120000) return v;
    int fb = 0;
    if (read_int(N_BTEMP, &fb) && fb > 0) return fb * 10;   // 0.1 -> 0.001
    return 0;
}

// ---------- 控制 ----------
static int wall_last = -1;
static int g_pct_last = 100;   // v4.2：最近一次生效档位（供热响应采集）

// ===== v4.1 智能层 =====
// 1) 60 个 1 秒温度样本 → 斜率 → 预测 120 秒后温度，提前软着陆
// 2) 自适应滞环：最近波动幅度 >1℃ 时把死区从 0.5℃ 加宽到 1.0℃
// 3) SOC 联合：≤40% 放宽 1℃（散热余量大），≥80% 收紧 1℃（恒压段效率低）
static int  s_bt[60]; static int s_bt_n = 0;
static void smart_push(int bt) { s_bt[s_bt_n % 60] = bt; if (s_bt_n < 100000) s_bt_n++; }

static int smart_slope() {            // 0.001℃/秒
    if (s_bt_n < 20) return 0;
    int span = (s_bt_n >= 60 ? 59 : s_bt_n - 1);
    if (span <= 0) return 0;
    int newest = s_bt[(s_bt_n - 1) % 60];
    int oldest = s_bt[(s_bt_n - 1 - span) % 60];
    return (newest - oldest) / span;
}

static int smart_swing() {            // 最近 60 个样本的峰谷差（0.001℃）
    if (s_bt_n < 10) return 0;
    int n = (s_bt_n >= 60 ? 60 : s_bt_n);
    int lo = 1 << 30, hi = -(1 << 30);
    for (int i = 0; i < n; i++) {
        int v = s_bt[(s_bt_n - 1 - i) % 60];
        if (v < lo) lo = v;
        if (v > hi) hi = v;
    }
    return hi - lo;
}

static bool turbo_on();   // 定义在 wall_tick 之后

// ===== v4.5 电池传感器伪装 =====
// 只改「电池类」节点的读数（batt_therm / batt_temp / battery / conn_therm），
// CPU/GPU/射频等一律保持真实。控制侧仍走持久 fd 读真值，不受伪装影响。
static bool mask_on() {
    FILE *fp = fopen(MASK_CONF, "r");
    if (!fp) return false;
    int v = 0;
    if (fscanf(fp, "%d", &v) != 1) v = 0;
    fclose(fp);
    return v == 1;
}

static bool batt_class(const std::string &t) {
    return t == "batt_therm" || t == "batt_temp" || t == "battery" || t == "conn_therm";
}

static std::map<long, int> g_bfd;      // zone -> 真实值只读 fd（挂载前打开）

static std::string mask_path(long z) {
    char p[256];
    snprintf(p, sizeof(p), "%s/fake_batt_%ld", WORK, z);
    return std::string(p);
}

static int apply_batt_mask() {
    if (!mask_on()) return 0;
    mkdir(WORK, 0755);
    DIR *d = opendir(ZROOT);
    if (!d) return 0;
    int ok = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, "thermal_zone", 12) != 0) continue;
        long z = atol(e->d_name + 12);
        std::string base = std::string(ZROOT) + "/" + e->d_name;
        std::string type;
        if (!read_str((base + "/type").c_str(), type)) continue;
        if (!batt_class(type)) continue;
        std::string tgt = base + "/temp";
        int v = 0;
        if (!read_int(tgt.c_str(), &v) || v <= 0 || v > 120000) continue;

        // 挂载前先拿持久 fd（挂载不影响已打开的 inode）
        if (!g_bfd.count(z)) {
            int fd = open(tgt.c_str(), O_RDONLY | O_CLOEXEC);
            if (fd >= 0) g_bfd[z] = fd;
        }
        int ft = v / 100 - 60;
        if (ft < 320) ft = 320;
        if (ft > 430) ft = 430;
        std::string fp = mask_path(z);
        int wf = open(fp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (wf < 0) continue;
        char b[16];
        int n = snprintf(b, sizeof(b), "%d\n", ft);
        ssize_t wr = write(wf, b, n); (void)wr;
        close(wf);
        umount2(tgt.c_str(), MNT_DETACH);
        if (mount(fp.c_str(), tgt.c_str(), nullptr, MS_BIND, nullptr) == 0) ok++;
    }
    closedir(d);
    logf("[mask] 电池传感器伪装: %d 个节点", ok);
    return ok;
}

// 每轮把伪装值跟着真实温度更新（pwrite 固定 6 字节，无截断空窗）
static void mask_tick() {
    if (g_bfd.empty()) return;
    // ① 先把 batt_therm 真值落盘（独立于下面的写 fake 循环）
    {
        int rb = 0;
        for (auto &kv : g_bfd) {
            std::string bp = std::string(ZROOT) + "/thermal_zone" + std::to_string(kv.first) + "/type";
            std::string tp;
            if (!read_str(bp.c_str(), tp) || tp != "batt_therm") continue;
            char b[32];
            ssize_t n = pread(kv.second, b, sizeof(b) - 1, 0);
            if (n <= 0) continue;
            b[n] = 0;
            int v = atoi(b);
            if (v > 0 && v < 120000) rb = v;
        }
        if (rb > 0) {
            FILE *fp = fopen(WORK "/real_batt.tmp", "w");
            if (fp) { fprintf(fp, "%d\n", rb); fclose(fp); }
        }
    }
    for (auto &kv : g_bfd) {
        char b[32];
        ssize_t n = pread(kv.second, b, sizeof(b) - 1, 0);
        if (n <= 0) continue;
        b[n] = 0;
        int v = atoi(b);
        if (v <= 0 || v > 120000) continue;
        int ft = v / 100 - 60;
        if (ft < 320) ft = 320;
        if (ft > 430) ft = 430;
        char buf[16];
        int len = snprintf(buf, sizeof(buf), "%d\n", ft);
        if (len != 6) continue;
        int wf = open(mask_path(kv.first).c_str(), O_WRONLY | O_CLOEXEC);
        if (wf < 0) continue;
        ssize_t wr = pwrite(wf, buf, len, 0); (void)wr;
        close(wf);
    }
    {
        FILE *fp = fopen(WORK "/mask_nodes.tmp", "w");
        if (fp) { fprintf(fp, "%d\n", (int)g_bfd.size()); fclose(fp); }
    }
}

static void mask_off() {
    // 按节点路径卸载（不依赖 g_bfd：重启后 g_bfd 是空的，但旧挂载可能还在）
    int n = 0;
    DIR *d = opendir(ZROOT);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (strncmp(e->d_name, "thermal_zone", 12) != 0) continue;
            std::string base = std::string(ZROOT) + "/" + e->d_name;
            std::string type;
            if (!read_str((base + "/type").c_str(), type)) continue;
            if (!batt_class(type)) continue;
            std::string tgt = base + "/temp";
            if (umount2(tgt.c_str(), MNT_DETACH) == 0) n++;
        }
        closedir(d);
    }
    for (auto &kv : g_bfd) if (kv.second >= 0) close(kv.second);
    g_bfd.clear();
    if (n > 0) logf("[mask] 卸载旧伪装 %d 个节点", n);
}

// 控制用：优先走持久 fd（伪装后仍读真值），否则直接读节点
static int batt_real_temp_ctrl(const std::vector<Zone> &zs) {
    for (auto &kv : g_bfd) {
        char b[32];
        ssize_t n = pread(kv.second, b, sizeof(b) - 1, 0);
        if (n <= 0) continue;
        b[n] = 0;
        int v = atoi(b);
        if (v > 0 && v < 120000 &&
            zone_temp_by_type(zs, "batt_therm") > 0) {
            // 只有 batt_therm 的 fd 才作为控制源
            std::string type;
            std::string bp = std::string(ZROOT) + "/thermal_zone" + std::to_string(kv.first) + "/type";
            if (read_str(bp.c_str(), type) && type == "batt_therm") return v;
        }
    }
    return batt_real_temp(zs);
}

static void wall_tick(const std::vector<Zone> &zs) {
    static long dbg0 = 0;
    long t0 = mono_ms();
    bool dbg_this = (t0 - dbg0 > 30000);
    if (dbg_this) dbg0 = t0;

    int en, wall_c, cap, ic;
    load_wall_cfg(&en, &wall_c, &cap, &ic);

    int wc = 0; read_int(N_CURR, &wc);

    if (!en) {
        if (wc != cap) { write_int(N_CURR, cap); logf("温度墙关闭，恢复上限 %.2fA", cap / 1e6); }
        wall_last = -1;
        int rm = -1;
        if (read_int(N_RM, &rm) && rm != 1) write_int(N_RM, 1);
        return;
    }

    int bt = batt_real_temp_ctrl(zs);
    if (dbg_this) logf("[diag] zones=%d bt=%d wc=%d cap=%d en=%d", (int)zs.size(), bt, wc, cap, en);
    if (bt <= 0) return;

    // ===== 智能分档 =====
    smart_push(bt);
    int slope = smart_slope();                     // 0.001℃/秒
    int pred  = bt + slope * 120;                  // 预测 120 秒后
    int swing = smart_swing();
    int hys   = 500 + (swing > 1000 ? 500 : 0);    // 波动大→死区 1.0℃

    int soc = 0; read_int(N_BCAP, &soc);
    int wall_eff = wall_c;
    if (soc > 0 && soc <= 40) wall_eff += 1000;    // 低电量：放宽 1℃
    else if (soc >= 80)       wall_eff -= 1000;    // 高电量：收紧 1℃

    // ===== v4.3 SOC 感知上限（19 小时热标定）+ 季节补偿 =====
    // 标定数据来自冬季（环境 19~20℃）；夏天同电流下电池整体更热，
    // 因此用"充电启动温度"做环境代理：每比 22℃ 高 1℃，上限降 2%（系数夹在 0.78~1.0）。
    // <40%：不裁剪（适配器实际只给 10~11A） / 40~59%：9.0A / 60~79%：7.0A / ≥80%：不裁剪
    int soc_cap = 0;
    if (soc >= 40 && soc < 60)      soc_cap = 12000000;
    else if (soc >= 60 && soc < 80) soc_cap = 9000000;

    // v4.4 极速模式：模块完全让路——阈值抬到 55℃、SOC 段上限取消
    // 目的：把"最少时间充满"路径上的模块侧约束清零，只留 55℃ 安全兜底
    if (turbo_on()) {
        wall_eff = 55000;
        soc_cap = 0;
    }
    if (soc_cap > 0) {
        int env = 22000;
        FILE *ef = fopen(ENV_CONF, "r");
        if (ef) { if (fscanf(ef, "%d", &env) != 1) env = 22000; fclose(ef); }
        double k = 1.0 - (env / 1000.0 - 22.0) * 0.015;
        if (k > 1.0)  k = 1.0;
        if (k < 0.85) k = 0.85;
        int scaled = (int)(soc_cap * k);
        if (scaled < MIN_CURR) scaled = MIN_CURR;
        soc_cap = scaled;
        static long last_env = 0;
        long ne = mono_ms();
        if (ne - last_env >= 120000) {
            last_env = ne;
            logf("[env] 启动温度 %.1f℃ → 季节系数 %.2f → SOC 段上限 %.2fA",
                 env / 1000.0, k, soc_cap / 1e6);
        }
    }

    int raw_pct;
    if (bt < wall_eff)             raw_pct = 100;
    else if (bt < wall_eff + 1700) raw_pct = 90;
    else if (bt < wall_eff + 3700) raw_pct = 70;
    else if (bt < wall_eff + 5700) raw_pct = 45;
    else                           raw_pct = 20;

    // 预测软着陆：还没到阈值，但按当前升温速率 120 秒内会到 → 提前降到 90%
    if (raw_pct == 100 && slope > 0 && pred >= wall_eff - 300) raw_pct = 90;

    static int g_pct = 100;
    if (raw_pct < g_pct) {
        if (bt >= wall_eff || (slope > 0 && pred >= wall_eff)) g_pct = raw_pct;
    } else if (raw_pct > g_pct) {
        if (bt <= wall_eff - hys) g_pct = raw_pct;
    }
    int pct = g_pct;
    g_pct_last = pct;

    {
        static long last_smart = 0;
        long n = mono_ms();
        if (n - last_smart >= 30000) {
            last_smart = n;
            logf("[smart] slope=%.2f℃/min pred=%.1f℃ swing=%.2f℃ wall_eff=%.1f soc=%d hys=%.2f pct=%d",
                 slope * 60.0 / 1000.0, pred / 1000.0, swing / 1000.0,
                 wall_eff / 1000.0, soc, hys / 1000.0, pct);
        }
    }


    int want = cap / 100 * pct;
    if (soc_cap > 0 && want > soc_cap) want = soc_cap;   // 与 SOC 段上限取较小值
    if (want < MIN_CURR) want = MIN_CURR;

    int rm_want = (pct <= 60) ? 0 : 1;
    int rm_cur = -1;
    if (read_int(N_RM, &rm_cur) && rm_cur != rm_want) {
        if (write_int(N_RM, rm_want))
            logf("充电温度限流: %s", rm_want ? "解除" : "恢复");
    }

    if (pct >= 100) {
        int tgt = cap;
        if (soc_cap > 0 && tgt > soc_cap) tgt = soc_cap;
        if (wc != tgt) {
            write_int(N_CURR, tgt);
            if (tgt < cap)
                logf("温度墙: 电池 %.1f℃ 未到阈值，SOC %d%% 段上限 %.2fA", bt / 1000.0, soc, tgt / 1e6);
            else
                logf("温度墙: 电池 %.1f℃ < 有效阈值 %.1f℃，上限 %.2fA",
                     bt / 1000.0, wall_eff / 1000.0, tgt / 1e6);
        }
        wall_last = -1;
        return;
    }

    int dead = cap / 40;
    if (wall_last < 0 || abs(wall_last - want) >= dead) {
        write_int(N_CURR, want);
        logf("温度墙: 电池 %.1f℃（有效阈值 %.1f℃，超出 %.1f℃）→ %d%% / %.2fA",
             bt / 1000.0, wall_eff / 1000.0, (bt - wall_eff) / 1000.0, pct, want / 1e6);
        wall_last = want;
    }
}

static bool turbo_on() {
    FILE *fp = fopen(TURBO_CONF, "r");
    if (!fp) return false;
    int v = 0;
    if (fscanf(fp, "%d", &v) != 1) v = 0;
    fclose(fp);
    return v == 1;
}

static int g_vtemp = 0;

static void vt_tick(const std::vector<Zone> &zs) {
    int bt = batt_real_temp_ctrl(zs);
    if (bt <= 0) return;
    if (bt >= VT_GIVEUP) {
        int cur = 0;
        if (read_int(N_FAKE, &cur) && cur != -999) {
            write_int(N_FAKE, -999);
            logf("虚拟温控: 真实 %.1f℃ ≥ 57℃，交还系统真实温控", bt / 1000.0);
        }
        g_vtemp = -999;
        return;
    }
    int ft = bt / 100 - VT_OFFSET;
    if (ft < VT_MIN) ft = VT_MIN;
    if (ft > VT_MAX) ft = VT_MAX;
    int cur = 0;
    if (read_int(N_FAKE, &cur) && cur != ft) {
        if (write_int(N_FAKE, ft)) {
            // 日志节流：变化 ≥0.5℃ 或距上次 ≥60 秒才记一行
            // （写值仍然每次都执行，只是不刷屏；升温期原来每秒 1 行）
            static int  last_ft = -9999;
            static long last_ms = 0;
            long now = mono_ms();
            bool big = (last_ft < 0) || (ft > last_ft ? ft - last_ft : last_ft - ft) >= 5;
            bool timeout = (now - last_ms) >= 60000L;
            if (big || timeout) {
                logf("虚拟温控: 真实 %.1f℃ -> 策略 %.1f℃", bt / 1000.0, ft / 10.0);
                last_ft = ft;
                last_ms = now;
            }
        }
    }
    g_vtemp = ft;
}

static void charge_tick() {
    int v = -1;
    if (read_int(N_CTRL, &v) && v != 0) write_int(N_CTRL, 0);
    if (read_int(N_PPS, &v) && v != 1) write_int(N_PPS, 1);
}

// ---------- 曲线 ----------
static void hist_sample() {
    int soc = 0, bi = 0, ps = 0;
    read_int(N_BCAP, &soc);
    read_int(N_BCURR, &bi);
    read_int(N_BTEMP, &ps);
    auto zs = scan_zones();
    int ntc = batt_real_temp(zs);
    if (ntc <= 0) ntc = ps * 10;
    if (soc <= 0 && ntc <= 0) return;
    int fd = open(HIST_CSV, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) return;
    char b[128];
    int n = snprintf(b, sizeof(b), "%ld,%d,%d,%d,%d\n", (long)time(nullptr), soc, bi, ntc, ps);
    ssize_t w = write(fd, b, n); (void)w;
    close(fd);

    // 热响应采集（v4.2）：给后续"学习本机热特性"做标定用
    // epoch,soc,ntc,fake,chg_curr,ibat,slope(0.001℃/s),pct
    int chgc = 0;
    read_int(N_CURR, &chgc);
    int fd2 = open(THERMAL_CSV, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd2 >= 0) {
        char b2[160];
        int n2 = snprintf(b2, sizeof(b2), "%ld,%d,%d,%d,%d,%d,%d,%d\n",
                          (long)time(nullptr), soc, ntc, ps, chgc, bi, smart_slope(), g_pct_last);
        ssize_t w2 = write(fd2, b2, n2); (void)w2;
        close(fd2);
    }
}

static void hist_trim() {
    static char lines[300][128];
    int n = 0;
    FILE *fp = fopen(HIST_CSV, "r");
    if (!fp) return;
    while (n < 300 && fgets(lines[n], sizeof(lines[n]), fp)) n++;
    fclose(fp);
    if (n < 240) return;
    FILE *wp = fopen(HIST_CSV, "w");
    if (!wp) return;
    for (int i = n - 200; i < n; i++) fputs(lines[i], wp);
    fclose(wp);
}

static void show_hist() {
    FILE *fp = fopen(HIST_CSV, "r");
    printf("{\"rows\":[");
    int n = 0;
    if (fp) {
        char line[160];
        while (fgets(line, sizeof(line), fp)) {
            long ts = 0; int a = 0, b = 0, c = 0, d = 0;
            if (sscanf(line, "%ld,%d,%d,%d,%d", &ts, &a, &b, &c, &d) != 5) continue;
            if (n) printf(",");
            printf("[%ld,%d,%d,%d,%d]", ts, a, b, c, d);
            n++;
        }
        fclose(fp);
    }
    printf("],\"n\":%d}\n", n);
}

// ---------- dump ----------
static void dump_json() {
    auto zs = scan_zones();
    int btemp = 0, cap = 0, bvolt = 0, bcurr = 0;
    read_int(N_BTEMP, &btemp);
    read_int(N_BCAP, &cap);
    read_int(N_BVOLT, &bvolt);
    read_int(N_BCURR, &bcurr);
    int uvolt = 0, ucurr = 0;
    read_int(N_UVOLT, &uvolt);
    read_int(N_UCURR, &ucurr);
    int ctrl = -1, pps = -1, fake = -999;
    read_int(N_CTRL, &ctrl);
    read_int(N_PPS, &pps);
    read_int(N_FAKE, &fake);

    std::vector<int> cpus;
    for (auto &z : zs)
        if ((z.type.rfind("cpu-", 0) == 0 || z.type.rfind("cpullc", 0) == 0)
            && z.type.find("trip") == std::string::npos)     // 排除 cpu-hw-trip（阈值不是温度）
            cpus.push_back(z.temp);
    std::sort(cpus.begin(), cpus.end(), std::greater<int>());
    int cpu_max = cpus.empty() ? 0 : cpus[0];

    int gpu = 0, conn = 0, chg = 0, batt_drv = 0;
    for (auto &z : zs) {
        if (z.type.rfind("gpuss", 0) == 0 && z.temp > gpu) gpu = z.temp;
        if (z.type == "conn_therm") conn = z.temp;
        if (z.type == "charger_therm") chg = z.temp;
        if (z.type == "batt_temp" || z.type == "battery") batt_drv = z.temp;
    }
    int ntc = zone_temp_by_type(zs, "batt_therm");
    int bt = batt_real_temp(zs);
    // v4.5：电池节点被伪装后，dump（独立进程）读节点拿到的是假值，
    // 这里优先读 daemon 落盘的真实值
    int mmask = mask_on() ? 1 : 0;
    if (mmask) {
        int rv = 0;
        if (read_int(WORK "/real_batt.tmp", &rv) && rv > 0) { bt = rv; ntc = rv; }
    }

    int wall_en, wall_c, wall_cap, wall_ic;
    load_wall_cfg(&wall_en, &wall_c, &wall_cap, &wall_ic);
    int wcur = 0; read_int(N_CURR, &wcur);

    std::string st;
    read_str(N_BSTAT, st);
    bool chging = is_charging();
    int pid = 0;
    bool alive = false;
    if (read_int(PID_FILE, &pid) && pid > 0) alive = (access(("/proc/" + std::to_string(pid)).c_str(), F_OK) == 0);

    printf("{");
    printf("\"batt_temp\":%d,", btemp);
    printf("\"vtemp\":%d,", fake);
    printf("\"real_batt_temp\":%d,", bt / 10);
    printf("\"ctrl_limit\":%d,", ctrl < 0 ? 0 : ctrl);
    printf("\"pps_ptf\":%d,", pps < 0 ? 0 : pps);
    printf("\"usb_voltage\":%d,", uvolt);
    printf("\"usb_current\":%d,", ucurr);
    printf("\"bat_voltage\":%d,", bvolt);
    printf("\"bat_current\":%d,", bcurr);
    printf("\"capacity\":%d,", cap);
    printf("\"status\":\"%s\",", st.c_str());
    printf("\"charging\":%s,", chging ? "true" : "false");
    printf("\"daemon_alive\":%s,", alive ? "true" : "false");
    printf("\"cpu_list\":[");
    for (size_t i = 0; i < cpus.size() && i < 8; i++) printf("%s%d", i ? "," : "", cpus[i]);
    printf("],");
    printf("\"cpu_max\":%d,", cpu_max);
    printf("\"cpu_real\":%d,", cpus.empty() ? 0 : cpus[0]);
    printf("\"cpu_therm_real\":%d,", cpu_max);
    printf("\"gpu_real\":%d,", gpu);
    printf("\"gpu_kgsl\":%d,", gpu);
    printf("\"batt_real\":%d,", bt);
    printf("\"batt_ps\":%d,", btemp);
    printf("\"batt_drv\":%d,", batt_drv);
    printf("\"batt_ntc\":%d,", ntc);
    printf("\"chg_real\":%d,", chg);
    printf("\"conn_real\":%d,", conn);
    printf("\"wall_on\":%d,", wall_en);
    printf("\"wall_c\":%d,", wall_c);
    printf("\"slope\":%d,", smart_slope());
    printf("\"pct\":%d,", g_pct_last);
    printf("\"turbo\":%d,", turbo_on() ? 1 : 0);
    printf("\"mask\":%d,", mask_on() ? 1 : 0);
    {
        int mn = 0;
        if (read_int(WORK "/mask_nodes.tmp", &mn) && mn > 0) { /* 用落盘值 */ }
        else mn = (int)g_bfd.size();
        printf("\"mask_nodes\":%d,", mn);
    }
    printf("\"wall_curr\":%d", wcur);
    printf("}\n");
}

static void show_status() {
    int v = 0;
    const struct { const char *p; const char *n; } items[] = {
        { N_BTEMP, "battery/temp " }, { N_FAKE, "fake_temp    " },
        { N_CTRL,  "ctrl_limit   " }, { N_PPS,  "fake_pps_ptf " },
        { N_CURR,  "wired_chg_curr" },
    };
    for (auto &it : items) {
        v = 0;
        if (read_int(it.p, &v)) printf("  %s = %d\n", it.n, v);
        else                    printf("  %s = (读失败)\n", it.n);
    }
    int bt = batt_real_temp(scan_zones());
    printf("  真实电池温度 = %.1f℃\n", bt / 1000.0);
    printf("  充电中       = %s\n", is_charging() ? "是" : "否");
}

// ---------- 守护 ----------
static void run_daemon() {
    int lk = open(LOCK_FILE, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
    if (lk >= 0 && flock(lk, LOCK_EX | LOCK_NB) != 0) {
        printf("already running\n");
        return;
    }
    mkdir(WORK, 0755);
    {
        int fd = open("/proc/self/oom_score_adj", O_WRONLY | O_CLOEXEC);
        if (fd >= 0) { ssize_t w = write(fd, "-1000", 5); (void)w; close(fd); }
    }
    {
        FILE *fp = fopen(PID_FILE, "w");
        if (fp) { fprintf(fp, "%d\n", getpid()); fclose(fp); }
    }
    write_int(N_FAKE, -999);
    mask_off();                 // 先卸干净上一次残留的伪装挂载（否则 fd 会打开假 inode）
    apply_batt_mask();          // v4.5：电池传感器伪装（mask.conf=1 时）
    logf("daemon 启动 pid=%d (v4.5.0)", getpid());

    bool last_chg = false;
    long last_hist = 0;
    for (;;) {
        bool chg = is_charging();
        if (chg != last_chg) {
            logf("充电状态变化: %s", chg ? "开始充电" : "停止充电");
            last_chg = chg;
            // v4.3-fix：环境代理只在"未充电"时更新（充电中读的是电池自身发热温度，
            // 拿它当环境会把系数打到下限 0.78，无谓压掉 22% 电流）
            if (!chg) {
                static long last_env_scan = 0;
                long ne = mono_ms();
                if (ne - last_env_scan >= 600000L) {
                    last_env_scan = ne;
                    int t = batt_real_temp(scan_zones());
                    if (t > 0) {
                        int old = 45000;
                        FILE *ef = fopen(ENV_CONF, "r");
                        if (ef) { if (fscanf(ef, "%d", &old) != 1) old = 45000; fclose(ef); }
                        if (t < old) {
                            FILE *w = fopen(ENV_CONF, "w");
                            if (w) { fprintf(w, "%d\n", t); fclose(w); }
                            logf("[env] 环境代理更新 %.1f℃（未充电最低值）", t / 1000.0);
                        }
                    }
                }
            }
        }
        std::vector<Zone> zs = scan_zones();   // v4.1：每轮只扫一次，wall/vt 共用
        if (chg) {
            charge_tick();
            vt_tick(zs);
        } else {
            int cur = 0;
            if (read_int(N_FAKE, &cur) && cur != -999) {
                write_int(N_FAKE, -999);
                g_vtemp = -999;
                logf("未充电：虚拟温控关闭，恢复真实温度上报");
            }
        }
        mask_tick();            // v4.5：伪装值跟随真实温度
        wall_tick(zs);

        long m = mono_ms();
        if (m - last_hist >= 10000L) { hist_sample(); hist_trim(); last_hist = m; }
        sleep(chg ? 1 : 5);
    }
}

// ---------- main ----------
int main(int argc, char *argv[]) {
    const char *cmd = argc > 1 ? argv[1] : "status";

    if (!strcmp(cmd, "daemon")) { run_daemon(); return 0; }
    if (!strcmp(cmd, "dump"))   { dump_json(); return 0; }
    if (!strcmp(cmd, "hist"))   { show_hist(); return 0; }
    if (!strcmp(cmd, "status")) { show_status(); return 0; }
    if (!strcmp(cmd, "log")) {
        int n = argc > 2 ? atoi(argv[2]) : 60;
        FILE *fp = fopen(LOG_FILE, "r");
        if (!fp) return 0;
        static char lines[1000][256];
        int c = 0;
        while (c < 1000 && fgets(lines[c], sizeof(lines[c]), fp)) c++;
        fclose(fp);
        for (int i = (c > n ? c - n : 0); i < c; i++) fputs(lines[i], stdout);
        return 0;
    }
    if (!strcmp(cmd, "wall")) {
        int en, wc, cap, ic;
        load_wall_cfg(&en, &wc, &cap, &ic);
        const char *a = argc > 2 ? argv[2] : nullptr;
        if (!a) {
            printf("{\"wall_on\":%d,\"wall_c\":%d,\"curr\":0}\n", en, wc);
            return 0;
        }
        if (!strcmp(a, "on"))  en = 1;
        else if (!strcmp(a, "off")) en = 0;
        else {
            // 阈值已定死：数字参数一律拒绝（防止旧 UI 缓存把阈值改掉）
            printf("{\"ok\":false,\"why\":\"fixed\",\"wall_c\":%d}\n", FIXED_WALL_C);
            return 1;
        }
        mkdir(WORK, 0755);
        FILE *fp = fopen(WALL_CONF, "w");
        if (fp) { fprintf(fp, "%d %d 0 %d %d\n", en, wc, g_cap_cfg, g_ic_tier); fclose(fp); }
        logf("温度墙: %s, 阈值 %.1f℃", en ? "开启" : "关闭", wc / 1000.0);
        printf("{\"ok\":true,\"wall_on\":%d,\"wall_c\":%d}\n", en, wc);
        return 0;
    }
    if (!strcmp(cmd, "thermal")) {
        // 导出最近 N 条热响应样本（默认 200）
        int lim = argc > 2 ? atoi(argv[2]) : 200;
        FILE *fp = fopen(THERMAL_CSV, "r");
        printf("{\"rows\":[");
        int n = 0;
        if (fp) {
            static char lines[2000][160];
            int c = 0;
            while (c < 2000 && fgets(lines[c], sizeof(lines[c]), fp)) c++;
            fclose(fp);
            for (int i = (c > lim ? c - lim : 0); i < c; i++) {
                long ts = 0; int a = 0, b = 0, cc = 0, d = 0, e = 0, f2 = 0, g2 = 0;
                if (sscanf(lines[i], "%ld,%d,%d,%d,%d,%d,%d,%d", &ts, &a, &b, &cc, &d, &e, &f2, &g2) != 8) continue;
                if (n) printf(",");
                printf("[%ld,%d,%d,%d,%d,%d,%d,%d]", ts, a, b, cc, d, e, f2, g2);
                n++;
            }
        }
        printf("],\"n\":%d}\n", n);
        return 0;
    }
    if (!strcmp(cmd, "restore")) {
        int n = 0;
        for (auto &z : scan_zones()) {
            std::string tp = std::string(ZROOT) + "/thermal_zone" + std::to_string(z.num) + "/temp";
            // 只卸非 sysfs 挂载：这里简化处理，直接尝试写回真实值不需要，跳过
            (void)tp; n++;
        }
        mask_off();
        write_int(N_FAKE, -999);
        write_int(N_CTRL, 0);
        write_int(N_PPS, 1);
        write_int(N_CURR, DEF_CAP);
        write_int(N_RM, 1);
        printf("已恢复：虚拟温控关闭、限流解除、电流上限 %.2fA\n", DEF_CAP / 1e6);
        return 0;
    }
    printf("用法: %s {daemon|dump|hist|status|wall [on|off|30-60]|log [行数]|restore}\n", argv[0]);
    return 0;
}
