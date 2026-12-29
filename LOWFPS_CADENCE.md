# LOWFPS_CADENCE — 低帧自适应分数节拍 + 治 guard 1x 摆动（task-50）

> 副本：`xmx-framegen-lowfps/`（从 main `xmx-framegen/` 复制，**main 未动**）。
> 构建：`build-mingw.ps1` 成功、`-Wall` 0 warning。
> 新 exe：`xmx-framegen-lowfps/xmx_framegen.exe`，1,429,082 B，SHA256 `70f9de2b8061cb9102389f58dcfd96762e0b0542fc1effb714c8739cc26a4150`。
> 合并：`LOWFPS_CADENCE.diff`（main → 本副本，4 个文件：`src/lowfps_cadence.h` 新增 + `src/main.cpp` + `src/vk_renderer.h/.cpp`）。
> 未改：shaders、capture.*、wgc_capture.*、ifnet_npu.*、build 脚本、config.ini、文档（除本文件）。

---

## 0. 结论（先看这个）

| 项 | 结果 |
|---|---|
| ① 低帧自适应分数节拍（默认开） | `acc += dt/D; n = floor(acc) clamp [2,6]; acc -= n`（Bresenham）。**60fps→2（与旧一致）**；50→2/3；45→2/3；40→3；33.3→3/4；30→4；25→4/5（平均 4.8）；20→6；18/15/12fps→封顶 6（108/90/72fps） |
| ② guard 1x 摆动 | **默认关**（`XMX_FPS_GUARD=1` 才开）。开启时阈值 15/18.5 → **8/12**，且要求**连续 2s** 才切（旧 15/18.5 无持续时间，MHW 13 分钟 toggle 66 次）；低帧已由分数节拍补帧，15–20fps 不再回 1x |
| ③ 60fps 回归 | 同场实测：源 59.0 fps → `2×117 3×2` 平均 2.02x → **119 fps**；lat 49.1ms（旧 51.5–55.3）；perf epoch 3.29ms / presblk 0.33ms（旧 3.0–3.14 / 0.31–0.61）；真 60.0fps 对（trace）全 `frames=2, t=0.5000` |
| ④ 低帧真机（StellarBlade，39–44fps） | 旧 v10：`2x` → **80–101 fps**；新：`2.76–2.86x` → **117–120 fps**；trace：`dt=33.33→4`、`dt=25→3`、`dt=50→6`、`dt=16.67→2` |
| ⑤ 数值验证（无 GPU） | `xmx_framegen.exe --cadence-selftest` → **PASS（fails=0）**，输出见 `cadence_selftest.txt`（帧数序列、平均输出、抖动/丢帧跨度、t 序列逐项断言） |
| ⑥ 关键坑（已修） | `kMaxPresentFrames=8` 时 `AcquireSwapImages(8)` 会**永久阻塞**（swapchain 只有 8 张图，Windows flip 模型正在显示的 front buffer 拿不到）→ 实测 dt=66ms 触发 8 帧对后卡死；**改为 6**：≤18fps 封顶 6 张，实测 83–127ms/8.2–8.8fps 加载场景不再卡（6 帧对正常出 41–59fps） |
| ⑦ 副作用/风险 | 低帧补满 120fps 后 **[lat] 从 ~58–67ms 升到 ~86ms**（+15–25ms，显示队列一次多 2–4 帧）；60fps 窗口 latency 反而 49–50ms（旧 51–58）。见 §5 |
| 回旧开关 | `XMX_LOWFPS_AUTO=0` → 旧 `round(120/src) clamp 1..4` 逻辑 + 旧 t（guard 仍默认关；`XMX_FPS_GUARD=1` 才开）；`XMX_FPS_GUARD_FORCE=1/0` 强制直通/关；`XMX_LOWFPS_TRACE=1` 逐对打 `[lowfps-trace]`；`XMX_LOWFPS_DBG=1` 打 5+ 帧对分段诊断 |

---

## 1. 问题与根因（对应 lead 给的 MHW 数据）

- 旧自适应：`frames = clamp(round(display_hz / capture.source_fps()), 1, 4)`。源 41–49fps 时按 EMA 常算出 2x → 输出只有 82–101fps；源 25fps → 5→clamp 4 → 100fps；源 20fps → 6→clamp 4 → 80fps。每对固定 2/4 张，**填不满** 120Hz 的显示槽 → 空槽 = 「偶尔掉输出帧」/节奏诡异。
- 旧 guard：`XMX_FPS_GUARD` 默认开，`LO=15 / HI=18.5` 无持续时间；MHW 13 分钟 toggle 66 次，guard ON 14 窗 median 18fps → 切 1x 直接把输出减半。
- 旧 t（2x）：`t_mode=3` 的 `t=1−D/T̄` 是「2 张/对、prev→synth 走 T̄−D」的模型；现在 n 张填满 `dt/D` 个槽后，prev→synth 就是 1 个 D → 应按显示槽 `t_i=i*D/dt` 对齐（60fps 时两者都是 0.5，重合）。

## 2. 实现

### 2.1 分数累计器（`src/lowfps_cadence.h`，纯逻辑；main 和 selftest 共用）

```
D = 1000 / display_hz (120Hz → 8.3333 ms)   dt = 本对真实源间隔（WGC SystemRelativeTime 差）
acc += dt / D;  raw = floor(acc + 1e-9);  n = clamp(raw, 2, kMaxPresentFrames=6);  acc = clamp(acc - n, 0, 1)
```

- **dt 来源**：main 原来算的 `real_dt_ms`（`frame_src_ts[r] − last_rendered_src_ts`，要求上一对渲染的就是 prev 槽）
  提前到 frames 决策之前；范围 `[8,100] ms`（12–125fps）。**drain 丢帧 → 本对 dt=2T/3T → n 自动变大把空槽填上**
  （60fps 丢 1 帧: 16.67,16.67,**33.33**→4；再跨 50ms→6）。异常 → 用 `capture.source_frame_ms()` EMA 兜底。
  DDA（`source_fps()==0` 且无源时间戳）→ 仍固定 2x（旧行为，不做分数节拍）。
- **高刷新源**（`dt/D < 1.5`，源 >~80fps）→ 旧四舍五入规则（可 1x 直通）：70fps→2；90fps→1。
- **`XMX_LOWFPS_AUTO=0`** → 完全走旧公式（不调用本类、旧 t_mode 3）。
- 实测推导表（`cadence_selftest.txt` §[const]）：

| 源 fps | dt ms | n 序列 / 平均 | 输出 fps |
|---|---|---|---|
| 60 | 16.667 | 2（全 120 对） | **120.0** |
| 50 | 20.0 | 2/3 平均 2.400 | 120.0 |
| 45 | 22.222 | 2/3 平均 2.667 | 120.0 |
| 40 | 25.0 | 3 | 120.0 |
| 33.3 | 30.0 | 3/4 平均 3.600 | 120.0 |
| 30 | 33.333 | 4 | 120.0 |
| 25 | 40.0 | **4,5,5,5,5,4,5…** 平均 4.800 | 120.0 |
| 20 | 50.0 | 6 | 120.0 |
| 18 | 55.556 | 6（封顶） | 108.0 |
| 15 | 66.667 | 6（封顶） | 90.0 |
| 12 | 83.333 | 6（封顶） | 72.0 |
| 70 | 14.286 | 2（高刷新规则） | 140*（旧同） |
| 90 | 11.111 | 1（高刷新规则） | 90 |

### 2.2 `mult` / 手动倍率

- `--mult 3/4`（或 config `mult=3/4`）：**仍强制**（不被分数节拍改）。
- `--mult 1`：1x 直通（不变）。
- `mult=2`（用户当前 config）与 `auto(mult=0)`：**都走分数节拍**（低帧才补；60fps 仍 2、25fps→4/5）。
- 热键/托盘改倍率 → `last_seen_mult` 变化 → `lowfps_cad.Reset()` 清余数。

### 2.3 t 序列（`RecordPresentCommands` 不变式）

- 低帧节拍路径：main 设 `set_t_mode(0)` + `set_timing(本对 dt, D)` → `t_base=0`、`t_step=D/dt`
  → **`t_i = i*D/dt`（i=1..n−1），真实帧 t=1**（与 lead 要求一致）。例：
  - 60fps n=2 → `[0.5000]`（=旧 t）
  - 30fps n=4 → `[0.2500, 0.5000, 0.7500]`
  - 25fps n=4 → `[0.2083, 0.4167, 0.6250]`；n=5 → `[0.2083, 0.4167, 0.6250, 0.8333]`
  - 20fps n=6 → `[0.1667, 0.3333, 0.5000, 0.6667, 0.8333]`
- **封顶**（`raw>6`，15–19fps）：dt 填不满 n 个显示槽 → 改用 `t_step=1/n` → `t_i=i/n`（把源间隔均分，避免
  最后一步从 `i*D/dt` 猛跳到 1）；实现 = main 传 `set_timing(n*D, D)`。`LowfpsCadence::last_capped` 标记。
- 旧路径（`XMX_LOWFPS_AUTO=0` / `--mult 3/4` / guard 1x / DDA）**照旧**：`t_mode=3` + ema_pair_ms 等，逐字未动。
- **多合成帧共享一次 NPU 推理**：`RecordPresentCommands` 只是用同一份 out4 画 n−1 张；`StartNpuPair`/`FinishOneNpuPair`
  只做一次 InferBegin/InferEnd（`P.frames` 只是 present CB 的帧数）。实测 4/5/6 帧对 epoch 0.36–1.02ms（正常）。

### 2.4 guard

- 默认 **off**（`pacing.guard = EnvFlag("XMX_FPS_GUARD", false)`）。
- 若 `XMX_FPS_GUARD=1`：`kGuardLo=8.0, kGuardHi=12.0`（旧 15/18.5），**连续 2.0s** 低于 LO 才开、连续 2.0s ≥HI 才关；
  切换/直通时 `lowfps_cad.Reset()`，恢复后从 2x 重新累计。`XMX_FPS_GUARD_FORCE=1/0` 保持原语义（日志/直通不变）。
- 结论：低帧下不再需要 guard（分数节拍接管；15–20fps 不再回 1x）；保留 opt-in 只做 <8fps 极端兜底。

### 2.5 `kMaxPresentFrames 4 → 6` 与数组

- `vk_renderer.h`：`kMaxPresentFrames = 8 → 改成 6`（先改 8，实测 8 帧对卡死，见 §4.3）。
  `sem_acquire_`/`sem_render_`/`npu_defer_idx_`/`npu_defer_sems_`、`AcquireSwapImages`/`RecordPresentCommands`
  的 `idx[]`/`wait_sems[]`/`wait_stages[]`/`signal_sems[]`、`PresentSwapImages` count、`npu_defer_count_` 全都按该常量走
  （自动扩到 6×10 个 semaphore）。`RecordPresentCommands` 循环 `i+1<frames` 对 3–6 帧 t 序列成立（上面数值）。
- 为什么不是 8：swapchain 只有 8 张图（`img_count=max(minImageCount+1,8)`，不能随便减）；Windows flip 模型下
  正在显示的 front buffer 要等下一次 present 才会释放 → `vkAcquireNextImageKHR` 要一次拿满 8 张 = 永久阻塞。
  6 帧（8−2）实测同场正常（多次 `AcquireSwapImages(6) done 0.0ms`）。**不要把常量单独改回 8**，除非同时把 swapchain 图数提到 ≥10–12 并重新实测。

### 2.6 日志 / 验证入口

- 启动：`[pacing] ... 低帧自适应分数节拍=1 (2..6 frames)` + `[lowfps] 分数节拍开启：...`（含预期表）。
- 每 2s 一行 `[lowfps]`（默认摘要第 6 行；`XMX_LOWFPS_AUTO=0` 时不打）：
  `[lowfps] auto=1 本窗 2×48 3×3 4×29 5×2 6×1 | 平均 2.86x → 输出 117 fps | 分数节拍 82/83 对 | 均 dt 24.0 ms | 末对 dt 33.3 → frames=4 (acc=1.00) | 源EMA 44.1`
- `[main]`：混合倍率窗改打 `输出 平均 2.86x (117 fps)`（全窗同一倍率时仍打旧格式 `输出 2x (…)`，60fps 回归逐字一致）。
- `XMX_LOWFPS_TRACE=1`：逐对 `[lowfps-trace] dt=33.33 -> frames=4 (acc=0.984, raw=4, D=8.333 Hz=120) t=[0.2500,0.5000,0.7500]`。
- `XMX_LOWFPS_DBG=1`：`frames>=5` 的对在 Finish 各步打 `[lowfps-dbg]`（定位 acquire 卡死用；平时无开销）。
- `--cadence-selftest [--cadence-selftest-out <txt>]`：不建窗口/不碰 GPU/不占单实例锁，写 `cadence_selftest.txt`（默认 exe 旁），
  **返回码 0 = PASS**。可和运行中的实例并存。

### 2.7 状态重置

`rebuild_for_resize`（窗口/尺寸/自动切游戏/重建）、fg 开关键、热键改倍率 → 清 `lowfps_cad` 余数、
`lowfps_hist` / 窗计数 / guard 计时 / `lowfps_last_*`，保证重建后不拿旧余数。

## 3. 文件与改动量（`LOWFPS_CADENCE.diff`，48.8 KB / 891 行）

| 文件 | 改动 | 说明 |
|---|---|---|
| `src/lowfps_cadence.h` | **新增** 102 行 | `LowfpsCadence`（Step/Reset）、`LowfpsTAt/LowfpsTStep` |
| `src/main.cpp` | +433 / −52 | 提前算 real_dt、frames 决策（mult/低帧/旧）、guard 新滞回+2s、t 路径切换、`[lowfps]`/trace/dbg 日志、窗统计、重置、`--cadence-selftest` |
| `src/vk_renderer.h` | +10 / −2 | `kMaxPresentFrames = 6` + 注释；`RenderPair` 注释 |
| `src/vk_renderer.cpp` | +30 / −1 | 仅注释 + `XMX_LOWFPS_DBG` 分段日志（不动算法） |

无着色器/权重/配置/构建脚本改动；copy 里的 `config.ini` 仍是复制来的 main 版（未用于测试，测试走 installed）。

## 4. 验证

### 4.1 build + selftest（无 GPU）

- `build-mingw.ps1` 成功（`build-lowfps.log`；`-Wall` 无 warning，仅 openvino 头 pragma 噪声）。
- `xmx_framegen.exe --cadence-selftest` → **PASS (fails=0)**，`cadence_selftest.txt` 全文 46 行；关键表见 §2.1；
  t 断言：严格递增、∈[0.05,0.95]、`=clamp(i*D/dt)`（float 同式）；25fps 前 8 对 = `4,5,5,5,5,4,5,5` + acc 余数 0.8→0.6→0.4→0.2→0→…
- 抖动：`dt={16.5,16.7,16.9}` 60fps → 90/90 全 2（`+1e-9` 只治 4.999999 边界，不吞抖动）。

### 4.2 真机（installed 目录 WGC；StellarBlade；用户 23:02:59 起 `插帧 关闭`/旧实例 idle）

**方法**：备份 installed `config.ini`（sha `1aa2c11c…8261`）与 `xmx_framegen.exe`（sha `26dc8e1e…7b96`），
全程持 `tmp/gpu-bench.lock`；每次只停 idle 的 xmx（**不 kill 游戏**），config 临时 `fg=1`（其余不动，`mult=2`、`capture=wgc`、`lag=2`），
跑完立即逐字节恢复 exe/config 并重启原实例（实测恢复后 sha 与备份一致，原实例 23:17:12 重启后 idle），
`xmx_lowfps` 未写入 installed（新 exe 直接替换 `xmx_framegen.exe` 后还原）。

> ⚠️ **A/B 的 old 相没跑成**：第一次把 backup exe 直接从副本目录启动（`ConfigPath()` 取 exe 所在目录 → 它读了副本的
> `config.ini`：DDA/mult=0）→ 进了 DDA（2fps 级），日志写到副本的 `xmx-framegen.log`（`live-logs/old_v10.log` 为 0 行是
> 因为读的是 installed log）。**所以 old 基线改用 installed 日志里同一游戏/同一 exe/同 config 的 23:00–23:02:59 窗口**
> （`live-logs/baseline_v10_2300_2303.log`；同场其它条件一致）。新 exe 的两次 run 都是 installed 路径 + installed config。

**a) 60fps 回归（new_final，cap=6，23:17）**

| | 源窗口 | 输出（旧） | 输出（新） | [lat] | [perf] epoch / presblk |
|---|---|---|---|---|---|
| 旧 v10 | 60.0fps | `2x 112` | — | 52.53ms | 3.14 / 0.31 |
| 旧 v10 | 59.2fps | `2x 113` | — | 51.50ms | 3.13 / 0.31 |
| 旧 v10 | 58.7fps | `2x 106` | — | 55.25ms | 3.12 / 0.33 |
| **新** | 59.0fps | — | **平均 2.02x → 119fps**（`2×117 3×2`） | **49.10ms** | 3.29 / 0.33 |
| **新** | 52.3fps | — | **平均 2.04x → 120fps**（`2×115 3×1 4×2`，均 dt 17.0ms） | **49.93ms** | 3.00 / 0.78 |

- 真 60.0fps 区间：`[lowfps-trace] dt=16.67 → frames=2 (raw=2) t=[0.5000]`（和旧 `t=0.5` 逐位一致；trace 的 raw=1 是
  WGC 时间戳 166666 ticks < 2*D 的 clamp-min-2 边界，n 仍是 2、acc 归 0——不会 1/3 抖）。
- 59.0fps 时偶尔 3 帧（119 对里 2 对）→ 输出 119 vs 旧 118；这是「输出≈120」的目标行为，不是退化。
- `[pace]` 60fps 窗（verbose）：`<4:117 4-10:1 10-20:109 20-40:4 >40:1 | p90 17.79 / max 64.09 | >12ms 114/232 | 阻塞 avg 0.17/max 0.80`；
  旧同条件 58–60fps 窗 `p90 17.79–19.03 / max 33.6–34.8 | 阻塞 avg 0.15–0.17/max ~1`（同量级，无退化）。
- `[perf]` 的分段：`npuin 1.11 | prevcopy 1.82 | epoch 3.29`（旧 `npuin 0.07–0.45 / prevcopy 0.17–0.56 / epoch 3.0–3.14`）——小幅波动随窗口。

**b) 低帧真机（new_dbg 23:14，cap=8 构建；dt≤50 时与最终 cap=6 逻辑逐位相同）**

| 源窗口 | 旧 v10 输出 | 新输出 | 新 `[lowfps]` 帧数分布 | [lat] 旧→新 |
|---|---|---|---|---|
| 44.1fps | 2x（同段 42.0→96、46.4→101） | **2.86x → 117fps** | `2×48 3×3 4×29 5×2 6×1`（均 dt 24.0） | 58.2→88.6 |
| 39.2fps | 80（2x） | **2.77x → 120fps** | `2×53 3×1 4×33`（均 dt 23.1） | 67.1→86.0 |
| 41.4fps | 96–101（2x，42–46fps 窗） | **2.76x → 120fps** | `2×58 3×2 4×22 6×5`（均 dt 23.0） | 61.2→85.7 |

（旧 v10 在 41–49fps 时 `[main]` 全部是 `输出 2x`：42.0fps→96、46.4fps→101、38.9fps→80。）

- trace 证据（new_dbg）：
  `dt=33.33 → frames=4 (raw=4) t=[0.2500,0.5000,0.7500]`；`dt=25.00 → frames=3 t=[0.3333,0.6667]`；
  `dt=50.00 → frames=6 t=[0.1667,0.3333,0.5000,0.6667,0.8334]`；`dt=16.67 → frames=2 t=[0.5000]`；
  `dt=66.66 → frames=8`（cap=8 构建 → 见 §4.3 卡死）；final 构建：`dt=83.33 → frames=6 (raw=10) t=[0.1667..0.8333]`。
- trace 计数（new_final 全 359 对）：`16.67→2 ×253`、`33.33→4 ×21`、`25→3 ×4`、`50→6 ×4`、`66.7–127→6 ×~50`；
  new_dbg（321 对）：`16.67→2 ×200`、`33.33→4 ×98`、`50→6 ×10`、`25→3 ×5`、`41.66→5 ×1`、`66.66→8 ×1`（cap8 卡死那次）。
  `dt=33.33` 偶发 3/5 是累计器在量化边界（33.33ms≈3.9996×D）的进位，长窗平均仍 4.0。
- `[guard] 低帧保护=off`（新默认）在 39–44fps 窗内 0 次直通；旧同场 13 分钟 toggle 66 次、ON 窗 median 18fps。
- 说明：`[perf]` 的 `NPU infer 13.9–14.4ms` 是 `last_infer_ms` 把与 **presblk 的 overlap** 算进去；
  verbose `[npu-async] epoch 0.50 = … inferwait 0.01 … | 并行 presblk 13.84` → NPU 本身没有变慢（inferwait 0.01–0.26ms）。
- 注：低帧时 `presblk` 从 0.3ms 涨到 ~14ms（FIFO 下 4–6 张 present 的阻塞，与 infer 并行、被 `epoch` 排除）。

**c) 极低帧 / 封顶 6（final cap=6，23:17，游戏进加载/后台 ~8fps）**

- `源 19.7fps（过渡窗，均 dt 31.7）→ 平均 3.45x → 101fps`（`2×28 3×1 4×19 6×12`）；`源 8.3fps → 5.82x → 59fps`；
  `源 8.8 → 6.00x → 41fps`；`8.2 → 6.00x → 41fps`；**全程无卡死**（17/17、14/14 对都完成）。
- 封顶时 t=`i/6`（不是 i*D/dt）：`dt=83.33 → raw=10 → frames=6 → t=[0.1667…0.8333]`。
- 这里 [lat] 很大（386–553ms）是因为源 8fps 时 6 帧/对只占 50ms、源间隔 100–120ms + 显示队列积压；属于极低帧
  + 封顶场景（MHW 实际 <20fps 的 16 窗里没有这么低；若真遇到可 `XMX_FPS_GUARD=1` 让它 <8fps 2s 后 1x 直通）。

### 4.3 发现并修掉的坑：8 帧对卡死

- 23:10 首跑（cap=8）：`[lowfps-trace] dt=75.00 → frames=8` → 之后 22s 无日志；`[lowfps-dbg] ... 6) AcquireSwapImages(8) begin` 后再无输出
  → `vkAcquireNextImageKHR` 拿不到第 8 张图（swapchain 仅 8 张；检测/显示占着 front buffer）。
- 6 帧对同场正常（`AcquireSwapImages(6) done 0.0ms`、Finish 走完、下一对继续），8 帧对 100% 复现（23:14 再复现一次）。
- 修复：`kMaxPresentFrames=6`（见 §2.5）；23:17 重跑遇到 66→83→127ms 的 dt 也没再卡（frames=6 走完）。
- 如果不改 swapchain，**上限就是 6**；想回到 15fps→120 需同时把 swapchain 图数提到 ≥10–12 再实测。

## 5. 风险 / 副作用 / 未覆盖

1. **低帧延迟 +15–25ms**（真机 42–44fps：[lat] 58–67 → 86ms）。原因：一次多 present 2–4 张，FIFO 队列里多压
   ~8–33ms；并不是 NPU 变慢（inferwait 0.01–0.26ms）。60fps 窗口 [lat] 49–50ms（旧 51.5–55.3）不升反降。
   - 可选缓解（未验证）：`XMX_NPU_DEPTH=2`（深 3→2，低帧少 1 对滞后 ≈ 20–25ms；60fps 勿用，历史实测 depth2 忙时会 50→100）；
     或把低帧迟滞做成动态 depth（本次没做，留作下一步）。
2. **≤18fps 封顶 6**：18→108、15→90、12→72fps（不是 120）。想 20→6 已达成；更高需扩 swapchain。
3. **`--mult 2`/config mult=2 语义变了**：低帧时会自动补到 3–6 帧（原来固定 2x）。`--mult 1` 仍 1x；`--mult 3/4` 仍强制。
4. **DDA** 无源时间戳 → 新节拍不启用（固定 2x，同旧）；新逻辑主要在 WGC 生效。
5. **GPU/XMX ifnet 回退 / 块匹配路径** 未真机验证（本次真机全走 NPU 路径）；代码上 t/t_base 同式、多帧 present 走同一
   `RecordPresentCommands`；理论上成立，合并前可让 lead 用 `--no-npu` 冒烟一次（npu 不可用时同路径）。
6. `XMX_LOWFPS_AUTO=0` 只回旧 frames/t 逻辑；guard 默认值不会跟着回旧（要旧全套：`XMX_LOWFPS_AUTO=0 XMX_FPS_GUARD=1`）。
7. 未做真机 `XMX_FPS_GUARD=1`（8/12 + 2s）与 `--mult 3/4` 的回归；逻辑是原分支小改，建议 lead 合并后用户试玩时看一眼 `[guard]`。
8. 测试期间用户 23:02:59 已把插帧关掉（fg=0）、旧实例 idle；三次短测共 ~2 分钟。**已还原**：installed exe sha
   `26dc8e1e…7b96`、config sha `1aa2c11c…8261`（逐字节 == 备份）、原实例 idle 重启（pid 11512 于 23:17:12）。
   `--mult 3/4` 等未动 config；installed 目录未留下新 exe（只临时覆盖 `xmx_framegen.exe` 后换回）。

## 6. 复现 / 使用

```
# 构建（副本）
powershell -ExecutionPolicy Bypass -File xmx-framegen-lowfps\build-mingw.ps1
# 离线数值自测（无窗口/无 GPU/不占单实例锁）→ 写 cadence_selftest.txt，rc 0 = PASS
xmx-framegen-lowfps\xmx_framegen.exe --cadence-selftest
# 真机（installed）：把新 exe 放 %LOCALAPPDATA%\xmx-framegen，config fg=1 / mult=2 / capture=wgc
#   XMX_LOWFPS_TRACE=1  → 看 [lowfps-trace] 逐对 dt→frames→t
#   XMX_LOWFPS_AUTO=0   → 回旧
#   XMX_FPS_GUARD=1     → 开旧式保护（已改 8/12+2s）
#   XMX_NPU_DEPTH=2     → 低帧延迟 A/B（可选）
```

## 7. 产物清单（都在 `xmx-framegen-lowfps/`）

- `LOWFPS_CADENCE.md`（本文件）、`LOWFPS_CADENCE.diff`（main→副本，4 文件 891 行）
- `xmx_framegen.exe`（SHA256 `70f9de2b…4150`, 1,429,082 B）、`build-lowfps.log`
- `cadence_selftest.txt`（--cadence-selftest 输出，PASS, 46 行）
- `live-logs/baseline_v10_2300_2303.log`（旧 v10 同场基线）、`new_dbg.log`（低帧 39–44fps，cap8 构建，2–6 帧对）、
  `new_final.log`（cap6，60fps→119fps 回归 + 8fps 加载封顶）、`driver_console.txt`/`dbg_console.txt`/`final_console.txt`
- `live_ab_test.py`/`live_dbg_test.py`/`live_final_test.py`（installed 短测驱动 + 备份/字节恢复/重启）、
  `installed_config.backup.ini`、`installed_xmx_framegen.backup.exe`（= 原 installed bytes）
- `cadence_sim.py`（Python 原型，同公式；cap6 版）
- `logtail_decoded.txt`（用户 23:02 关插帧的日志证据）

## 8. 合并

```
# 在 main 目录应用（或直接 cp 4 个文件 + 重建）
patch -p1 < xmx-framegen-lowfps\LOWFPS_CADENCE.diff
# 或: cp xmx-framegen-lowfps\src\{lowfps_cadence.h,main.cpp,vk_renderer.h,vk_renderer.cpp} xmx-framegen\src\
powershell -ExecutionPolicy Bypass -File xmx-framegen\build-mingw.ps1
```
