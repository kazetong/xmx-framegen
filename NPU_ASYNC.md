# NPU IFRNet 异步流水线（NPU_ASYNC）— 实施与验证

> **历史快照（原文 v5，2026-12-16）** — 结论仅代表当时版本；**当前 = v9，见 `README.md` §一**。
> 本文旧默认/旧 exe 已过时：之后 v6 lag 3→2、v8 早 Finish 默认关/drain、v9 NPU async+staging+defer auto 已取代本文默认。保留作证据，勿按本文配当前版本。
> 原副本 `xmx-framegen-async/` 已合并进主项目；v5 的 depth=3 延迟 +2 对（~33ms）已被 v6 的「快时 +1 对 / 忙时 +2 对」取代（v9 默认 depth=3、早 Finish off）。

副本：`xmx-framegen-async/`（从 21:10 的主项目 `xmx-framegen` 复制，只改副本）。
目标：修「GPU 被游戏占用时 NPU 同步桥塌到 20–30 对/s」——把每对帧 `submit CB1 → vkWaitForFences` 的
同步等待从关键路径上拿掉。

> **最终方案（A，lead 确认）**：`depth=3` 的 pending FIFO 流水线（Start 当前对 → Finish 最老 pending 对）。
> 源码 = `src/vk_renderer.h/.cpp` + `main.cpp` 一行 (`cfg.capture_lag = g_lag;`)；备份 + sha256 在
> `backup-npu-async/`。另一路 session 曾在副本里写 `InferStart/InferWait` + BEGIN/FINISH 设计（21:13–21:17），
> 已由 lead 确认弃用；当前副本已无那些改动（`ifnet_npu.*` 与主项目一致）。

---

## 0. 结果摘要

| 项 | 同步 MVP（原） | **异步（本改动）** |
|---|---|---|
| 桌面 DDA live（120Hz，12s） | 60.0 对/s → 2x 120 fps | **60.0 对/s → 2x 120.0 fps**（`async-live-3`，6/6 样本） |
| `[ifnet-npu]` CB1 wait（稳态） | **4.5–5.5 ms**（每对都等） | **0.00 ms**；提交→wait 间隔 **33.3 ms**（=2 对时间，depth=3） |
| infer（`ov_infer_request_infer`） | 3.1–3.4 ms | 3.1–3.3 ms（不变） |
| `[perf]` 光流 / XMX / 合成 / 合计 | 2.1 / 1.7–2.4 / 5.5–6.0 / 10.0 ms | **0.7 / 1.8–2.2 / 4.2–4.3 / 6.7–7.2 ms**（合成=CPU finish epoch，见 §4） |
| bench（`bench=1`，`[ifnet-bench]`） | 4.04 ms（中位） | 4.71 ms 单次（当时 GPU busy 20%，噪声；bench 路径未改，见 §5.2） |
| DDA `--window` 参数 | — | 60→120，CB1 wait 0.00，age 33.3 ✓ |
| 游戏重载场景（真游戏） | 20–30 对/s | **60→120fps（lead 后续真游戏 RE9 复测：WGC 零拷贝 1282×759、mult=2、48s/24 窗口平均 ~56 对/s→111fps、峰值 62→124）**；见下方「回填」 |
| re9 运行中（非受控，DDA 源只有 ~20 新帧/s） | — | depth=3：18.8–19.7 对/s，**CB1 wait 0.00**，age 101.8ms，infer 3.3–4.3ms；depth=2：19.2 对/s，wait 0.00，age 50.8ms。**等待已消除，吞吐=源帧率（源限制）**；但该时段源帧率本身只有 ~20/s（DDA 新画面 40 次/2s），不能当吞吐对照 |

**原理**：同步版 `CB1` 排在「上一对的 CB2/present CB」后面，`vkWaitForFences` 立刻等它 → 等待 = 队列延迟。
异步版把 CB1 提前提交（排在上一对 present 之前），并且**隔 2 次 RenderPair（≈2 对时间）才 wait 它的 fence**
→ 队列延迟被 2 对时间吸收。DDA 实测：wait 4.5–5.5ms → **0.00ms**（提交→wait 33.3ms）。

> **回填（lead 后续受控复测，真游戏）：** RE9 真游戏（WGC 零拷贝 1282×759、`mult=2`）**60→120fps**：
> 48s / 24 窗口平均 **~56 对/s → 111fps**、峰值 **62→124**（偶有 45–55 的窗口）；GPU 占用 **3d 2.9% + neural(NPU) 16.9%**。
> 即 v5 的异步流水线把真游戏吞吐从同步的 20–30 对/s 修到了 60→120。来源：`README.md` §一/§十二、`docs/IFRNET.md` §7。

---

## 1. 设计（depth=3 pending FIFO；Start→Finish）

### 1.1 每次 `RenderPair(frames>1, slot)`（`RenderPairNpuAsync`）
```
0) pending_present_（上一轮 Finish 留的最后一帧）→ vkQueuePresentKHR        [原逻辑]
1) if (present_pending_[slot]) 等 present_fence_[slot]（复用该槽的 present 资源）[原逻辑]
2) Start 当前对：
     录 CB1 到 cmd_[slot]：reset query pool, ts0,
       host barrier(D3D11 共享显存), ts4,
       RecordIfnetNpuIn（npuin: uPrev/uCur → in-buf）,
       ts5, ts1,
       prev copy（capture_image_[slot_tex_[slot]] → prev_image_[slot]）+ TransitionImage,
       ts2 (BOTTOM),
     vkQueueSubmit(CB1, fence_[slot])，**不等待**；入 pending FIFO（记录 frames / pc / t_step /
       t_base / t_submit）；fence_pending_[slot]=true。
3) 若 pending 数 > depth-1 → Finish 最老的一对（见 1.2）。
4) return。
```
**每次最多 Finish 一对**（infer 3.3ms 阻塞），正好抵消每次 Start 的 1 对；稳态 pending 数 = depth-1 = 2。

### 1.2 `FinishOneNpuPair()`（FIFO 取最老 pending）
```
1) 等 CB1 fence（2 次调用前提交 → 稳态 0.00ms）；age = now - t_submit（33.3ms）
2) CPU infer：in-buf → IfnetNpu::Infer → out-buf（失败 → out4 清零，同同步版；dump 逻辑保留）
3) 重录 cmd_[slot] 为 CB2：RecordIfnetNpuOut + ts3(BOTTOM)
4) acquire 本对 frames 张 swapchain 图（sem_acquire_[slot][i]）——原逻辑在 RenderPair 开头，现推迟到此
5) 录 present CB（cmd_present_[slot]）：用 Start 时快照的 P.pc / P.t_step / P.t_base 算各帧 t
6) submit CB2（signal sem_compute_done_[slot] + fence_[slot]）→ submit present CB
   （wait comp_done + acquire sem；signal sem_render_[slot][i]）→ present_pending_[slot]=true
7) vkQueuePresentKHR 前 frames-1 帧；最后一帧存 pending_present_（下一次 RenderPair 开头 present）[原逻辑]
8) 累计统计 + 出队（npu_pending_[slot].active=false → NpuSlotPending=false）
```
时间戳（与同步版同约定）：`0=CB1 start, 1=npuin end, 2=CB1 end(prev copy), 3=CB2 end(npuout), 4/5=npuin 起止`。
`RetireComputeFence` 照旧读 0..3、NPU 模式跳过 4..11。

### 1.3 为什么 Start 在 Finish 之前（队列序）
同一队列提交顺序（depth=3）：
```
CB1(1), CB1(2), CB1(3), CB2(1), present(1), CB1(4), CB2(2), present(2), CB1(5), CB2(3), present(3), …
```
`CB1(P)` 排在上一对 present **之前**（它前面只有更早的 CB1，都是 ~0.2ms 级的小 dispatch）。
在 call P+2 等 `CB1(P)` 的 fence 时，中间已经过了：call P 的 infer/提交、main 循环、call P+1 的 Start/Finish、
call P+2 的 Start → 2 对时间（60 对/s → 33.3ms）的 slack。同步版 `CB1(P)` 排在 present(P-1) 后且
立刻 wait → 等 4.5–5.5ms（DDA）/ 20–44ms（游戏重载）。
> 若改成「先 Finish 再 Start」：队列序变成 CB2(P-1), present(P-1), CB1(P) → 少 1 次调用 slack。所以用 Start 先。

### 1.4 深度 / 约束（`npu_async_depth_`）
- 默认 `min(3, 10 - lag)`；`lag=3 → depth=3`。环境变量：`XMX_NPU_DEPTH=1..4`（会再 clamp 到 `10-lag`）；
  `XMX_NPU_SYNC=1` 强制走同步 MVP 路径（A/B 用，`depth=1` 等价）。
- **为什么 `depth <= 10 - lag`**：pending 槽 = 最近 depth-1 个渲染槽 `r-1..r-(depth-1)`；采集槽
  `c = r + lag (mod 10)`。要求 c 不落在 pending 里，否则 main 的 `TryWaitFence(c)`/`Grab(c)` 会在旧对
  仍读该槽纹理时覆盖它。lag=3、depth=3 时 c=r+3 与 {r-1,r-2} 不相交；lag=8 → depth≤2。
- **为什么 depth <= 4**：main 的 rel 列表满 4 个会走 `WaitFence(rel_slot[0]) + while(!TryRetirePresent)`
  强制回收；depth≤4 时最老 entry 一定已经 Finish（不是 pending）→ 不会死等。
- depth=3 的代价：输出延迟 +2 对（60fps 时 ~33ms）。depth=2 → +1 对，但对游戏 44ms 队列延迟只能
  恢复到 ~42 对/s（T=(L+T)/2，估算）；depth=3 → T≈16ms → 60 对/s。可现场用 `XMX_NPU_DEPTH` 调。

### 1.5 WGC 零拷贝纹理生命周期（关键正确性）
原逻辑：`rel` 列表在 `TryRetirePresent(slot)`（present fence 完成）后才 `capture.ReleaseTexture`；
零拷贝时 `SetSlotTexture(r)` 前还要 `while (!renderer.TryRetirePresent(r)) Sleep(0)`。
异步后 present 被推迟到 Finish → 必须让「pending 未 finish」也算「未 retired」：
- **`TryRetirePresent(slot)`**：开头 `if (NpuSlotPending(slot)) return false;`
  → rel 列表不会提前 ReleaseTexture；`SetSlotTexture(r)` 前的等待循环也不会在 present 未提交时放行。
- **`TryWaitFence(slot)`**：`if (NpuSlotPending(slot)) return true;`（**不等、不 drain**）。
  原因：main 在拿到新帧之前会反复对同一个 `r` 调 `TryWaitFence(r)`（此时 `pending[r]==false`，不会重入
  RenderPair）；若这里返回 false 就会走 `WaitFence(r)` → 把刚提交的 CB1 立刻等掉（我第一版踩了这个坑，
  见 §5.3 async-live-1/2）。
- **`WaitFence(slot)`**（直接调用/防御路径）：若该槽 pending → `while (NpuSlotPending(slot) && npu_q_n_>0)
  FinishOneNpuPair()` 按 FIFO 收尾到该槽空闲；再走原逻辑。对 main 的 `rel_n>=4` 强制回收路径安全。
- **ResetHistory / 开关切换**：`RenderPair` 入口 `if (npu_async_ && !have_prev_ && npu_q_n_>0)
  AbortNpuPending()`：只等 CB1 fence 回收、**不** infer/不提交 CB2/present、清空队列 → 之后走原单帧路径；
  rel 列表里这些槽的 entry 会在下一轮 `TryRetirePresent`（present_pending_=false）→ true → 释放 ✓。
- **`pending_present_` / acquire**：acquire 移到 Finish（render CB 不需要 swapchain 图）；pending_present_
  仍在每次 RenderPair 开头 present 上一轮 Finish 的最后一帧（与原时序一致：Finish→下一次开头）。
- **final present 的 `t`**：Start 时快照 `pc/t_step/t_base`，Finish 用快照 → 即使期间 `set_timing` 更新也
  与推理时 `net_t` 一致（3x/4x 的 t/fk 语义不变）。
- **单帧路径（frames==1：首帧 / mult=1 / 自动 1x）**：先把 pending 收尾，再走原来的单帧 RenderPair 代码（未改）。
- **`--no-npu` / `--no-ifnet`**：`npu_async_` 只在 `ifnet_npu_ && depth>=2` 时为真；这两条路径走原 `RenderPair`
  正文，一行未改（`--no-npu` 的 `ifnet_gpu_` 路径、`--no-ifnet` 块匹配路径）→ 代码层面零回归。

### 1.6 时间戳 / 日志统计
- `[ifnet-npu]` 每 30 对：`推理 avg X ms (n=30, max Y) | CB1 wait avg W ms（提交→wait A ms, depth=D）`
  - `wait` = `FinishOneNpuPair` 里 `vkWaitForFences` 实际等待；`age` = `t_submit → 开始 wait`（slack）。
  - 同步版同一行是 `npuin 提交→fence W ms`（即刻等，W=4.5–5.5ms DDA / 20–44ms 游戏）。
- `[perf]`（`pass_times`）：光流 = npuin（ts1-ts0），XMX = prev copy（ts2-ts1）；**合成** 在异步 NPU 下改用
  CPU 墙钟 **finish epoch**（wait + infer + CB2 录制/提交）——因为 GPU 的 `ts3-ts2` 含 2 对流水线驻留
  （30ms+）不再能代表成本；`合计 = 光流+XMX+合成`。`pass_times` 的 0 样本判断也兼容 epoch。
- `last_acquire_ms_` = Finish 里 acquire 的耗时（等帧+拿图）；`last_present_ms_` = Finish 段耗时；
  `last_gpu_ms_` = 本次 RenderPair 总耗时；`last_wait_ms_` = 0（原样）。
- 初始化日志：`[ifnet-npu] 异步流水线: 开启（depth=3, lag=3）`。
- 统计字段：`npu_acc_age_ms_`/`npu_acc_epoch_ms_`/`npu_epoch_n_`；Init/Shutdown 清零；`AbortNpuPending` 不清统计。

---

## 2. 改动清单

| 文件 | 改动 |
|---|---|
| `src/vk_renderer.h` | `RendererConfig::capture_lag`；`npu_async()` 访问器；`PushConstants` 从 cpp 挪到 header（pending 快照用）；`NpuPendingPair` + `npu_pending_`/`npu_q_`/`npu_q_head_`/`npu_q_n_`/`npu_async_`/`npu_async_depth_`/`capture_lag_` + 3 个统计字段；方法 `RenderPairNpuAsync/StartNpuPair/FinishOneNpuPair/NpuSlotPending/AbortNpuPending`。 |
| `src/vk_renderer.cpp` | 删 cpp 内 `PushConstants` 定义（保留 static_assert）；Init 清状态 + 算 depth/`npu_async_` + 日志；`TryWaitFence`/`TryRetirePresent`/`WaitFence` 的 pending 处理；`AbortNpuPending`/`StartNpuPair`/`FinishOneNpuPair`/`RenderPairNpuAsync` 新增（~350 行）；`RenderPair` 顶部异步分派（frames>1→异步；frames==1 先收尾）；`pass_times` 合成=epoch；Shutdown 清 pending 状态。 |
| `src/main.cpp` | 仅 1 行：`cfg.capture_lag = g_lag;`（在零拷贝 clamp 之后填 cfg）。 |
| `backup-npu-async/` | 本次源码备份（vk_renderer.h/cpp、main.cpp、ifnet_npu.h/cpp + SHA256SUMS.txt）。 |
| `NPU_ASYNC.md` | 本文档。 |

未改：shaders、ifnet_npu.h/.cpp、build 脚本、config、capture/WGC 代码、bench 路径。

---

## 3. 验证（DDA 桌面 live，120Hz，`tools/gpu_live.py` / 手跑）

### 3.1 异步（最终 build，`async-live-3`）
```
[ifnet-npu] 异步流水线: 开启（depth=3, lag=3）
[main] 运行中：Ctrl+Alt+Q 退出。XMX=on  IFRNet=on(NPU)  刷新率=120Hz  倍率=手动
[ifnet-npu] 推理 avg 3.27 ms (n=30, max 3.53) | CB1 wait avg 0.00 ms（提交→wait 33.3 ms, depth=3）
...
[main] 渲染 60.0 fps -> 输出 2x (120 fps), 等帧+拿图 0.0/呈现 8.3/栅栏 0.0 ms, 单帧 16.35 ms
[perf] 光流 0.70 ms | XMX 1.82 ms | 合成 4.20 ms | 合计 6.72 ms
[loop] 迭代 123 次，每轮平均：等栅栏 0.01 / 等拷贝 0.00 / 渲染 15.56 / 采集 0.47 ms
```
12s 内 6 个 `[main] 渲染` 样本：**60.0–61.2 对/s → 120.0–122.0 fps**；`CB1 wait avg` 每个 30 对窗口均 0.00 ms，
age 稳定 33.3 ms；infer 3.07–3.33 ms；无 `推理失败` / `渲染失败` / 丢弃日志。
（更长的 20s 长稳/回归矩阵本计划在 21:21 后跑，被 lead 启动的 installed 实例占 mutex 挡住，未完成——见 §5.4。）

### 3.2 DDA + `--window`（手动 args `--capture dda --window NPU_WGC_TEST --mult 2`）
60→120；`CB1 wait avg 0.00（提交→wait 30.1→33.3 ms）`；`[perf] 光流 0.08–0.12 | XMX 0.16–0.73 | 合成 3.67–4.19`。
（此测试用于确认 `--window` 参数本身不触发问题。）

### 3.3 同步版对照（同机 DDA）
- 主项目 21:15 `live-baseline-pre-async`：60.0→120.0 fps；`[perf] 光流 1.31 | XMX 2.23 | 合成 4.98 | 合计 8.54`。
- 之前（NPU_MVP 验证）同 DDA 日志：`CB1 wait` 稳态 4.5–5.5 ms（`npuin 提交→fence`）。
- 游戏日志（`tmp/seg7149.txt`）：重载时 `npuin 提交→fence` 11→20–44ms、合成 19.9→49.5ms、20 对/s。
→ 异步把稳态 wait 从 4.5–5.5ms 压到 0.00ms（DDA 下已无等待）。

### 3.4 非受控观测：re9 运行中（本机此时没有「无游戏」的干净环境）

> 以下是 21:23–21:27 的非受控观测（仅说明「等待已消除、吞吐=源帧率」），不能当吞吐对照；受控真游戏结果见 §0 回填。
21:23–21:27 期间 lead 的 installed 实例与 re9 在跑（re9 PID 23244 一直活着）。我抢到 mutex 的窗口里：
- **depth=3**（run 95，12s）：`[main] 渲染 18.8–19.7 对/s → 2x 38–39 fps`；`CB1 wait avg 0.00 ms（提交→wait 101.8 ms, depth=3）`；
  infer 3.32–4.32ms（max 17.76 一次尖峰）；`[perf] 光流 0.06 | XMX 0.14 | 合成 5.2–5.8 | 合计 5.4–6.0`；
  同时 `[capture] 新帧 38–40 / 2s`、`[ddastat] DDA 新画面 40 次/2s`、`[main] 单帧 4.1–9.6ms`、`[loop] 迭代 900+/2s`。
  → **CB1 wait 已经是 0**；吞吐 19.5 对/s ≈ DDA 源新帧 20/s（源限制，不是 NPU/队列限制）。
  （同步版在游戏里是 CB1 wait 20–44ms、主循环 41 次/2s。这里主循环 965 次/2s，说明等待确实不再挡主循环。）
- **depth=2**（run 96，env XMX_NPU_DEPTH=2）：`19.2 对/s`，`CB1 wait 0.00（提交→wait 50.8 ms, depth=2）`，
  infer 3.50ms —— depth=2 的 age 正好是 1 对（~52ms），depth=3 是 2 对（~102ms），符合设计。
- 这段时间 re9 自身把机器压得很重（compile_model 2.55→5.48s），所以**不能**把 19.5 对/s 当吞吐对照。
  lead 的受控真游戏复测才是判据。理论上 L=44ms 时：depth=3 → T=(44+3.3)/3≈16ms → 60 对/s；
  depth=2 → T=(44+3.3)/2≈24ms → ~42 对/s。

### 3.5 未完成 / 被阻塞的回归（21:2x 快照；真游戏项已由 §0 回填，其余仍无复测记录）
`--no-npu`（GPU ifnet）、`--no-ifnet`（块匹配）、`--mult 4`、`XMX_NPU_SYNC=1` 同步对照、bench 复测：
21:21 起 lead 的 installed 实例（`%LOCALAPPDATA%\xmx-framegen\xmx_framegen.exe`）反复占着单实例 mutex
（我的 exe 静默退出、无日志）→ 这几项**没有跑成**（多次尝试日志为 0 行）。这些路径的代码未改：
`npu_async_` 只在 `ifnet_npu_ && depth>=2` 时生效；`--no-npu`/`--no-ifnet` 走原 `RenderPair` 正文；
bench 走 `BenchIfnetNpu` 同步循环 → 预期零回归，但**请合并后补跑一次**。

---

## 4. 复现
```powershell
$env:TMP=$env:TEMP="$PWD\tmp\gcc-tmp"
powershell -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-async\build-mingw.ps1
py310\python\python.exe tools\gpu_live.py --project xmx-framegen-async --no-build --label async-live
py310\python\python.exe tools\gpu_bench.py --project xmx-framegen-async --no-build --label async-bench
# A/B：同步 MVP（XMX_NPU_SYNC=1）或 depth=2
$env:XMX_NPU_SYNC='1'; xmx-framegen-async\xmx_framegen.exe --mult 2
$env:XMX_NPU_DEPTH='2'; ...
```
调参环境变量：`XMX_NPU_DEPTH=1..4`（默认 `min(3, 10-lag)`）、`XMX_NPU_SYNC=1`（强制同步）；
`XMX_NPU_DUMP_DIR` 仍可落盘异步 Finish 时的 `npuin_e2e.bin / out4_e2e.bin`（与 pyov 对照）。

---

## 5. 已知限制 / 备注

1. **+2 对延迟**（depth=3，60fps 时 ~33ms）：这是 v5 拿 2 对时间吸收队列延迟的代价；depth=2 只 +1 对但对
   游戏重载（L≈44ms）只能回到 ~40 对/s。可 `XMX_NPU_DEPTH` 现场权衡。**v6 的早 Finish 已把快时有效 depth 降到 2
   （+1 对≈16.7ms），忙时仍 depth=3；见 `LATENCY.md` / `docs/IFRNET.md` §7.1。**
2. **游戏重载场景**：已由 lead 真游戏复测回填 —— RE9（WGC 1282×759、mult=2）**60→120fps**，24 窗口平均
   ~56→111、峰值 62→124（§0）；不再按「未实测」引用。DDA 下 wait 已 0.00ms。
3. **bench 未变**：`bench=1` 仍走 `BenchIfnetNpu` 的同步桥循环（主项目 NPU 桥 bench 4.00–4.04ms）。
   本副本 `async-bench-1` 单次 **4.71ms 是当时 GPU busy 20% 的噪声，勿引用**。bench 量的是 NPU 桥本身，
   不含流水线收益；如需"异步 bench"可另测 live（[main] 渲染 fps / [ifnet-npu] wait）。
4. **WGC 零拷贝无法本地验证**：用 DeepSeek 窗口 / 自建 WinForms 动画窗口尝试 `--capture wgc` 都
   `CreateForWindow 0x80070005`（本 session 拿不到可 WGC 捕获的窗口；游戏关着）→ 只能做代码推理（§1.5）。
   另发现：**WGC init 失败 → 回退 DDA 后主循环不渲染**（`[main] 运行中` 后无输出；用 `XMX_NPU_SYNC=1`
   同步路径同样复现 → 预存在问题，非本改动引入，未修）。
5. **`[perf] 合成` 语义**：异步 NPU 下改为 CPU finish epoch（wait+infer+CB2 提交）；GPU 时间戳的
   `ts3-ts2` 含驻留不再使用。`pass_times` 兼容 epoch 样本数（acc_frames_==0 时仍会用 epoch）。
6. **`live_history.tsv` 的 `async-live-1/2`**（21:16–21:17）是中间 buggy 版的残留：第一版让
   `TryWaitFence(pending) → false` → main 的 `WaitFence(r)` 立刻把 pending 全 drain 掉（age 0.0ms，
   反而 88–94 对/s、输出 178 fps 虚高、`[fence] 渲前等槽r` 1123ms）；已修（§1.5）→ `async-live-3` 才有效。
   **不要引用 async-live-1/2 的数字**。
7. `AbortNpuPending` 只在 `!have_prev_`（ResetHistory / 首帧）触发；被丢弃的 max 2 对不再 present。
8. `depth` 与 `lag` 的约束是编译期 clamp（`min(3, 10-lag)`）；若以后把 `kSlots` 改小/`lag` 调大，需重看 §1.4。
9. 代码中 `NpuSlotPending` 的 `TryWaitFence→true` 语义是「不阻塞、不算完成」，与注释"该槽渲染是否已完成"
   有出入——已在代码注释里写明原因；真正的等待入口是 `WaitFence`（FIFO 收尾）与 `FinishOneNpuPair`。

---

## 6. 文件 hash（备份 `backup-npu-async/SHA256SUMS.txt`）
```
d67275225cff7a0cb482907454fb11fadd1cba55f89d8b4c5c15359cb854a518  ifnet_npu.cpp   (未改，主项目同)
900d4776aaa68804db5c71f840b3c1c26225f379dc72c5a1fa296830852dc240  ifnet_npu.h     (未改)
439ab1093af316fd4cfde01cc99440836137fd94888bd9c8eb1bf7a68e978b19  main.cpp        (主项目 + capture_lag 一行)
6b69a7170186f16c28e57df739a552dcc07a520503b71eba6699c39e55eadf82  vk_renderer.cpp
5cd4e7e2ae87835dda1e3f139f992a0ee98cdfb6a670393708e7e67399390c1b  vk_renderer.h
```
