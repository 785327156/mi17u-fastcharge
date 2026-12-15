#!/usr/bin/env python3
"""热特性标定：从 thermal.csv 反推各 SOC 段的稳态电流建议。

字段：epoch,soc,真实温度,策略温度,电流上限(µA),电池电流(µA),斜率(0.001℃/s),档位
用法：python3 calibrate.py [thermal.csv] [--allow 3.0]
原理：焦耳热 ∝ I²，故 I_new = I_meas * sqrt(ΔT_allow / ΔT_meas)
"""
import sys, statistics, argparse

def load(path):
    rows = []
    for line in open(path, encoding="utf-8", errors="replace"):
        p = line.strip().split(",")
        if len(p) != 8:
            continue
        try:
            rows.append([int(x) for x in p])
        except ValueError:
            continue
    return rows

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("csv", nargs="?", default="thermal.csv")
    ap.add_argument("--allow", type=float, default=3.0, help="允许温升 ℃")
    ap.add_argument("--soc-step", type=int, default=10)
    a = ap.parse_args()

    rows = load(a.csv)
    # 只保留「充电中、|I|≥2A、温度 30~60℃」的样本，排除放电与瞬态
    rows = [r for r in rows if r[5] < 0 and abs(r[5]) / 1e6 >= 2.0 and 30000 <= r[2] <= 60000]
    print(f"可用样本: {len(rows)}（已过滤：充电中 / |I|≥2A / 30~60℃）")
    if not rows:
        return

    buckets = {}
    for ts, soc, ntc, fake, chg, ibat, slope, pct in rows:
        key = (soc // a.soc_step * a.soc_step, chg // 1000000)
        buckets.setdefault(key, []).append((ntc / 1000.0, abs(ibat) / 1e6, slope / 1000.0 * 60))

    print(f"\n{'SOC段':>8} {'上限A':>6} {'样本':>4} {'均流A':>6} {'均温℃':>7} {'温升℃/min':>10} {'建议A':>6}")
    print("-" * 62)
    for key in sorted(buckets):
        v = buckets[key]
        if len(v) < 3:
            continue
        soc, cap = key
        i_avg = statistics.mean(x[1] for x in v)
        t_avg = statistics.mean(x[0] for x in v)
        s_avg = statistics.mean(x[2] for x in v)
        # 温升为正才反推；负值说明在降温，给"可加档"
        if abs(s_avg) < 0.1:
            suggest = i_avg                    # 已接近热平衡，就是稳态电流
        elif s_avg > 0:
            suggest = i_avg * (a.allow / s_avg) ** 0.5
        else:
            suggest = i_avg * 1.15             # 还在降温，可试探加流
        if suggest > 22:
            suggest = 22.0                     # 硬件上限保护
        print(f"{soc:>6}-{soc+a.soc_step-1:<2} {cap:>6} {len(v):>4} {i_avg:>6.2f} {t_avg:>7.1f} {s_avg:>+10.2f} {suggest:>6.2f}")

    print("\n说明：")
    print("  · 温升为负（降温）的桶给出 +15% 试探值，需实际验证")
    print("  · 样本 <3 的桶被跳过；完整标定建议 ≥300 条（约 3 轮完整充电）")
    print(f"  · 允许温升设定 {a.allow}℃（对应 52℃ 阈值 − 当前均温的安全余量）")

if __name__ == "__main__":
    main()
