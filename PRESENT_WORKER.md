# PRESENT_WORKER — vkQueuePresentKHR 工作线程（降延迟 / 流畅度）

副本：`xmx-framegen-wpresent`（`robocopy /E` 自 `xmx-framegen`，`build-mingw.ps1 -Clean` 全量重建）。
产物：`xmx-framegen-wpresent\xmx_framegen.exe`，SHA256 `FC8A0D2FA2C8EC1F09E9291C88D8DA5169EFD902ACCE4EF99FD20F31D9A55252`（1,445.6 KB）。
日期：2026-12-19。未改 main / qres-next / release；installed 只做短测后已逐字节恢复。

## 结论（先看这里）

- **默认建议：`XMX_PRESENT_WORKER` 默认 1 + worker 开启时 `npu_defer_present` 默认 0。** 即本副本默认行为。
  重载 3 对交错 A/B（22 s × 6，游戏 SB-Win64-Shipping 全程在跑，30 窗/臂）：
  `[pace] 阻塞[主线程]` 3.01 → **0.00 ms**，`presblk` 6.05 → **0.00 ms**；`[main] 渲染 fps` 中位 47.3 → 46.3、
  输出 fps 中位 94.5 → 93.0（均值 95.9 → 95.5，**噪声内**；CV 9.9% → 7.9%），bad<80 窗 0 → 0。
  按 defer 窗 +19 ms 的“真显估”口径：96.4 → **83.9 ms（−12.5 ms）**（`[lat]` 原始值 77.4 → 83.9 反而 +6.5 ms，
  因为 `[lat]` 口径本来就不含 defer 多出的一对延迟，对比时必须 +19 ms，勿直接拿 `[lat]` 比）。
- **收益主要来自 defer=0，worker 的额外增益是“主循环不再在 present 阻塞”**：lat-matrix 的同期
  `224/d3/fifo/defer0`（旧 exe、无 worker）[lat] 81.9 / out 92.0 / CV 6.2% / 阻塞 1.15 ms；本 worker 臂
  [lat] 83.9 / out 93.0 / CV 7.9% / 主线程阻塞 0（等锁 avg 0.68）。都远优于基线 defer=1。
  即：**只改 `XMX_NPU_DEFER_PRESENT=0` 就能拿到大部分延迟收益**；worker 把这 1.15 ms 阻塞也去掉、把
  阻塞挪到 worker（worker 自己 `vkQueuePresentKHR` 平均 3.63 ms/次，max 99.6 ms 样本，只占 worker 墙钟），
  代价是主线程等 queue 锁 avg 0.68 ms（单窗 max 41.8 ms 样本）。**两者选其一：推荐默认开 worker+defer0；
  保守可 `XMX_PRESENT_WORKER=0`+`XMX_NPU_DEFER_PRESENT=0`（没有新线程风险的保底）。**
- 边界：worker+defer=1 正常；worker+immediate 未崩但**那两轮 post-resume 源帧崩塌，数据不可用**；
  toggle（XMX_TOGGLE_TEST_AT=8,16）能关/开并恢复渲染；XMX_TEST_REBUILD_AT=8,16 两次重建（含 WGC 重建）
  worker 3 次启动/2 次排空 join、0 崩溃。**没跑长稳（最长 28 s），没测真热键/真拖窗口，没做 visual tearing 评估。**

## 改法（`src/vk_renderer.h` / `src/vk_renderer.cpp`；`src/main.cpp` 只改 `[pace]` 日志）

- **worker 线程**：`Init()` 末尾建 `std::thread`（`PresentWorkerLoop`）；`Shutdown()`/`ResetRuntimeState()`
  入口 `PresentWorkerStop()`：置 stop → 把 `present_jobs_` 里已入队的 job 全部做完（不能丢 sem wait /
  已 acquire 的图）→ join。`Shutdown` 先 stop 再 `vkDeviceWaitIdle`/销毁 swapchain。`Init` 重建时重启。
  `XMX_PRESENT_WORKER=0` → 完全不建线程，走旧的主线程直接 present 路径（默认 defer 也回旧值）。
- **请求结构**：`PresentJob{slot, count, idx[4], sems[4]}` 入 `std::deque` + condition_variable；worker 逐帧
  `vkQueuePresentKHR`，整批调用全部返回后 `present_worker_done_[slot].store(true)`（原子）。
  `PresentSwapImages(..., slot)`：worker 开→只入队；关→旧循环（顺带把 slot 参数补上）。
  走 worker 的路径：NPU 异步 Finish 的立即 present、`FlushDeferredPresent`、同步路径（块匹配 / GPU ifnet /
  1x / DDA）的 present。**worker 开时同步路径不再做 `pending_present_` 最后一帧分拆**，整批入队一次 present。
- **默认 defer**：`EnvFlag("XMX_NPU_DEFER_PRESENT", present_mode_ == 0 && !present_worker_on_)`；
  `XMX_NPU_DEFER_PRESENT=1/0` 仍双向覆盖。`npu_defer_slot_` 记下被 defer 的槽，flush 时带上。
- **Vulkan 外部同步**：新 `queue_mu_`；所有 `vkQueueSubmit`/`vkQueueWaitIdle`/`vkQueuePresentKHR` 与
  `vkAcquireNextImageKHR` 都持它（`QueueSubmitLocked`；`QueuePresentRecorded`）。
  **acquire 不能持锁阻塞**（worker 拿不到锁去 present → 图不归还 → 死锁）：worker 模式下 acquire 改为
  `timeout=0` 轮询（调用期间持锁、之后 `Sleep(1)`），整段墙钟仍记入 `等图`。
- **present 完成/retire 门**：`TryRetirePresent(slot)` 依次要求 `!NpuSlotPending` → `present_pending_` →
  `present_worker_done_[slot]`（present 调用全部发出/返回）→ `vkGetFenceStatus(present_fence_)` → reset。
  `MarkPresentPending(slot)` 置 pending 的同时把 done 清 false（防 defer 时凭上一对旧 done 提前 retire）。
  `WaitPresentSlot(slot)` 先等 done 再 `vkWaitForFences`。这修掉「presentCB 的 fence 已 signal 但 worker
  还没发出 present → sem_render_/描述符/图被提前复用」的竞态；sem 的 wait 只由 worker 消费一次。
- **worker 失败传播**：worker 里 `vkQueuePresentKHR` 返回非 SUCCESS/SUBOPTIMAL（OUT_OF_DATE/DEVICE_LOST…）
  → `present_worker_failed_` + err；main 下一次 `RenderPair()` 开头检查到就 return false → main 的
  `renderer.Shutdown()/Init(cfg)` 重建（Shutdown 内会排空旧 job）。
- **统计**（`PresentPaceStats` 新增 `wblk_*` / `qwait_*`，加 `pace_mu_` 保护与 worker 并发写）：
  `[pace]` 行现在打 `阻塞[主线程] avg/max (n)`（= 主线程自己 vkQueuePresentKHR 的耗时；worker 开=0）+
  `worker阻塞 avg/max (n)` + `等锁 avg/max (n)`（主线程 submit 等 queue_mu_）+ 原有 `等图`。
  `[perf] presblk` 沿用 FlushDeferredPresent 的墙钟 → worker+defer0 为 0。旧 `阻塞 avg` 字段名/语义变了，
  下游日志解析需跟着改（verbose 行同步改）。
- `XMX_NPU_DEPTH` / lag / tier / 低帧 governor 的 `last_presblk_ms_` 未改：worker 开时它≈0（主循环确实
  不再被 present 阻塞）；压力退避看 `pair_wall` / `acquire` 仍工作。

## 真机 A/B 方法

installed 目录 live，把 `xmx-framegen-wpresent\xmx_framegen.exe` 临时拷入并跑 `tmp\gpu-bench.lock` 目录锁；
先备份已装 exe/config（`bench\installed_before\`，exe `B9FA39DC…12EFE`、config `1AA2C11C…8261`）。
每 run：config 临时 `fg=1, ifnet=1, bench=0, mult=0, present=<fifo|immediate>`（其余原样），
env `XMX_LOG_VERBOSE=1, XMX_NPU_TIER=224x128`，并按 run 设 `XMX_PRESENT_WORKER` / `XMX_NPU_DEFER_PRESENT`；
等 `[main] 运行中` 后计 22 s（10 个 2 s 窗），`Process.Kill()`，读本 run 新增日志，config 重写。
全程未 kill 游戏（SB-Win64-Shipping pid 10640 一直在，GPU 重载窗口）。runner/分析器：`bench\run_live.ps1`、
`bench\analyze_live.py`、`bench\run_specs.txt`、`live_*.raw.log`。

### 表 A — 重载 3 对交错 A/B（pre-suspend，01:03–01:05，各 30 窗）

| 臂 | 窗 | 渲染 fps 中位 | out 中位 / 均值 / min | out std/CV | <90 窗 | bad<80 | [lat] 中位 | 真显估 | 阻塞[主线程] avg | worker阻塞 avg | 等锁 avg | presblk | defer |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| worker=0（旧默认，defer=1） | 30 | 47.3 | 94.5 / 95.9 / 80 | 9.54 / 9.9% | 8 | 0 | 77.4 | 96.4 | 3.01 | 0 | 0 | 6.05 | 1 |
| worker=1（新默认，defer=0） | 30 | 46.3 | 93.0 / 95.5 / 83 | 7.52 / 7.9% | 7 | 0 | 83.9 | 83.9 | **0.00** | 3.63 | 0.68 | **0.00** | 0 |

逐对（out 中位 / [lat] 中位）：a: 94.0·78.6 → 90.5·85.9；b: 95.0·78.4 → 98.0·73.2；c: 96.5·76.4 → 94.5·82.7。
单窗样本极值：worker 臂 `wblk max 99.6 ms`、`qw max 41.8 ms`（各 1 个离群窗）；`infer` 中位 8.71→8.80 ms 不变；
`epoch` 3.17→9.97 ms（defer=1 时 present 阻塞从 epoch 里扣掉，不能直接比）。
对照 lat-matrix 同期 `224/d3/fifo/defer0`（无 worker，20 窗）：[lat] 81.9 / out 92.0 / CV 6.2% / 阻塞 1.15。

### 表 B — 边界（post-resume 09:30–09:35，机器负载更轻，源 ≈53–56 fps，**不可与表 A 横比**）

| run | 配置 | 窗 | 渲染 | out 中位 / min | bad | [lat] | 主线程阻塞 | wblk | 等锁 | presblk | 备注 |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---|
| wd1 | worker=1, defer=1 | 10 | 55.6 | 111.5 / 108 | 0 | 58.6 | 0 | 0.76 | 0.00 | 0.01 | 正常，defer=1 仍晚一对 |
| orig | 原 v10.8 exe，默认 | 10 | 52.9 | 105.5 / 93 | 0 | 64.6 | 2.21 | — | — | 4.48 | 基线 |
| w0_d | worker=0 | 10 | 55.5 | 112.0 / — | 0 | 58.8 | 0.68 | — | — | 1.35 | 同段 A/B |
| w1_d | worker=1 | 10 | 52.8 | 105.5 / — | 0 | 69.5 | 0 | 2.46 | 0.72 | 0.00 | 同段 A/B（中段 3 窗掉到 90–99，源抖） |
| wimm | worker=1, immediate | 5 | 25.3 | 81.0 / 61 | 2 | n/a | 0 | 2.22 | 0 | 0 | 源窗口 7.7–33 fps 崩，三轮多倍率（3.1x） |
| oimm | worker=0, immediate | 10 | 41.3 | 83.5 / 77 | 1 | 93.2 | 1.62 | — | — | 0 | 同样差 → 是 immediate+环境，不是 worker 特有 |
| tog | worker=1，TOGGLE 8/16 s | 8 | 47.1 | 95.5 / 78 | 1 | 71.9 | 0 | 2.35 | 0.63 | 0 | 关→开后恢复渲染（86/105/86/78/82），无崩 |
| reb | worker=1，REBUILD 8/16 s | 11 | 55.1 | 110.0 / 106 | 0 | 60.5 | 0 | 0.34 | 0.00 | 0 | 2 次重建 0.68/0.65 s；worker start=3/stop=2；无崩 |

- ⚠️ **01:05:27 开始的第一次 wd1 被整机休眠打断（约 01:05–09:30）**：恢复后该 run 的 `ran=30281 s`、
  窗口只有 1 fps（1 个 9 窗残片），**已弃用并由 09:31 的重跑覆盖**（表 B 的 wd1 是重跑）。表 A 的 6 个 run
  全在休眠前完成，不受影响。post-resume 的原始/即时模式数据波动很大，只作“不崩/能恢复”证据。
- 重建日志：`[resize] selftest(env)#1/#2 … → [present-worker] 已排空并停止（join）→ 线程已启动 → 重建完成 0.68/0.65 s`，
  之后 10+ 窗 fps 正常。toggle：`[toggle-test] #1 8.00s → 插帧 关闭`、`#2 16.00s → 插帧 开启`，随后继续出窗。
- 全程 0 条 `[present-worker] present 失败` / `[VK]` 失败 / GPU stall 记录；backoff/guard 触发 0。

## 风险 / 未做

1. **并发面**：所有 host 访问 queue/swapchain 由 `queue_mu_` 串行（Vulkan 规范要求 externally synchronized）；
   sem_render_/描述符/图复用由 `present_worker_done_`+present fence 双门控。仅测了 6×22 s + 4 边界 run（≤28 s），
   **没有长稳/高强度抖动 soak**；没有开 validation layer。
2. **等锁不是严格 0**：worker 在 FIFO present 里持 `queue_mu_` 时主线程 `vkQueueSubmit` 要等（均值 0.68 ms，
   30 窗里单窗 max 41.8 ms 一次；worker 自己的调用 max 99.6 ms 一次）。要完全消除需要独立 present 队列
   （本实现未尝试：device 只建了 1 个 queue）。**收益上限因此有限：真正去掉的是主线程 present 调用阻塞，
   不是所有排队。**
3. **`[lat]` 口径**：`[lat]` 不含 defer 多出的一对；表 A 的“真显估” = 旧默认窗 +19 ms（17–21 中值）的约定。
4. **immediate 未定论**：post-resume 的 immediate 两轮都异常（worker 与旧路径都差），不能得出结论；
   FIFO 是主线。mailbox 本机不支持。
5. **未做**：真实拖拽/切窗/热键（用 `XMX_TEST_REBUILD_AT` 走同一 `rebuild_for_resize` 路径、
   `XMX_TOGGLE_TEST_AT` 走同一 `g_toggle_fg` 路径）；长时功耗/热；视觉 tearing。
6. 若 Lead 不想要新线程：本副本 `XMX_PRESENT_WORKER=0` 即旧路径（已经 A/B 验证），可只把
   `XMX_NPU_DEFER_PRESENT` 默认改成 0（lat-matrix 的 #2 证明大部分延迟收益已在）。

## 附件

- `PRESENT_WORKER.diff`（3 个源文件的统一 diff，644 行）
- `bench\run_live.ps1`（锁/config/exe 替换/采样/恢复/重启原实例）、`bench\run_specs.txt`、
  `bench\analyze_live.py`（`-v` 逐 run 摘要；无参数池化表）、`bench\live_*.raw.log`（逐 run 新增日志）、
  `bench\run_ab*.console.log`（runner 控制台）、`bench\installed_before\`（原 exe/config 备份）。
- selftest：`tmp\wpresent_cadence_selftest_final.txt`、`tmp\wpresent_lowfps_selftest_final.txt`
  （`[selftest] PASS (fails=0)` / `[lowfps-fix selftest] PASS (fails=0)`，进程 exit 0）。
- 测后 installed：exe `B9FA39DC…12EFE`、config `1AA2C11C…8261`（逐字节恢复，SHA 已核），原 exe 实例已重启
  （pid 35152，fg=0 空闲）；`tmp\gpu-bench.lock` 已释放；游戏 10640 全程未动；main/qres-next 未动。
