# PENALTY_ABLATE — 2x 路径「每帧 +21%」的假 2x 消融定位

2026-12-21 02:21–02:48 · 子任务 `penalty-ablate` · RE9 前台（re9 pid 13004，Arc 140V，1920×1080@120，PDH 1Hz + IGCL 0.25s）
**只写**：`xmx-framegen-ablate\`（v11.11 源码副本 + 1 个文件小改 + 重编）、`tmp\penalty-ablate\`、`%LOCALAPPDATA%\xmx-ablate\` 运行副本。
**main / installed 未改**：`xmx-framegen\xmx_framegen.exe` = installed = `261E566D…B94C`（1,602,974 B）。

## 0. TL;DR

1. **触发 +21% 的那一环是「NPU RIFE flow 推理」那一步（`FlowInferBegin/End`，每对 ~5.5–5.7 ms）。**
   在 CAP=2 的 2x 里**只跳过这一推理调用**（`XMX_ABLATE=2`，其余 npuin / npuout / interp / 2 张 present / pacing 全部照旧）：
   re9 每帧 GPU 忙时 **21.10 → 17.51 ms（−17%）**，GPU 时钟中位 **1625 → 1950 MHz**，`gpuPowerLimited` 1.00 → 0.00，GPU power 6.64 → 9.68 W。
   **plan2 复测确认**：skip infer 17.15 / 17.50 ms；**反过来只留 infer 的 `ABLATE=13`（npuin+npuout 跳过、interp→cur）仍 21.23 / 20.89 ms @1500/1300 MHz → infer 单独就够**。
2. **其它 2x 环节都不是**（都在 infer 开着时单独删，仍罚）：
   - `ABLATE=8` interp 全屏 shader → 直接输出 cur（只留一次 texelFetch）: **21.19 ms @1300 MHz**（不降）
   - `ABLATE=32` 每对只 acquire/present 1 张（2x 计算、1x present）: **21.77 ms @1300 MHz**（不降）
   - `ABLATE=1` skip npuin: **20.73 ms @1300 MHz**；`ABLATE=4` skip npuout: **20.77 ms @1300 MHz**（不降）
   - 反过来，infer 关掉时：`ABLATE=15`（NPU 全关+interp→cur）**17.50 ms @1850**、`ABLATE=23`（NPU 全关+合成帧只画 1×1）**17.75 ms @1850**、`ABLATE=6`（skip infer+npuout）**17.93 ms @1950**。
3. **不是「GPU 总负载到阈值 → 频率/功耗」**：本轮的 2x 格总 3D 都 98.5–99.4%（**包括 infer 关、仍饱和的 4 格**），
   但 infer 关的 4 格时钟 1850–1950、re9 每帧 17.5–17.9 ms；infer 开的 6 格时钟 1300–1625、20.7–21.8 ms。
   → 不是 GPU 活多少，而是 **infer 的开关**决定时钟。
4. 机制数字（与 `penalty-clock` 的 IGCL 采样）：infer 开 → GPU 时钟中位均值 **1354 vs 1900 MHz（−29%；均值 1480 vs 1875 = −21%）**，
   re9 每帧 GPU 忙时 **+19%**（6 格均值 21.04 vs 4 格 17.67）；GPU power 反而更低（6.4–6.6 W vs 8.9–9.7 W）且 `gpuPowerLimited=1`。
   即 **NPU 推理把共享功耗预算吃掉 → GPU 降频 → re9 每帧变长**，不是「多做了 GPU 工作」。
   （时钟是 IGCL `gpuCurrentClockFrequency` 中位数；pwrLim 是 `gpuPowerLimited` 样本均值。）

## 1. 做法

### 1.1 假 2x 开关（`XMX_ABLATE`，仅副本；默认 0 = v11.11 原行为）

改 `xmx-framegen-ablate\src\vk_renderer.cpp`（**唯一改动文件**，diff 见 `tmp\penalty-ablate\ablate.diff`，147 行）：

| bit | env 值 | 删掉什么 | 走哪条路径 |
|---:|---:|---|---|
| 1 | 1 | 不录 npuin compute | `StartNpuPair` 里跳过 `RecordIfnetNpuIn` |
| 2 | 2 | 不跑 NPU 推理 | `FinishOneNpuPair` 里跳过 `FlowInferBegin/End`（out4 memset 0 → flow=0，interp 照旧走 use_flow=1） |
| 4 | 4 | 不录 npuout compute | 跳过 `RecordIfnetNpuOut` |
| 8 | 8 | 合成帧不采样 flow | `RecordPresentCommands`: 合成帧 `use_flow=0, t=1`（直接 texelFetch cur 的廉价全屏画） |
| 16 | 16 | 合成帧只画 1×1 像素 | 同上 but scissor 1×1（其余照旧，纯测 present） |
| 32 | 32 | 每对只 present 1 张 | acquire 1 张（不是 2 张），把 frames 张都画进这 1 张（合成→真实），只 present 它；`out_count` 改到 acquire/wait/signal/defer/present 全链 |

组合即各 case（例：15=1|2|4|8 = 不跑 NPU 且 interp→cur；23=1|2|4|16 = 只多 present + 1×1 画；13=1|4|8 = 只留 infer）。
假 2x 的合成帧内容无意义（只测 cost）；`ABLATE=0` 与 v11.11 完全同路（只是多几个 if）。
**exe 哈希**：`976556E5987C1BFF68B287755B29E5CAF81DF27DA22657525444A511835B1C70`（1,604,174 B，未改 main 的 261E566D…B94C）。
源码 `vk_renderer.cpp`：main `B7C88653…CC22` → ablate `4C4591A1…9847`。构建 `xmx-framegen-ablate\build-mingw.ps1`（增量 14.4s，1 个 cpp）。

### 1.2 测量（沿用 `tmp\src-save-live\` 的同一套）

- 运行副本 `%LOCALAPPDATA%\xmx-ablate\`（从 installed 全量拷，config 同 savesrc：`fg=1 mult=2 ifnet=1 npu=1 capture=wgc lag=1 auto=1 window=StellarBlade`）。
- `tmp\penalty-ablate\run_matrix.ps1`（savesrc 版改 `$app` + 就绪判据）：
  持 `tmp\gpu-bench.lock` → 杀光 xmx_framegen → 每格新起 xmx + 进程级 env → 等 RE9 前台 →
  等「连续 2 个 `[lowfps]` 窗：输出≥70 fps 且 退避=0」→ settle 4 s → **on 窗 14 s** → 杀本格 xmx → post 3 s。
  （本轮 v11.11 的 startup-fast 让 depth 线常不出现，故去掉「必须见过 depth 1→3」；就绪判据改成上面的连续好窗。）
- 计数器：`gpumon.py`（PDH `\GPU Engine(*)\Utilization Percentage`，1 Hz，按 pid×engine 聚合；re9=13004、dwm=1772、xmx=本格 pid）。
  **direct pt = xmx3D + (DWM3D − 0.45)**（0.45 = SRC_SAVE 两次 xmx-off 的 DWM 基线；本轮没有 off 格）。
- 时钟：`tmp\penalty-clock\clock_sampler.py`（IGCL，0.25 s；`gpu_mhz`=`gpuCurrentClockFrequency`，`power_W`、`pwr_lim`、`freq_throttle`），
  整轮同一进程采样，按每格 `meta.t_on0/t_on1` 切。`tmp\penalty-ablate\clock.jsonl`。
- **源 fps**：`[main] 渲染 X fps` 是**渲染对/s**（每对吃 1 张源帧）。`[lowfps] … drop N` 是 2 s 窗内 WGC drain 丢掉的真源帧。
  **到达源 fps = 渲染对/s + drop/2**（`src`=7 个 2 s 窗均值）。`re9 ms/帧 = re9 3D% × 10 / 到达源 fps`。
  （为什么不直接用 `[main] 源窗口 … fps`：那是 α=0.2 的瞬时 EMA 快照，本轮 m8 读 38.9 而实际 43.0 对/s，7 点均值被 lag 拉偏 → 用到达速率。）
- 每格 fg 检查：所有格 PDH 窗 `fg_on=1.00`、`fg0=fg1=re9`。

## 2. 结果（plan1，11 格，2026-12-21 02:25–02:32）

| label | 开关 | 到达源 fps | 渲染对/s | out fps | 倍率 | re9 3D% | xmx 3D% | DWM% | direct pt | re9 ms/帧 | 时钟中位 MHz | 时钟均值 | GPU W | pwrLim |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| pa_1x_force_a | 1x FORCE | (50.9对/s) | 50.9 | 51.0 | 1.00 | 94.7 | 1.17 | 2.68 | 3.39 | **18.60**† | 1800 | 1849 | 8.87 | 0.65 |
| pa_2x_cap2_a | CAP=2 ctrl | 43.9 | 42.9 | 85.7 | 2.00 | 92.5 | 3.30 | 2.45 | 5.31 | **21.10** | 1625 | 1543 | 6.64 | 1.00 |
| pa_2x_m8_a | ABLATE=8 interp→cur | 43.9 | 43.0 | 86.0 | 2.00 | 93.1 | 2.75 | 2.50 | 4.80 | **21.19** | 1300 | 1456 | 6.44 | 1.00 |
| pa_2x_m15_a | ABLATE=15 NPU全关+cur | 54.8 | 40.8 | 81.5 | 2.00 | 95.8 | 0.96 | 1.87 | 2.37 | **17.50** | 1850 | 1842 | 8.87 | 0.94 |
| pa_2x_m23_a | ABLATE=23 NPU全关+1×1 | 53.9 | 45.0 | 90.2 | 2.00 | 95.7 | 0.81 | 2.21 | 2.57 | **17.75** | 1850 | 1850 | 8.90 | 0.78 |
| pa_2x_m32_a | ABLATE=32 单 present | 42.5 | 42.5 | 85.2 | 2.00 | 92.5 | 3.40 | 2.38 | 5.33 | **21.77** | 1300 | 1469 | 6.36 | 0.98 |
| pa_2x_m2_a | ABLATE=2 skip infer | 53.0 | 44.6 | 89.0 | 2.00 | 92.8 | 2.65 | 2.24 | 4.44 | **17.51** | 1950 | 1950 | 9.68 | 0.00 |
| pa_2x_m1_a | ABLATE=1 skip npuin | 44.8 | 43.8 | 87.9 | 2.00 | 93.0 | 2.77 | 2.62 | 4.94 | **20.73** | 1300 | 1459 | 6.42 | 0.94 |
| pa_2x_m4_a | ABLATE=4 skip npuout | 44.5 | 43.5 | 87.0 | 2.00 | 92.5 | 3.22 | 2.58 | 5.36 | **20.77** | 1300 | 1475 | 6.53 | 1.00 |
| pa_2x_m6_a | ABLATE=6 skip infer+npuout | 51.5 | 47.6 | 95.1 | 2.00 | 92.3 | 3.31 | 2.63 | 5.49 | **17.93** | 1950 | 1859 | 9.06 | 0.36 |
| pa_2x_cap2_b | CAP=2 ctrl | 44.7 | 42.9 | 86.0 | 2.00 | 92.4 | 3.36 | 2.60 | 5.52 | **20.67** | 1300 | 1481 | 6.51 | 0.91 |

† 1x 强制没有 `[lowfps]` 行 → 无 drop 数据，用 渲染对/s 50.9 算：94.66×10/50.9 = 18.60 ms。
**分组**：infer 开（cap2×2、m8、m32、m1、m4，n=6）re9 每帧 **21.04 ms（20.67–21.77）**，时钟中位均值 1354 MHz（1300–1625），W 6.48；
infer 关（m2、m6、m15、m23，n=4）**17.67 ms（17.50–17.93）**，时钟中位均值 1900 MHz（1850–1950），W 9.13。
→ **infer 开/关 = 21.04 / 17.67 = +19.1%**；2x 对照（20.89）对 1x 强制（18.60）= +12.3%。
（本轮 1x 绝对数比 SRC_SAVE 的 16.48 慢：见 §5 局限。）

时钟分布（每格 0.25 s 样本）：infer 开 6 格的 **<1600 MHz 占比 48–63%**（p50 1300–1625），infer 关 4 格 **0–9%**（p50 1850–1950；m6 有 9% 过渡样本），1x 0%（p50 1800）。
即开/关不是均值小差，是整段落在低 clock 档。
注：m32 单 present 时 `[main] 输出 2x (85 fps)` 仍是按 frames 名义统计；`[pace] … n=86`（每 2 s）= 对数 = 实际 present 数（对照 2x 是 ~170）。

### 2.1 逐条读法

- **interp 全屏 shader**：m8 把它换成 `use_flow=0` 直出 cur（xmx 3D 3.30→2.75，direct 5.31→4.80），re9 仍 21.19 / 1300 MHz。→ 不是 interp。
  m15（同时把 NPU 全关）才 17.50 / 1850 → 不是 interp 省下的那 0.5 pt「时间片」。
- **present / DWM**：m32 只 present 1 张（实际 present 数=对数 42.5/s；表的 out 85.2 是名义 frames 统计），
  re9 21.77 / 1300；m23 相反（2 张 present、合成帧只画 1×1）17.75 / 1850。→ 不是 present/DWM 合成。
- **npuin / npuout**：m1（skip npuin）20.73 / 1300、m4（skip npuout）20.77 / 1300 → 都不降；m2（只 skip infer）17.51 / 1950；m6（skip infer+npuout）17.93 / 1950。
- **总 GPU 负载**：11 格里除 1x 的 99.28% 外，所有 2x 格 total 3D 都 98.5–99.4% 饱和（infer 关也一样）。
  同样是「99% 饱和」，infer 关 → 1850–1950 MHz / 17.5–17.9 ms；infer 开 → 1300–1625 / 20.7–21.8。→ 不是「GPU 总负载到阈值」。
- **时钟 ↔ re9 ms**：infer 开组时钟均值 1480 → 21.04；infer 关组 1875 → 17.67；1x 1849 → 18.60。
  时钟 −21% ↔ 每帧 +19%。`voltage/clock/power` 的因果由 `penalty-clock` 的 IGCL 数据补。

## 3. 复测（plan2，02:42:57–02:46:10，同样 14 s/格，等 penalty-hunt 的空档后拿到锁）

顺序交错：`cap2 → m2 → 13 → m2 → cap2 → 13`。

| label | 开关 | 到达源 fps | 渲染对/s | out fps | 倍率 | re9 3D% | xmx 3D% | DWM% | direct pt | re9 ms/帧 | 时钟中位 MHz | 时钟均值 | GPU W | pwrLim |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| pa_2x_cap2_c | CAP=2 ctrl | 43.9 | 43.1 | 86.0 | 2.00 | 91.9 | 3.46 | 2.51 | 5.52 | **20.94** | 1375 | 1506 | 6.76 | 0.98 |
| pa_2x_m2_b | ABLATE=2 skip infer | 54.8 | 38.8 | 77.6 | 2.00 | 94.0 | 1.98 | 2.02 | 3.55 | **17.15** | 1850 | 1863 | 9.07 | 0.91 |
| pa_2x_inferonly_a | ABLATE=13 只留 infer | 44.3 | 43.6 | 87.4 | 2.00 | 94.0 | 1.77 | 2.55 | 3.88 | **21.23** | 1500 | 1531 | 6.67 | 1.00 |
| pa_2x_m2_c | ABLATE=2 skip infer | 53.6 | 44.6 | 89.2 | 2.00 | 93.8 | 2.62 | 2.30 | 4.47 | **17.50** | 1950 | 1918 | 9.39 | 0.48 |
| pa_2x_cap2_d | CAP=2 ctrl | 44.7 | 43.0 | 85.8 | 2.00 | 91.9 | 3.63 | 2.64 | 5.82 | **20.56** | 1300 | 1471 | 6.68 | 0.96 |
| pa_2x_inferonly_b | ABLATE=13 只留 infer | 44.9 | 44.0 | 88.0 | 2.00 | 93.9 | 1.88 | 2.66 | 4.09 | **20.89** | 1300 | 1494 | 6.40 | 0.94 |

- CAP=2 对照复测 20.94 / 20.56（plan1 21.10 / 20.67）→ 稳定；skip infer 17.15 / 17.50（plan1 17.51）→ 稳定，−17%。
- **关键：`ABLATE=13`（1|4|8 = 跳过 npuin + 跳过 npuout + interp→cur，只留 NPU 推理、interp 用廉价 cur 直出）：
  21.23 / 20.89 ms，时钟 1500 / 1300，xmx 3D 只有 1.77–1.88%。**
  → **infer 单独就足以复现完整惩罚**（此时 GPU 上几乎没有 2x 的活：无 npuin、无 npuout、无 flow warp）。
- 全部 16 格（plan1+2）：**infer 开 n=10 → 20.99 ms（20.56–21.77），时钟中位均值 1360 MHz；infer 关 n=6 → 17.56 ms（17.15–17.93），1900 MHz → +19.5%**。
  （infer 开组 = 4×cap2、m8、m32、m1、m4、2×inferonly；infer 关组 = 2×m2 加 plan1 的 m2/m6/m15/m23。）

## 4. 归因结论（给 lead）

> **是 NPU 推理（RIFE flow NPU，`FlowInferBegin/End`）这一步让 re9 每帧 +19~21%。**
> plan1 的 11 格 + plan2 的 6 格复测（含「只留 infer」的 13）：infer 开 n=10 均值 20.99 ms @1360 MHz，infer 关 n=6 均值 17.56 ms @1900 MHz。
> 不是 interp shader，不是 present/多 DWM，不是 npuin/npuout 的 GPU compute，也不是「GPU 总负载到阈值」。
> 触发后观测到 GPU 时钟 1300–1625 MHz（infer 关 1850–1950；1x 1800）、`gpuPowerLimited=1`、GPU power 6.4–6.6 W（关 8.9–9.7 W）
> → **是功耗/频率路径**：NPU 推理吃共享功耗预算 → GPU 降频 → re9 每帧 GPU 忙时变长 ~19%。
> （下一步若省 GPU：让 infer 少跑/降频次/降网格（`XMX_RIFE_GRID` 小档）/NPU 功耗让路；纯删 GPU 的 interp/present 无效。）

## 5. 局限

- plan1 每格 1 次、14 s（7 个 2 s 窗 / 13–14 个 PDH 样本）；plan2 对 CAP=2（共 4 次）、skip-infer（共 3 次）、infer-only（2 次）交错复测 → 全部复现（§3）。
  其余 7 个消融格仍 n=1；顺序非随机。
- 本轮 1x 强制只有 50.9 对/s、18.60 ms（SRC_SAVE 时 57.2 / 16.48）→ 机器本轮整体状态/时钟与上轮不同；
  所有对比只在本轮内（同 lock、同晚、同已测 11 格内）成立，绝对数不可与上轮直接混用。
- `direct pt` 的 DWM 基线用 SRC_SAVE 的 0.45（本轮没测 off → 未重测基线）。
- 假 2x 只测 cost：`ABLATE=8` 的合成帧=当前帧、`15/23` 画面是废的、`2` 的 flow=0 是错帧；**不宜当质量/正确性使用**。
- `ABLATE=2` 删的是整个 `FlowInferBegin/End` 调用（含输入 memcpy、start_async、wait、output copy），
  即「推理调用」而非单 NPU 硬件计数；`ABLATE=13`（只留这个调用）也复现 → 能说「推理这一步」，
  但单凭消融不能区分「NPU 硬件功耗」vs「这段 CPU 等待改变了节奏」。时钟数据（infer 开→低）与 penalty-clock 的 IGCL 功耗采样指向功耗/频率路径。
- `pwrLim` 均值的判别不如时钟干净（infer 关的 m15=0.94、m23=0.78 仍高时钟）；以时钟中位/均值为准。
- 没有采 NPU 能耗/温度；未改 main / installed。

## 6. 文件 / 复现

| 文件 | 内容 |
|---|---|
| `xmx-framegen-ablate\src\vk_renderer.cpp` | 唯一改的源（`XMX_ABLATE` 位掩码；147 行 diff） |
| `xmx-framegen-ablate\xmx_framegen.exe` | 1,604,174 B，sha256 976556E5…1C70（build log `tmp\penalty-ablate-build1.log`） |
| `tmp\penalty-ablate\ablate.diff` | main → ablate 的 unified diff |
| `tmp\penalty-ablate\plan1.json` / `plan2.json` | 格表（label/env/dur） |
| `tmp\penalty-ablate\raw\*.meta.json`, `logs\*.log`, `clock.jsonl` | 每格 t_on0/t_on1、xmx pid、fg；xmx 日志切片；IGCL 0.25s |
| `tmp\penalty-ablate\summary.json` / `derived.json` / `table1.md` / `table_all.md` / `derived_table.md` / `hashes.txt` | analyze.py / summarize2.py / gen_table.py 输出；哈希 |
| `tmp\penalty-ablate\{analyze.py,summarize2.py,summary.py,gen_table.py,run_matrix.ps1,gpumon.py}` | 测量与分析脚本 |
| `%LOCALAPPDATA%\xmx-ablate\` | 运行副本（exe=ablate 版，config fg=1）；没改 installed `%LOCALAPPDATA%\xmx-framegen\` |

复现一格（持锁、RE9 前台）：

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File tmp\penalty-ablate\run_matrix.ps1 -Plan plan1.json -FgWaitSec 120 -KeepInstalled
py310\python\python.exe -X utf8 tmp\penalty-ablate\analyze.py
py310\python\python.exe -X utf8 tmp\penalty-ablate\summarize2.py
py310\python\python.exe -X utf8 tmp\penalty-ablate\gen_table.py
```
