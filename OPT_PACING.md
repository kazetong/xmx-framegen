# OPT_PACING — opt3：swapchain 图数 env + t 用真实源帧时间戳 + 低帧保护（+ 1x 路径 fence 等待修复）

> **历史快照（原文 v8，2026-12-17）** — 结论仅代表当时版本；**当前 = v9，见 `README.md` §一**。
> 本文旧默认/旧 exe 已过时：v8 报告（swap 图数 / t 真实源 / 低帧保护）；guard 15/18.5、真 t 已默认；v9 `XMX_T_MODE=3` 为默认 t。保留作证据，勿按本文配当前版本。

> task-32 / pacing-impl，2026-12-17 00:11–00:23（UTC+8）。
> 基线：**`xmx-framegen-opt2`**（= v7 + WGC 有界 drain + `[grab]/[pace]` 打点 + `[lat]` 口径修正 + 画质 A 档），
> exe SHA256 `B90952B935F758A1941BEFC9D04A57E76DDCD050C7B4403B7B1B2A69CBFF0AE4`。
> 只改副本 **`xmx-framegen-opt3/`**（从 opt2 整目录复制）；main / opt / opt2 未动。
> 改动源文件：`src/main.cpp`、`src/vk_renderer.cpp`、`src/vk_renderer.h`（统一 diff：`OPT_PACING.diff`，345 行）。
>
> **最终 exe**：`xmx-framegen-opt3/xmx_framegen.exe`，1,401,434 B，
> SHA256 `D3D61A351A5EC728B68B4DC8B4A85D7A18FBF4ECBF48166A8CB9579FFB15BA4B`。
> Round-1 A/B 用的中间 exe（只差最后的「等槽 r」fence 修复）：`B80877435EA60CC3545512912419FC96DF47AEF151BDD91668C2B13498F2B35A`。
>
> 实测环境：`%LOCALAPPDATA%\xmx-framegen\` 目录跑（workspace 目录 WGC `CreateForWindow 0x80070005`，本机已知）；
> re9 pid 24700 一直在前台（Get-Counter re9 3D 89.6–94.1%，未 kill、未改游戏设置），120Hz，1920×1080；
> installed config 备份 `tmp/opt-pacing/config.orig.ini`（sha256 `29ceac8b…a596`，192 B），每 run 后逐字节恢复、结束核对一致；
> 持 `tmp/gpu-bench.lock`（与 early-investigate 串行）；config：`fg=1,mult=2,lag=2,present=fifo,capture=wgc,window=RESIDENT EVIL`。
> 数据：18s/run（5s 启动/编译 → 观察 18s → 8–9 个 2s 窗），**稳态 = 去掉第 1 个 2s 窗**，表内为 run 中位再取中位（括号=run 间 min–max）。
> Round-1：13 runs（00:11:20–00:16:45，exe B8087743）；Round-2 最终验证：5 runs（00:20:51–00:23:01，exe D3D61A35）。

---

## 0. 一屏结论（先看这 10 条）

1. **① swapchain 图数 env 已实现（`XMX_SWAP_IMAGES`，默认 8）**；A/B **8 vs 4 vs 5 vs 6 完全无差别**：
   渲染 32.05–32.58 fps（输出 64–65）、`[lat]` avg 86.2–88.0 / max 117–122 ms（run 间最高 125.7）、每对 loop 渲染 15.1–15.9 ms、
   CB1 wait 4.1–4.7 / age 40.2–41.7 ms、present 调用阻塞 avg 2.7–3.1 / max 37.9–40.2 ms、`>40ms` 间隔 27.5–28.5 个/2s、
   **acquire 等图 0.01 ms（max ≤0.19）**。→ **H3「8 张 FIFO bufferbloat」不成立**（至少本机 WDDM/FIFO 路径）：
   图数减到 4 既没降低 present 阻塞，也没把阻塞转移到 acquire。**默认保持 8**（env 保留可调，4 已验证可正常运行）。
2. **② t 改用本对两帧真实 `SystemRelativeTime` 差**：`t_step = display_interval / (cur_st − prev_st)`，
   要求上一对渲染的就是 prev 槽、且 dt ∈ [8,80] ms，否则回退 EMA（旧行为）；`XMX_T_REAL=0` 退回旧 EMA。
   实测（BASE）：per-pair dt **p50 16.7–20.9 ms / avg 30–31 ms**，而源 EMA 30.9–31.0 ms；
   旧 EMA 的 t_step≈**0.28**，新 t_step 平均 **0.36**（16.7 ms 的对→0.5，33 ms→0.25，50 ms→0.17）。
   旧 EMA 对这些**逐对**真实跨度的 |err| avg **54–60%**、p95 **111–120%**（比 pacing.md 的 13% 大得多：13% 是对 2s 窗均值，窗外逐对 dt 是 16.7/33/50 混合）。
   回退率 0–9/窗（中位 ~6.5/63 对 ≈10%，多为重复/异常 dt）。吞吐/延迟**无变化（预期）**；丝滑度只能靠目视/录像确认（本轮未做）。
3. **③ 低帧保护已实现**（Vela 式滞回）：源 EMA **< 15 fps → 直通 1x**（frames=1：不 warp、不 NPU 推理）；**≥ 18.5 → 恢复**；
   `XMX_FPS_GUARD=0` 关、`XMX_FPS_GUARD_LO/HI` 可调、`XMX_FPS_GUARD_FORCE=1/0` 强制（A/B 用）。
   当前状态源 EMA 33–40 fps → **自然触发 0 对**（`GUARD_OFF` 与 `BASE` 等价；`guard 本窗直通 0/66 对`）。
   强制打开：1x 输出、`[perf] 光流 0.00 / XMX 0.00`、无 `[ifnet-npu] 推理` 行、无 `[lat]`（没有 Finish）。
4. **额外发现并修掉一个 drain × 1x 的隐性卡顿**：强制直通（frames=1）时，**没新帧的轮次也在等刚渲完的槽 r 的 compute fence**
   （`渲前等槽r 1905 ms x41`，等 46 ms/次）→ 只跑 **21.75 fps**。修法：只有 `pending[r]`（真的要渲这一对）才 `TryWaitFence/WaitFence(r)`
   （`main.cpp:1263-1276`；不渲时槽 r 不会被复用，下一轮 pending 时再回收）。
   修后强制直通：**53.08 fps（52.5–53.65）**，`等栅栏 0.00`、栅栏 x0、present 间隔 p50 17.2 / p90 23.9 ms、present 阻塞 avg 0.02 / max 0.34 ms
   → **2.44×**。同一修复也覆盖 `mult=1`（v7 的 mult=1 是 51.55 fps）。
5. **无回归**：最终 exe（含 wait-skip 修复）FIN_BASE：渲染 **32.42**（32.35–32.50）fps、输出 64.75、
   `[lat]` 88.6（88.03–89.17）/118.06、CB1 wait 4.23、age 40.45、>40ms 27/2s、present 阻塞 avg 2.98/max 38.42；
   vs Round-1 BASE：32.28 / 64.5 / 86.16 / 118.55 / 4.26 / 40.15 / 27.5 / 2.89 / 37.88 → 差异在 run 间漂移内（±3%）。
6. **滞回切换路径验证**：`XMX_FPS_GUARD_LO=40, HI=45`（人为抬高阈值）使 1x↔2x 在 18s 内切换 on=13/off=12 次，
   无崩溃、无渲染失败、栅栏 x0；说明开关状态机与 pending 对 flush（`RenderPair(1)` 里 `FinishOneNpuPair` 收尾）正常。
   **默认阈值 15/18.5 离实际 33–40 fps 很远 → 不会抖**；把阈值调到接近真实源 fps 会抖（合理，勿那样配）。
7. **建议默认 = 当前 exe 的默认**：`XMX_SWAP_IMAGES` 不设（=8）、`XMX_T_REAL` 不设（=1 真实时间戳）、`XMX_FPS_GUARD` 不设（=1，15/18.5）。
   即：opt3 默认行为 = opt2 + 真实 t + 低帧保护 + 1x fence 修复；swap 图数保持 8。
8. **没解决/没做的**：present-all 的 burst 节拍（`<4ms` 62/2s + `>40ms` 27/2s、present 阻塞 max ~38 ms）**不随图数变化**；
   真正的节拍/延迟大头仍是 H2（一对两帧背靠背 present）+ FIFO；要动得走 P3b present stagger / P3c 时间驱动 60fps。
   t 的真实观感、真 2–6 fps 场景的 guard 触发（无法在不改游戏设置的前提下造出）未实测；见 §5。
9. **换图数/env 等风险低**：`XMX_SWAP_IMAGES` 只影响 swapchain 创建（clamp 到 `[minImageCount, maxImageCount]`，本机 min=2 max=16），
   4/5/6 已实跑无失败、无 acquire 阻塞；不改配置时 = 旧行为（8）。
10. 产物：本文件 + `OPT_PACING.diff` + `tmp/opt-pacing/pacing_runs/`（每 run `log.txt`/`meta.json`，汇总 `summary_runs.md`、`summary_groups.md/json`、`windows.csv`）
     + runner `tmp/opt-pacing/pacing_suite.ps1`、`cases_pacing*.txt`、analyzer `tmp/opt-pacing/analyze_pacing.py`。

---

## 1. 实现明细（file:line = opt3 当前文件行号）

| # | 改了什么 | 位置 | 环境变量 / 默认 |
|---|---|---|---|
| ① | `CreateSwapchain` 图数：旧 `max(min+1,8)` → 读 `XMX_SWAP_IMAGES`；>0 时用该值并 clamp 到 `[minImageCount, maxImageCount]`；日志 `[vk] swapchain 图片数=N (min=.. max=..，XMX_SWAP_IMAGES)` 与实际 `[vk] swapchain WxH, N 张` 都打印 | `src/vk_renderer.cpp:510-526`（日志 523-525） | `XMX_SWAP_IMAGES=4/5/6/7/8`，默认 8；`0/负/未设` = 旧行为 |
| ①b | `[pace]` 增加 **acquire（等图）整段耗时** 统计：`AcquireSwapImages` 内 QPC 包住整对 acquire → `pace_acq_ms_` → `take_present_pace` 输出 `acq_n/acq_avg_ms/acq_max_ms`；main 的 `[pace]` 行尾追加 `\| 等图 avg X / max Y ms (n=Z)` | `src/vk_renderer.cpp:1947-1958`（acquire）、`1979-1995`（take）、`src/vk_renderer.h:92-95, 301`；`src/main.cpp:1495-1501`（日志） | — |
| ② | 真实源间隔：main 记 `last_rendered_src_ts / last_rendered_slot`；对 pair r 取 `cur_ts=frame_src_ts[r]`、`prev_slot=(r+9)%10`，若 `last_rendered_slot==prev_slot && cur_ts>0 && last_rendered_src_ts>0` 且 `dt=(cur−prev)/1e4 ∈ [8,80] ms` → `src_ms_used=dt`；否则 EMA（`capture.source_frame_ms()`，DDA 用 `ema_dt`）。仍调 `renderer.set_timing(src_ms_used, 1000/display_hz)`（**t=display/src 语义与旧逻辑相同**，只换 src 估计；`FrameTimeStep` 未改） | `src/main.cpp:1331-1376`（计算+`set_timing`）、`1401-1404`（成功后记 last_rendered）、`897-907`（状态） | `XMX_T_REAL=0` → 全程旧 EMA；默认 1 |
| ②b | `[pace] t:` 打点（每 2s）：真实源间隔 p50/avg(n)、EMA、t_step avg、旧 EMA 逐对 \|err\| avg/p95/max、回退数/总对数、t_real/frames | `src/main.cpp:1503-1527`；窗口统计累加 `1337-1354` | — |
| ③ | 低帧保护（滞回）：`sfps=capture.source_fps()`（WGC 保留帧 0.8/0.2 EMA；DDA=0 → 不触发）。`!on && sfps<lo → on`（打 `[guard] 低帧保护 开启…`）；`on && sfps>=hi → off`（打 `[guard] 低帧保护 关闭… → 恢复 Nx`）；`on → frames=1`（在手动/自适应选完 frames 之后覆盖；RenderPair(frames=1) 走单帧透传：不 warp、不 NPU；pending 对先 Finish 收尾）。每 2s 打 `[guard] 低帧保护=on/off 状态=触发/正常 \| 本窗直通 a/b 对 \| 源 EMA … \| 切换 on/off` | `src/main.cpp:1301-1322`（状态机）、`897-907`（状态，rebuild/开关时重置）、`1528-1533`（日志） | `XMX_FPS_GUARD=0` 关；`LO=15`、`HI=18.5`；`FORCE=1/0` 强制 |
| ④ | **等槽 r fence 只在要渲时做**：`if (pending[r]) { TryWaitFence(r)/WaitFence(r) }`；原来每轮都等（没新帧时 r 是刚渲完的槽 → 白等 ~46 ms） | `src/main.cpp:1262-1277` | 无 env（修复，默认生效）；不影响 2x 正常路径（该等待原本就是 0 次/0 ms） |
| ⑤ | 启动打一行 `[pacing] t_real=… 低帧保护=… (lo/hi/force) \| XMX_SWAP_IMAGES=…`；rebuild/toggle 时清 guard/t 统计状态 | `src/main.cpp:828-859`、`1080-1090`、`1132-1134` | — |

说明：t 的 `[lat]`/`[pace]`/CB1 等既有字段**未改语义**；`[main] 渲染` / `[capture]` / `[loop]` / `[fence]` 行格式未改（旧的 ab_run 解析仍可用）。
新行只有 `[pacing]`、`[pace] t:`、`[guard]` 以及 `[pace]` 行尾追加的 `等图 …`。

### 1.1 低帧保护细节

- 阈值判断用 `capture.source_fps()`：WGC = `wgc_capture.cpp` 的 `src_frame_ms_` 0.8/0.2 EMA（只喂保留帧，drain 下≈实际喂给渲染的源帧率）。
  当前 opt3 live：EMA 33–40（保留帧 ~65/2s）但「新帧+丢帧 ≈ 50–52/s」→ 真实源 ~50 fps；EMA 被 drain 压低了。
  所以默认 15/18.5 只在**交付帧率真的崩到 <15**（2–6 fps 场景）才触发；在 35–50 fps 正常状态不会误触（实测 0 对）。
- `frames=1` 后 `last_frames=1`，`[main] 渲染 … -> 输出 1x`；`update_stats` 面板同。
- 进入 guard 时若 NPU 异步队列里还有 pending 对：`RenderPair(1)` 会先 `while (npu_q_n_>0) FinishOneNpuPair()` 把旧对收尾（present 出去），再走单帧 path。
- 退出 guard：`have_prev_` 仍为 true（1x path 也 `RecordPrevCopy`），prev 就是最后一个透传的真实帧；下一对正常 2x。
- `XMX_FPS_GUARD_FORCE=1`：进入时打一次 switch on，一直 `guard_now=true`（不看 EMA）；`=0`：强制关（`lowfps_guard_on=false`）。
- **未做**：guard 期间不额外降 `mult`/不改变 `present`；不在 guard 时降低采样/关 overlay。guard 只做「直通不插帧」。

### 1.2 ④ 的机制（为什么 1x 直通曾只有 21.75 fps）

- `[loop]` 等栅栏 22 ms/iter（86 iter/2s），`[fence] 渲前(等槽r) 1905 ms x41 次` → 每次 46 ms；`[pace]` present 间隔 p50 49.7 ms（= 20 fps）。
- 序列：t 抓帧→渲 slot r（sync 1x path：compute CB `si[0]` 带 `fence_[r]`，present CB `si[1]` 带 `present_fence_[r]`，present 1 张）；
  下一轮没新帧（drain 把池抽干了 + 1x 循环比源快时）→ `r` 不变（`pipeK` 未增）→ 旧代码仍 `TryWaitFence(r)` 失败 → `WaitFence(r)` 等**刚渲完那对**的 compute fence → 它排在 FIFO present 后面 ~46 ms 才 signal。
  v7 的 mult=1 能跑 51.5 fps 只是因为「每轮恰好有新帧 → r 每轮加 1」，这个等待碰巧没撞上（它的 `[fence] 渲前等槽r` 也 ~40 ms/次 ×40）。
- 修复：`pending[r]==false`（这轮不渲）时不等 r 的 fence。此时不 SetSlotTexture / 不 RecordPrevCopy / 不 acquire，槽 r 不复用；
  下一轮 `pending[r]` 时再 `TryWaitFence(r)`（槽 r 上一次渲是 10 对之前，早完成）→ `WaitFence` 0 次（实测 `[fence] … x0`）。
  fence 的 `RetireComputeFence`（读 GPU 时间戳累加 `[perf]`）延后到下次渲该槽前/rel 回收时做，不丢统计
  （guard 下 `[perf]` 正常：光流 0.00 / XMX 0.00 / 合成 0.16 ms）。
- 安全性：2x 异步路径 `RenderPairNpuAsync → StartNpuPair` 本身有 `fence_pending_[slot] → WaitFence(slot)` 防呆；本次只把 main 的等待条件收紧。2x 实测 `[fence] x0`（与修改前一致），无回归。

---

## 2. 测量方法 / 口径（与 opt-ab、early 一致）

- runner：`tmp/opt-pacing/pacing_suite.ps1`（改自 early 的 PS suite；py310 子进程写 installed 目录会 PermissionError，所以用 PowerShell 写 config/起 exe）。
  每 run：改 installed config → `cmd /c start "" xmx_opt3.exe`（cwd=installed）→ 等 `[main] 运行中` → 观察 18 s → `Stop-Process` 只杀自己的 PID → 立即逐字节恢复 config → 日志切片 → `pacing_runs/<name>/`。
  exe：`xmx-framegen-opt3/xmx_framegen.exe` → `%LOCALAPPDATA%\xmx-framegen\xmx_opt3.exe`（结束后已删）。
- 解析：`tmp/opt-pacing/analyze_pacing.py`（`run_pacing_ab.py` 的 `parse_run/summarize`）→ 每窗一行 `windows.csv`，每 run 稳态中位 `summary_runs.md`，按 case 分组中位 `summary_groups.md/json`。
- 稳态 = 去掉每 run 第 1 个 2s 窗（启动/首帧/池填充瞬态）；每 run 7–8 个稳态窗。
- `[main] 渲染` 的 `呈现/单帧` 是 2s 边界末样本，只用 `[loop] 渲染 × iters / pairs` 作每对均值；`[lat] avg/max` 的原义未变（Finish 那对 WGC st → RenderPair 返回）。
- 吞吐：`render fps`、`out fps = render×mult`、`src fps` 是 `[capture] 源窗口` EMA；`新帧` = `[capture] 新帧/2s`（保留帧）；`drain dropped` = `[grab]` 窗内丢。
- 环境/噪声：re9 全程跑（GPU mid-run 采样 re9 86–91%，gpu_before/after 91.6/89.6%）；各 case 按轮交错（Round-1：BASE,SW4,SW5,SW6,TEMA,GUARD_OFF,GUARD_FORCE → 再 BASE,SW4,SW5,TEMA,SW4TEMA,SW4TEMA）；无其它 xmx 同时跑（锁）；单次 2s 窗源 fps 抖动大（30–40），所以看多窗中位 + 重复。

---

## 3. A/B 结果

### 3.1 Round-1（exe `B8087743`，13 runs；稳态窗中位的中位，括号 run 间 min–max）

| case（env） | n | 渲染 fps | 输出 fps | 源 EMA | [lat] avg | [lat] max | loopR/对 | CB1 wait | age | >40ms/2s | present 阻塞 avg/max | 等图 avg/max | 结论 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| **BASE**（默认：swap8,t real,guard on） | 2 | 32.28 (32.1–32.45) | 64.5 | 36.98 | 86.16 | 118.55 | 15.46 | 4.26 | 40.15 | 27.5 | 2.89 / 37.88 | 0.01 / 0.12 | 基线 |
| **SW4** `XMX_SWAP_IMAGES=4` | 2 | 32.33 (31.9–32.75) | 64.5 | 32.42 | 87.78 | 117.40 | 15.52 | 4.14 | 40.70 | 27.75 | 2.97 / 38.88 | 0.01 / 0.06 | 无差别 |
| **SW5** `=5` | 2 | 32.15 (31.95–32.35) | 64.25 | 34.85 | 87.16 | 121.84 | 15.14 | 4.25 | 41.65 | 27.75 | 2.71 / 38.14 | 0.01 / 0.06 | 无差别 |
| **SW6** `=6` | 1 | 32.05 | 64.0 | 30.70 | 88.04 | 117.50 | 15.89 | 4.69 | 40.60 | 28.5 | 2.89 / 38.69 | 0.01 / 0.03 | 无差别 |
| **TEMA** `XMX_T_REAL=0`（旧 EMA） | 2 | 32.38 (32.1–32.65) | 64.5 | 34.65 | 86.59 | 119.98 | 15.54 | 4.62 | 41.10 | 27.75 | 2.86 / 38.22 | 0.01 / 0.07 | 无差别（预期） |
| **SW4TEMA** `=4,T_REAL=0` | 2 | 32.58 (32.35–32.8) | 65.0 | 35.55 | 87.55 | 117.90 | 15.99 | 4.06 | 40.20 | 27.5 | 3.14 / 40.16 | 0.01 / 0.09 | 无差别 |
| **GUARD_OFF** `XMX_FPS_GUARD=0` | 1 | 31.80 | 64.0 | 33.10 | 88.13 | 118.26 | 15.92 | 4.94 | 41.40 | 28.0 | 2.86 / 41.85 | 0.01 / 0.05 | 与 BASE 同（guard 未触发） |
| **GUARD_FORCE**（修复前，`FORCE=1`） | 1 | **21.75** | 22.0 (1x) | 20.75 | — | — | 0.86 | — | — | 41.0 | 0.06 / 0.76 | 0.01 / 0.04 | **1x fence 卡 46ms；已修，见 3.2** |

附：`× 等图` 在 4/5/6 张下都是 0.01 ms → acquire 没接住 present 的阻塞；swap 图数不改变任何指标。
（Round-1 的 `[vk] swapchain 图片数=` 分别为 8/4/5/6，实际 `[vk] swapchain 1920x1080, N 张` 也一致。）

### 3.2 t 的对比（Round-1；`[pace] t:` 窗口统计的中位）

| case | per-pair 真实 dt p50 / avg ms | 源 EMA ms | t_step avg | 旧 EMA 逐对 \|err\| avg / p95 / max | 回退/总对（中位） |
|---|---|---|---|---|---|
| BASE（t real） | **16.7 / 30.98** | 30.98 | **0.36** | **58.9% / 112.7% / 119%** | 6.5 / 63 |
| SW4（t real） | 20.85 / 30.95 | 30.95 | 0.35 | 53.8% / 112.9% / — | 6.5 / 64 |
| SW5（t real） | 18.77 / 31.25 | 31.25 | 0.35 | 56.1% / 115.3% / — | 6.0 / 64 |
| SW6（t real） | 16.7 / 31.20 | 31.20 | 0.36 | 55.8% / 119.3% / — | 8 / 65 |
| **TEMA（旧 EMA）** | 18.77 / 30.90 | 30.90 | **0.28** | 56.3% / 112.6% / — | 6.5 / 64 |
| SW4TEMA（旧 EMA） | 16.7 / 30.73 | 30.73 | 0.28 | 56.9% / 113.3% / — | 4.0 / 66 |

- 同一对帧的「真实跨度」= `cur_st − prev_st`：drain 下常在 16.7 ms（相邻保留）或 33/50 ms（跳过 1–2 帧）之间跳；EMA 30.9 ms 只是均值。
  旧公式 `t_step=display/EMA=8.333/30.9=0.27–0.28`：对 16.7 ms 的对，正确是 0.5（差 −44%）；对 50 ms 的对，正确是 0.167（差 +68%）。
  新公式逐对用实际 dt → t_step 0.5 / 0.25 / 0.17，**与所插两帧的实际时间跨度匹配**（语义仍是 t=display/src，见 §1）。
- t 只影响合成帧内容时间（interp `tt`/`fk`/`net_t`），不改变 NPU/GPU 工作量 → 对 fps/lat/pace 无影响是预期；**丝滑度/速度感需要目视或高速录像确认（本轮无）**。
- 回退（dt<8 或 >80 或 prev 槽不连续）中位 ~6.5/63 对（≈10%）；回退时用 EMA（同旧行为）。若要进一步降回退可放宽到 [4,100] 或对重复帧用上次有效 dt；本轮未做（保守）。
- 注意与 pacing.md 的 13% 不是同一口径：13% 是「2s 窗实际 fps 均值 vs EMA」；这里是「每一对的真实跨度 vs EMA」。EMA 差不多等于 avg(dt)，但逐对误差很大 → 正是要改的原因。

### 3.3 低帧保护 / fence 修复（Round-2 最终 exe `D3D61A35` vs Round-1 修复前 `B8087743`）

| case（exe） | n | 渲染 fps | 输出 | 源 EMA | [lat] avg/max | CB1 wait / age | 等栅栏/iter | 栅栏(渲前) | present p50/p90 | present 阻塞 avg/max | >40ms/2s | NPU/infer | 本窗直通 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| GUARD_FORCE 修复前（B8087743） | 1 | 21.75 | 1x 22 | 20.75 | — | — | 22.14 ms | 1905 ms x41 | 49.8 / 51.3 | 0.06 / 0.76 | 41 | 无 | 353/353 对 |
| **FIN_GUARD_FORCE**（D3D61A35） | 2 | **53.08 (52.5–53.65)** | 1x 53.25 | 54.25 | — | — | **0.00 ms** | **0.0 ms x0** | **17.2 / 23.9** | **0.02 / 0.34** | 2.0 | 无（`[perf] 光流 0.00/XMX 0.00`） | 108/108 对/窗（全直通） |
| **FIN_BASE**（D3D61A35，guard on） | 2 | 32.42 (32.35–32.5) | 2x 64.75 | 32.73 | 88.6 / 118.06 | 4.23 / 40.45 | — | 0.0 x0 | 4.22 / 48.4 | 2.98 / 38.42 | 27.0 | infer 3.25 / CB1 4.23 | 0 / ~65 对/窗 |
| Round-1 BASE（B8087743） | 2 | 32.28 | 2x 64.5 | 36.98 | 86.16 / 118.55 | 4.26 / 40.15 | — | 0.0 x0 | 4.25 / 48.06 | 2.89 / 37.88 | 27.5 | 3.25 / 4.26 | 0 |
| **FIN_GUARD_NAT** `LO=40,HI=45`（D3D61A35） | 1 | 41.0 | 1x/2x 混合 | 39.75 | 78.13 / 134.41 | 5.07 / 37.3 | — | 0.0 x0 | 9.25 / 48.19 | 1.92 / 39.5 | 22.5 | 有（2x 段） | on=13 / off=12 次切换；~49/83 对/窗直通 |

- FIN_GUARD_FORCE 的 `[guard]` 每窗都是 `状态=触发 本窗直通 106/106 对 | 切换 on=1 off=0`；`[pacing] … force=1`；无 `[lat]`、无 `[ifnet-npu] 推理` 行。
- FIN_GUARD_NAT 是**人为把阈值抬到 40/45**，1x 时源 EMA 会被拉到 45–57（1x loop 快→抓到的保留帧多），于是反复 on↔off（约 1 次/2–3 对）。
  证明：滞回状态机、on 时 flush pending NPU 对、off 后恢复 2x 都 OK（无失败、无 fence 卡）；**不是推荐配置**。
- 默认 `LO=15/HI=18.5` 时：全部 BASE 窗 `本窗直通 0/66 对`、`切换 on=0 off=0`；`GUARD_OFF` 与 BASE 无差别 → 默认对当前 33–40 EMA 状态零干预。
- FIN_BASE 与 Round-1 BASE 的差在漂移内（渲染 +0.4%、[lat] +2.8%）；fence 修复只在「pending[r]==false 且 fence 本来还没 signal」时省去等待，2x 正常路径该等待原本 x0/0.0ms → 无行为变化。
- 真 2–6 fps 场景：本轮没能造出（不能改游戏设置/无法让 re9 掉到 2–6 fps）。按代码：EMA<15 触发后 frames=1；1x 路径的 loop 上限实测 ≥53 fps（源 50+ 时），所以 2–15 fps 源都能 1x 直通。
  1x pending 对在进入 guard 时 `FinishOneNpuPair` 收尾（最多 depth−1=2 对旧合成，约几十 ms 后停止插帧）。

---

## 4. 判读 / 机制

- **swap 图数（H3）**：4 张时 `[vk] swapchain 1920x1080, 4 张`；acquire 0.01 ms（没被卡），而 present 阻塞的 avg≈2.9 / max≈38 ms、`>40ms` 间隔 ≈27/2s 与 8 张完全一样 → present 阻塞**不是** swapchain 图数限制的（至少本机 FIFO/WDDM：图够用时队列深度不由 image count 决定）。
  所以「8 张 × 8.33ms ≈ 67ms bufferbloat」这个解释在本机复现不了；**不要再往图数上做**。env 留着（4/5/6 已验证），默认 8。
- **present burst 仍在**：每窗 `<4ms` 62 个（成对背靠背）+ `20–40ms` ~20 + `>40ms` 27 个（= 对间隔 1.5–2+ refresh），一个对 ~31 ms（32.2 fps）。present 调用阻塞 max 37–40 ms 不定期发生在成对 present 里（FIFO 等 vblank），avg 2.9 ms。
  要动是节奏层（P3b stagger / P3c 时间驱动 60fps）的活，不是本 task 的 env。
- **t**：见 §3.2。真实 dt 的 p50 16.7ms 说明「源实际交付 ~50/s，drain 后喂给渲染 ~32/s」；用 EMA 的 31ms 给 16.7ms 的帧对算 t 会恒定偏大 1.7 倍（t 从 0.5 变 0.28）→ 这次改成逐对实际值。注意每次回退 EMA 时仍是旧行为。
- **guard**：默认阈值应保持 LO=15 / HI=18.5。drain 下 `源 EMA` 不是真源 fps（保留帧 EMA），但它是「交付给插帧器的源率」的合适代理：真正的 2–6fps 崩溃会让它跌破 15；当前 33–40 离阈值很远。若把阈值抬到 ~40 会像 FIN_GUARD_NAT 那样频繁切换（1x→EMA 升→off→2x→EMA 降→on），**不要**。
- **fence 修复**：drain 与 1x 同步路径的交互 bug（非本 task 引入，v7 mult=1 也靠「每轮都有新帧」侥幸；opt2 drain 抽干池后暴露）。修后 1x/guard 才能真的 53 fps 而不是 21.75 fps；对 2x 路径无影响（实测 no-regression）。

---

## 5. 风险 / 限制 / 下一步

**风险**
1. `XMX_T_REAL` 默认开：极端水印/重复帧（dt<8ms）或长 stall（dt>80ms）回退 EMA；回退 ~10%（中位 6.5/63 对）→ 这些对仍是旧的 0.28。若用户目视觉得「速度感」变差，可 `XMX_T_REAL=0` 一键回旧；或后续放宽 dt 窗口。
2. guard 默认开：只对 WGC（`source_fps()>0`）生效；DDA 模式 `source_fps()==0` → 不触发（保持旧行为）。若将来 DDA 也要保护，需要用 `ema_dt` 或新指标（本轮未做）。
3. guard 的 EMA 是「保留帧 EMA」：若 drain 丢帧极端到保留率 <15 fps（即使真源 50fps），会触发直通——但此时循环本身已 <15fps，直通反而合理（避免 852ms age 插帧）。当前实测保留 32–42fps，未触发。
4. `XMX_FPS_GUARD_FORCE` 仅测试用，正常不设。
5. 4/5/6 张 swapchain 实际跑过无失败；但只在 1920×1080/该驱动下验证，别把它当跨机结论。
6. **所有结论来自同一台机器同一时段**（re9 90% GPU、120Hz、WGC 零拷贝、drain 默认开、画质 A 档默认开）。跨时段绝对值会漂（见 AB.md）：只与同期 BASE 比。
7. 未做目视/录像/240fps 拍摄：t 与 guard 的观感收益、present burst 的显示端真实节拍都未测；本轮给的是日志指标与行为验证。

**下一步（若 lead 继续）**
- 用最终 exe 让用户/lead 目视 A/B `XMX_T_REAL=1 vs 0`（同一场景，看速度脉冲/鬼影）；看 `[pace] t` 的 dt 分布是否与预期一致。
- 真低帧保护：可在 `--mult 1` 或人为让源掉帧（改游戏设置由用户决定）时验证 EMA<15 的开启/恢复；或用一个小的 `XMX_FPS_GUARD_LO=45` 临时触发。
- present burst：P3b「synth 后隔 ~1 vsync 再 present real」/ P3c 时间驱动 60fps（120/2）——本 task 的 swap 图数实验已排除 bufferbloat 这条简单路。
- 可选：把 `[pace]` 的 `acq_avg/max` 并入 lead 的总表；把 t 的 dt 分布（hist 而非 p50/avg）加进 `[pace] t` 以便离线精确算 t_err 直方图。

---

## 6. 复现命令（workspace 根）

```powershell
# 构建（只编 opt3）
powershell.exe -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-opt3\build-mingw.ps1
# 结果: xmx-framegen-opt3\xmx_framegen.exe  sha256 D3D61A35…BA4B

# A/B（PowerShell suite；自己拷 exe→installed\xmx_opt3.exe、持 tmp/gpu-bench.lock、改/逐字节恢复 installed config）
powershell.exe -NoProfile -ExecutionPolicy Bypass -File tmp\opt-pacing\pacing_suite.ps1 `
  -CasesFile tmp\opt-pacing\cases_pacing.txt -Seconds 18 -GpuSample -LockTimeoutSec 900
# 最终验证（wait-skip 修复后）：
powershell.exe -NoProfile -ExecutionPolicy Bypass -File tmp\opt-pacing\pacing_suite.ps1 `
  -CasesFile tmp\opt-pacing\cases_pacing_final.txt -Seconds 18 -GpuSample -LockTimeoutSec 900

# 分析（读 pacing_runs/*/log.txt，写 summary_runs.md / summary_groups.md/json / windows.csv）
py310\python\python.exe -X utf8 tmp\opt-pacing\analyze_pacing.py
```

产物/证据位置：
- `xmx-framegen-opt3/OPT_PACING.md`（本文件）、`xmx-framegen-opt3/OPT_PACING.diff`
- `tmp/opt-pacing/pacing_runs/<run>/{log.txt,meta.json}`、`summary_runs.md`、`summary_groups.md|json`、`windows.csv`
- `tmp/opt-pacing/pacing_suite_console_round1.log`、`pacing_suite_console_final.log`、`pacing_session_ps_round1.json`、`pacing_session_ps.json`
- 脚本：`tmp/opt-pacing/pacing_suite.ps1`、`cases_pacing.txt`、`cases_pacing_final.txt`、`analyze_pacing.py`、`run_pacing_ab.py`（早期 python 版，留作解析库）
- installed：测试用 `xmx_opt3.exe` 已删；config 恢复为 `29ceac8b…a596`（fg=0,mult=2,lag=2,fifo,wgc）；`xmx_early.exe`（early 的）未动；无 xmx 进程残留；锁已释放。

## 7. 未改 / 确认没碰

- `xmx-framegen/`、`xmx-framegen-opt/`、`xmx-framegen-opt2/`、`xmx-framegen-optq/`、`tmp/opt-ab/`、`tmp/opt-pacing/early/` 未改。
- 未改 re9 / 游戏设置；未 kill re9。
- opt3 `config.ini` 未改（仍是 opt2 副本里的原内容；live 用 installed config，通过 env 切 case）。
- 画质 shader（interp.frag 等）未改；drain 逻辑未改；NPU 异步/early Finish 未改。
