# OPT_NPU_ASYNC — NPU 异步 infer（OpenVINO async）+ 输入 copy 归零 + 延迟 present overlap

> **历史快照（原文 v9 组件报告 / opt7，2026-12-17）** — 结论仅代表当时版本；**当前 = v9，见 `README.md` §一**。
> 本文旧默认/旧 exe 已过时：**v9 已把 defer 默认从 on 改为 auto（FIFO=1 / 非 FIFO=0）**；async/staging 已入 main；`[lat]` 不含 defer。保留作证据，勿按本文配当前版本。

> task-37 / **npu-async**，2026-12-17 01:02–01:36（之后机器休眠，01:50 复盘）。
> 只改副本 **`xmx-framegen-opt7/`**（从 main v8 = exe `A279F3D9…CF6C` 整目录复制；main / opt4 / opt6 未动）。
> 最终 exe：`xmx-framegen-opt7/xmx_framegen.exe`，1,410,521 B，**SHA256 `284CF72F3BE807E87903D56416DE0EF265F4D57552E10CCD8C6BB51C0168805B`**
> （= 跑出验证数据 `runs3/VERIFY_ASYNC2` 的 build；最后一次 main.cpp 仅撤回诊断字段后重建，hash 逐位复现）。
> 数据/脚本：`tmp/opt7/`（`run_suite.ps1`、`cases*.txt`、`analyze.py`、`check_dump.py`、`runs*/`、`summary_runs*.json`、`dump_async2/`、`dump_legacy/`）。
> 环境：RE9 1080p 1920×1080 Max60，120Hz；installed 目录 `%LOCALAPPDATA%\xmx-framegen\xmx_npuasync.exe`；
> config 逐字节备份/恢复（`tmp/opt7/config.orig.ini` SHA256 `29ceac8b…9a596` 192 B）；`tmp/gpu-bench.lock` 与 present-opt / wgc-probe 串行。
> 另：present-opt 发现「DSH GUI 盖住 re9 → 基准失真」，本轮 round2 起先最小化 DSH + 每次 200ms 检查/重聚焦 re9（`run_suite.ps1` 内）。

---

## 0. 一屏结论

1. **「输入 memcpy 1.5–2.2 ms」不是 memcpy**：`IfnetNpu::Infer` 里的 `last_copy_ms_` 把 **`BindOut → set_output_tensor_by_index ×4`** 也算进去了。
   10 个槽轮转 → 每次 `out4` 指针都不同 → 每对都重新绑 4 个输出张量（约 1.0–1.8 ms）；172 KB 的 HOST_CACHED memcpy 本身只有 **0.02–0.04 ms**
   （`NOASYNC` epoch 7.90 → `NODEFER` 6.88，差 ~1 ms；`[npu-async] copy 0.03 ms` 是实测）。
2. **修法**：输出张量在 `Init` 时**一次性绑到内部 staging out4**（`out_stage`，57344 f32），`InferEnd` 里 staging→out4 一次 memcpy（~0.03 ms）。
   不再 per-call `set_output_tensor`。→ 输入侧总成本 **~1.5 ms → ~0.1 ms**。
3. **OpenVINO 真异步**：`ov_infer_request_start_async(req)`（`InferBegin`：输入 memcpy + start）→ 中间干 6.5 ms 的活 → `ov_infer_request_wait(req)`（`InferEnd`）。
   实测：**inferwait 0.30–0.58 ms**（原本 3.5–4.3 ms 串行），infer 被完全藏掉。
4. **拿什么和 infer overlap**：把**上一对**的 `PresentSwapImages`（`vkQueuePresentKHR` 阻塞 ~6.5 ms/对）延迟到下一对 `FinishOneNpuPair` 的 `InferBegin` 之后执行。
   即：`wait CB1 → copy+start_async → present(上一对) [6.5ms] → wait infer(≈0) → CB2/acquire/presentCB/submit → 本对 present 存起来给下一对`。
   —— present 阻塞从「纯串行」变成「infer 的 overlap 窗口」。**代价：显示延迟 +1 对（~20 ms）**；`XMX_NPU_DEFER_PRESENT=0` 可关。
5. **结果（同轮对照）**：`[perf] 合成`（CPU epoch）**7.9–9.2 → 1.3–2.0 ms**（中位 **1.94 ms**，−76%；目标 ≤4 ✓）。
   `RenderPair` 同一控制台样本 14.5 → **9.0 ms**（−5.5）。**但 fps 没涨**：40.8/39.9（对照）→ **40.2–41.6**（处理）≈ 40.2 中位 — **验收线 ≥47 未达**。
6. **为什么 fps 不涨**（实测定论，`[loop2]`）：省下的 5 ms 被主循环其它段吃掉：`Grab` 5.6 → **7.4 ms/对**、等待/其它 5.2 → **8.6 ms/对**（`sleep1` ~250–370ms/2s + 未归因 `other` 296–454ms/2s）。
   每对仍是 **~24.7 ms**：render ~9.0 + grab ~7.2 + sleep/other ~8.5。WGC 交付 ~48.5/s、drain 只留最新丢 16–17 帧/2s → 保留 **80–84 帧/2s**。
   → **NPU 已不是瓶颈**；瓶颈变成 **WGC 交付/Grab + 主循环 Sleep(1)/统计**（与 task-36 present-opt、task-39 wgc-probe 的题目重叠）。
7. **数值等价**：同输入同 NPU，新 async 路径 vs 旧同步 `Infer` 逐字节比较 **8/8 对 diff_floats=0/458752，max_abs_diff=0**（`[npu-verify]`，同一对输入同一进程内 AB）。
   pyov(CPU) 对 dump 的 npuin→out4 复算 max abs diff 3.9e-3 / mean 1.9e-4（NPU vs CPU 设备差；旧文档 NPU-vs-pyov(NPU)=0 是 bit-exact 口径）。
8. **没有崩**：全部 run 正常 `[main] 运行中` → 观察 → kill；无 `推理失败`/`渲染失败`/丢日志；config 逐字节恢复；re9 24700 未动。

**一句话**：任务只完成了前半（epoch 7.4→1.9、copy 1.5→0.03、infer 3.5→0.3 串行），fps 被 Grab/Sleep/交付端顶住没动（40.2 vs 41.8，±噪声）；
把本副本的 async 改动和 **present-opt（present 阻塞）+ wgc-probe（Grab/drain）** 的成果合并，才有机会把保留率推到 ≥47。
`XMX_NPU_ASYNC_INFER=0` 一键回到 v8 行为（同轮实测 7.90–9.18 epoch / 39.9–40.8 fps，供 A/B）。

---

## 1. 改动（文件级）

| 文件 | 改了什么 |
|---|---|
| `src/ifnet_npu.h` | 新增 `InferBegin/InferEnd/infer_inflight`、指标 `last_wait_ms/last_start_ms/last_outcopy_ms`。 |
| `src/ifnet_npu.cpp` | ① staging out4（`out_stage` + 4 个 `ov_tensor_t*`，Init 时 `set_output_tensor` 一次）；`InferBegin`= 输入 memcpy + `ov_infer_request_start_async`（动态加载 `ov_infer_request_start_async` / `ov_infer_request_wait`，缺失则异步不可用）；`InferEnd`= `ov_infer_request_wait` + staging→out4 memcpy；`FreeRuntime` 若 async_inflight 先 wait 再释放；旧 `Infer`（legacy，按 out4 指针 BindOut）原样保留供 A/B。`BindOut` 置 `stage_bound=false`（踩坑，见 §5）。 |
| `src/vk_renderer.h` | `npu_async_infer_ / npu_defer_present_ / npu_defer_active_ / npu_defer_idx_/sems_/count_`；`FlushDeferredPresent() / DumpNpuPairOnce()`；`[npu-async]` 累计字段 `na_acc_*`。 |
| `src/vk_renderer.cpp` | `FinishOneNpuPair` 重排（§2）；`FlushDeferredPresent`；`AbortNpuPending` / 单帧 RenderPair 路径 flush 延迟 present；`ResetRuntimeState` 清状态；env 开关；`[npu-async]` 每 30 对日志；`DumpNpuPairOnce` 抽出（`XMX_NPU_DUMP_DIR`）；`XMX_NPU_VERIFY_LEGACY` 数值 A/B 钩子（只验证 run 用）。 |
| `src/main.cpp` | **仅诊断**：`[loop2]` 每 2s 的主循环归因（`render/grab/sleep1/rel/spin/z/stat/peek/2s/other` 的计时；不改行为）。 |
| `tmp/opt7/*` | 测试 suite、cases、analyze、check_dump、runs 原始日志、dump。 |
| `OPT_NPU_ASYNC.md` | 本文。 |

未改：shaders、capture/wgc_capture、config、build 脚本、weights。
相对 main v8：`src/ifnet_npu.{h,cpp}`、`src/vk_renderer.{h,cpp}`、`src/main.cpp`（仅 `[loop2]` 计时）+ 新文档。

### 环境变量（默认开）

> **v9 更新**：`XMX_NPU_DEFER_PRESENT` 默认已从 on 改为 **auto：FIFO=1 / 非 FIFO（immediate/mailbox）=0**；`XMX_NPU_ASYNC_INFER` 仍默认 on。本文其余默认/数字是 opt7 当时值；当前默认见 `README.md` §一。

| env | 默认 | 作用 |
|---|---|---|
| `XMX_NPU_ASYNC_INFER=0` | on | 关：走旧 `Infer`（含 per-slot BindOut）+ 立即 present = **v8 行为**（对照） |
| `XMX_NPU_DEFER_PRESENT=0` | opt7: on；v9: auto（FIFO=1 / 非 FIFO=0） | 关：保留 async infer + staging，但 present 立即发（≈只拿到 copy 收益，`epoch 6.9–7.4`） |
| `XMX_NPU_VERIFY_LEGACY=1` | off | 仅验证：每对再跑一次旧 `Infer` 到临时 out4，逐字节比 + `[npu-verify]` 日志 |
| `XMX_NPU_DUMP_DIR=<dir>` | — | 前 2 对落盘 `npuin_e2e.bin / out4_e2e.bin`（沿用 v8 行为；async 路径在 InferEnd 后 dump） |

---

## 2. 设计（`FinishOneNpuPair` 新流程）

旧：`wait CB1 → copy → sync infer 3.5 → CB2 → acquire → presentCB → submit → present (6.5ms block)`（epoch 7.37）。
新（默认）：
```
1) wait CB1 fence                                   (0.5–0.7ms；原 1.86)
2) InferBegin: 输入 memcpy (~0.03) + start_async (~0.1)
3) 【overlap】FlushDeferredPresent(): 上一对存的 frames 张 vkQueuePresentKHR  (presblk ~6.5–7.6ms)
4) InferEnd: wait (~0.3–0.6) + staging→out4 memcpy (~0.03)
5) CB2(npuout) 录制 → acquire → present CB 录制 → submit CB2 → submit presentCB   (~0.45)
6) 本对 present（idx/sems）存进 npu_defer_*，等下一对 Finish 的 step 3 再发
```
- `epoch_ms = (after-submit − tw0) − presblk_ms`（`[perf] 合成` = 这一步，**不含**并行 present 阻塞；`[npu-async]` 另列 `并行 presblk`）。
- 首个 Finish 没有可延迟的 present → presblk=0，infer 等待照旧（一次性，20 ms 级，之后进入稳态）。
- **正确性要点**：
  - present fence / `TryRetirePresent`：presentCB 已在 step 5 提交，`present_fence_` 正常挂；`TryRetirePresent` 判定的是 GPU presentCB 是否读完 WGC 纹理（**不是** display 时刻）→ 完成即可释放 WGC 纹理；`vkQueuePresentKHR` 延迟只影响显示，presentation engine 只持有 swapchain image。
  - swapchain 图：step 3 先 flush 上一对 present，step 5 才 acquire 本对 → 与旧顺序一致；acquired image 在延迟期间不归还。
  - `sem_render_`（signal_sems）被延迟的 present 消费；同槽 10 对后才再用。
  - flush 出口：`AbortNpuPending`（历史重置）先 flush；`RenderPair` 单帧路径（guard 1x / mult=1）先 Finish 完 pending 再 flush；`Shutdown` 走 `vkDeviceWaitIdle`（未发出的 present 直接丢弃，swapchain 一并销毁）；`ResetRuntimeState` 清 defer 状态。
  - 失败：InferBegin/InferEnd 失败 → `out4` 清零（flow=0/mask=0/res=0 → 当前帧）+ 限频日志（同旧语义）；`FreeRuntime` 先 wait 在途 async。
  - `[lat]` 口径：源帧→`RenderPair` 返回（本次 Finish）；延迟 present 使**本对**的 present 不在本次返回前 → `[lat]` 少算 ~present 阻塞；实测 93–96 ms（对照 95–98）——**口径效应**；真实显示延迟 +1 对（~20 ms）。需要低延迟可 `XMX_NPU_DEFER_PRESENT=0`（但基本只拿 copy 收益）。

---

## 3. 实测（1080p，installed 目录 WGC，16s/条，稳态=去首 2s 窗中位）

数据：`tmp/opt7/runs*/<case>/log.txt`；汇总 `summary_runs{1,2,3}.json`（`analyze.py`）。
**控制组**：`XMX_NPU_ASYNC_INFER=0`（= v8 行为，在同 exe 里）。基线参考（opt4, v8+perf2）：41.8 fps / epoch 7.37 / wait 1.86 / ov 3.53 / copy 1.55 / present 6.48 / GPU 0.70。

| case（轮） | 配置 | 渲染 fps | [perf]合成=epoch | CB1 wait | infer avg | copy | start | iwait | outcopy | other | 并行 presblk | [lat] avg | 新帧/2s | drain丢/2s |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| **NOASYNC** (r1) | async_infer=0 | 40.8 | 7.90 | 2.03 | 3.85 | — | — | — | — | 5.87 | 0 | 95.96 | 82 | 17 |
| **NOASYNC2** (r2) | async_infer=0 | 39.9 | 9.18 | 1.98 | 4.28 | — | — | — | — | 6.88 | 0 | 97.56 | 80 | 18 |
| **NODEFER** (r1) | defer=0（仅 staging+async） | 40.9 | 6.88 | 2.15 | 3.79 | 0.04 | 0.12 | 3.67 | 0.04 | 0.46 | 0 | 94.66 | 82 | 16 |
| **NODEFER2** (r2) | defer=0 | 40.3 | 7.35 | 1.69 | 4.51 | 0.04 | 0.11 | 4.35 | 0.04 | 0.52 | 0 | 95.25 | 81 | 16 |
| **OPT7_A** (r1) | **默认** | 40.65 | **1.34** | 0.54 | 7.96* | 0.03 | 0.10 | 0.30 | 0.04 | 0.45 | 7.55 | 93.28 | 82 | 17 |
| **OPT7_C** (r2) | **默认**（聚焦） | 40.10 | **1.96** | 0.61 | 7.50* | 0.04 | 0.11 | 0.58 | 0.03 | 0.47 | 6.76 | 95.71 | 81 | 16 |
| **OPT7_D** (r2) | **默认**（聚焦） | 40.20 | **1.94** | 0.66 | 7.42* | 0.03 | 0.10 | 0.56 | 0.03 | 0.45 | 6.79 | 93.13 | 81 | 17 |
| **OPT7_E** (r3) | 默认（**前景丢了 43 次**，噪声） | 41.60 | 1.26 | 0.04 | 6.75* | 0.02 | 0.08 | 0.38 | 0.04 | 0.37 | 6.45 | 86.93 | 84 | 14 |
| VERIFY_ASYNC2 (r3) | 默认 + verify | 40.70 | 1.54 | 0.57 | 7.03* | 0.03 | 0.08 | 0.40 | 0.04 | 0.40 | 6.59 | 92.91 | 83 | — |

注：表中 `[perf]合成=epoch` 列取 `[perf] 合成`（`npu_acc_epoch_ms_` 的 2s 窗中位）；`[npu-async]` 的 30 对窗 epoch 中位为 1.56 / 1.98 / 1.82（A/C/D），同一口径差在窗长。
\* async 下 `[ifnet-npu] 推理 avg` = `last_infer_ms_` = **start_async→wait 返回的墙钟**（= copy+start+**presblk**+iwait），不是纯 NPU 算力；
纯 NPU 时间仍 ~3.5–4.3 ms（基线口径），已被 overlap。`copy/start/iwait/outcopy/other/presblk` 来自 `[npu-async]`（每 30 对）。
- **离群剔除**：`OPT7_B`（r1）11.15 fps / 呈现 869 ms —— 外部扰动（后经 present-opt 证实是 DSH GUI 盖住 re9 / 窗口状态），**作废不引用**。
  round1 的 OPT7_A、NODEFER、NOASYNC 在「聚焦修复」之前跑，但数值与 round2 一致 → 采信。
- **默认 3 条（A/C/D）中位**：fps **40.20**、epoch **1.94**（1.34–1.96）、wait 0.61、copy 0.03、start 0.10、iwait 0.56、outcopy 0.03、other 0.45、presblk 6.79、lat 93.3。
- **对照 2 条（NOASYNC/2）**：fps 40.3、epoch 7.90–9.18（中位 8.54）、wait 2.0、infer 3.85–4.28、present 5.7–6.9。
- 相对同 exe 对照：**epoch −6.6 ms、copy −1.5 ms、infer 串行 −3.5 ms；fps 基本不变（±1 噪声）**。

### 3.1 为什么 fps 没涨（`[loop2]`，OPT7_E 的 3 个 2s 窗）
```
[loop2] 2028ms/2s = render 681 + grab 576 + sleep1 374 + rel 74 + spin 0 + z 5 + stat 0 + peek 22 + 2s 0 + other 296
[loop2] 2032ms/2s = render 763 + grab 597 + sleep1 245 + rel 47 + spin 0 + z 7 + stat 1 + peek 16 + 2s 0 + other 354
[loop2] 1980ms/2s = render 734 + grab 400 + sleep1 283 + rel 81 + spin 0 + z 8 + stat 1 + peek 20 + 2s 0 + other 454
```
（`sum2s` 在 2s 块内打印时还没累加 → 该块耗时落在 `other`；E 的 3 窗对应 41.1/44.9/42.6 fps，整体 41.6）
- 每对（对照 NOASYNC2 → OPT7）：**render 14.2 → 9.0**；**grab 5.6 → 7.4**；**sleep/rel/other 5.2 → 8.6**。总和仍是 **~24.7 ms/对**（1000/40.5）。
- 迭代 211–291 次/2s；`新帧 80–84/2s` + `drain 丢 16–18/2s` → 交付 ~48.5/s；保留 40–41/s。
- 解释：NPU 让出 5 ms 后，主循环变成**等帧**（`sleep1` 250–370 ms/2s）、且 `capture.Grab` 自身从 5.6 涨到 7.4 ms/对（WGC 帧池/DWM 握手，与 present-opt 的 Grab 发现同向），
  再叠加未归因的 `other` 296–454 ms/2s（含 2s 统计块里的 ~16 条 `Logf` 与每轮簿记）。交付 48.5/s 里仍被 drain 丢掉 ~8/s。
  → **对间隔没缩短 = fps 没涨**；这不是 NPU/infer 的锅了。要 ≥47 需要动 Grab/drain/Sleep/日志（与 task-36/39 合流），单靠本改动不够。

### 3.2 数值验证（`[npu-verify]`，`XMX_NPU_VERIFY_LEGACY=1`）
```
[npu-verify] async vs legacy(out4): n=1 pairs, diff_floats=0/57344, max_abs_diff=0, legacy_ok=1
[npu-verify] async vs legacy(out4): n=8 pairs, diff_floats=0/458752, max_abs_diff=0, legacy_ok=1
```
同一对输入、同一 OpenVINO NPU request：**新 async+staging 路径的 out4 与旧同步 `Infer` 逐字节相同（8 对，458,752 floats，0 diff）**。
旧同步路径在 NPU_MVP.md 已验证与 pyov(NPU) bit-exact（max abs diff=0）。
独立 pyov 复算（`tmp/opt7/check_dump.py dump_async2 CPU`，用 async 落盘的 `npuin_e2e.bin` 复算 `out4_e2e.bin`）：
`max abs diff = 0.00389129, mean = 0.000188023` —— 这是 **NPU vs CPU 设备差**（旧文档「pyov」对照用 NPU 设备得到 0；本轮未再跑 pyov(NPU) 以免占 NPU/抢锁）。
落盘 dump：`tmp/opt7/dump_async2/{npuin_e2e.bin,out4_e2e.bin}`（async 路径）、`tmp/opt7/dump_legacy/`（旧路径）。

---

## 4. 复现 / 数据

```powershell
# 构建（opt7）
powershell -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-opt7\build-mingw.ps1
# 跑（自带 lock / 备份恢复 config / 最小化 DSH + 聚焦 re9）
powershell -NoProfile -ExecutionPolicy Bypass -File tmp\opt7\run_suite.ps1 -CasesFile tmp\opt7\cases2.txt -Seconds 16 -OutSub runs2
py310\python\python.exe tmp\opt7\analyze.py tmp\opt7\runs2\*\log.txt
# 数值 A/B（同一进程内 async vs legacy）
#   env XMX_NPU_VERIFY_LEGACY=1 → [npu-verify] 行
# 旧行为 A/B：XMX_NPU_ASYNC_INFER=0（=v8）；只关延迟 present：XMX_NPU_DEFER_PRESENT=0
```
- 用例：`cases.txt`（r1: OPT7_A/B, NODEFER, NOASYNC）、`cases2.txt`（r2: OPT7_C/D, NOASYNC2, NODEFER2）、`cases_diag.txt`（r3: OPT7_E, VERIFY_ASYNC2）、`cases_verify.txt`（VERIFY_ASYNC, DUMP_LEGACY）。
- 原始日志：`tmp/opt7/runs/`、`runs2/`、`runs3/`、`runs_v/`（每 case 有 `log.txt` + `meta.json`，含 config sha / 恢复校验 / 前景丢失计数）。
- **未完成**：原计划最后一轮「`[loop2]` 补记 2s 块耗时 + `XMX_WGC_DRAIN=0` 对照」——01:27 起排队等 lock，wgc-probe 连续持锁（01:29:48 起，机器 01:50 休眠/跨 18h）→ `run_suite` 超时退出，**没跑成**。相关假设（DRAIN0 可能到 ~45 fps 但延迟涨）**未验证，不引用为数据**。

## 5. 踩坑 / 风险 / 未做
- **坑 1（数值 A/B 钩子）**：`BindOut` 忘了清 `stage_bound` → VERIFY 模式下第 2 对起 async 仍写旧输出指针，`[npu-verify]` 报 397,690/458,752 diff（n=1 时 0）。
  修：`BindOut` 入口 `stage_bound=false` → 重跑 n=8 **diff=0**。**只影响 `XMX_NPU_VERIFY_LEGACY` 组合**（默认路径不调 legacy `Infer`，`stage_bound` 一直 true）。
- **坑 2（环境）**：present-opt 发现 DSH GUI 在前台会盖住 re9 → round1 的 OPT7_B 11 fps 是这原因（我们 round2 起加了 200ms 前景检查 + `Focus-Re9`；
  round3 OPT7_E 仍有 43 次前景丢失 / 聚焦失败，数据标噪声）。这解释了 session 内 fps 抖动（39.9–41.6）。
- **延迟**：延迟 present 让**显示延迟 +1 对（~20 ms）**；`[lat]` 数字看起来没变（93–96 vs 对照 95–98）是口径效应。
  若 present-opt 的窗口方案把 present 阻塞降到 ~1 ms，本 overlap 的收益也就消失（那时 `XMX_NPU_DEFER_PRESENT=0` 更合适，只留 staging+async）。
- 未做 / 待验：`mult=3/4`、`XMX_NPU_EARLY=1`、`--no-npu/--no-ifnet` 回归、`XMX_WGC_DRAIN=0` 组合、`XMX_SWAP_IMAGES` 组合、pyov(NPU) 复算、长稳 run（仅 16s 窗）。
  代码层面这些路径未改（`npu_async_infer_` 仅 `npu_async_` 为真时生效；`--no-ifnet`/`--no-npu`/同步路径不经过 `FinishOneNpuPair`）。
- `[perf] 合成` 口径变化：仍是 CPU epoch，但**扣掉**与 infer 并行的 `presblk`（`[npu-async] 并行 presblk` 单列）；`[perf] 合计` 不再等于「整对渲染时间」。

## 6. 建议（给 lead）
1. **本改动的收益是真的**：`epoch 7.9 → 1.9 ms`、`copy 1.5 → 0.03`、infer 3.5 ms 串行 → 0.3；`RenderPair 14.5 → 9.0 ms`。但**单独合入 fps 不动**（40.2 vs 40.8 对照），别只拿它报 +9fps。
2. **fps 的下一刀在 Grab/Sleep/统计/交付端**：`[loop2]` 显示 `grab 7.4 ms/对` + `sleep1` 250–370 ms/2s + `other` 300–450 ms/2s 是新的墙。
   优先：把 `capture.Grab` 7 ms 拆开（wgc-probe task-39）；把 `Sleep(1)` 换短等/把 drain 丢帧降下来；检查 2s 统计块的 `Logf`（`fflush` 每条）成本。
3. 与 present-opt（task-36）合并时注意：本改动的 overlap 窗口 = present 阻塞 6.5 ms；若他们把 present 降下来，应默认 `XMX_NPU_DEFER_PRESENT=0`（否则白加 1 对显示延迟）。
   （**v9 最终**：defer 改 auto —— FIFO=1 / 非 FIFO=0；immediate 下即 0；见 `README.md` §一）
4. 不想加显示延迟：`XMX_NPU_DEFER_PRESENT=0` 仍拿 staging 收益（epoch 7.9→6.9，~1 ms）。
