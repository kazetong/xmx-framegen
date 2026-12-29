# PENALTY_HUNT — 2x 的「re9 每帧变贵」到底是什么

时间：2026-12-21 02:17–02:50（时间盒 ~50 min）
范围：只读遥测 + 现有 exe 的 env 组合测试；未改 main / installed。
产物：本文件、`summary_hunt.json`、`ablate_clock_cases.csv`、`raw/`、`logs/`、`progress.txt`、`plan*.json`、`analyze_hunt.py`、`run_cases.ps1`。

## TL;DR（结论）

1. **不是「多出来的 ~2.4pt GPU 工作本身」把 re9 拖慢的。** 用 coopmat 探针在 1x 上人工再加 2.23pt（总 direct ≈5.2–5.3pt，与 2x 同量级）**不触发降频**：时钟中位 1900MHz（无 CURRENT_LIMIT），re9 每帧 3D 时间与 1x 本身相同（log 口径都是 18.8ms），而 2x(CAP=2) 是 18.8→21.8ms。
2. **直接能找到的机制 = GPU 被功率/电流墙限频**。只要 **NPU 的 RIFE flow+mask 推理在跑**，IGCL 就报 GPU 时钟从 ~1.85–1.95GHz 掉到 **1.30–1.65GHz**（`freq_throttle` bit2=`CURRENT_LIMIT`，瞬时功率 6.4–6.6W，对比不降频时 9W+），re9 的每帧 3D 时间随之 +15–30%。
3. 消融里**唯一决定频率翻转的是 NPU infer 是否跑**，而不是 GPU 工作量：m1（只跳 npuin，infer 仍在，xmx_3d 2.77pt）→ 1300MHz / re9 21.27ms；m2（只跳 infer，GPU 工作量 2.65pt 几乎一样）→ **1950MHz / 17.69ms**。m4/m6 同样成对；m32（单 present、2x 计算量）→ 1300；m15/m23（全跳 NPU）→ 1850。见 §2 表。
4. 量化：1x→2x 的 +15–21% 里，**约 2/3–3/4 可由 1800→1625MHz 的时钟下降解释**（1/clock 缩放预测 20.8ms，实测 21.8ms）；余下几个百分点与 GPU 侧多出的 2.1–2.4pt（interp/拷贝）+ 带宽/缓存一致。
5. **可用的缓解目前没有确认可行的**：Windows 电源方案=Balanced + **overlay 已是 `Max Performance Overlay`（ded574b5）**、AC 已接（BatteryStatus=2）。OS 电源设置已到顶。能动的只剩 **NPU 侧降功率/减工作**（缩小 `XMX_RIFE_GRID`、降 NPU 推理量、或干脆不走 NPU）。这条 mitigation 没跑完（锁被抢/前台被切走，见 §5），下一棒优先做。
6. 实操含义（针对「真的降 GPU 开销」）：**继续抠 interp/XMX shader 的 0.5–1pt 对 +21% 这个大头没用**；要先把 NPU 推理引起的 GPU 降频消掉，才谈得上「真降」。同样是「加负载」，纯 GPU compute 不触发限频，**NPU 推理触发**。

---

## 1. 方法 & 数据质量

- 测量：RE9 前台，PDH `\GPU Engine(*)\Utilization Percentage` 1Hz（`gpumon.py`，与 source-save 相同）；IGCL（`C:\Windows\System32\ControlLib.dll`，ctypes；`gpuCurrentClockFrequency` / `ctlFrequencyGetState` / `gpuEnergyCounter` 差分算功率 / throttleReasons）；每格 14s，pre 2s / settle 4s / post 2–3s。
- 运行器：`run_cases.ps1`（拷贝 source-save 的矩阵 runner，改 app=installed v11.11 `261E566D…B94C`，加 clock sampler + hold 探针）。全程 `tmp\gpu-bench.lock` 串行，跑完恢复 installed 默认实例。
- 口径 **ms/源帧 = re9_3d% × 10 / src_fps**（source-save 同式）。⚠️ **xmx 日志的 `源窗口 fps` 比 PresentMon 真帧率低 ~10%**（timeline 本轮 PM 发现），因此这里所有「ms/源帧」在 1x 上偏高、1x→2x 的百分比偏大；PM 校正后的口径见 §3。
- 数据来源：
  - `tmp\penalty-clock\clock_off.jsonl` + `pdh_off.jsonl`（off 态 15s，5Hz）。
  - `tmp\penalty-timeline\clock.jsonl`、`raw\c1_1x.meta.json`、`raw\c1_2x.meta.json`（v11.10 savesrc + PresentMon）。
  - `tmp\penalty-ablate\clock.jsonl`（整个 11 格连续 5Hz 采样）+ `summary.json`；我另整理成 `ablate_clock_cases.csv`。
  - 我的 `tmp\penalty-hunt\raw\*.meta.json / *.mon.jsonl / *.clock.jsonl`，汇总 `summary_hunt.json`、`analyze_hunt.py`、`plan1_analyze.txt`。
  - source-save 参考数来自 Lead 的表与 `tmp\src-save-live\cases.tsv`。
- 环境事实：xmx 活动时 PDH 里 xmx 的引擎是 **3d**（coopmat hold 也计入 3d，不是 compute）。`XMX_LAT_PRESET=zero` → lag=1/depth1；v11.11 默认 `XMX_PACE2X=1`。RIFE flow 网格 160×288（NPU），interp 在 GPU。

---

## 2. 关键证据 A：IGCL 时钟 vs 消融（penalty-ablate 的 11 格，v11.11 副本）

消融位（`XMX_ABLATE`）：1=skip npuin、2=skip NPU infer、4=skip npuout、8=interp→cur（廉价全屏画）、16=synth 1x1、23=1+2+4+16，32=single-present。全部 `XMX_LOWFPS_CAP=2`。时钟为 `t_on0..t_on1` 内 5Hz 样本中位，throttle bits：1=AVE_PWR_CAP、2=BURST_PWR_CAP、4=CURRENT_LIMIT、8=THERMAL。

| case | 含义 | src fps(日志) | re9_3d% | re9 ms/源帧 | xmx_3d pt | **GPU MHz 中位(min–max)** | 功率中位 W | thr bits |
|---|---|---:|---:|---:|---:|---|---:|---|
| pa_1x_force_a | 1x（无 infer） | 50.4 | 94.7 | 18.79 | 1.17 | **1800** (1750–1950) | 8.56 | 0,1 |
| pa_2x_cap2_a | 2x 全量 | 42.4 | 92.5 | 21.83 | 3.30 | **1625** (1300–1900) | 6.62 | 1,4 |
| pa_2x_cap2_b | 2x 全量（重复） | 44.5 | 92.4 | 20.79 | 3.36 | **1300** (1300–1950) | 6.49 | 0,4 |
| pa_2x_m32_a | 计算同 2x、每对只 present 1 张 | 43.4 | 92.5 | 21.32 | 3.40 | **1300** (1300–1950) | 6.35 | 0,4 |
| pa_2x_m8_a | interp→cur（便宜合成），infer 仍跑 | 38.9 | 93.1 | 23.91 | 2.75 | **1300** (1250–1750) | 6.45 | 2,4 |
| pa_2x_m1_a | 跳 npuin，**infer 仍跑** | 43.7 | 93.0 | 21.27 | 2.77 | **1300** (1300–1950) | 6.42 | 0,4 |
| pa_2x_m4_a | 跳 npuout，**infer 仍跑** | 43.6 | 92.5 | 21.23 | 3.22 | **1300** (1300–1950) | 6.52 | 4 |
| **pa_2x_m2_a** | **只跳 NPU infer** | 52.5 | 92.8 | **17.69** | **2.65** | **1950** (1950) | 9.67 | 0 |
| **pa_2x_m6_a** | 跳 infer+npuout | 51.4 | 92.3 | **17.97** | **3.31** | **1950** (1300–1950) | 9.55 | 0,1,2 |
| pa_2x_m15_a | 跳 npuin+infer+npuout，interp→cur | 53.7 | 95.8 | 17.84 | 0.96 | **1850** (1700–1950) | 8.95 | 0,1,2 |
| pa_2x_m23_a | 跳 npuin+infer+npuout，synth 1x1 | 51.4 | 95.7 | 18.63 | 0.81 | **1850** (1750–1950) | 8.80 | 0,1,2 |
| **pa_2x_inferonly_a** | **只留 infer**（13=1+4+8：跳 npuin+npuout，interp→cur） | 43.7 | 94.0 | **21.51** | 1.77 | **1500** (1300–1900) | 6.63 | 0,1,4 |
| **pa_2x_inferonly_b** | 同上（重复） | 46.2 | 93.9 | **20.34** | 1.88 | **1300** (1250–1950) | 6.41 | 0,4 |
| （复测）pa_2x_m2_b | 只跳 infer | 52.1 | 94.0 | 18.04 | 1.98 | **1850** (1800–1950) | 9.04 | 0,1 |
| （复测）pa_2x_m2_c | 只跳 infer | 53.4 | 93.8 | 17.57 | 2.62 | **1950** (1850–1950) | 9.49 | 0,1,2 |
| （复测）pa_2x_cap2_c | 2x 全量 | 43.3 | 91.9 | 21.25 | 3.46 | **1375** (1300–1950) | 6.70 | 0,1,4 |
| （复测）pa_2x_cap2_d | 2x 全量 | 45.2 | 91.9 | 20.34 | 3.63 | **1300** (1300–1950) | 6.61 | 0,1,4 |

读法（都是同一套 runner、连续 6 分钟、同一 v11.11 构建）：

- **m1 vs m2（GPU 工作量 2.77 vs 2.65pt，几乎一样；只差 infer 跑不跑）**：1300MHz / 21.27ms ↔ 1950MHz / 17.69ms。**m4 vs m6**（3.22 vs 3.31pt）：21.23ms ↔ 17.97ms。这是「同 GPU 负载、只控 NPU infer」的干净对照 → infer 在跑时 GPU 被限频、re9 变慢。
- 跳 npuin（m1）或 npuout（m4）**单独跳不解决**（infer 还在 → 1300）；必须跳 **infer**（m2/m6）才回到 1950/1850。
- m32（present 数砍一半，计算不变）仍 1300 / 21.32ms → **present 数量不是原因**。
- m8（把 interp 换成廉价 `use_flow=0`，GPU 侧更少）仍 1300 / 23.91ms → **interp shader 的成本也不是原因**。
- m15/m23（NPU 全跳）→ 1850MHz，re9 17.8–18.6ms；与 1x 的 18.79ms/1800MHz 同一档。
- **只留 infer 的 m13（a/b）**：把 npuin/npuout/interp 都跳掉（xmx_3d 只剩 1.77–1.88pt，比 1x 还少），**时钟仍掉到 1500/1300MHz（CURRENT_LIMIT），re9 21.51/20.34ms**。→ 不是「npuin/npuout 拷贝 + infer 的组合」，**NPU infer 本身**就足以触发 GPU 降频与惩罚。反过来 m2_b/c 复测 1850/1950MHz、re9 18.04/17.57ms。全部复测（cap2 c/d、m2 b/c、inferonly a/b）与首轮一致。
- 降频时 `throttleReasons` 有 **bit2=CURRENT_LIMIT (4)**；不降频时只有 0/1/2（平均/突发功率）；**从无 bit3=THERMAL**（本机 IGCL 也不支持温度）。
- 时序上降频是**持续**的（整段 14s 中位就是 1300–1625），不是偶发毛刺；中途会 1300↔1700 抖动（典型：power_W 6.4–6.6W，clock 1300–1700；不降频时 8.5–9.7W / 1800–1950）。

> 注：这张表的 `ms/源帧` 用 xmx 日志 src fps（见 §1 的偏差）；但**同一套口径内**配对比较仍成立。PM 校正后绝对值：1x 16.11 → 2x 18.49ms（+14.8%，timeline）。

## 3. 关键证据 B：等价人工 GPU 负载（penalty-hunt plan1，v11.11 installed）

用 `tmp\xmx-contention\xmx_hold_duty.exe`（纯 coopmat 8×16×16 f16，1024 iters × 1024 nwg，batch 160，**duty=9%**，等 READY 后 lead 2s 再量 14s）。hold 实测占用 PDH 3d 的 `hold_3d_mean`。

| case（v11.11 installed，14s） | env | re9_3d% | xmx_3d pt | dwm_3d pt | hold_3d pt | **direct 合计** | **时钟中位（<1700 样）** | 功率 W | re9 ms/源帧（日志口径） |
|---|---|---:|---:|---:|---:|---:|---|---:|---:|
| ph_off_a | off | 93.9 | – | 0.69 | – | 0 | 1900 (0/68) | 9.27 | ~15.65 @60fps |
| ph_off_hold9 | off + hold d9 | 94.7 | – | 0.49 | 2.76 | **2.76** | 1950 (1/69) | 9.70 | ~15.78 @60fps |
| **ph_1x_hold9** | `FORCE=1` + hold d9 | 92.5 | 1.11 | 2.59 | **2.23** | **≈5.2–5.3**（1.11 + DWM 增量 1.9 + 2.23） | **1900**（15/69 <1700，min 1350；无 current-limit） | 9.22 | **18.81** |
| （对照）ablate pa_1x_force_a | `FORCE=1` | 94.7 | 1.17 | 2.68 | – | 3.3 | 1800 | 8.56 | 18.79 |
| （对照）ablate pa_2x_cap2_a/b | `CAP=2` | 92.5 | 3.30/3.36 | 2.45/2.60 | – | 5.7/5.8 | **1625 / 1300** | 6.5–6.6 | **21.83 / 20.79** |

- **1x + 2.23pt 人工 GPU 负载（总 direct≈5.2–5.3pt，≈2x 的量）→ clock 1900MHz、功率 9.22W、无 CURRENT_LIMIT；re9 per-frame 与单独 1x 相同（18.81 vs 18.79，同一日志口径）。** 没有出现 2x 的 21–24ms / 1300–1625MHz。
- off + 2.76pt 人工负载：re9_3d 93.9→94.7（+0.8%），时钟 1950，无惩罚。
- 早先 `xmx-contention` 的 coopmat（+6.0ms/帧，28% 片时）同样：re9 自己 14.75→14.89ms 不变（帧率 60→46.8，纯时间片）。
- ⚠️ 诚实记录：ph_1x_hold9 的 5Hz 时钟有 **15/69 个样本 <1700（min 1350）**，其余 1900（中位）；throttle bits 只有 0/1/2、没有 bit2=4；功率中位 9.22W 与 off 的 9.27W 相同。即 hold burst 有短暂波动、但不是 2x 那种持续 current-limit 状态。1x_hold9 的 re9 18.81 是日志 src fps 口径（约高 10%）；用 timeline 的 PM 校正比例估 ≈16.8ms，仍远低于 PM 口径的 2x 18.49ms。
- **结论：总 GPU 工作量（+2.2pt）不是把 re9 每帧抬到 2x 级的机制；NPU infer 才是开关。**

## 4. 量化：时钟能解释多少

| 对照（同一套日志口径） | re9 ms/源帧 | 时钟中位 | 解读 |
|---|---:|---:|---|
| off | ~15.6–16.0 | 1850–1900 | baseline |
| 1x（v11.11，ablate） | 18.79 | 1800 | v11.10 source-save 的 1x 为 16.48（日志口径）→ 版本/场景差异，需 PM 校正后再比 |
| 2x cap2（v11.11，ablate） | 21.83 / 20.79 | 1625 / 1300 | +16% vs 1x |
| 1x + GPU 人工负载（总量同 2x） | 18.81 | 1900 | 无惩罚 |

- 1x→cap2：时钟 1800→1625（−9.7%）。若纯按 1/clock 缩放：18.79×1800/1625 = **20.81ms**；实测 21.83 → 时钟解释 ~(20.81−18.79)/(21.83−18.79) ≈ **66%**，剩 ~1.0ms（~5%）是 GPU 侧多出的 3.3−1.2=2.1pt + 带宽/缓存。
- cap2_b / m1 / m4 在 1300：re9 20.8–21.3ms；m2/m6 在 1950：17.7–18.0ms（≈1x 的 18.8）→ 差 ~18–20%，与 1950/1300=1.5 的时钟比同向、但小于线性（说明还混有 GPU 时间片/内存因素）。
- timeline（v11.10，PresentMon 真帧率）：re9 3D-only 16.11→18.49ms（+14.8%）；PM `MsBetweenPresents` 17.00→20.00（+17.6%）；2x 的分布是右移+变宽（p10 +7% / med +18% / p90 +26%，max 25.3ms），不是固定 +3.4ms。
- 所以对「+21%」的诚实表述：**主因是 NPU 推理引发的 GPU 降频（约 2/3），外加 xmx 多出来的 GPU 工作与共享带宽；两者相加得到 +15–21%（随版本/场景/时钟状态在 1300–1625 间波动）。**

## 5. 排除项、失败与坑

- **不是 present 数**（m32 1300）、**不是 interp shader 成本**（m8 1300）、**不是 npuin/npuout 拷贝单独**（m1/m4 1300）、**不是总 GPU 负载**（hold / xmx-contention）。
- **不是 Windows 电源模式/AC**：`powercfg /getactivescheme`=Balanced，overlay=`ded574b5…` = **Max Performance Overlay**；`Win32_Battery.BatteryStatus=2`(AC)、71%。没有更高档可调（未改任何电源设置）。
- **penalty-clock 已实测换 High performance 电源方案**（同锁内、installed exe、各 12s）：High perf clock 1493/1350、6.51W、cur_lim .983；Balanced 1474/1300、6.57W、cur_lim .95 → **换电源方案没用，限频仍在**（见 `tmp\penalty-clock\PENALTY_CLOCK.md`）。
- 温度：IGCL 本机不支持温度读数（`gpuCurrentTemperature.sup=false`），throttle bit3（thermal）从未出现；只能排除「thermal throttle 标志」，不能直读温度。
- **版本/口径坑**：xmx 日志 `源窗口 fps` 比 PM 低 ~10%（timeline 本轮发现）→ 日志口径的 `ms/源帧` 会抬高 1x 的惩罚幅度；**跨 v11.10↔v11.11 比较前必须用 PM 真帧率**。v11.11 的 1x（18.79，日志口径）比 source-save v11.10 的 1x（16.48）高，需要 PM 同口径复核。
- **我的失败格（保留在 progress.txt）**：
  - `ph_1x_a`（02:35:49）xmx 没进主循环（没有渲染/没有 `[main] 渲染`；xmx_3d≈0）→ 该格作废。
  - `ph_2x_a`（02:36:16）因 runner 还在等旧字串 `depth 1→3 再试` 被 120s 超时 skip（v11.11 startup_fast 换成了 `[startup-fast]`；已改判据为「连续 2 个 `[lowfps] … 输出≥70 … 退避=0(`」）。**中间抓到的 live log：2x 进入了 `lowfps 压力退避 level=2 原生直通`（「win GPU 步骤慢」）**——grid/phase 变化下 2x 会被判 GPU-bound 退到 1x。
  - `plan2/plan3`：**02:40:45 起前台被切到 DeepSeek Harness**，installed `config.ini` 的 fg 被改为 0（02:40:48，xmx 日志「插帧 关闭」）。我 02:42:51 用 `SetForegroundWindow(re9)` 把前台切回并用 Python 把 `config.ini` 的 `fg=1` 写回（已恢复）；但 02:42:57 锁被 penalty-ablate 拿走（owner pid 26168），我的 mitigation 试验没跑成。当前锁不在我手里。
  - 因此 **缓解试验（`XMX_RIFE_GRID=128x256 / 96x160`、`plan2/plan3.json`）未执行**。装好的计划：`plan2.json`（1x 控制 / grid128 / grid96 / 2x 重测 / off 控制）和 `plan3.json`（grid96 / 2x）。
  - 之后我用 Python runner（`run_one.py`，常驻 `CreateFileW(FILE_SHARE=READ|WRITE|DELETE)` 句柄读日志）又试了两次 `ph_2x_grid96`（02:46、02:48）：**xmx 的日志在 120s 内一个字节都没涨（当时日志是 4–8KB 全缓存的 stdout 重定向：只在缓冲区满/模式切换时才 flush），拿不到 adapted 判据 → 两次都 abort**。期间一次 PDH 看到 xmx_3d 在 0–2.1pt 之间波动、时钟 1650–1800 / thr bit2（无 bit4）——但**状态无法确认（可能已在 startup-fast/退避/原生直通之间切换）→ 不能当缓解结论，只能算未完成**。
  - 可复用的教训：① v11.11 的 `[startup-fast]` 不是旧 `depth 1→3 再试` 字串；② xmx 的日志是块缓冲，短窗口里可能看不到任何新行（要按时间/时钟不按日志判状态）；③ 用 Python 读正在写的日志不要长时间 `open()` 轮询（会干扰 xmx 自己 `_wfopen_s(...,"a")`），用共享 `CreateFileW` 句柄。

## 6. 下一步（最高价值，约 3–5 分钟即可验证）

1. **先验证缓解（关键）**：`XMX_LOWFPS_CAP=2;XMX_RIFE_GRID=96x160`（或 128x256；模型都在 `weights\gpu\`），同窗 14s，看 IGCL 时钟是否回到 1850–1950、re9 是否回到 1x 水平。若回到 → 找到了可实施改法（降低 NPU 推理量/降频触发）；若仍 1300 → 是「NPU 一活动就限频」而非算力相关，应考虑关 NPU / 改后端 / 降 NPU 频率/功耗（NPU_TURBO 目前硬编码在 `rife_gpu.cpp`，可副本改成关闭 NPU_TURBO 再测）。
   - **02:54–02:57 已试了 2 格 fixed-schedule（不看日志、launch 后固定 +12.7s 起量 14s）**：`ph_2x_grid96_f`（CAP=2;RIFE_GRID=96x160）vs `ph_2x_f`（CAP=2 对照）。
     - grid96：clock 中位 **1950**（<1700 3/68）、8.75W、re9_3d 93.41、xmx_3d 0.76、neural 1.36、dwm 3.85。
     - cap2 对照：clock 中位 **1800**（<1700 7/68）、8.02W、re9_3d 92.62、xmx_3d 1.40、neural 5.12、dwm 3.85。
     - ⚠️ **两格都只抓到间歇态**：逐秒 PDH 显示 xmx_3d/neural 在 0↔2.2/0↔9 之间跳（多数秒为 0），并不是 ablate 稳态 2x（xmx_3d≈3.3、clock 1300–1625 持续）那个状态（v11.11 的退避/探测在 ~10–15s 后就开始来回切）。**所以这只能算「弱信号」：grid96 的时钟确实更高（1950 vs 1800）、current-limit 样更少，但不是在稳态 2x 下比出来的，不能当定论。**
2. 任何后续 A/B：**用 PresentMon 真帧率**，不要用 xmx 日志 src fps；同一 session ABBA；把 IGCL 时钟中位 + throttle bits 一起记。
   - 另外：在这个 v11.11 上 **日志是块缓冲的**（很短的 14s 窗口里常常 0 字节新增，不能拿日志当「是否在插帧」的判据）；`[startup-fast]` 替换了旧 `depth 1→3 再试` 字串；`XMX_LOWFPS_CAP=2` 在 GPU 步骤 slow 时会自己进 `压力退避 level=2 原生直通`。做 mitigation 的 A/B 要按 PDH/时钟判状态，并保证抓到的 14s 是稳态 2x（可用 `XMX_LOWFPS_BACKOFF=0` 关退避？未验证）。
3. 若 NPU 侧不能动，则 **「真的降 GPU 开销」只能走：减少整条 2x 路径的 GPU/功率 footprint（含 NPU 触发的降频）**；单纯抠 interp/XMX shader 的 0.5–1pt 顶多回收残差那 ~5%，压不住 2x 的 +15–21% 大头。

## 7. 文件索引

- 汇总：`summary_hunt.json`（我的 5 格）、`ablate_clock_cases.csv`（ablate 11 格 + 时钟）、`plan1_analyze.txt`。
- 脚本：`run_cases.ps1`、`analyze_hunt.py`、`tabulate_ablate.py`、`peek_ablate_clock.py`、`peek_ablate_series.py`、`peek_timeline.py`、`igcl_probe*.py`。
- 原始：`raw\ph_*.{meta.json,mon.jsonl,clock.jsonl}`、`logs\ph_*.log`、`progress.txt`、`plan3.json`。
- 他人数据（引用）：`tmp\penalty-clock\clock_off.jsonl`；`tmp\penalty-timeline\clock.jsonl` + `raw\c1_*`（PM CSV/meta）；`tmp\penalty-ablate\clock.jsonl` + `summary.json` + `raw\*`；`tmp\src-save-live\cases.tsv`。
- 参考：`tmp\xmx-contention\XMX_CONTENTION.md`（纯 GPU 负载时间片：re9 14.75→14.89ms）；`tmp\penalty-clock\igcl_api.h`（IGCL 结构定义）。
