# PENALTY_CLOCK — 1x→2x 每帧 +21% 的频率/功耗归因

日期：2026-12-21 02:20–02:50（与 penalty-hunt / penalty-timeline / penalty-ablate 同轮）
状态：v11.11 installed `261E566D…B94C`，RE9 前台，Intel Arc 140V (Lunar Lake)。

## 结论（TL;DR）

**2x 的每帧 +21% 主要是 GPU 被平台限频，不是 2x 的 GPU 工作量本身。**
2x 时 GPU 时钟从 ~1.85–1.90 GHz 掉到 ~1.30–1.63 GHz（均值 −20%~−23%，最低 1300 MHz 占 62%），
`gpuCurrentLimited=1` / `freq throttleReasons=4 (CURRENT_LIMIT)`；同时 **GPU 功耗反而更低**
（6.4–6.7 W vs off/1x 的 8.8–9.1 W），所以不是平均功耗顶到 17 W（IGCL 报的 power domain
defaultLimit=17000 mW）。
触发点是 **NPU 推理（FlowInferBegin/End）**：消融 `XMX_ABLATE=2`（只跳过 NPU infer）→ 时钟
1950 MHz、9.68 W、cur_lim=0，re9 每帧时间回到 17.69 ms；只要 infer 在（infer on 的 8 格）→
时钟 1300–1625 MHz、6.4–6.6 W、cur_lim≈1、re9 21–24 ms。**这是平台共享电流/功耗（EDP/PL4）
机制，不是应用层改代码能绕开的**；应用层只能减工作量或减少 NPU 推理。

## 1 直接计数器：Intel IGCL（无需 TFLOPS 代理）

- `C:\Windows\System32\ControlLib.dll`（IGCL v1.1）用 Python ctypes 调用成功：`ctlInit(flags=1)` →
  1 个 Intel adapter。Windows 自带 PDH/typeperf/WMI 只有 GPU Engine/Memory 利用率，**没有**
  频率/功耗计数器；IGCL 有。
- 可用（`ctlPowerTelemetryGetV2`，Version=1）：
  - `gpuCurrentClockFrequency`（MHz，瞬时；与 freq domain 的 actual 一致）
  - `gpuEnergyCounter`（J，累计）+ `timeStamp`（s）→ **power_W = ΔJ / Δs**（V2 限 50 ms 一次）
  - `globalActivityCounter` / `renderComputeActivityCounter` / `mediaActivityCounter`（累计秒）
  - `gpuPowerLimited` / `gpuCurrentLimited` / `gpuVoltageLimited` / `gpuTemperatureLimited` / `gpuUtilizationLimited`
  - `ctlEnumFrequencyDomains` → domain 0 GPU：min 100 max 1950 canControl=false；domain 1 media：min 100 max 1200
  - `ctlEnumPowerDomains` → 1 domain：**defaultLimit=17000 mW**，min/max=-1，canControl=false；
    `ctlPowerGetLimits` 返回 0x4000000A (UNSUPPORTED_FEATURE)
- **本平台不支持**（bSupported=false）：`gpuCurrentTemperature`、`gpuVoltage`、`gpuPowerPercent`、
  `gpuEffectiveClock`、`gpuCurrentTemperature`、`vram*`。
- `gpuPowerLimited` 比较“粘”（off 也 0.77 为 1，throttleReasons 多为 2=BURST_PWR_CAP）；
  **有判别力的是 `gpuCurrentLimited` + throttleReasons=4**：off/1x 为 0，2x/infer-on 为 0.70–0.98。
- 脚本：`tmp\penalty-clock\igcl_telemetry.py`（底层）、`clock_sampler.py`（JSONL 采样，~0.2 s：
  `gpu_mhz/freq_actual/freq_request/freq_tdp/freq_throttle/power_W/pwr_lim/cur_lim/...`）。
  用法：`py310\python\python.exe tmp\penalty-clock\clock_sampler.py --seconds 15 --interval 0.2 --out X.jsonl --label 2x`
  （py310 是隔离模式，脚本顶部需把自身目录 insert 进 sys.path；已在 `clock_sampler.py` 修好）。

## 2 三态读数（RE9 前台匹配窗）

### A. 同轮相邻窗（penalty-timeline 的 IGCL 0.25s + PresentMon；最干净）

| 状态 | IGCL 样本 | GPU MHz 均值 / 中位 (p10–p90) | GPU 功耗均 (中位) | pwr_lim | cur_lim | throttle 主因 | re9 MsGPUTime 均 (中位) | re9 fps |
|---|---:|---|---:|---:|---:|---|---:|---:|
| 1x `XMX_FPS_GUARD_FORCE=1` | 51 (13.2s) | 1890 / 1900 (1800–1950) | 9.14 W (9.18) | 0.69 | 0.00 | 1=AvePwrCap (34/51) | **17.00 ms** (16.80), n=703 | 58.8 |
| 2x `XMX_LOWFPS_CAP=2` | 50 (13.1s) | **1462 / 1300** (1300–1850) | **6.72 W** (6.69) | 1.00 | **0.90** | **4=CurrentLimit** (46/50) | **20.00 ms** (19.89), n=597 | 50.0 |

→ 相邻窗 1x→2x：时钟均值 **−22.6%**（中位 −31.6%，62% 样本=1300MHz），功耗 **−26.5%**，
re9 每帧 GPU 时间 **+17.6%**（17.00→20.00 ms）。按周期数看 17.0×1.89=32.1 → 20.0×1.462=29.2
Mcycles（−9%）：每帧工作量没有增加，时间变长与降频一致。timeline 用 PresentMon 对齐窗
（去掉 start 前 1.17 s）重算：clock 1439/1893，thr=4 44/46、cur_lim 44/46，结论不变。
数据：`tmp\penalty-timeline\clock.jsonl`、`raw\c1_1x.meta.json`、`raw\c1_2x.meta.json`、
`live_summary.json`；用 `tmp\penalty-clock\timeline_window_stats.py` 复算。

### B. off（我 02:31:59–02:32:15，15 s，75 样本，RE9 全程前台）

| 指标 | 值 |
|---|---:|
| GPU MHz 均值 / 中位 (p10–p90) | 1819 / 1850 (1600–1950)；前 2 s 有 1500→1950 ramp，2s 后均值 1833 |
| GPU 功耗 均 / 中位 (p10–p90) | 8.77 W / 9.09 W (7.49–9.54) |
| pwr_lim / cur_lim 占比 | 0.77 / 0.00 |
| throttleReasons 直方图 | 2=Ave/BurstPower 58/75，0=无 17/75 |
| PDH re9 3D% | 16 样均值 90.56%（首样 0 计入）→ 15.09 ms @60fps；**去首样 96.6% → 16.10 ms/源帧**（对齐原表 15.50 的量级） |
| PDH 原始 | `pdh_off.jsonl`；IGCL 原始 `clock_off.jsonl`；复算 `analyze_clock_states.py off` |

### C. 另一轮复核（penalty-ablate 的 xmx-ablate 副本，mask=0，XMX_ABLATE 未开；IGCL 0.25 s 匹配窗）

> 口径注意（timeline 校验）：xmx 日志的 `源窗口 fps` 比 PresentMon 实测低（1x 51.7 vs 58.8 = −12%，
> 2x 47.2 vs 50.0 = −5.7%）。所以下表 `PDH 3D% ÷ xmx日志src_fps` 的 **绝对值偏高、1x→2x% 偏大**，
> 只能作同口径相对参考。**用 PM 真帧率：3D-only 16.11→18.49 ms（+14.8%）；PM MsGPUTime 17.00→20.00 ms
> （+17.6%）。** 本节引用的不是 PM 值；§2A 的 17.00→20.00 是 PM MsGPUTime 原值。

| case | 样本 | MHz 均 / 中位 | 功耗均 | cur_lim | re9 ms/源帧 (PDH 3D%÷src) | src fps |
|---|---:|---|---:|---:|---:|---:|
| 1x forced | 46 | 1849 / 1800 | 8.87 W | 0.00 | 18.79 | 50.4 |
| 2x cap2 a | 54 | 1543 / 1625 | 6.64 W | 0.70 | 21.83 | 42.4 |
| 2x cap2 b | 54 | 1482 / 1300 | 6.51 W | 0.91 | 20.79 | 44.5 |

→ 与 A 同方向同量级（这轮 1x 的 src 偏低在 50 fps，绝对值不能直接对原表）。数据
`tmp\penalty-ablate\clock.jsonl` + `raw\pa_*.meta.json`；复算 `tmp\penalty-clock\ablate_clock_windows.json`。

## 3 消融：开关是 NPU infer，不是 GPU 工作量（penalty-ablate 同轮数据）

`XMX_ABLATE` 位：1=skip npuin，2=skip NPU infer，4=skip npuout，8=interp→cur，
16=synth 只画 1x1，32=单 present。下表的 clock/power 窗来自我的 `ablate_window_stats.py`。

| case | mask | MHz 中位 (均) | 功耗均 | cur_lim | re9 ms/源帧 | 判读 |
|---|---|---:|---:|---:|---:|---|
| 2x cap2 a | 0 | 1625 (1543) | 6.64 W | .70 | 21.83 | infer on |
| 2x m1 | 1 skip npuin | 1300 (1459) | 6.42 W | .94 | 21.27 | infer on → 仍限频 |
| 2x m4 | 4 skip npuout | 1300 (1475) | 6.53 W | 1.00 | 21.23 | infer on → 仍限频 |
| 2x m8 | 8 interp→cur | 1300 (1456) | 6.44 W | .98 | 23.91 | infer on → 仍限频 |
| 2x m32 | 32 single-present | 1300 (1469) | 6.36 W | .98 | 21.32 | infer on → 仍限频 |
| **2x m2** | **2 skip infer** | **1950 (1950)** | **9.68 W** | **0.00** | **17.69** | **只关 infer → 时钟/时间恢复** |
| 2x m6 | 2+4 | 1950 (1859) | 9.06 W | 0.00 | 17.97 | 恢复 |
| 2x m15 | 1+2+4+8 | 1850 (1842) | 8.87 W | 0.00 | 17.84 | 恢复 |
| 2x m23 | 1+2+4+16 | 1850 (1850) | 8.90 W | 0.00 | 18.63 | 恢复 |

→ 只要 NPU infer 在，哪怕 GPU 只做 1x1 的 present（m32，GPU work≈最小），GPU 也被打到 1300 MHz；
只 skip infer 就能回到 1950 MHz / 9.68 W / 17.69 ms（与 off 的 16.1、1x 的 17.0–18.8 同量级）。
**“GPU 功耗更低但 gpuCurrentLimited=1”**：不是平均功耗墙（17 W 没碰到），是平台级
current/power-sharing（PL4/EDP；NPU 推理的突发电流把 GPU 的 current-limit 拉起来）→
GPU 时钟降 → 每帧时间变长（20 ms 级）→ 2x 看起来“每帧 +21%”。

## 4 缓解 / 平台状态

- 电源：**AC 在线**（PowerLineStatus=Online，电池 71%）。活动 scheme=平衡
  `381b4222-f694-41f0-9685-ff5bb260df2e`，但注册表 `ActiveOverlayAcPowerScheme` 和 `Dc` 都是
  **Max Performance Overlay `ded574b5-45a0-4f42-8737-46345c09c238`** → 已经是最佳性能档。
  `powercfg /list` 另有 High performance `8c5e7fda-…` 和“野蛮系统优化电源V20” `1cb8b882-…` 可用。
- CPU 负载：在 DSH 前台时 Get-Counter 看 re9 2.3%、DSH 0.4%、dwm 0.3%（其余 <0.1%），
  没有明显 CPU 抢占；RE9 前台时进程名会换，未单独测。没有其它 GPU 程序（xmx 之外）。
- IGCL 的 power limit 不可写（canControl=false，ctlPowerGetLimits 不支持），freq domain 也不可写；
  **应用层改不了电流/功耗墙**。
- **High performance plan 实测（02:50，installed exe 261E…B94C，XMX_LOWFPS_CAP=2，12 s/格，
  RE9 前台 100%，同一把锁内先后切换）**：
  - 切到 High performance `8c5e7fda-…`：60 IGCL 样；clock 均/中位 **1493/1350**（p10 1300、p90 1700），
    power **6.51 W**，cur_lim **0.983**，thr=4 59/60，re9 PDH 3D 均值 85.2%（13 样含首样 0；去首样
    92.3%）→ 19.83 ms/源帧（去首样 21.48；xmx-log src 43.0）；xmx 启动 0.31 s。
  - 恢复 Balanced `381b…` 后同锁内对照：60 样；clock 均/中位 **1474/1300**，power **6.57 W**，
    cur_lim **0.95**，thr=4 57/60，re9 3D 均值 85.5%（去首样 92.6%）→ 20.39 ms/源帧（去首样 22.09；
    src 41.9）；启动 0.27 s。
  - → **High performance 没把 2x 的时钟拉回 1850–1900，也没消除 cur_lim**；均值仅差 +1.3%、
    ms 差 −2.7%（噪声级）。**OS 电源方案不是有效缓解**。结束已恢复原 scheme（`scheme_final` 验证
    `381b4222-… 平衡`）。数据：`clock_2x_highperf.jsonl`/`clock_2x_bal2.jsonl`、`pdh_*`、`log_*`、
    `mitigate_powercfg_ps.json`、`mitigate_progress.txt`。
- **未做/受限**：电池态（拔电只会更低）；Intel Graphics Software 面板无 CLI，未动；
  CPU 抢占未在 RE9 前台态专门测（当时其他进程都很静）。
- 我的干净 installed-exe 1x 复测在 02:32:18 启动后 25 s 内没有写一行日志（进程存活但没有
  `[main] 运行中`）：疑似上一实例的 `Local\xmx-framegen-single` 单实例 MessageBox 阻塞（启动代码在首行
  Logf 之前，冲突时 `MessageBoxW` 会一直等）；finally 已 kill 并释放锁，未污染数据。之后 1x/2x 用
  的是 ablate/timeline 同一份 v11.11 代码路径的同轮数据。

## 5 复用的文件

| 文件 | 用途 |
|---|---|
| `igcl_telemetry.py` | ctypes 绑定 + `read_v2` 单次读（全字段） |
| `clock_sampler.py` | `--seconds --interval --out --label` JSONL 采样（0.2s，含 fg_pid/title） |
| `igcl_power_info.py` | power domain defaultLimit/limits 读取 |
| `run_clock_states.py` | 持 `tmp\gpu-bench.lock` 的 off→1x→2x runner（日志检测目前用 `LOCALAPPDATA\xmx-framegen\xmx-framegen.log`，失败见 §4） |
| `analyze_clock_states.py` | 我的 off 汇总（clock/power/PDH） |
| `ablate_window_stats.py` | ablate clock+meta 匹配窗 → `ablate_clock_windows.json` |
| `timeline_window_stats.py` | timeline c1_1x/c1_2x 的 matched-window 统计 |
| `mitigate_powercfg.ps1` | High performance vs Balanced 的 2x 对照（必须在 elevated pwsh host 里跑：Python 子进程执行 powercfg /setactive 会“没有权限”；含自动恢复 scheme + 释放锁） |
| `clock_2x_highperf.jsonl` / `clock_2x_bal2.jsonl` | 缓解对照原始 IGCL（各 60 样）及 `pdh_*` / `log_*` / `mitigate_powercfg_ps.json` |
| `clock_off.jsonl` / `pdh_off.jsonl` | 我的 off 原始数据（75 样本 / 16 PDH 样） |
| `igcl_api.h` / `Sample_TelemetryAPP.cpp` | Intel 官方 IGCL 头/示例（用于结构布局核对） |

## 6 局限

- 我的 off 窗和 timeline 的 c1_1x 窗不是同一秒（off 02:31:59–02:32:15；c1_1x 02:32:55–02:33:08），
  off 均值 1819/中位 1850 略低于 c1_1x 1890/1900（游戏场景轻微漂移）；但 1x→2x 用同一轮相邻窗
  （1890→1462）已独立成立，且 ablate 另一轮同向。
- 功耗是 IGCL `gpuEnergyCounter` 的 ΔJ/Δt（GPU chip 功耗；不含 CPU/内存/NPU 的整机功耗）。
- `gpuCurrentLimited` 是 50 ms 量化 + 50 ms 限频采样的指示量；只能说明该窗内限频在起作用，
  不等于精确的电流数值。
- 源帧率口径：xmx 日志 `[main] 源窗口 fps` 系统性偏低（timeline 校验：1x 51.7 vs PM 58.8；
  2x 47.2 vs PM 50.0），因此 PDH 3D% ÷ xmx日志 src_fps 的 ms/源帧高估、1x→2x% 偏大；
  以 PresentMon 真帧率为准：3D-only 16.11→18.49（+14.8%），MsGPUTime 17.00→20.00（+17.6%）。
  这也解释了本文 §2C/§3 的 PDH ms 绝对值和百分比与 §2A 的差异。
- PS 脚本坑：`mitigate_powercfg.ps1` 在 PS5.1 下无 BOM 时中文 literal 会变 mojibake（判 `运行中` 永远
  false → 假 “startup not found”）；已改成 ASCII `Ctrl+Alt+Q`。另 `(NowSec - $t0)` 在 PowerShell 里
  会被当命令+参数（返回绝对时间），要写 `((NowSec) - $t0)`。Python 子进程跑 `powercfg /setactive`
  无权限，须在 pwsh host 直接执行。
- TFLOPS 探针（xmx_hold_duty / xmx_peak_bench）未在每一态内跑：直接 MHz 已可读，且探针本身
  会改变功耗/频率状态；不必要。penalty-hunt 的 1x+人工 GPU 负载格（把 1x 顶到 direct≈5.7pt）
  是下一个关键判别：若 1x 加负载也掉到 1300–1625 MHz/current-limit 且 re9 ms → 21 ms，
  则进一步证明是“总 GPU 功耗压力”而不是 NPU infer 专属；若只有 NPU infer 触发，则是 NPU↔GPU
  共享 current budget。
