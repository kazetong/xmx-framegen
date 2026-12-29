# PENALTY_TIMELINE — PresentMon 帧级核验：1x→2x 的每帧 +~18–20% 是真的，但是“变宽变慢”而不是“每帧均匀 +3.4ms”

- 时间：2026-12-21 02:24–02:39 (CST)，v11.10 src-save（`%LOCALAPPDATA%\xmx-savesrc\xmx_framegen.exe`，Medium IL），RE9 前台。
- 同轮：`tmp\penalty-clock\PENALTY_CLOCK.md`（IGCL 时钟/功耗/消融）、`tmp\penalty-ablate`、`tmp\penalty-hunt`。
- 串行：`tmp\gpu-bench.lock`（我 02:24:29–02:25:49 一次失败取数后释放；02:32:45–02:35:13 正式取数）；每次起 xmx 前先杀光现有 xmx_framegen，从未碰 re9。
- 原始数据 + 复算脚本：`tmp\penalty-timeline\raw\*.csv`、`raw\*.meta.json`、`raw\sampler*.jsonl`、`cpu.jsonl`、`clock.jsonl`、`analyze_live.py` 等（见 §7）。

## TL;DR

1. **发现为真**：PresentMon 2.5.1 逐帧（`--process_name re9.exe --timed 12`）测得 1x 平均 **17.000 ms**（58.82 fps，n=703）→ 2x **19.997 ms**（50.01 fps，n=597），**均值 +17.6%、中位 +18.4%**。旧 PDH 用 xmx 日志 src_fps 推的 16.48→19.73（4 个 cap2 case 均值，+19.8%；Lead 表里的 19.86 对应 +20.5%）同方向且只高 ~2–3pt。用本轮紧邻的干净 off 基线（16.710 ms / 59.84 fps，与旧 off 15.50 ms 的三维公式一致）算是 **+19.7%**。
2. **不是 1Hz 平滑或重尾假象**：2x 每帧中位 19.879 ms、p99 24.55、max 25.30；**没有 >25.3 ms 的离群长帧**。不存在“少数尖峰拉高均值”。
3. **也不是“每帧均匀 +3.4 ms”**：1x 的 sd 0.885 ms → 2x **2.129 ms**（IQR 1.02→3.13）；p10 只 +7%，中位 +18%，p90 +26%；2x 有 19.8% 的帧 >22 ms（1x 为 0%），也有 20.5% 的帧 <18 ms、7.9% <17 ms。2x 分布是**从 15 到 25.3 ms 的宽平台**；两分量高斯拟合 18.39 ms (47.5%) / 21.43 ms (52.5%)，但 ΔBIC 仅 6.2 → **不能说是干净的双峰**（off/1x 反而更被 2-GMM 偏好，那是轻偏态的过拟合）。另有 lag-1 自相关 −0.290（负=短长交替）、5 帧节律 (0.48)、以及明显的秒级慢漂移（每秒均值 18.6→20.8 ms）。**一句话：每个分位都变慢，但慢得不均匀。**
4. **PDH 1Hz 侧**：旧 src-save-live 4 个 cap2 case 的 1 Hz PDH 表（`mon.jsonl`）逐秒**平稳、无锯齿**：1x re9 3D 94.27±1.09 → 2x 92.53±0.84（**降 1.7pt**，不是升）；total 3D 98.88±1.01 → 99.24±0.85（同顶在 ~99%）。本轮 PM 窗对齐同样：re9 3D 94.76→92.48，xmx3D 1.16→3.15，xmx neural 0→20.16，dwm3D 2.67→2.62，total 99.36→99.20。**re9 的 3D% 掉了，不是被拉高；掉得不够多，所以每帧 3D 时间 = 3D%×10/fps 从 16.11 涨到 18.49 ms（+14.8%）。**
5. **同期最大的可观测变化是 GPU 限频**（与 penalty-clock 同源数据）：1x **1893 MHz / 9.16 W / throttleReasons=1(power) / cur_lim=0** → 2x **1439 MHz / 6.71 W / throttleReasons=4(current) 44/46 采样 / cur_lim=44/46**；2x 频率中位 1300 MHz（30/46），偶发 1650–1950。off 复核 c2_off **1929 MHz / 9.35 W / cur_lim=0**。**但 2x 内 0.25 s 时钟样本与逐帧时间相关很弱（r=0.009；±2s 平移最大 0.171），不能在这份数据里证明“哪一帧被降频直接拉长”** —— 时钟的因果交给 penalty-clock 的消融（只关 NPU infer → 1950 MHz、17.69 ms）。
6. **其它同期量**：CPU 总占用 65.7%→63.8%（8 逻辑核的 %，基本不变）；re9 自身 245.9%→220.0%（1 核=100）、xmx 11.0%→41.0% (**+30pt**)、dwm 20.6→20.8%。GPU shared memory 6.508→6.535 GB（+27 MB）。re9 PresentMode：off=`Hardware Composed: Independent Flip`，**1x 和 2x 同为 `Composed: Flip`**（1x 就已发生，不能解释 2x 的差）。`MsUntilDisplayed` 21.36→33.55(1x)→38.17 ms(2x)；re9 的 `MsBetweenDisplayChange` 16.9→50.9(1x)→48.7 ms(2x)——**又是 1x 就已如此**。
7. **xmx present 节拍**：PresentMon 计 2x 中 xmx 1164 行/597 re9 帧 = **1.95 次/re9 帧（~97.6 次/s）**，但它很“碎”：xmx 自己的 MsBetweenPresents 中位 9.50、p90 49.66、约 10% 的间隔 ≤2 ms（连发）；每个 re9 区间里 xmx present 个数 {0:113, 1:105, 2:166, 3:131, 4:71, 5:10}。**帧时间与 xmx 相位无强关系**：corr(帧时, 区间内首次 xmx present 的相位)=0.194；corr(帧时, 距上次 xmx present 的时间)=0.369，但控制住上一帧时长后系数只剩 0.077（上一帧 −0.177）。帧时与区间内 xmx present 个数 corr=0.522，主要是**长帧机械地装得下更多 xmx present**（0个=18.38ms → 3个=21.23ms）——方向是时长→个数，不是个数→时长。没有“相位锁定”证据。
8. **基线漂移警告**：同轮两个 off 是 17.076 ms（58.56 fps，re9 3D 98.1%、总 99.2%，已顶满）与 16.710 ms（59.84 fps，re9 3D 93.1%、总 95.0%，与旧 off 15.5ms 一致）。两者差 2.2%（可能是 02:24 那次离杀 xmx 太近/场景或时钟；c1_off 时 IGCL 采样器还没启动，无时钟）。因此：2x vs c1_off = +17.1%，2x vs c2_off = +19.7%，2x vs 1x = +17.6%，**1x 相对 c2_off 仅 +1.7%、相对 c1_off −0.4% → 本轮 1x 的惩罚≈0–2%，不是 6%**。旧 src-save 的 1x +6.3% 可能部分来自 xmx 日志 fps 偏低（见 §3.3）。
9. **口径修正**：`src_fps`（xmx 日志 `源窗口 ... fps`）比 PresentMon 实测 fps 低：1x 51.7 vs 58.8（−12%），2x 47.2 vs 50.0（−5.7%）。因此用 `re9_3d×10/src_fps` 会把 1x 的每帧时间抬高、把 1x→2x 的百分比夸大。用 PresentMon 真值：`MsBetweenPresents` **17.00→20.00（+17.6%）**，`MsGPUTime` 同值，PDH re9 3D-only 口径 **16.11→18.49（+14.8%）**。**+21% 应下调为“约 +15–18%”**；方向、量级、可复现性都成立。

## 1. 采集与数据可信度

| case | 状态 | 本地时刻 (PM 窗) | 帧数 | fps | 备注 |
|---|---|---|---:|---:|---|
| c1_off | off（无 xmx） | 02:24:36.4–02:24:49.5 | 700 | 58.56 | 02:24:29 拿锁→杀 xmx 28340→1.4s 后开始；IGCL/CPU 采样器尚未开 |
| c1_1x | `XMX_FPS_GUARD_FORCE=1` | 02:32:55.2–02:33:08.4 | 703 | 58.82 | adapt 1.51 s；settle 4 s；PM exit 0；fg 全程 re9 |
| c1_2x | `XMX_LOWFPS_CAP=2` | 02:33:37.1–02:33:50.2 | 597 | 50.01 | adapt 19.04 s（含退避/恢复的启动段，不在 on 窗）；on 窗 log 无 压力退避/re9-degrade；fg 全程 re9 |
| c2_off | off（无 xmx） | 02:33:56.6–02:34:09.7 | 715 | 59.84 | fg 采样到 12.22 s 仍 re9，13.22 s 变 DSH；meta 的 fg_at_on1 记为 DSH，PM 窗结束前都是 re9 |

- **为什么没有 c2_1x / c2_2x**：c2_off 结束后前台被切到 DeepSeek Harness（不是我的输入；可能是 Lead/用户切窗），我的 runner 等 60s 后超时退出并释放锁；按 Lead 指示不再排队，下一棒给 penalty-hunt。故本轮只有 **1 个干净的逐帧 1x 与 1 个逐帧 2x + 2 个 off**。分布结论有 597/703 帧的统计力，但“重复轮”靠旧 PDH 4 个 2x case + 本轮 1 次确认。
- **PresentMon**：`PresentMon-2.5.1-x64.exe`（RivaTuner 插件目录），参数 `--process_name re9.exe --process_name xmx_framegen.exe --output_file <csv> --timed 12 --terminate_after_timed --no_console_stats --session_name PenTimeline --stop_existing_session`；4 个 case 的 `pm_exit` 均为 0，stderr 只有正常的 “session stopped” 提示。CSV 每行 = 一次 Present；`MsBetweenPresents` 第一行为 NA（已剔除）。
- **PDH**：`sampler.py` 1 Hz（同 gpumon 的 `\GPU Engine(*)\Utilization Percentage` per pid/engine + `\GPU Adapter Memory(*)\Shared Usage` + `Working Set - Private`）。**踩坑**：本机 `\GPU Adapter Memory` 的 Dedicated 恒 0，只有 Shared 有值；ctypes `\Process(*)\% Processor Time` 只返回 19 个实例（缺 re9/dwm），CPU 改用另一个 PowerShell `Get-Counter -SampleInterval 1` 进程（`cpu_sampler.ps1`，443–454 实例）才拿到；`clock.jsonl` 是 penalty-clock 的 IGCL 遥测 0.25 s 通过 `clock_launch.py` 跑的（py310 的 `python310._pth` 隔离，直接跑脚本 import 不到同目录模块）。
- **对齐**：PresentMon 的 `TimeInMs` 相对捕获起点，`t_on0` 是 Start-Process 前记录的；用 `delay = (t_on1-t_on0) - (last TimeInMs + median interval)` 估出 start 延迟 1.16–1.17 s，PM 帧墙钟 = t_on0+delay+TimeInMs/1000。PDH/CPU/clock 的态均值按这个 PM 窗（不是 t_on0..t_on1 全窗）重算（`key_numbers.py`，它给出的 re9_3d 与 §3.1 小表逐项一致）。
- 每态 `fg`：sampler 每秒记录 fg_name；c1_off/c1_1x/c1_2x 全部 13/13 是 re9.exe（另有 meta fg0/fg1 都是 re9）；c2_off 到结束仍是 re9（最后的切窗在 PM 窗之后）。

## 2. 主结果：三态逐帧分布（PresentMon，re9.exe）

### 2.1 统计表（ms）

| case | state | frames | fps | mean | median | sd | p10 | p25 | p75 | p90 | p95 | p99 | max | min |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| c1_off | off-A | 699 | 58.56 | 17.076 | 17.022 | 0.633 | 16.28 | 16.65 | 17.45 | 17.91 | 18.23 | 18.78 | 19.58 | 15.69 |
| c2_off | off-B | 714 | 59.84 | 16.710 | 16.640 | 1.177 | 15.91 | 16.36 | 16.91 | 17.32 | 17.77 | 19.44 | 42.21 | 15.05 |
| c1_1x | 1x | 702 | 58.82 | 17.000 | 16.792 | 0.885 | 16.09 | 16.40 | 17.41 | 18.28 | 18.73 | 19.69 | 20.59 | 15.08 |
| c1_2x | 2x | 596 | 50.01 | 19.997 | 19.879 | 2.129 | 17.21 | 18.39 | 21.52 | 23.03 | 23.57 | 24.55 | 25.30 | 15.03 |

（表内是 `MsBetweenPresents`；fps=(frames−1)/(TimeInMs 跨度)。off-B 的 max 42.21 是 1 个孤立离群（1 帧），不影响 median/p90；去掉它也仍是 16.70→16.71 ms。`MsGPUTime` 的 mean/median 与 `MsBetweenPresents` 到三位小数相同：17.077/17.018，16.713/16.637，17.000/16.799，19.995/19.889。）

- **2x / 1x**：mean **+17.6%**，median **+18.4%**，p90 **+26.0%**，p10 +7.0%，p99 +24.7%，sd ×2.41，IQR 1.02→3.13 ms。
- **2x / off-B**：+19.7%；**1x / off-B**：+1.7%；**1x / off-A**：−0.4%；off-A/off-B：+2.2%。
- 2x **>22 ms 占 19.8%、>23 ms 占 10.4%、>24 ms 占 2.9%**（1x 均为 0%），但 2x **<18 ms 占 20.5%、<17 ms 占 7.9%**（1x 85.0% / 61.1%）。**不是均匀平移**：低分位几乎没动，中高分位越拉越大。

### 2.2 1 ms 直方图（帧数）

| 区间 (ms) | c1_off | c1_1x | c1_2x |
|---|---:|---:|---:|
| 15–16 | 17 | 58 | 9 |
| 16–17 | 324 | 371 | 38 |
| 17–18 | 300 | 168 | 75 |
| 18–19 | 55 | 84 | 83 |
| 19–20 | 3 | 19 | 105 |
| 20–21 | 0 | 2 | 94 |
| 21–22 | 0 | 0 | 74 |
| 22–23 | 0 | 0 | 56 |
| 23–24 | 0 | 0 | 45 |
| 24–25 | 0 | 0 | 16 |
| 25–26 | 0 | 0 | 1 |

2x：**宽平，16–24 ms 全有**，没有 33/50 ms 的 vblank 丢失长帧（最大 25.30）。GMM：1 分量 μ=19.99 sd=2.13；2 分量 18.39(sd1.37, 47.5%) / 21.43(sd1.60, 52.5%)，ΔBIC=6.2（弱）；off 的 2 分量 μ=16.85/20.56 仅 1.2% 权重，ΔBIC 984 只说明 off 的轻右偏，不是双峰。**结论：宽平台分布，可能有弱双峰倾向，不是显著双峰。**

### 2.3 时间结构（说明“不均匀”的来源，不是纯噪声）

- `MsBetweenPresents` 的 lag-1 自相关：off +0.386，1x −0.162，**2x −0.290**（负=相邻帧短长交替）；lag-2：+0.467/−0.067/+0.197；lag-3：+0.621/+0.587/+0.301。
- 最大自相关 lag：off 6 (0.733)、1x 6 (0.699)、**2x 5 (0.481)**（≈10 Hz 节律；2x 的周期从 6 帧变成 5 帧，恰好 50fps 的 10Hz 周期）。
- 2x 的每秒均值（PM `TimeInMs` 分桶）：18.6, 19.2, 19.8, 19.6, 19.9, 20.3, 20.5, 19.3, 20.8, 20.8, 20.6, 20.7 ms → **慢漂移**（约 +2 ms 的秒级爬升）；1x：16.7,17.5,17.5,17.0,17.0,17.0,17.4,16.5,16.7,16.9,16.8,17.3（均值 16.7–17.5）。
- 偶/奇帧均值：off 17.169/16.984（差 +0.184），1x 16.890/17.110（−0.220），**2x 19.765/20.230（−0.465）**；成对和 sd：1.05/1.17/2.42。

### 2.4 显示路径 / 延迟的同期变化

| 指标 (re9) | c1_off | c1_1x | c1_2x |
|---|---:|---:|---:|
| `MsRenderPresentLatency` mean | 16.951 | 16.874 | 19.862 |
| `MsUntilDisplayed` mean (med) | 21.36 (21.65) | 33.55 (34.16) | 38.17 (38.58) |
| `MsBetweenDisplayChange` mean (med / p90) | 17.10 (16.67 / 16.75) | 50.86 (49.99 / 83.33) | 48.67 (49.96 / 83.33) |
| `MsInPresentAPI` mean | 0.201 | 0.183 | 0.186 |
| PresentMode | Hardware Composed: Independent Flip 699 / Hardware IF 1 | **Composed: Flip 703** | **Composed: Flip 597** |
| xmx PresentMode 计数 | — | 623 HW Composed IF / 213 Composed Flip / 2 HW IF | 959 HW Composed IF / 170 Composed Flip / 35 HW IF |

- **1x 起就变**：PresentMode 从 Independent Flip 掉到 Composed: Flip、DWM 3D 从 0.55 涨到 2.67pt、re9 的 display-change 间隔 ~50 ms（≈ 只有 1/3 的 re9 present 真正换屏），这些在 1x 和 2x **一样**，不是 2x 的惩罚来源。2x 相对 1x 的增量在 `MsUntilDisplayed` (+4.6 ms, +13.8%) 与 `MsRenderPresentLatency` (+3 ms, 跟着帧时走)。
- 1x 的 `MsUntilDisplayed` 33.5 ms vs off 21.4 ms 主要是 present 链切换的固定代价（+12 ms）；2x 再 +4.6 ms 来自帧时自身变长。

## 3. PDH 1Hz 复核（旧 src-save-live raw + 本轮）

### 3.1 旧 src-save-live（v11.10，4 个 cap2 case 均值；无 PresentMon）

| state | cases | src_fps(日志) | re9 3D% | re9 3D ms/帧=3D%×10/fps | xmx 3D% | dwm 3D% | total 3D% |
|---|---:|---:|---:|---:|---:|---:|---:|
| off | 2 | 60（假定） | 92.995 | **15.50** | 0 | 0.449 | 94.606 |
| 1x_force | 1 (`r3_guardforce1_1x`) | 57.214 | 94.266 | **16.476** | 1.147 | 2.640 | 98.877 |
| 2x_cap2 | 4 | 46.925 | 92.534 | **19.732** | 3.173 | 2.663 | 99.238 |
| 2x_default | 3 | 46.476 | 92.117 | 19.855 | 3.497 | 2.653 | 99.152 |
| 2x_guard0 | 2 | 47.532 | 92.245 | 19.410 | 3.313 | 2.732 | 99.155 |
| 2x_ceil80 | 2 | 43.707 | 92.511 | 21.208 | 3.317 | 2.578 | 99.277 |
| 2x_ceil100 | 1 | 44.75 | 91.697 | 20.491 | 3.990 | 2.536 | 99.154 |
| 2x_ceil0 | 1 | 44.867 | 91.772 | 20.454 | 3.913 | 2.565 | 99.156 |

→ **所有 2x 变体 19.4–21.2 ms**（cap2/default/guard0/ceil80/100/0 都中招）；1x 16.476 → 2x_cap2 19.732 = **+19.8%**（Lead 引用的 19.86 更接近 2x_default 19.855 / 或另一种汇总；2x 组 4 case 的均值是 19.732）。上轮 `n_backoff_trig=0`、`n_re9degrade=0`，即测量窗内没有退避。

**PDH 1 Hz 每秒原序列（无锯齿）**：
- 1x `r3_guardforce1_1x` re9_3d: `95.2 93.3 96.1 94.2 93.8 95.7 94.9 93.6 93.7 95.7 93.3 94.3 93.6 92.4`（mean 94.266, sd 1.090, CV 1.16%）
- 2x `r2_cap2_a` re9_3d: `92.8 92.5 93.6 91.5 93.7 92.6 92.8 92.9 90.9 94.6 91.9 93.4 91.7`；4 case 合并 mean 92.534, sd 0.840, CV 0.91%
- off `r1_off_a` re9_3d: `93.4 91.8 92.6 93.6 93.8 92.9 90.1 93.1 92.8 93.6 93.3 95.5 95.6 94.4 91.5 91.9`（mean 93.123, sd 1.409, CV 1.51%）
- total 3D：1x 98.877±1.006；2x 99.238±0.849；off 94.606±1.258。**没有周期锯齿（1 Hz 抽样下看不到次秒结构，但秒级均值平稳）**，也**没有**“2x 下 re9 3D% 更高”——反而 94.27→92.53 **−1.73pt**（+xmx3D 1.15→3.17、dwm 2.64→2.66 略升，total 幾乎不变 ~99）。

### 3.2 本轮 PM 窗对齐的 PDH 1Hz

| case | re9 3D% | re9 compute% | xmx 3D% | xmx neural% | dwm 3D% | total 3D% | fps(PM) | re9 3D-only ms/帧 | total 3D ms/帧 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| c1_off | 98.11 | 4.31 | 0 | 0 | 0.55 | 99.23 | 58.56 | 16.75 | 16.94 |
| c1_1x | 94.76 | 4.09 | 1.16 | 0 | 2.67 | 99.36 | 58.82 | 16.11 | 16.89 |
| c1_2x | 92.48 | 4.24 | 3.15 | 20.16 | 2.62 | 99.20 | 50.01 | 18.49 | 19.84 |
| c2_off | 93.07 | 3.88 | 0 | 0 | 0.80 | 95.01 | 59.84 | 15.55 | 15.88 |

- 本轮 1x→2x：re9 3D −2.28pt、xmx 3D +1.99pt、xmx neural +20.16pt、dwm ~flat；total 3D ~flat 99.2。
- **按 PM fps 的 3D-only 每帧时间 16.11→18.49 (+14.8%)**；PM 逐帧 `MsBetweenPresents` 是 17.00→20.00 (+17.6%)；PM `MsGPUTime` 也是 17.00→20.00。两者差 ~0.6–1.5 ms 是因为 PDH “3D engine 时间”不含 re9 的 compute（~4%）和其它 engine，而 PresentMon `MsGPUTime` 是整帧 GPU busy。**口径不同但方向一致**。
- c2_off 的 3D-only 15.55 ms 与 Lead 原表 off 的 15.50 ms 完全一致 → 旧“off 15.50”没问题；c1_off 的 16.75 是另一状态（98.1% 顶满）。
- **per-second（本轮 sampler，[t_on0,t_on1] 全窗）**：1x re9_3d mean 94.42 sd 1.46；2x 92.07 sd 1.64；total 1x 99.04 sd 1.38、2x 98.77 sd 1.69。原序列见 `print_series.py` 输出/`live_summary.json`。

### 3.3 `src_fps` 口径问题（重要）

- xmx 日志 `[main] 渲染 x fps -> 输出 ... 源窗口 s ms (y fps)` 的 `y`（旧表 `src_fps` 的来源）本轮：1x = 48.5,50.8,49.0,49.5,54.1,58.1 → 均值 **51.7**；但 PresentMon 同窗 fg re9 实测 **58.82 fps**（−12%）。2x：50.0,41.5,49.5,49.0,47.4,45.7 → 均值 **47.2** vs PM **50.01**（−5.7%）。`[lowfps] 本窗 1×N` 求和 1x=631 帧 / 约 12s（52.6），PM 703 帧（58.8）也是低 ~10%。xmx 的 `输出 fps` 也低于 PM 计数（1x 52.2 vs 58.8；2x 83.7 vs PM xmx 行 97.6/s）。
- 旧 src-save 的 `re9_ms_per_src = re9_3d×10/src_fps` 因此会**系统性高估 1x 的每帧时间**（分母被低估 12%）并把 1x→2x 的 % 夸大。旧表 16.48→19.86 (+20.5%) 的分子 `re9_3d` 本身没问题，但分母该用 PM 真值。
- 用 PM 真值的结论：**mean MsBetweenPresents 17.00→20.00 = +17.6%**（median +18.4%）；**3D-only 16.11→18.49 = +14.8%**。所以 “+21%” 的精确说法应是 **+15–18%**（取决于用帧间隔/整帧 GPU 时间还是 3D-only 时间），不是 21%。方向是确定无疑，且旧 PDH 的 +19.8% 与我本轮 PM 的 +17.6% 相差 ~2pt（其中约一半来自口径）。

## 4. 同期量（本轮 PM 窗对齐，IGCL 0.25 s + Get-Counter 1 Hz + PDH 1 Hz）

| 指标 | c1_off | c1_1x | c1_2x | c2_off |
|---|---:|---:|---:|---:|
| GPU MHz 均值 / 中位 | n/a | **1893 / 1900** | **1439 / 1300** | **1929 / 1950** |
| MHz 直方图（PM 窗） | n/a | 1800:8,1850:5,1900:18,1950:15 | **1300:30**,1350:1,1600:2,1650:2,1700:6,1750:2,1850:2,1950:1 | 1950:33,1900:6,1850:5,1800:1 |
| 功耗 W（Δenergy/Δt） | n/a | 9.160 | **6.705** | 9.353 |
| throttleReasons（主） | n/a | 1:AvePwrCap 30/46；0:15；2:1 | **4:CURRENT_LIMIT 44/46**；1:1；2:1 | 0:33；1:10；2:2 |
| `cur_lim=1` 采样数 | n/a | 0 | **44/46** | 0 |
| `volt_lim=1` | n/a | 0 | 44/46 | 0 |
| CPU 总占用 %（8 逻辑核） | n/a* | 65.7 | 63.8 | 57.5 |
| re9 CPU（1 核=100） | n/a* | 245.9 | 220.0 | 236.2 |
| xmx CPU | 0 | 11.0 | **41.0** | 0 |
| dwm CPU | n/a* | 20.6 | 20.8 | 15.3 |
| GPU Shared Mem (GB) | 6.112 | 6.508 | 6.535 | 6.052 |

\* c1_off 时 CPU 采样器（02:27:39 才启动）未开；c1_off 的 GPU memory 来自 sampler_run1（13 个 1 Hz 样本 6.112 GB）。

- 2x 的时钟均值比 1x **−24.0%**（1893→1439），去掉 PM window 最前 1.2 s 后 2x 为 1429 MHz；中位 −31.6%；功耗 −26.8%；当前限流占 44/46。`pwr_lim` 也在 2x 最高（46/46），但 penalty-clock 指出有判别力的是 `cur_lim`（off/1x 为 0，2x 0.90–1.0）。
- **时钟不是稳态一条直线**：2x 的 46 个 PM 窗样本里 30 个=1300，另有 6×1700/2×1650/2×1600/2×1750/2×1850/1×1950 的短时回升。**但这些 0.25 s 时钟样与同一时段的逐帧时间几乎不相关**：corr=0.009（帧时 vs 插值到帧时刻的 clock）；平移 ±2 s 扫，最大只有 0.171（+0.5 s）。把帧按最近 clock 样本分组：clock≤1400 组 n=359 mean 19.96、>1400 组 n=237 mean 20.06。**所以“限频”是 Penalty-clock 消融证明的状态级主因，但它不是通过“哪 0.25 s 低就哪几帧慢”的简单锁相体现的**（可能 1300↔1900 的切换比 0.25 s 采样更快／或 IGCL 读数是平滑值）。这条留给 penalty-clock 的消融结论（只关 NPU infer→1950MHz、17.69ms）来解释。
- CPU：**总占用几乎不变（65.7→63.8）**；2x 多出的工作量就是 xmx +30pt 的 CPU（11→41）与 re9 自己 −26pt（246→220）。dwm ~flat。没有 CPU 饱和（~64% 的 8 核）。**xmx neural 引擎 20.16%**（1x 为 0）是 2x 独有的最大新增 GPU-related 占用（另外 xmx 3D +2pt）。
- 内存：GPU shared usage 只 +27 MB（6.508→6.535 GB）——无 VRAM 压力/溢出迹象；`adapter_mem_ded` 本机恒 0 无读数。

## 5. xmx present 节拍、相位、自相关（c1_2x）

- PresentMon 2x 的 xmx 行 1164 条；re9 597 → **1.95 条/re9 帧**；按 `TimeInMs` 跨度 ≈ 97.6 条/s。xmx 日志 `输出 83.67 fps`（`[lowfps] 本窗 2×N`：82/86/84/88/85/79）比 PresentMon 的 present 条数低（PresentMon 把重发/叠加层 present 也计了）。
- xmx 的 `MsBetweenPresents`：mean 20.43，median **9.50**，p90 **49.66**，p99 83.57，max 112.75；直方图主峰 8.0–8.5ms（~223 条）、34ms 附近（~127 条）、50ms 附近（~75 条）以及 0–2 ms 的 “连发” ~10%。**它的 present 不是平滑的 2/帧节拍，而是突发+空档**。
- 每个 re9 帧间隔内的 xmx present 数：0:113，1:105，2:166，3:131，4:71，5:10；对应的 re9 平均帧时 18.38 / 19.00 / 20.04 / 21.23 / 21.45 / 21.50 ms —— corr(个数, 帧时)=0.522。**这是机械关系（帧越长，能落进去的 xmx present 越多）**，不能读成 xmx present 造成变慢。
- 相位：每个 re9 present 时刻，距上一次 xmx present 的时间与随后 re9 帧时的 raw corr = **0.369**；但控制前一帧时长后（cur ~ prev_ft + gap）系数只有 **0.077**（prev 系数 −0.177；prev 与 gap corr −0.377）→ 这是帧时自相关（2x ac1=−0.290）导致的共变，不是相位效应。区间内第一个 xmx present 的相位与帧时 corr=0.194。**没有证据说 re9 帧时跟 xmx present 相位锁定。**
- 1x 的 xmx：838 条（~70/s），每 re9 间隔 {0:80, 1:414, 2:200, 3:8}，xmx 内部中位 18.13 ms。1x 时 xmx 像“每源帧 1 次复制 present”为主，2x 变成 1.95 条/帧 + 突发。

## 6. 可靠性检查 / 注意

- **PDH 没有骗人，但 PDH 的 1Hz 也做不出分布**：1Hz 只能证明秒级均值平稳（旧 CV 0.9–1.4%）；它看不到 2x 在 1 s 内 16→24 ms 的宽分布、短长交替、秒级漂移。正是 PresentMon 才能给出 sd 加倍等结论。
- **均值/中位都是“真”的**（597 帧，SE(mean)≈2.13/√597=0.087 ms；1x 703 帧 SE≈0.033 ms；差 3.0 ms 极显著，≈32 SE）。**但“每帧 19.86ms”不准确**：单帧 15.0–25.3 ms，48% >20、10% >23；有 20.5% <18。重尾不存在（无 >25.3 的帧；19.8% 的帧 >22ms 是“宽尾”不是少数尖峰）。
- **off 基线有两个值**（17.076 与 16.710 ms），差 2.2%：c1_off 是与旧 off（15.5ms）不一致的那一个（其 re9 3D 98.1%、total 99.2%，已饱和）；不能拿它当唯一基线。c2_off 与旧 off 的 3D 公式 15.55 一致。最稳的是拿同轮相邻的 c1_1x 当基线：**+17.6%**。
- 本轮 1x 相对 c2_off 只有 +1.7%（3D-only +3.6%）；相对 c1_off 是 −0.4%。**旧 src-save 的 1x +6.3% 是否为真 1x 代价、还是 xmx 日志 src_fps 的低估/场景差，本轮无法单独定论**；但与 2x 的 +18~20% 相比，1x 的代价小得多且不稳定。
- 未取到 c2_1x/c2_2x 复本轮（fg 切走）。若要补：等 penalty-hunt 跑完后再排一轮 3 态 12s（我已在 02:35:13 释放锁并按约定让给 hunt）。
- c1_2x 的幅值 = 19.04s 适配（启动时可见退避/degrade，on 窗开始前 4 s settle 已稳定；`on` 窗 log 无 压力退避/`[re9-degrade]`/`[srcpause]` 行）。c1_1x on 窗 631 帧日志计数 < PM 703 帧（同 §3.3 的 stats 偏低，不是丢帧结论）。
- 本轮 02:24–02:35 期间系统还有其他 agent 的编译/采样活动（Get-Counter 的 top 里偶见 cc1plus 62% 等）；总 CPU 只 ~64% 未饱和，但 c1_off 的异常可能与此/场景有关。无其他 GPU 程序（除 xmx）。

## 7. 文件 / 复算

所有路径相对 `C:\Users\xiaozheng\Documents\deepseek-harness\default-workspace\tmp\penalty-timeline\`。

| 文件 | 内容 |
|---|---|
| `PENALTY_TIMELINE.md` | 本报告 |
| `raw\c1_off.csv`, `c1_1x.csv`, `c1_2x.csv`, `c2_off.csv`（+ `.meta.json`） | PresentMon 2.5.1 逐帧原始 CSV（含 re9 & xmx 两个应用）、起止墙钟/日志偏移 |
| `raw\sampler_run1.jsonl`（c1_off 的 1Hz PDH） | gpumon 同源 GPU engine 1Hz，`raw\sampler.jsonl` 是正式轮 |
| `cpu.jsonl` | Get-Counter 1Hz：cpu_total、re9/dwm/xmx/deepseek harness 的 % Processor Time + top8 |
| `clock.jsonl` | IGCL 0.25s：gpu_mhz/freq_*/throttleReasons/power_W/cur_lim/temp/volt 等 |
| `logs\c1_1x.log`, `logs\c1_2x.log` | xmx 日志切片（含适配段与 on 窗；on 窗 offsets = meta.log_size_on0/on1 − log_size0） |
| `progress.txt` | 取数时间线（失败的第一轮 + 正式轮 + 释放锁） |
| `live_summary.json` | `analyze_live.py` 的完整结果（逐 case + pooled states + sampler 摘要） |
| `key_numbers.json` | PM 窗对齐的 PDH/CPU/clock 关键值（本报告 §3.2/§4 的表） |
| `existing_pdh_stats.json`, `old_states.json` | 旧 src-save-live PDH 1Hz 复算结果（§3.1） |
| `analyze_existing.py`, `summarize_old.py` | 旧 src-save-live 复算 |
| `analyze_live.py` | 本轮 PresentMon+PDH pooled 报告（GMM、hist、per-state） |
| `phase_clock_analysis.py`, `clock_frame_align.py`, `xmx_relation.py` | 自相关/相位/时钟-帧相关分析 |
| `dist_facts.py`, `parse_logs_live.py`, `print_series.py`, `key_numbers.py` | 分位/直方图、日志解析、每秒序列、PM 窗对齐 |
| `run_capture.ps1`, `plan.json`, `plan2.json` | 本轮取数 runner（PS5.1 需 UTF-8 BOM，已修）；`sampler.py`, `cpu_sampler.ps1`, `clock_launch.py` |
| `sampler_test.jsonl`, `clock_test.jsonl`, `cpu_sampler.ps1` 等 | 冒烟测试/小工具 |

复算顺序：`py310\python\python.exe analyze_live.py` → `key_numbers.py` → `dist_facts.py` → `phase_clock_analysis.py` → `clock_frame_align.py` → `xmx_relation.py`。

## 8. 追加（02:51，收到 penalty-clock 更新；不改前文任何数字）

- penalty-clock 已按本报告口径修订 `PENALTY_CLOCK.md`：§2A 保留 PM MsGPUTime 17.00→20.00；§2C/§3 注明 `src_fps` 偏低、PDH ms 绝对值偏高（PM 真帧率 3D-only 16.11→18.49，+14.8%）；并加注 PM 窗对齐的 clock 1439/1893、thr=4 44/46。
- penalty-clock 新增 High performance 电源方案 2x 对照（02:50，installed exe，`XMX_LOWFPS_CAP=2`，12 s/格，同锁内先后切换）：High performance 2x 均/中位 **1493/1350 MHz**、6.51 W、cur_lim 0.983、thr=4 59/60、19.83 ms/源帧；恢复 Balanced 后 2x：**1474/1300 MHz**、6.57 W、cur_lim 0.95、thr=4 57/60、20.39 ms/源帧。→ 换 OS 电源方案不能把 2x 时钟拉回 1850–1900，也没消除 cur_lim；已恢复 Balanced scheme。数据见 `tmp\penalty-clock\clock_2x_highperf.jsonl`、`clock_2x_bal2.jsonl` 等。
- 与本报告的关系：与我的 1x 17.00 → 2x 20.00 ms（+17.6%）一致（High perf 2x 19.83–20.39 ms 仍在同水平）；2x 惩罚不依赖 OS 电源方案。
