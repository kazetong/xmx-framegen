# PACE_SMOOTH — 48–60fps 也走分数节拍（120Hz 填槽）

日期：2026-12-19（pace-smooth 子任务）· 副本：`xmx-framegen-pace`（robocopy 自 main `xmx-framegen`，`build-mingw.ps1 -Clean`）
产物：`xmx-framegen-pace\xmx_framegen.exe`（1,485,165 B，SHA256 `EA224176553F5E7E4217F3BE51DF8941EA0FDE8F6EC76A887AC14CC3B4EE701A`）
补丁：`PACE_SMOOTH.diff`（5 文件，+187 / −25）；未改 main / release / installed 最终态。

## 1. 先量：v10.9（E47574A4）verbose 28 s

installed 目录、`tmp\gpu-bench.lock` 串行；config 临时 `fg=1, ifnet=1, bench=0, mult=0, present=fifo`；`XMX_LOG_VERBOSE=1`；worker 默认开、defer=0、176×96 NPU。13 个 2 s 窗：

| 指标 | 值 |
|---|---|
| out fps | mean 110.5 / median 111 / 104–115 |
| 渲染对数 | 55.3 /s（median 窗） |
| 源 EMA（`源窗口 fps`） | median 58.7，52.8–60.0；均 dt（EMA）median 17.7 ms |
| frames 直方图 | **2×1428，3×7** → 平均 2.00（几乎全是固定 2x） |
| `[pace]` present 间隔 | <4:1400 / 4-10:48 / 10-20:1253 / **20-40:151 / >40:18**（n=2870） |
| >20 ms 占比 / >12 ms | **5.9%** / 49.3%；窗 p50 中位 8.43、p90 17.55、max 最大 83.21 ms |
| presblk / 主线程 present 阻塞 | 0 / 0 |
| worker 阻塞 avg med / max | 2.56 / 67.70 ms；等锁 avg med 0.63 ms |
| drain | 52 帧/40 次，13/13 窗；占 源到达(pairs+drops) **3.5%** |
| 空槽估计 | 120−out.mean = **9.5 槽/s（7.9%）** |

**主因确认：`ratio<2.5` 固定 2x。** 源 EMA 58.7（52.8–60.0）→ ratio 1.97–2.27，全落固定分支 → frames=2 → out=2×55.3=110.6。若按源到达率 2×（58.7）本应 ~117.4，但 drain 掉 3.5% 的到达帧、对数只有 55.3。
**43.7 ms 空洞不是主因、也不是 NPU presblk（=0）/主线程阻塞（=0）。** `[pace]` 是 present *调用时刻* 间隔：同一对 2 张在 <4 ms 内 burst 提交，所以 <4 占 49%，10–20 占 44%（对间隔）；>20 ms 只占 5.9%（20–40:151，>40:18=0.63%）。>40 的窗 12/13 都伴随 drain（同窗 `[grab] gap max` 25–176 ms），窗口级 corr(>20,drain) 0.28、corr(>20,源 fps) −0.36 —— 更像源到达 gap + 主循环 hitch → WGC 积压/有界 drain 丢帧，不是单一 FIFO/worker 阻塞。本次不动它。

## 2. 改法（5 文件）

- `src/lowfps_cadence.h`
  - `Step(dt, D, max_frames, double src_ema_fps = 1.0e9, double fixed2_min_fps = 59.5)`；新增 `kFixed2MinRatio=1.97`。
  - 固定四舍五入分支条件：`ratio < 1.97`（高刷源旧规则不变）**或** `ratio∈[1.97,2.5) 且 src_ema_fps ≥ fixed2_min_fps`（60fps 安全区）。
  - 其余 [1.97,2.5)（源 EMA 低 = **48–59.5fps**）落 Bresenham（2/3 交替；0.98 headroom 后目标 117.6）。`ratio≥2.5` 原逻辑不变。
  - 关键：60fps×0.98=1.96<1.97 → 仍旧四舍五入 → 恒 2；默认 `src_ema_fps=1e9` = 旧行为（直接调用 Step 的旧 selftest 断言不动）。
- `src/lowfps_governor.h`
  - 默认 `frac_enter_fps 46→59.5`、`frac_exit_fps 50→60.0`（0.8 s / 2.0 s 迟滞不变）；新增 `frac_fixed2_min_fps=59.5`。
  - `Decide` 的 frac 分支 `cad.Step(dt*headroom, D, cap, src_fps, cfg.frac_fixed2_min_fps)`。
  - 语义：EMA<59.5 持续 0.8 s 进 frac，≥60.0 持续 2 s 回固定；60 附近两条路径的帧数都是 2，不会抖动出 3 帧。
- `src/main.cpp`
  - `XMX_PACE_FRAC_MIN_FPS`（默认 59.5；`0`=还原 v10.9 旧行为：enter 46 / exit 50 / fixed2_min 0）；`XMX_PACE_HEADROOM`（默认继承 0.98）。
  - 新增 `[pacing] 近2x分数节拍: enter<.../exit>=.../fixed2 EMA门...`、`[pacing] headroom...`、每窗 `[lowfps-frac] frac_on=.. srcEMA.. acc.. ratio_eff.. frames..` 日志。
  - `[pace]` 摘要与 verbose 直方图都新增 `>20ms n/N`（`PresentPaceStats.over20`）。
  - selftest：cadence 新增 48–60 分数节拍段；lowfps 的 B 段改为「60/59.5 仍全 2；59/58.5/55/50/48 → 0.8 s 后 Bresenham avg≈max(2,(1000/fps)×0.98/D)（117.6 目标）」+「60fps×0.98 ×600 对仍全 2」+「ratio 2.064+EMA60 固定 2」。原 44fps 迟滞、60→45 抖动 0.33 s 不切 frac 等断言保留通过。
- `src/vk_renderer.h` / `src/vk_renderer.cpp`：`PresentPaceStats::over20`，`take_present_pace` 里 `v>20.0` 计数。

## 3. selftest（新 exe，exit 0）

- `--cadence-selftest`：`[selftest] PASS (fails=0)`；新增 `[frac48-60] srcEMA 55 ×600 → avg=2.1367 out=117.5 fps 3x=82`；50→2.3517/117.6；48→2.4500/117.6；`60fps*0.98 ×600 bad=0 | ratio 2.064+EMA60 ×600 bad=0`。
- `--lowfps-selftest`：`[lowfps-fix selftest] PASS (fails=0)`；`[B60] 60.0 → 150 对全 2（bad=0 frac_on=0）`、`59.5 → 150 对全 2`；`[B48-60] 59→avg 2.000；58.5→2.006；55→2.133；50→2.356；48→2.450`；`[B60h] 60fps×0.98×300 bad=0`。
- 实跑 trace 证 60fps 不退化：新 exe + `XMX_LOWFPS_TRACE=1` 20 s（1112 对）→ `dt≤16.807ms（EMA≥59.5）391 对全部 frames=2 / raw≤2`；`dt≤17.007ms（EMA≥58.8）482 对全部 2`；最小的 3 帧对 dt=17.27ms（EMA 57.9）。→ 3 帧只在源 EMA <~58.8 才开始出现。

## 4. 真机 A/B（同场、installed 目录、相间两轮 25 s）

新 exe；旧行为 = 同一 binary 加 `XMX_PACE_FRAC_MIN_FPS=0`（即 v10.9 路径）。每 run 10–12 个 2 s 窗；A 轮 new→old，B 轮 new→old。

| 组 | 窗 | out mean / med / min | avg frames | 2/3/4 | >20ms | >40ms | drain(占到达) | 到达/s | 等锁 avgmed | worker阻塞 avgmed |
|---|---:|---:|---:|---|---:|---:|---:|---:|---:|---:|
| old 两轮 | 24 | 98.8 / 98.0 / 84.0 | 2.010 | 2373/25/0 | 10.07% | 68/4805 | 230 (8.8%) | 54.8 | 0.88 | 3.09 |
| **new 两轮** | 23 | **103.6 / 103.0 / 93.0** | **2.177** | 1838/392/1 | **8.74%** | 56/4839 | 270 (10.8%) | 54.4 | 2.27 | 5.57 |

- 轮内：A new 102.4 vs old 96.8（+5.8%）；B new 104.8 vs old 100.9（+3.9%）。合并 +4.8%；按实际到达率归一 `out/(2×arrival)` 0.917→0.971（**+5.2%**）。空槽 21.2→16.4 槽/s。
- 两轮>20 ms 占比 10.07%→8.74%（‑1.33 pt）；>40 ms 1.42%→1.16%。presblk 全 0；退避全 0（main 默认 `XMX_LOWFPS_BACKOFF=0` 即关闭，未测开）。frames 直方图证实 2/3 交替（new 3 帧占 17.6%，old 1.0%）。
- headroom 复测（同一新 exe，`XMX_PACE_HEADROOM`）：0.98 两轮（20 窗）out mean **112.2** vs 0.94 两轮 **108.7**（到达 54.5 vs 54.4/s；rel 1.034 vs 1.006）；0.94 的 等锁 avgmed 1.10 vs 1.33、worker 4.19 vs 4.56 略低，但 out 反而低 → **保持默认 0.98**。0.94 无收益。
- 初始 baseline (v10.9 原 exe) mean 110.5 是当时源更高（EMA med 58.7）的另一次采样，不与上表混合比较；上表 old 是新 exe 的 env=0 同期 control。

## 5. 副作用 / 风险 / 未做

1. **等锁与 worker 阻塞变大**（等锁 avgmed 0.88→2.27 ms，worker 阻塞 3.09→5.57 ms）→ 输出逼近 120 时 FIFO 队列变满，present worker 持 `queue_mu_` 阻塞 → 主线程 submit/acquire 等锁。**drain 8.8%→10.8%** 吃掉了一部分增益（否则按 0.98×120 应是 +11% 而不是 +5%）。这是 present-worker 单 queue 锁的代价，本次未改。
2. 60fps 安全区：`ratio≥1.97 && 源 EMA≥59.5` 固定 2；60×0.98=1.96 仍走旧四舍五入 → 恒 2（selftest + 实跑 trace 双证）。59.5–60 区两条路径都是 2；48–59.5 才 2/3。迟滞 0.8 s/2.0 s 未变。
3. **未修**：>20 ms 提交间隔（主要来自 drain + 源 hitch）仍在（new 8.7%）。可能的下一步：降低 present/acquire 的队锁争用（独立 present queue）或 drain 策略，而不是再动 cadence；`XMX_PACE_HEADROOM<0.98` 实测无益。
4. backoff 默认关，未验证 `XMX_LOWFPS_BACKOFF=1` 下新 3 帧对是否按 pair 级阈值触发（presblk 均 0；窗口级 pair_lag 在 drain 高时 old/new 都会触发）。
5. 测试窗口（25 s × 4 + headroom 22 s × 4 + trace 20 s）有环境噪声：源 EMA 48–60 漂移大（同组两轮 48.8→59.8）。结论用同场相间两轮 + 到达率归一，勿单看绝对值；25s 级样本不作长稳结论。

## 6. 测后状态

- installed：exe `E47574A4…A30B`、config `1AA2C11C…C8261`（含 fg=0）逐字节恢复、SHA 核对；idle 实例已重启（`xmx_framegen` 运行中，fg=0）。
- 游戏 `SB-Win64-Shipping` pid 10640 全程未动（仍在）。`tmp\gpu-bench.lock` 已释放。main / qres / qedge 未改。
- 副本新增：`PACE_SMOOTH.md`、`PACE_SMOOTH.diff`、`cadence_selftest.txt`、`lowfps_selftest.txt`；`bench\`：`run_live_pace.ps1`、`analyze_pace.py`、`summarize_ab.py`、`dump_windows.py`、`pace_*` raw/日志、`pace_ab_analysis.txt`、`pace_ab_summary.txt`、`headroom_analysis.txt`、`pace_base_analysis.txt`、`headroom_console.*.log`。

## 7. 复现

```
# 构建 + 自测（副本根）
powershell -File build-mingw.ps1 -Clean
xmx_framegen.exe --cadence-selftest --cadence-selftest-out cadence_selftest.txt
xmx_framegen.exe --lowfps-selftest --lowfps-selftest-out lowfps_selftest.txt
# live A/B（脚本会自己拿 tmp\gpu-bench.lock、备份/替换→运行→逐字节恢复 installed 并重启原实例）
powershell -File bench\run_live_pace.ps1 -Specs 'newA|new|25|;oldA|new|25|XMX_PACE_FRAC_MIN_FPS=0;newB|new|25|;oldB|new|25|XMX_PACE_FRAC_MIN_FPS=0'
python bench\analyze_pace.py -v bench\pace_newA.raw.log ...
python bench\summarize_ab.py
```
