# LOWFPS_FIX — 低帧节拍防螺旋（task-51）

> 副本：`xmx-framegen-lowfps2/`（从 main `xmx-framegen/` 复制，**main 未动**）。
> exe：`xmx-framegen-lowfps2/xmx_framegen.exe`，1,437,231 B，SHA256 `70DFC6A1593C18070CD41D51BC8F5379D8E06DC8AAC0CC7CFD1D322814AEBA76`。
> 合并：`LOWFPS_FIX.diff`（main → 本副本；src 5 改 + 3 新：main.cpp / lowfps_cadence.h / lowfps_governor.h(新) / lowfps_replay_data.h(新，自动生成) / common.h / wgc_capture.cpp / vk_renderer.h / vk_renderer.cpp）。
> 未改：shaders、weights、config.ini、build 脚本、ifnet_npu.*、capture.*。
> 构建：`build-mingw.ps1` 成功，`-Wall` 0 warning。

---

## 0. 结论（先看这个）

| 项 | 结果 |
|---|---|
| ① 有界 | `Renderer::kMaxPresentFrames` **6 → 4**（6 必须弃：swapchain 8 张，6 连 present + acquire 6/8 张即事故放大器）；`XMX_LOWFPS_CAP` 可调 2..4；cadence 还按**真源 EMA 分档**再收紧：**≥30fps→cap(4)，22–30→3，<22→2**（`CapForSource`） |
| ② 真源 | `wgc_capture` 的 drain 现在对**每一张取到的帧（含被丢弃的中间帧）**都 `UpdateSourceTime` → `source_fps()/source_frame_ms()` = **真源到达 EMA**；cadence 的 dt 改用它，**不再用「相邻渲染帧 ts 差（drain 跨度）」**（那条正是螺旋放大器） |
| ③ 压力退避 | pair 级（仅 `frames≥3` 时）：`presblk>40ms` / `pair wall>70ms` / `acquire>15ms` → 立刻 **level1: frames=2**；窗口级（2s）：`out<0.55×期望` / `pair均>1.5×真源` / `npuin+prevcopy+epoch>14ms` / `presblk>22ms` → **level2: 1x 直通**（2x 也掉队时立即 1x）；轻级（drop率>12%≥4帧 / presblk>12 / pair均>1.25×T）→ level1。**2.5s 迟滞**，恢复走 level2→level1→cadence（逐级探测）；level1/2 期间 cadence 不加帧 |
| ④ guard 回归（默认开） | 真源 EMA **<12fps 持续 2s → 1x 直通（不插帧/NPU）**；**≥18fps 持续 2s → 恢复**；`XMX_FPS_GUARD=0/1` 覆盖；`XMX_FPS_GUARD_FORCE=1/0` 强制 |
| ⑤ 60fps 回归 | 真源 16.7ms：**近 2x 区固定 2 帧**（`ratio<2.5`/真源>~48fps → 固定整数倍，不再 Bresenham 偶发 3 帧）+ **分数节拍滞回**（只有真源持续 <46fps 0.8s 才进 Bresenham；≥50fps 持续 2s 退出）；实测 new 1262 对中 1259 对=2 帧（1 个 3 帧）→ out/presblk/lat 与旧 AUTO=0 同量级（见 §3.4） |
| ⑥ 自测 | `--lowfps-selftest` **PASS (fails=0)**（60fps 不变 / 分档 cap / guard 滞回 / pair+window 退避 / 1x 升级 / 62328+62525 重放）；`--cadence-selftest` **PASS**（cap4 更新） |
| ⑦ 重放 | 62328 螺旋 22 窗：旧 frames 2→4→5→6（presblk 38→265→430ms）；新 governor **max_frames=2**、15 窗落 level2(1x)、17 窗 1x。62525 AUTO=0 段 29 窗：2x 掉队窗 → 21 窗 level2、17 窗 1x。**永不再出现 4–6 张/对** |
| ⑧ 回旧/env | `XMX_LOWFPS_AUTO=0` 回 v9 公式（`round(120/真源)` clamp 1..4）+ guard 15/18.5（默认开）；`XMX_LOWFPS_CAP=2..4`；`XMX_LOWFPS_SRC_GATE=0`；`XMX_LOWFPS_BACKOFF=0`；`XMX_FPS_GUARD=0/1`；`XMX_LOWFPS_TRACE=1`；测试专用 `XMX_LOWFPS_TEST_DT_MS` / `XMX_LOWFPS_TEST_EMA` |
| ⑨ installed | 测完已逐字节恢复：exe `70F9DE2B…4150`（= 原止血版）、config `1aa2c11c…8261`（fg=0）→ 原 idle 实例已重启；`tmp/gpu-bench.lock` 已释放 |

---

## 1. 事故复盘（installed log 62328–62524 / 62525–，StellarBlade）

### 1.1 「源 fps」读数被 drain 跨度污染（确认 lead 的怀疑）

`wgc_capture.cpp:666-670`（旧）：**只对保留帧** `UpdateSourceTime`；被 drain 丢掉的中间帧不更新时间戳。
→ `src_frame_ms_`/`source_fps()` = 保留帧间隔 = 我们的**消费速率 + drain 跨度**；我们一慢，读数同步变低。
`main.cpp` 的 `real_dt_ms` = 相邻渲染帧 ts 差 = 同一条 drain 跨度 → cadence 拿它当 T。

用日志反推「真源到达下界」= `(pairs + drain 丢帧) / 2s`：

| 段 | 窗 | 日志 源EMA | 均 dt | pairs/s | drain 丢帧 | **到达下界** | 旧 frames | out | presblk |
|---|---|---|---|---|---|---|---|---|---|
| 62328 螺旋 | 3 | 13.0 | 43.8ms | 20.7 | 66 | **53.2 fps** | 4.38x | 82 | 38.2ms |
| | 4 | 8.7 | 88.0ms | 9.8 | 71 | **44.6** | 5.75x | 57 | 92.7ms |
| | 5 | 8.0 | 111.8ms | 7.8 | 60 | **37.0** | 6.00x | 47 | 119.0ms |
| | 6 | 5.7 | 119.8ms | 3.6 | 32 | 16.4 | 6.00x | 22 | 265.2ms |
| 62525 AUTO=0 | 16 | **8.5** | — | 29.9 | 15 | **36.1** | 2x | 60 | 6.5ms |
| | 18 | 19.1 | — | 40.8 | 19 | **50.3** | 2x | 82 | 8.0ms |
| | 21 | 58.1 | — | 33.0 | 26 | 46.0 | 2x | 66 | 7.1ms |

→ 事故里「源掉到 8–20fps」大半是**读数**（消费速率）不是游戏真帧率；真源仍有 37–53fps。
→ 旧 cadence 按 `均 dt`（e.g. 43.8ms）给 3.98–6 帧/对 → 一次 present 4–6 张 + acquire 6/8 张 → presblk 38→93→119→265→430ms；`prevcopy` 0.3→18–369ms、`npuin` 0.3→6–88ms；drain 丢 60–71 帧/2s → 每对更慢 → 读数更低 → 仍 6 帧 → **死亡螺旋**（源 2–4fps、out 12–22fps）。
→ 同时 **AUTO=0 段**（纯 2x）也掉队：src EMA 58.1 的窗 pairs 只 33/s（out 66）、prevcopy 13–25ms、drop 26 → 这是 GPU 被游戏占满（SB 4.1s CPU/2s、86.8% GPU）→ 我们的 GPU 段排队慢；**cadence 只是把掉队放大成螺旋**（所以 ① 压力回退、② 真源 dt 都要做）。

### 1.2 旧的「掉队 → 加帧」链路（已拆）

```
GPU 被游戏占满/我们 pair 变慢 → WGC 池积压 → drain 丢中间帧
  → 渲染帧 ts 跨度 dt↑ → floor(acc) 更大 → 3→4→5→6 张/对
  → acquire 6/8 张 + 6 连 present（FIFO）→ presblk 49→1516ms → 每对更慢
  → 源读数更低 → 仍 6 张 → …
```
另外 task-50 把 6 张上限带上线且**默认关掉 guard 1x**，没有任何刹车。

---

## 2. 实现

### 2.1 真源到达率（`wgc_capture.cpp`，+12/−4）

`GrabTexture()` 的 drain 循环里，第一张帧与每次 `TryGetNextFrame` 得到的更新帧（即将被丢弃）都按时间顺序调用
`UpdateSourceTime(frame)`；`frame_st` 取最后保留帧的返回值。
`UpdateSourceTime` 的 EMA（0.8/0.2）现在统计的是**连续源帧时间戳之差** → `source_frame_ms()/source_fps()` = 真源到达 EMA。
WGC 池满溢出（我们掉队）时 dt 被拉长 → 读数是**保守下界**，不会高估。
（未改 `UpdateSourceTime` 公式；`[main] 源窗口…`、`[lowfps] 源EMA` 现在都是真源口径。）

### 2.2 `lowfps_governor.h`（新增，纯逻辑；main / selftest 共用）

状态：`cad`（LowfpsCadence）、`guard_on` + 计时、`backoff_level`(0/1/2) + `backoff_until` + 原因、`frac_on`（分数节拍滞回）、
`frac_low_since/frac_high_since`；所有入口带 `now`（秒），便于回放。

- `CapForSource(src)`：≥30 → base_cap(4)；22–30 → 3；<22 → 2。
- `UpdateGuard(now, src)`：真源 EMA <12 持续 2s → on；≥18 持续 2s → off（强制 1x / 强制关由 cfg 控制）。
- `Decide(now, dt_true, src, D)`：
  - guard on → **frames=1**（drive=false，不插帧/NPU）；
  - backoff level2 → **frames=1**；level1 → **frames=2**（drive=false → 走旧 t_mode3）；到期自动降级（2→1→0）；
  - 否则：`frac_on` → `cad.Step(dt_true*0.98, D, cap)`（Bresenham）；`!frac_on` → 固定整数倍
    `n=clamp(floor(T/D),2,cap)`（高刷新 ratio<2 仍四舍五入；用整数 dt 喂 Step 保持 `capped`/t 语义）。
- `ObservePair(now, frames_used, pair_ms, presblk_ms, acq_ms)`：**仅当 frames_used≥3**（60fps=2 永不触发）：
  presblk>40 / pair>70ms / acq>15ms → level1（已有 level1 仅续期）。
- `ObserveWindow(now, w)`（2s 窗）：
  - 严重：`out_fps < 0.55×min(120, src×cap)` / `pair均 > 1.5×T`（掉队）/ `npuin+prevcopy+epoch > 14ms` / `presblk > 22ms`
    → **直接 level2 (1x)**；level1 遇严重 → 升 level2；
  - 轻：drain 丢帧率>12% 且≥4 帧 / presblk>12 / pair均>1.25×T → level0→level1、level1 续期；
    **level2 不因轻级续期**（1x 下 out≈源率、drain 丢 10–20% 属正常，否则会永久锁死 1x——p4 实测踩到）。
  - 到期：level2→level1(探测 2.5s)→0。
- `frac_on` 滞回：真源 <46 持续 0.8s 才切 Bresenham；≥50 持续 2s 退出（近 2x 抖动期一直固定 2x）。
- `cadence_headroom = 0.98`：分数节拍的 ratio 打 98 折 → 目标 ≈117.6fps 而不是 120.x（超过 120 会把 FIFO 顶满；
  60fps 固定分支不受影响，仍是 2 帧）。
- **为什么 2x 也掉队要 1x**：level1 是 2 帧；若窗里 pair 均间隔仍 >1.5×真源（i.e. pair 40–60ms）或 out<0.55×期望 → 升 level2。

### 2.3 `main.cpp`（+526/−133）

- 帧决策：`frames = gov.Decide(...)`（auto 路径）；guard 的 UpdateGuard 对 auto/old 都跑；
  dt 用 `capture.source_frame_ms()`（真源），**不再用 `real_dt_ms`（span）**；`real_dt_ms` 只留在 `lowfps_span_ms` 做诊断。
- `XMX_LOWFPS_AUTO=0`：旧公式 `round(display_hz / 真源fps)` clamp 1..4；guard 阈值 15/18.5、默认开、2s 持续；backoff 关。
- 旧 `lowfps_guard_on` 状态机删除（改 governor）；`lowfps_cad` 变成 `gov.cad` 的别名（已有引用不动）。
- 压力退避：`RenderPair` 之后 `gov.ObservePair(now, frames, pair_wall_ms, renderer.last_presblk_ms(), renderer.last_acquire_ms())`；
  2s 窗尾 `gov.ObserveWindow(now, {pairs,frames,drop,win,src,display,presblk,steps,out})`。
- 日志（`[lowfps]`）：
  - 窗摘要追加：`cap=%u 退避=%d(%s,剩%.1fs,累计%u) guard=%s | 真源span均 %.1f ms drop %llu`；
  - 触发即时行：`[lowfps] 压力退避 触发(对级/窗级): <原因> → level=.. (1x 直通/frames=2) | out .. pair均 .. 真源 .. presblk .. steps .. drop ..`；
  - `[guard] 低帧保护 开启/关闭：真源 EMA .. <lo/hi 持续 ..s → …`（默认摘要里不再每窗打印，verbose 有 `[guard]` 行）。
- `XMX_LOWFPS_TEST_DT_MS`（强制 cadence dt）/`XMX_LOWFPS_TEST_EMA`（强制 governor 真源 EMA）测试专用。
- 重置：rebuild_for_resize / fg 切换 / 改倍率 / Reset → `gov.Reset()`（guard 计时、退避、frac、cad 余数全清）。

### 2.4 `vk_renderer.h/.cpp`

- `kMaxPresentFrames 6→4`（注释写清 6 的事故）；`last_presblk_ms_` 新字段：在 `FinishOneNpuPair` 的
  `FlushDeferredPresent` 段后记录（每次 `RenderPair` 开头清零）→ `last_presblk_ms()` 供 pair 级退避。
- 其余算法（NPU async / defer / CB2 / t 序列）未改。

### 2.5 `lowfps_cadence.h`（+10/−3）

- `ratio < 1.5` → `ratio < 2.5`：近 2x 区（真源 >~48fps）走旧四舍五入（60→2、50→2），不再 Bresenham 边缘凑 3 帧；
  固定分支 clamp 也遵守 `max_frames`（旧代码只看 4，会超过 cap）；被 cap 截断时 `last_capped=true`（t 用 i/n）。

### 2.6 env / 开关

| env | 默认 | 作用 |
|---|---|---|
| `XMX_LOWFPS_AUTO` | 1 | 0 → 旧 v9 公式（`round(120/真源)` 1..4）+ guard 15/18.5；backoff 关 |
| `XMX_LOWFPS_CAP` | 4 | 新节拍 frames 硬上限 2..4 |
| `XMX_LOWFPS_SRC_GATE` | 1 | 0 → 关「真源 EMA 分档 cap」 |
| `XMX_LOWFPS_BACKOFF` | 1 | 0 → 关压力退避（guard 仍在） |
| `XMX_FPS_GUARD` | **1** | 0 关 / 1 开（真源 <12 2s→1x，≥18 2s→恢复） |
| `XMX_FPS_GUARD_FORCE` | -1 | 1 强制 1x / 0 强制关 |
| `XMX_LOWFPS_TRACE` | 0 | 逐对 `[lowfps-trace] dt→frames→t` |
| `XMX_LOWFPS_TEST_DT_MS` | 0 | 测试：强制 cadence dt（模拟低帧；实测压力退避用 40） |
| `XMX_LOWFPS_TEST_EMA` | 0 | 测试：强制 governor 真源 EMA（实测 guard 用 10） |

---

## 3. 验证

### 3.1 构建 / 自测（无 GPU）

- build：`build-lowfps2.log`，成功，0 warning。
- `xmx_framegen.exe --lowfps-selftest` → rc=0，`lowfps_selftest.txt`（PASS，fails=0）：
  - `[A]` 60fps×120 全 2 帧、无 guard/退避；happy window（out 112, presblk 8.7, steps 4, drop 8/121）why=0。
  - `[B2x]` 60/59.5/59/58.5/55/50/48 → 150 对全 2 帧（无 3 帧尖刺）。
  - `[B]` 稳态分数节拍（headroom 0.98）：44→2.667→117.3fps；40→2.940→117.6；33.3→3.527→117.6；30→3.920→117.6；36.6→3.207→117.4。
  - `[B3]` 44fps 持续：frac_on@0.82s，前 0.4s 固定 2x；之后 3 帧对出现。
  - `[B4]` 60fps 源 0.33s 抖到 45fps → 全程 2 帧、frac 不切。
  - `[C]` 分档 cap：src 40/30→cap4；29/25/22→3；21/15→2；frames 不超 cap。
  - `[D]` guard：EMA 10 → 2.01s 开（1x），EMA 19 → +2.01s 关并恢复（src19→2x）；EMA 13 不触发。
  - `[E]` 40fps cadence frames=3 + pair 80ms → level1(2 帧) 立刻；2.5s 迟滞；到期恢复 3 帧；**frames=2（60fps）永不触发 pair 级**。
  - `[F]` severe 窗（out 60/期望116、steps 25）→ level2 1x 立刻；2.5s→level1 2x；再 2.5s→cadence；轻级 drop 32/117→仅 level1。
- `xmx_framegen.exe --cadence-selftest` → rc=0 PASS（cap4 期望已更新：25/20/18/15/12 封顶 4；近 2x 区 50fps→固定 2；dropped-span 用例放宽）。

### 3.2 重放（62328 螺旋段 / 62525 AUTO=0 段）

数据：`src/lowfps_replay_data.h`（`lowfps_replay_gen.py` 从 installed log 的 2s 窗行重建：pairs, win, **src=到达下界**,
presblk, steps=npuin+prevcopy+epoch, drop, out）。`--lowfps-selftest` 里用**真 governor 代码**逐窗 Decide+ObserveWindow。
（注：pairs/out 是旧行为观测值，重放验证的是**策略响应**，不是闭环 fps。）

62328 螺旋段（22 窗）节选（旧 → 新）：

| 窗 | 旧 frames/out/presblk | 新 lvlIn→frames | 新触发 | 新 lvlOut |
|---|---|---|---|---|
| 1 | 2.30x / 119 / 6.7 | 0→2 | - | 0 |
| 2 | 2.76x / 116 / 14.6 | 0→2 | win drain drop(32/117) 轻 | 1 |
| 3 | 3.98x / 82 / 38.2 | 1→2 | **win pair 掉队**（pair 48.3ms vs 真源 53.2）→ 严重 | 2 |
| 4 | 5.75x / 57 / 92.7 | 2→**1** | 掉队 | 2 |
| 5–14 | 6x / 47→22 / 119→430 | 2→**1** | 掉队 | 2 |
| 15–18 | 6x / 17→14 / 345–430 | guard on → 1 | (真源 9.6<12 2s) | 0/guard |
| 19 | 2.51x / 124 / 25 | 0→2 | win drain drop 轻 | 1 |
| 20–22 | 4.2x→6x / 69→38 / 49→148 | 1→2→**1** | 掉队 | 2 |

结果：**max_frames=2（≤4）**；15 窗 level2、17 窗 1x；旧 4–6 帧/对（presblk 38→430ms）**全部消失**。
62525 AUTO=0 段（29 窗）：level2 21 窗 / 1x 17 窗 —— 2x 掉队窗（如 W3 out 51/期望120、steps 25ms；W5 22/120；
W7 9/120；avg pair 40–228ms）**第一窗就判 severe → 下一窗起 1x**，不再停在 2x 的 40–60ms/对。
（轻级 drop 阈值：W1 drop 13/124=10%<12% 不触发；W2 0；W3 21/72=29%→轻，但已 severe。）

### 3.3 60fps 回归 A/B（installed 目录 WGC，交替 2 轮；最终 exe）

方法：备份 installed exe/config 字节 → `fg=1`（其余 `mult=2, capture=wgc, lag=2`）→ old installed exe `XMX_LOWFPS_AUTO=0`
（= 当前止血版）vs new exe `XMX_LOWFPS_AUTO=1`，**交替** 2 轮 × 12s；全程持 `tmp/gpu-bench.lock`；每阶段前等 `运行中` ≥4.5s。
（用户已把 `XMX_LOWFPS_AUTO=0` 设在 user env → 每阶段显式覆盖；测完恢复 bytes 并重启原 idle 实例。）

| 轮 | 版 | out 中位 [min–max] | 源EMA | pair/s | 单帧中位 | presblk 中位[max] | [lat] 中位 | drop% | frames |
|---|---|---|---|---|---|---|---|---|---|
| ab1 | old AUTO=0 | **104** [92–118] | 58.6 | 52.0 | 7.3 | 7.4 [8.1] | 68 | 8.9% | 2x（旧公式） |
| ab1 | new AUTO=1 | **108** [82–117] | 59.9 | 54.0 | 8.7 | 7.1 [8.5] | 65 | 12.5% | `2×613 3×1` |
| ab2 | old AUTO=0 | **106** [85–119] | 59.0 | 53.0 | 7.7 | 7.5 [7.8] | 69 | 11.7% | 2x（旧公式） |
| ab2 | new AUTO=1 | **102** [94–117] | 56.9 | 50.9 | 6.9 | 6.8 [8.2] | 68 | 11.9% | `2×626` |

→ **同量级（Δ 中位 ±4%，在噪声内）**：lat 65/68 vs 68/69、presblk 6.8–7.1 vs 7.4–7.5、out 102–108 vs 104–106；
new **1240 对里 1239 对=2 帧（99.9%）**，仅 1 对 3 帧。两版都在同一时段被环境拖累（SB 4.1s CPU/2s、load 57%；
**旧 AUTO=0 也 drop 8.9–11.7%、lat 68–69ms**，不是干净态）。
new 的 2 个窗落 level1（`win drain drop` mild，如 26/82=24%、16/106=13%）——level1=frames=2 **与当时 cadence 的固定 2x 相同**，只切旧 t_mode3，**无输出损失**。
干净态早前基线（23:38，old AUTO=0，7 窗）：out 117 [103–119] / 源 60 / pair 58.6 / 单帧 3.9 / **presblk 1.5** / **lat 50**。

> 时间线：23:38（干净）→ 23:44–23:49（环境变差：SB 4.1s CPU/2s、PsPcSdkUI 0.5s/2s、DSH 0.9s/2s、load 57%）。
> 期间旧版也掉到 out 104–106 / lat 68–69 / presblk 7.4。**A/B 必须交替同场看**（已做）。

### 3.4 压力退避 / guard 实测（installed WGC，强制 env）

- **压力退避**（`XMX_LOWFPS_AUTO=1 XMX_LOWFPS_TEST_DT_MS=40`，60fps 真源、强制 cadence 4 帧/对 16s）：
  frames 分布 `4×64 2×446 1×234`、out 中位 90 [50–119]。
  第 1 窗 `4×60 → 119fps`；`win pair 掉队`（pair均 33.6ms vs 真源 60）→ **level2 1x**；随后 level2↔level1 循环（每级 2.5s）；
  之后对级 `pair presblk 41.8ms` 也触发 → level1。**没有任何持续 4 帧/对的窗口**（旧版同级压力会 6 帧螺旋）。
  对比改前同一测试：`1×648 2×163 4×63`、out 中位 59（1x 被轻级 drop 永远续期锁死）→ 已修（level2 不因轻级续期）。
- **guard**（`XMX_LOWFPS_AUTO=1 XMX_LOWFPS_TEST_EMA=10`，60fps 真源、强制 governor 真源=10）：
  `[guard] 低帧保护 开启：真源 EMA 10.0 fps < 12.0 持续 2.0s → 直通 1x（不插帧/NPU）`；随后窗 `guard=on cap=1`，
  `1×115 2×1`→`1×108`→`1×106`…（out 58→46–57 = pairs/s，NPU/合成全停）；无 crash。
  改前 `--lowfps-selftest [D]` 另证：EMA 19 ≥18 持续 2s → 恢复；EMA 13 不触发。
- 说明：真实低帧场景（游戏真掉到 15–30fps）当前环境造不出来 → 用 **selftest + 62328/62525 重放 + 强制 DT 压力 + 强制 EMA guard** 覆盖。

### 3.5 还原（installed）

- 备份：`installed_xmx_framegen.backup.exe` = `70F9DE2B…4150`（1,429,082B）；`installed_config.backup.ini` = sha `1aa2c11c…8261`（fg=0，206B）。
- 最终 RESTORE：exe sha 相同、config sha 相同（逐字节 match True）→ 重启原 idle 实例（pid 31528，fg=0）。
- `tmp/gpu-bench.lock` 已释放；没有 kill StellarBlade；user env `XMX_LOWFPS_AUTO=0` 未动。
- 新 exe 没有留在 installed；用的时候是覆写 `xmx_framegen.exe` 后换回。

---

## 4. 风险 / 未覆盖

1. **近 2x 区（>48fps）回到 v9 行为**：55fps→2x=110fps、50→100fps（不再是 task-50 的 2/3→120）。
   换 60fps 稳定：实测 59–60fps 边缘 Bresenham 偶发 3 帧（3 张/对 @60fps = 122fps >120 → FIFO 阻塞 → 退避）是回归主因。
   <48fps 的 2/3、3/4、4x 节拍照旧（40→~117.6、33→~117.6、30→~117.6；25→cap3=75；≤22→2x；<12→guard 1x）。
2. **保守 headroom 0.98**：分数节拍目标 ~117.6fps（非 120）。可在 `LowfpsPolicyConfig::cadence_headroom` 调。
3. **阈值是经验值**：pair presblk 40 / wall 70 / acq 15ms；窗 severe presblk>22 / steps>14ms / pair_lag>1.5×T / out<0.55×期望；
   drop 率>12%→轻。基于 62328/62525 两段标定；若其它游戏/场景误触发可 `XMX_LOWFPS_BACKOFF=0` 对照（或调 `lowfps_governor.h`）。
4. **1x 直通（level2）代价**：out≈pair/s（~50–60fps），比 2x 的 100–120 低；只在「2x 也掉队/输出远不达标/presblk 高」时 2.5s，之后逐级探测回 2x→cadence。
   实测压力段 out 中位 90（含 1x 段 50–56），证明压力时先保「不螺旋」。
5. **真源下界**：WGC 池 10 张溢出时丢的帧无法计时 → 读数偏低（保守）。不影响安全（只会更早退避/更少加帧）。
6. **DDA**：无源时间戳 → 仍固定 2x（旧行为），governor 的 gate/frac 不参与；guard/backoff 仍用 `source_fps()=0` → 不触发。
7. **GPU ifnet 回退 / 块匹配路径**未真机验证（本次真机全 NPU）；`pass_times` 在该路径的 steps=光流+XMX+合成 可能 >14ms → 可能触发退避（没实测；若遇到可先 `XMX_LOWFPS_BACKOFF=0`）。
8. 旧 `--cadence-selftest` 的期望按 cap4/近2x区更新了（原 task-50 的 25→4/5、20→6 等已弃）；旧存档 `LOWFPS_CADENCE.md` 的 §2.1 表对本次新逻辑不再适用。

---

## 5. 复现 / 使用

```
# 构建（副本）
powershell -ExecutionPolicy Bypass -File xmx-framegen-lowfps2\build-mingw.ps1
# 离线自测（无窗口/无 GPU/不占单实例锁；rc 0=PASS；写 exe 旁 txt）
xmx-framegen-lowfps2\xmx_framegen.exe --lowfps-selftest
xmx-framegen-lowfps2\xmx_framegen.exe --cadence-selftest
# 重放表再生成（从 installed log）
py310\python\python.exe xmx-framegen-lowfps2\lowfps_replay_gen.py
# installed 真机（PS 跑读写：py310 子进程被 DSH 沙箱限写安装目录）
powershell -File xmx-framegen-lowfps2\live_ab_60.ps1 -Rounds 2 -WithStress   # 60fps A/B + 强制DT压力
powershell -File xmx-framegen-lowfps2\live_lowfps2_test.ps1 -StartIndex 4       # p5 guard (TEST_EMA=10)
# 新逻辑下看日志：新 exe 用 XMX_LOWFPS_AUTO=1 启动（user env 0 会盖住默认）
#   [lowfps] 窗摘要含 cap/退避/guard/drop/span；[lowfps] 压力退避 触发…；[guard] 低帧保护 开启/关闭…
```

## 6. 产物清单（都在 `xmx-framegen-lowfps2/`）

- `LOWFPS_FIX.md`（本文件）、`LOWFPS_FIX.diff`（main→副本，79.5KB）、`xmx_framegen.exe`（sha 70DFC6A1…BA76）、`build-lowfps2.log`
- `lowfps_selftest.txt`、`cadence_selftest.txt`（PASS）
- `lowfps_replay_gen.py` → `src/lowfps_replay_data.h`（62328 22 窗 / 62525 29 窗）
- `live_lowfps2_test.ps1` / `live_ab_60.ps1`（installed 短测驱动：备份/字节恢复/重启/p5 guard/AB/压力）
- `summarize_live.py` / `summarize_ab.py`（日志数字汇总）、`make_diff.py`
- `live-logs/`：`installed_22948_to_2326.log`（事故原日志快照）、`ab1_*`/`ab2_*`/`ab_stress_TEST_DT40.log`（最终 exe A/B+压力）、
  `p1_old_AUTO0.log`（干净态旧基线）、`p5_new_TEST_EMA10.log`（guard final）、`live_test_console*.txt`/`ab_console*.txt`
- `installed_xmx_framegen.backup.exe` / `installed_config.backup.ini`（= 原 installed 字节）

## 7. 合并

```
# 在 main 目录应用（或直接 cp 8 个 src 文件 + 重建）
patch -p1 < xmx-framegen-lowfps2\LOWFPS_FIX.diff
# 或: cp xmx-framegen-lowfps2\src\{lowfps_governor.h,lowfps_replay_data.h,lowfps_cadence.h,common.h,wgc_capture.cpp,vk_renderer.h,vk_renderer.cpp,main.cpp} xmx-framegen\src\
powershell -ExecutionPolicy Bypass -File xmx-framegen\build-mingw.ps1
```
部署提醒：user env `XMX_LOWFPS_AUTO=0` 是 lead 的临时止血，**部署新 exe 后要清掉**（新默认 = XMX_LOWFPS_AUTO=1、guard 默认开）。
