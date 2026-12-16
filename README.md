# 小米17u快充 v4.4.0

作者：帅气的欧巴

小米 17U（HyperOS / KernelSU）充电温度墙 + 虚拟温控模块，单文件 C++ 实现。

## 功能

| 模块 | 说明 |
|---|---|
| 充电温度墙 | 读独立 NTC（`batt_therm`，按 type 匹配不认编号），按真实温度分段控流：<阈值 100%、+1.7℃ 90%、+3.7℃ 70%、+5.7℃ 45%、更高 20%，回落过 0.5℃ 回差立即满额 |
| 虚拟温控 | 充电时把 `fake_temp` 报低 6℃（clamp 32~42℃），避开系统 `mca_strategy` 在 45℃ 的 `jeita-hot` 硬降；真实 ≥57℃ 自动交还系统温控；不充电立即恢复真实值 |
| 充电提速 | `wired_ctrl_limit=0` / `fake_pps_ptf=1` / `wired_thermal_remove` 自愈 |
| 曲线采样 | 每 10 秒记录 SOC/电流/真实温度，保留 200 行，供 WebUI 画折线 |

## 阈值（定死）

触发温度固定 **52.0℃**（`FIXED_WALL_C = 52000`），配置文件与 UI 均不可改；可调的只有开关、电流上限与 IC 交还档位。

## 构建

```bash
g++ -static -O2 -std=c++17 -o temp_charge_boost src.cpp
strip temp_charge_boost
```

产物为 aarch64 静态二进制（约 866KB），直接放入模块 `bin/` 即可。

## 安装

```
/data/adb/modules/mi17u_fastcharge/
├── bin/temp_charge_boost
├── webroot/index.html        ← KernelSU WebUI
├── post-fs-data.sh           ← 开机清理历史挂载
├── service.sh                ← late_start 启动 daemon
├── watchdog.sh               ← 30 秒看护
└── src/temp_charge_boost.cpp
```

`service.sh` 负责 `setsid bin/temp_charge_boost daemon`，`watchdog.sh` 每 30 秒核对 `daemon.pid` 的 cmdline，死了重新拉起。

## 命令

```
temp_charge_boost daemon          # 常驻
temp_charge_boost dump            # JSON（WebUI 用，27 字段）
temp_charge_boost status          # 文本
temp_charge_boost hist            # 曲线数据
temp_charge_boost wall on|off     # 开关（阈值不可改）
temp_charge_boost log [n]         # 日志
temp_charge_boost restore         # 关闭虚拟温控、解除限流
```

## 配置

`/data/adb/temp_charge_boost/wall.conf`

```
启用 阈值(忽略) 强制信任 电流上限(uA) IC交还档位
1    52000      0        18400000      4
```

## WebUI

深色科技感单页：状态舱（电池温度 / 功率 / 上限 / SOC）+ 实时功率 + 温度对比 + CPU 各核 + 3D 霓虹充电曲线（橙=真实温度、蓝=电流、绿虚线=SOC、红虚线=阈值、底部色带=限流档位）+ 温度墙 + 电池 + 守护 + 日志。

## 变更

- v4.0.2：虚拟温控日志节流（变化 ≥0.5℃ 或 ≥60 秒才记一行），写值仍每次执行
- v4.0.3：档位改为滞环状态机（降档需 ≥阈值、升档需 ≤阈值−0.5℃），消除 51.5℃ 边界反复切换

## 热特性标定

`tools/calibrate.py` 读取 `thermal.csv`，按 SOC 段 + 电流上限分桶，算平均温升速率，再用焦耳热关系反推可用电流：

```bash
python3 tools/calibrate.py thermal.csv --allow 3.0
```

原理：`I_new = I_meas × sqrt(ΔT_allow / ΔT_meas)`（散热功率 ∝ I²）。温升为负（降温）的桶给出 +15% 试探值。

首次运行（34 样本，5 分钟窗口）：

```
SOC段    上限A  样本  均流A   均温℃  温升℃/min  建议A
70-79     18     7   5.48   48.7    -0.46     6.30
80-89     18    27   4.22   46.6    -0.75     4.86
```

完整标定建议 ≥300 样本（约 3 轮完整充电），数据由 daemon 每 10 秒自动累积。

## 说明

- 温度源只认 `batt_therm`（独立电芯 NTC），`battery` / `batt_temp` 会被 `fake_temp` 改写，不参与控制
- 历史版本里 `profile.conf` 的 `batt_zone` 编号可能失效（节点会迁移），一律按 type 查
