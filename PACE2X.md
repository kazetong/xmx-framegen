# PACE2X — 2x 档（~90–98fps @120Hz）的 present 节拍

日期：2026-12-21 · 子任务：`pacing2x-exp` · 副本：`xmx-framegen-pace2x`（从 main `xmx-framegen` robocopy，只有 `src/` 4 个文件改动）
基线：v11.10，exe SHA256 `BA2A95B03C5ECF1233FF366CA918148747062882EB501C275A3AD0BACA857A7C`（1,593,326 B）
候选：`xmx-framegen-pace2x\xmx_framegen.exe`，SHA256 **`B77D8A91F48C31BF1FECD1E0459A532DDB0D2E07C6A5B414A5922621068338BC`**（1,598,366 B）
补丁：`PACE2X.diff`（`src/lowfps_cadence.h` +21、`src/main.cpp` +85/−2、`src/vk_renderer.cpp` +82/−3、`src/vk_renderer.h` +20/−1；main / installed / release 未动）

---

## 0. 一屏结论

- **2x 档的毛病是「成对 burst + 对间空洞」**：`[pace]` 直方图里 **<4ms 占 35.8%**、**20–40ms 占 18.0%**、**>40ms 占 4.8%**（不是 8.3/16.7 均匀交替）。根因：worker 一次拿到 2 张
  present 请求，第一张的 `vkQueuePresentKHR` 返回后立刻提交第二张 → 同槽/相邻槽挤在一起；而 pair 到达间隔本身很抖（实测 mean 24.39ms、stdev 10.41ms），
  抖动被原样传给显示。
- **改法（`XMX_PACE2X`，默认开）**：present worker 在 `count==2` 的批里，**每张 present 之前先等到自己的 due**；
  `gap = src_interval_ms_ / 2`（主循环已经 `set_timing` 的 pair 周期一半：被 cap 截顶时 = `frames×D/2` = **D = 8.333ms（一个 120Hz 槽）**，
  fixed-2x 时 = ema_pair/2 ≈ 11ms）。**due = 本次实际开始时刻 + gap**：迟到（due 已过）就立即发、并从实际开始重锚，
  **绝不补发 burst**。即「两张帧至少隔一个槽、把 pair 的两张均分到时间轴上」。
- **ABBA live（`XMX_LOWFPS_CAP=2` 强制 2x、16s/档、RE9 前台，剔除 depth1 过渡的 3 窗；21 窗/臂）**：
  - `[pace] p90` **34.30 → 19.40 ms**（−43%）
  - `>12ms` **34.6% → 25.0%**（−9.6 pt）；`>20ms` **22.8% → 9.8%**；`<4ms` **35.8% → 0.0%**
  - `out` **84.8 → 86.8 fps**（+2.3%，未变差）；`[lat]` **64.0 → 56.5 ms**（更低）；`worker阻塞` **4.61 → 1.74 ms**
  - 两轮方向一致（b1→n1、n2→b2 都改善）。
- selftest：`--cadence-selftest` PASS（新 `[pacing2x]` 仿真：45fps → 间隔恒 11.111ms/out 90.00；60fps → 8.333ms 不退化；迟到 13ms → 下一张 +11.11ms 不 burst）、
  `--lowfps-selftest` PASS（fails=0）。exe 与 main 同源 make，无新增依赖/库。
- 风险/局限见 §5：只节拍 2 帧批；**默认模式（3X_CEIL=90，不设 CAP=2）的 A/B 见 §4.4**；未做 vblank 相位对齐/主观观感。

---

## 1. 先量：2x 的帧间隔到底长什么样（task 1）

### 1.1 逐帧 trace（新增，只在实验开）

给 `QueuePresentRecorded` 加了 env `XMX_PACE2X_TRACE=1` 的逐帧日志（**只诊断用**：每次 present 一行 + flush，会扰动）：

```
[p2x-job] t=<入队QPC秒> seq=<入队序号> count=<批大小> slot=<管槽>
[p2x] t0=<present调用开始> t1=<返回> dt=<距上次t0 ms> blk=<t1-t0 ms> w=1 seq=… k=<批内第几张> cnt=<批大小>
[lowfps-trace] … t=[…] tnow=<QPC秒>          # 仅 XMX_LOWFPS_TRACE=1，加 tnow 便于对表
```

- 文件：`bench/ab/bt_default_a_fulllog.log`（`xmx_framegen_basetrace.exe` = v11.10 + 仅 trace；
  默认模式、`XMX_LOG_VERBOSE=1;XMX_PACE2X_TRACE=1;XMX_LOWFPS_TRACE=1`，RE9 前台 ~99s，5586 个 present 事件）
- 解析：`bench/analyze_trace.py <log>`。

**稳态段（depth1 过渡后，55.2s，n=5336；含 2/3 帧分数节拍混合）**：

| 口径 | p50 | p90 | >12ms | >20ms |
|---|---:|---:|---:|---:|
| 全部 present 起点间隔 | 8.28 | 22.94 | 26.2% | 12.7% |
| **批内**（k>0） | 6.25 | 11.46 | 9.0% | 3.3% |
| **批间**（k==0） | 12.46 | 39.38 | 51.3% | 28.9% |

- 前段全 2x 的一片（seq 498–560，63 对 / 125 间隔；基线）：**p50 7.49、p90 38.30、>12ms 33.6%、>20ms 18.4%**；
  modal interval：0ms×827、8ms×624、7×444、9×427、6×398、10×395、11×198、1×173、5×161、17×150、2×139、3×125、16×122、12×115、4×93
  → **大量 0–4ms（背靠背）+ ~16/17 + ~39ms 的洞**，不是均匀步进。
- worker 的 `vkQueuePresentKHR`：blk avg 6.61 / p50 6.96 / p90 11.69 ms（>5ms 63.7%）→ 每次调用基本被 vblank 挡住，
  返回后 worker 立刻再调用下一张 → 两张挤在一起。
- pair 的**入队**间隔（job 到达）：mean **24.39ms**、median 23.97、**stdev 10.41ms**（n=1885）→ pair 交付本身就是
  「~40ms、~7ms 交替」的簇；这是 p90 高的另一个根因。**只在批内挤 vs 摊开**，能改的是「同对两张不要背靠背」。
- 65 个 2x 对的 trace（seq 498–560）里 `t` 推算的 pair 周期 EMA 约 24.1ms（t1≈0.345），但 EMA 逐对抖 0.29–0.43。

### 1.2 不开 trace 的 `[pace]`（A/B 稳态，`CAP=2`）

基线两轮合并的 `[pace]` 直方图（n=3574）：

| 桶 | <4ms | 4–10 | 10–20 | 20–40 | >40 |
|---|---:|---:|---:|---:|---:|
| 基线 | **35.8%** | 26.8% | 14.6% | **18.0%** | **4.8%** |
| 候选 | **0.0%** | 57.4% | 32.8% | 9.5% | 0.2% |

→ 基线是「背靠背两张（<4ms 1/3）+ 8–10ms + 16ms + 25–40ms」；候选把 <4ms 清零、20–40 砍半、>40 几乎清零
（间隔分布变成 8.3(4–10) / 16.7(10–20) / 25(20–40) 三个台阶为主，且不再两张粘在一起）。

---

## 2. 设计：2x 节拍器（present worker 内，due-based spacer）

代码在 `Renderer::Pace2xBeforePresent(frame, count)`（`src/vk_renderer.cpp`），在 worker 循环里每张
`QueuePresentRecorded` 之前调用；纯决策在 `lowfps_cadence.h` 的 `Pace2xDecide / Pace2xNextDue`（selftest 共用）。

```
gap_ms = 0.5 * src_interval_ms_                 // 主循环 set_timing() 已给的 pair 周期 / 2
gap    = gap_ms / 1000
t_enter = NowSeconds()
st = Pace2xDecide(t_enter, due, gap_ms)         // due<=0 视为 now；now<due→wait=due-now；否则 wait=0, late=now-due
if st.wait_ms > 0:  睡到 due（>1.5ms 用 Sleep(1)，最后 Sleep(0) 细等；进程已 timeBeginPeriod(1)）
t_start = NowSeconds()
due = t_start + gap                             // 用「本次实际开始」重锚 → 迟到绝不补 burst
（late>1ms 计数入 [pace2x]）
```

- **只对 `count==2` 的批生效**（`XMX_PACE2X=0` 完全回 v11.10 行为；需 present worker + FIFO；worker 关/非 FIFO 不启用）。
  3/4 帧的分数节拍批（原本就在填 120 槽）**不动**。
- **gap 的来源**：main 每对已调 `renderer.set_timing(src_interval_ms, display_interval_ms)`；在
  `lowfps_drive` 分支里 `src_interval_ms_` 就是 `lowfps_t_dt`：
  - `CAP=2` 被截顶（`last_capped`）时 `lowfps_t_dt = frames×D = 16.67ms` → **gap = D = 8.333ms**（120Hz 槽；两张帧至少隔一个槽）；
  - 未截顶（fixed-2x）时 `lowfps_t_dt = ema_pair_ms`（`XMX_LOWFPS_T_PAIR` 默认开）→ gap ≈ 11–12.5ms。
  - 实测候选 `[pace2x] gap` 均值 8.80 / 9.00ms（多数窗 8.33），主动等 avg 5.6–5.8ms/张，late(>1ms) 23–25%。
- **为什么是这个方向**：worker 的 present 返回点≈vblank；旧逻辑紧接着发下一张 → 同槽 burst。
  现在下一张目标 = 本次实际开始 + gap（≥一个槽 D 或半个 pair 周期），自然把 pair 的两张分到时间轴两侧；
  pair 到达抖动的「洞」仍在（受交付率约束），但不会再两张粘在同一个槽里，也不会把 25/40ms 的块叠起来。
- 环境：`XMX_PACE2X`（默认 1；0=关）、`XMX_PACE2X_TRACE`（默认 0；逐帧 trace，只诊断）。
  日志：启动一行 `[pacing2x] 开启（XMX_PACE2X=1, FIFO=1, worker=1；…）`；每 2s 窗一行
  `[pace2x] n=<张数> gap <均值> ms | 主动等 avg … ms | 晚(>1ms) k (avg … ms)`。

---

## 3. 改动清单（`PACE2X.diff`）

| 文件 | 改了什么 |
|---|---|
| `src/vk_renderer.h` | `PresentPaceStats` 加 `p2x_n / p2x_gap_ms / p2x_sleep_avg_ms / p2x_late / p2x_late_avg_ms`；`QueuePresentRecorded(..., job_seq, job_frame, job_count)`；`PresentJob.seq`、`present_job_seq_`；`Pace2xBeforePresent`；`pace2x_on_ / pace2x_due_ / p2x_*` 成员 |
| `src/vk_renderer.cpp` | Init：`pace2x_on_ = EnvFlag("XMX_PACE2X",true) && present_worker_on_ && present_mode_==0`、`[pacing2x]` 日志；`Pace2xBeforePresent` 实现（due spacer）；worker 每张前调用；`take_present_pace` 汇总 p2x 统计；`ResetRuntimeState` 清 due/统计；`QueuePresentRecorded` 加 `[p2x]` trace（`XMX_PACE2X_TRACE`）、`EnqueuePresentJob` 加 `[p2x-job]` trace + seq |
| `src/lowfps_cadence.h` | 纯逻辑 `Pace2xStep / Pace2xDecide(now, due, gap_ms) / Pace2xNextDue(actual_start, gap_ms)` |
| `src/main.cpp` | `--cadence-selftest` 新增 `[pacing2x]` 3 段仿真（45fps/60fps/late-13ms）；`[lowfps-trace]` 加 `tnow=%.4f`；`[pace2x]` 默认窗摘要行 |
| `bench/` | `run_ab.ps1`（拿锁→等 RE9 前台→逐档跑，kill 旧 xmx、恢复 config；**只释放自己的锁**；测后恢复 installed 实例）、`plans`、`ab_stats.py`、`summarize_ab.py`、`analyze_trace.py`、`mkdiff.py`、`run_selftest.py`、`fix_regex.py`、`build_then_ab.ps1`，原始日志 `bench/ab/*.log` |

未改：`src/` 其余文件、shaders、build 脚本、main 目录、installed（只临时替换过 → 测后恢复默认实例，见 §7）。

---

## 4. 验证

### 4.1 build + selftest

- `powershell -File xmx-framegen-pace2x\build-mingw.ps1` → 构建成功，exe sha 如上。
- `xmx_framegen.exe --cadence-selftest --cadence-selftest-out …` → **`[selftest] PASS (fails=0)`**
  （新增 `[pacing2x] 45fps … avg=11.1111 min=11.111 max=11.111 bad=0 (gap 11.1111) → out 90.00 fps`、
  `[pacing2x] 60fps: intervals n=179 avg=8.3333 bad=0`、`[pacing2x] late 13ms → wait=11.01ms`）。
- `--lowfps-selftest` → **`[lowfps-fix selftest] PASS (fails=0)`**
- 文件：`bench/cadence_selftest_after.txt`、`bench/lowfps_selftest_after.txt`、`bench/selftest_console.txt`。

### 4.2 ABBA live A/B（`XMX_LOWFPS_CAP=2` 强制 2x，`XMX_LOG_VERBOSE=1`，16s/档，RE9 前台）

四档顺序 **b1(旧) → n1(新) → n2(新) → b2(旧)**；每档等 `[lowfps] 本窗 输出≥70` 适配（depth1→3）后 settle 4s 再取 16s；
剔除适配前 3 个 depth1 过渡窗（out 39–41）。原始：`bench/ab/{b1_cap2,n1_cap2,n2_cap2,b2_cap2}.log(.meta.json)`。
汇总：`bench/ab_stats.py`。

| 组 | 窗 | out fps | render fps | 源 EMA | pace p90 | >12ms | >20ms | worker阻塞 | `[lat]` 均 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| b1 旧 | 11 | 84.8 | 42.4 | 44.8 | 34.29 | 34.5% | 23.1% | 4.56 | 64.62 |
| n1 新 | 10 | 86.3 | 43.0 | 45.8 | 20.34 | 26.2% | 10.7% | 1.70 | 57.03 |
| n2 新 | 11 | 87.2 | 43.5 | 42.7 | 18.55 | 24.1% | 9.0% | 1.77 | 56.08 |
| b2 旧 | 10 | 84.8 | 42.4 | 43.6 | 34.32 | 34.8% | 22.6% | 4.67 | 63.37 |
| **旧合并** | 21 | **84.8** | 42.4 | 44.2 | **34.30** | **34.6%** | **22.8%** | **4.61** | **64.02** |
| **新合并** | 21 | **86.8** | 43.3 | 44.2 | **19.40** | **25.0%** | **9.8%** | **1.74** | **56.53** |

（>12%/>20% 为按样本数合并：旧 1238/3574、旧 816/3574；新 916/3661、新 359/3661。lat 为窗均的均值；`[lat]` 最大窗均 97.2→88.5 / 93.7→90.8。）
直方图（合并）：旧 `<4:35.8% 4–10:26.8% 10–20:14.6% 20–40:18.0% >40:4.8%`；新 `0% / 57.4% / 32.8% / 9.5% / 0.2%`。
`[pace2x]`（新）：n1 gap 8.80、主动等 5.63ms、late 24.9%；n2 gap 9.00、主动等 5.82ms、late 23.1%。
`loop2-pair` 的 render 均值 10.09→9.43ms（n1）→ 主循环 RenderPair 没变慢。
注：n1 的 `fg_at_run1=deepseek harness` —— 前台在 16s 窗**最后**才被切走（`[focus] 失焦≥500ms` 在窗末），窗内数据有效；
剔除 n1 最后一窗后 9 窗：out 86.4、p90 20.1、>12ms 26.2%，与 10 窗一致。其余 3 档 fg 全程 re9。

### 4.3 其他观测

- `[lat]` 下降 ~7.5ms：pacer 让 worker 不再 immediate present 两张 → present/回槽更早完成 → 下一对的 acquire 不被堵；`worker阻塞` 4.6→1.7ms、`等图` 0.39→0.28ms。
- 源 EMA 两臂 44.2 vs 44.2 → 同期可比；out 反而 +2.3%（pacing 让 FIFO 队列/等图更顺）。
- 未观察到渲染失败/resize/退避异常（verbose 日志 checks）。

### 4.4 默认模式（3X_CEIL=90，不设 CAP=2）—— 也测了，但为混合 2/3 帧节拍

`bench/plan_default.json`（bd1 旧 → nd1 新 → nd2 新 → bd2 旧，14s/档，同 §4.2；剔 3 个过渡窗；原始 `bench/ab/*_default.log`，
`bench/ab_default_stats.txt`）。此档是 2x/3x 混合（帧直方图含 3×、4×；pacing 只作用在其中的 `count==2` 批，`[pace2x] gap`≈12ms = ema_pair/2）：

| 组 | 窗 | out | 源 EMA | p90 | >12% | >20% | worker阻塞 | 等图 | `[lat]` |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| bd1 旧 | 10 | 100.1 | 40.9 | 22.38 | 21.9% | 10.4% | 7.43 | 4.43 | 68.45 |
| nd1 新 | 10 | 102.9 | 43.0 | 15.30 | 25.1% | 4.3% | 6.77 | 5.12 | 67.45 |
| nd2 新 | 9 | 99.7 | 44.5 | 14.63 | 24.5% | 3.9% | 5.50 | 4.20 | 64.11 |
| bd2 旧 | 10 | 90.7 | 46.5 | 29.41 | 30.8% | 16.7% | 6.39 | 1.46 | 63.82 |

- **稳定改善**：p90 22.4→15.3（轮1）、29.4→14.6（轮2）；>20ms 10.4→4.3%、16.7→3.9%；worker阻塞 7.43→6.77 / 6.39→5.50。
- **out / lat 未变差**：out 100.1→102.9（源 40.9→43.0）/ 90.7→99.7（源 46.5→44.5，源更低还更高）；lat 68.45→67.45 / 63.82→64.11（±0.3ms，噪声内）。
- **>12ms 混合**：轮1 21.9→25.1%（源也高了 2.1fps、帧分布 2×542/3×380 变 2×486/3×442）、轮2 30.8→24.5%。两轮源 EMA 没对齐
  （源漂移 40.9→43.0 / 46.5→44.5）→ 默认档的 >12% 不能下结论；`[pace2x]` 的 late 39.6%/29.0%（gap≈12ms 时更难等到 due）。
- 结论：默认混合档 **p90/>20 明显改善、out/lat 不变差**；>12% 受源漂移与 2/3 帧混合影响不明确。要干净结论需锁定源 EMA 或只测 2x 档（§4.2 的 CAP=2 即纯 2x）。

---

## 5. 风险 / 局限 / 没做

1. **只处理 `count==2`**：3/4 帧的分数节拍批没有节拍（它们本来就在填满 120 槽，留待下一步验证是否也要）。
2. **gap 取自 `src_interval_ms_`**（main 的 `lowfps_t_dt`）：在 CAP=2 截顶路径它=16.67 → gap=D=8.33（槽节拍）；
   在 fixed-2x 未截顶路径它=ema_pair（逐对 EMA，抖 0.29–0.43 in t 值）。默认模式结果见 §4.4；若要更稳可把 gap 喂
   一个长 EMA（未做）。
3. worker 读 `src_interval_ms_` 没加锁（float，单字写；实践良性，`set_timing` 在主线程逐对写）。若要严格可用原子变量。
4. 睡眠精度：进程已 `timeBeginPeriod(1)`，Sleep(1)/Sleep(0) 细等；late(>1ms) 约 24%，即 1/4 张没等到 due（是设计：迟到不补 burst）。
5. **没有 vblank 相位对齐**（未用 DWM timing / display timing）：只在时间轴上均分，不保证落进某个具体 vblank 槽；
   显示端仍是 vblank 量化（8.33 的整数倍）。`[pace]` 是 present 调用时刻，不是 scanout 实测。
6. 只有 16s×4 两轮（21 窗/臂），样本短；源 EMA 两臂 44.2 对齐。无主观观感/长稳/热键/present=PACE 测试。
7. **未做**：默认模式以外的 `CAP=3/4`、MAILBOX/IMMEDIATE、worker=0 路径；`XMX_PACE2X_FRAC` 未实现（仅注释提及过，已删）。
8. 过程事故：1:46–1:49 曾发生锁被孤儿 runner 释放/抢占 + 多 xmx 实例并行（我的 `build_then_ab` 子 runner 未及时退出），
   那批 b1 数据作废；1:49 起已停掉孤儿并改用「只释放自己 owner 的锁」的 `run_ab.ps1`。干净数据从 1:49:53 起（§4.2）。

---

## 6. 复现

```powershell
# cwd = workspace 根；构建（~14–45s 增量）
powershell -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-pace2x\build-mingw.ps1
# selftest（不要 Start-Process -Wait；用 python subprocess）
py310\python\python.exe xmx-framegen-pace2x\bench\run_selftest.py
# live ABBA：自己等 RE9 前台 → 拿 tmp\gpu-bench.lock → 逐档；结束恢复 installed 默认实例
powershell -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-pace2x\bench\run_ab.ps1 -Plan 'bench\plan_ab.json' -FgWaitSec 600
powershell -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-pace2x\bench\run_ab.ps1 -Plan 'bench\plan_ab2.json' -FgWaitSec 600
# 分析
py310\python\python.exe xmx-framegen-pace2x\bench\ab_stats.py xmx-framegen-pace2x\bench\ab\b1_cap2.log ...
py310\python\python.exe xmx-framegen-pace2x\bench\analyze_trace.py xmx-framegen-pace2x\bench\ab\bt_default_a_fulllog.log
```

用户 A/B 回退：同一 exe 加 `XMX_PACE2X=0` 即 v11.10 的旧节拍；`XMX_LOWFPS_CAP=2` 强制 2x 做对照。

---

## 7. 测后状态 / 产物

- installed：`%LOCALAPPDATA%\xmx-framegen\xmx_framegen.exe` 全程未被替换（只有 `run_ab.ps1` 启动自己的副本 / 最后按 runner 逻辑
  启动 installed 默认实例）。`xmx-framegen-pace2x\bench\ab\` 有每档 log/meta；`bench\ab\progress.txt` 有时间线。
- main `xmx-framegen\` 未改（exe 仍 `BA2A95B0…7A7C`）。副本 exe：候选 `B77D8A91…38BC`、基线 `xmx_framegen_v1110.exe`（=BA2A…）、
  basetrace `xmx_framegen_basetrace.exe` `C7D85E6FDB87507B12074EFC5E623105F8E8307C9B378A10513685973AE0C2F0`（只加 trace）。
- 其它文件：`PACE2X.diff`；`bench/cadence_selftest_after.txt`、`bench/lowfps_selftest_after.txt`；`bench/ab/bt_default_a_fulllog.log`。
- 需要用户怎么配合：2x 档（源 EMA≥45.5 → 固定 2x / `XMX_LOWFPS_CAP=2`）默认即生效，**只需在 RE9 前台正常玩 30–60s**，
  看 `[pace]` 的 p90/>12ms 是否如上；若感觉卡顿/节奏不匀/延迟变差，用 `XMX_PACE2X=0` 做 A/B 回退并反馈。
  默认模式（3X_CEIL=90 不设 CAP）的对照数字见 §4.4（若已完成）。
