# OPT_P0 — WGC 有界 drain + `[grab] gap` / `[pace]` 打点 + `[lat]` 口径修正

> **历史快照（原文 v8，2026-12-16）** — 结论仅代表当时版本；**当前 = v9，见 `README.md` §一**。
> 本文旧默认/旧 exe 已过时：v8 报告（drain / 打点 / `[lat]` 口径修）；drain 已默认开；v9 继续在其上（async/t-mode3/alpha255）。保留作证据，勿按本文配当前版本。

> 只改副本 **`xmx-framegen-opt/`**（从 main v7 `xmx-framegen/` 复制，main 未动）。
> 日期：2026-12-16。参考：`tmp/opt-ideas/latency.md` §3.1/§4.0、`tmp/opt-ideas/pacing.md` §4 P0/§6、`tmp/opt-ideas/borrow.md` §3.4。
> 构建：`build-mingw.ps1` → `xmx-framegen-opt/xmx_framegen.exe`（1,390,052 B，
> SHA256 `6A05D83D257FD804EE8649962CCB68A9FBE91B4DE9C57310858191BBE9D5B117`）。
> 基线 main v7 exe：`xmx-framegen/xmx_framegen.exe` SHA256 `09DD7B2BDEECDFDBB92974A288C0186746229BC588D03A6EE22B8E4DD7AED348`（未改）。

## 0. 一屏结论

| # | 改了什么 | 位置 | 状态 |
|---|---|---|---|
| ① | **WGC 有界 drain**：`GrabTexture` 拿到一帧后，池里还有更新帧就 `CloseCaptureFrame` 还旧帧、只留最新；单次最多 12 帧（池只有 10 缓冲），有丢帧/事件/额外轮询/触顶计数；`XMX_WGC_DRAIN=0` 可关（A/B） | `src/wgc_capture.cpp:638-708`（drain 645-667）、`wgc_capture.h`、`capture.h/.cpp` | 已实现+编译 |
| ②a | **`[grab] gap`**：Grab 成功后 `QpcNow100ns() − 源帧时间戳`，每 2s avg/max/min + drain 计数；WGC=`SystemRelativeTime`，DDA=`LastPresentTime`（同基 QPC 100ns，可用于冒烟/对照） | `src/main.cpp:1179-1195`（采样）、`1353-1373`（日志）；`capture.cpp:247-253` | 已实现+冒烟见 §4 |
| ②b | **`[pace]`**：每次 `vkQueuePresentKHR` 的 QPC 起始时刻 → 每 2s 间隔直方图 `<4 / 4-10 / 10-20 / 20-40 / >40 ms` + avg/p50/p90/max + `>12ms` 次数 + 调用阻塞 avg/max | `src/vk_renderer.cpp:1901-1969`（`QueuePresentRecorded`/`take_present_pace`）、`main.cpp:1374-1385` | 已实现+冒烟见 §4 |
| ③ | **`[lat]` 口径修正**：Grab 时按槽快照 `frame_src_ts[c]` → `RenderPair(..., src_ts)` → `NpuPendingPair.src_ts` → `FinishOneNpuPair` 设 `npu_last_finished_src_ts_` → main 直接读；**不再**用 `frame_tex[fslot]` 反查 `src_time_[idx]` | `main.cpp:1179-1185, 1257, 1270-1281`；`vk_renderer.h:60,80,324`；`vk_renderer.cpp:2185,2296,2356-2370` | 已实现+冒烟见 §4 |

说明：原 `[lat]` 只看 WGC 零拷贝（`capture.zero_copy()`）。现在 `src_ts` 对 WGC/DDA 都在 Grab 时快照
（WGC=`SystemRelativeTime`；DDA=`LastPresentTime`），所以 **DDA 也能打出 `[lat]`**（DDA 仅作对照/冒烟，
它多了 DDA 拷贝路径，与 WGC 不应当直接横比；不过用它可以在 re9 占 GPU 时验证 `[lat]` 口径是对的）。

## 1. 改动明细（file:line）

### 1.1 ① WGC 有界 drain — `src/wgc_capture.cpp`

`WgcCapture::GrabTexture()`（`wgc_capture.cpp:638-708`）原逻辑：`TryGetNextFrame` 拿 **队首=最老** 一帧 →
`GetFrameTexture` → `UpdateSourceTime` → size 检查 → 查池下标 → `frame_[idx]=frame; src_time_[idx]=frame_st` → D3D12 fence signal。

新增（在第一次 `TryGetNextFrame` 成功之后、取纹理/时间戳/尺寸之前）：

```cpp
// wgc_capture.cpp:645-667
const int max_extra = DrainMaxExtra();          // 默认 12；XMX_WGC_DRAIN=0 → 0（关闭）
int dropped = 0;
for (int i = 0; i < max_extra; ++i) {
  IDirect3D11CaptureFrame* newer = nullptr;
  HRESULT hr2 = pool->TryGetNextFrame(&newer);
  ++drain_polls_;
  if (FAILED(hr2) || !newer) break;
  CloseCaptureFrame(frame);                     // 旧的还池（IClosable::Close + Release）
  frame = newer;                                // 只留最新
  ++dropped;
}
if (dropped > 0) { drain_dropped_ += dropped; ++drain_events_; ... }
```

- **有界**：循环上限 `DrainMaxExtra()`（默认 12 = 池 10 缓冲取空 + 余量；`0..32` 可用
  `XMX_WGC_DRAIN_MAX` 调；`XMX_WGC_DRAIN=0` 显式关闭，优先级最高）。不是无上限 `while`；
  无积压时只多一次返回空的 `TryGetNextFrame`，不丢帧、不 `CloseCaptureFrame`。
- **只对最终保留（最新）帧做**原有步骤：`GetFrameTexture(frame,&tex)`、`UpdateSourceTime(frame)`（只喂保留帧）、
  `size_changed_` 尺寸检查（不匹配 → `size_changed_=true` + 丢弃 → main 走重建）、池下标查找、`src_time_[idx]=frame_st`。
- 诊断计数（`WgcCapture` 成员，`wgc_capture.h:50-56,90-95`；`Shutdown` 清零 `wgc_capture.cpp:263-268`；
  `Capture` 透传 `capture.h:52-57`）：`drain_dropped()` / `drain_events()` / `drain_polls()` /
  `drain_max_dropped()` / `drain_capped()`。
- 初始化的 `[wgc-zc] 有界 drain: 单次最多丢 N 帧（...）` 在 `InitZeroCopy` 打印（`wgc_capture.cpp:555`）。
- 环境变量：`XMX_WGC_DRAIN=0`（关）、`XMX_WGC_DRAIN_MAX=N`（0..32，默认 12）。静态读一次。

### 1.2 ②a `[grab] gap` + drain 计数 — `src/main.cpp`

- `capture.last_grab_src_time()`（`capture.h:50`，`capture.cpp:191,200,250`）：
  WGC 零拷贝成功 = `wgc_.src_time(idx)`（SystemRelativeTime）；DDA 成功 = `info.LastPresentTime.QuadPart`；
  其它/失败 = 0。
- Grab 成功后（`main.cpp:1179-1195`）：`frame_src_ts[c]=src_ts`；`gap = (QpcNow100ns()−src_ts)/1e4`，
  累加 `grab_gap_sum/max/min/n`（过滤 `−1000..60000 ms` 的异常值）。
- 每 2s 统计块（`main.cpp:1353-1373`）打一行：
  ```
  [grab] gap avg 1.95 ms / max 10.09 ms / min 0.40 ms (n=41) | drain 窗内丢 0 帧/0 次 | 累计丢 0 帧 / 累计 0 次 / 单次最多 0 / 额外轮询 0 / 触顶 0
  ```
  （WGC 满池期望 gap≈50–120ms；drain 生效后应掉到 ≈0–1 个源帧间隔。）

### 1.3 ②b `[pace]` — `src/vk_renderer.cpp` + `src/main.cpp`

- `Renderer::QueuePresentRecorded(&pi)`（`vk_renderer.cpp:1906-1919`）：包住 `vkQueuePresentKHR`，
  记录 **调用开始时的 QPC 秒**（相邻两次开始时刻之差 = `pace_intervals_ms_`）与调用阻塞时长
  （`t1−t0` → `pace_blk_ms_`，单位 ms）。所有 present 都走它：
  `PresentSwapImages` 的逐张 present（`1970`）和同步路径 `pending_present_` 的 present（`2391`）。
- `Renderer::take_present_pace(PresentPaceStats*)`（`vk_renderer.cpp:1920-1969`）：每次取走并清零；
  返回 n、`hist[5]`（`<4 / 4–10 / 10–20 / 20–40 / >40 ms`）、avg/p50/p90/max、`over12`、阻塞 avg/max/n。
- main 的 2s 块（`main.cpp:1374-1385`）打：
  ```
  [pace] present 间隔 ms: <4:38 4-10:0 10-20:0 20-40:0 >40:38 | avg 25.87 / p50 1.66 / p90 53.15 / max 99.59 | >12ms 38/76 | 调用阻塞 avg 0.34 / max 3.36 ms (n=77)
  ```
  （一对 2 帧背靠背 present → 小间隔落 `<4` 桶，下一对之前的间隔落 `10–20/20–40/>40` 桶；`>12ms` 次数/阻塞时间用于看 pacing。）
- `ResetRuntimeState()` 清 `pace_*`（`vk_renderer.cpp:2935-2938`）：窗口/重建后不吃旧样本。
- 注意：间隔用 **present 调用开始时刻** 统计（不是返回时刻）；阻塞时长单列，二者别混。

### 1.4 ③ `[lat]` 口径修正 — 逐层携带 `src_ts`

旧：`main.cpp` Finish 后 `renderer.last_npu_finished_slot()` → `capture.wgc_src_time((int)frame_tex[fslot])`。
`frame_tex[fslot]` 指向池纹理下标，`src_time_[idx]` 可能已被后续抓帧覆盖/复用（且 `frame_tex[fslot]` 是“现在”的槽纹理）。

新流程：
1. Grab 成功：`frame_src_ts[c] = capture.last_grab_src_time()`（`main.cpp:1185`）。
2. 进 RenderPair：`renderer.RenderPair(frames, r, frame_src_ts[r])`（`main.cpp:1257`）；
   `RenderPair` → `RenderPairNpuAsync` → `StartNpuPair(..., src_ts)`（`vk_renderer.h:60,125-127`；
   `vk_renderer.cpp:2185`）把 `P.src_ts = src_ts` 存进 `NpuPendingPair`（`vk_renderer.h:324`）。
3. `FinishOneNpuPair()`：`npu_last_finished_src_ts_ = P.src_ts`（`vk_renderer.cpp:2296`，与旧的
   `npu_last_finished_slot_` 并列；`RenderPair` 开头两者都清 `vk_renderer.cpp:2363-2364`）。
4. main 在 RenderPair 返回后：`const INT64 st = renderer.last_npu_finished_src_ts();`（`main.cpp:1275`），
   `lat = (QpcNow100ns() − st)/1e4` → 原 `lat_sum/max/n` 逻辑不变。
5. 去掉 `else if (capture.zero_copy())` 限制：`st>0` 即记（DDA 也走同一路，用于对照/冒烟）。
   非 async / 本次无 Finish → `last_npu_finished_src_ts()==0` → 不记样本（与旧行为一致）。

`last_npu_finished_slot()` API 保留（未删，兼容）；`frame_src_ts` 在重建时清零（`main.cpp:1016`）。

## 2. 预期 / 怎么判读

- **WGC 满池态**（`[capture] 轮询/新帧 ≈1.0`）：drain 前 `[grab] gap` 应 ≈50–120ms（35fps 态≈120）；
  drain 后应掉到 ≈0–1 个源帧间隔；`[lat]` 应随 gap **同向等幅**下降（Δlat ≈ Δgap），
  `[capture] 轮询/新帧` 变大（池被抽干，轮询空转多了）；`drain` 计数 >0 且 `单次最多` 反映积压深度。
- **`[pace]`**：目标 120Hz 下 present 间隔应集中在 8.3/16.7ms 附近（±2ms）；`>40ms`/`>12ms` 应为 0 或极少；
  一对 2 帧 present-all 会表现为 `<4` 桶（burst）+ 下一对间隔（~20ms@35fps 源）；阻塞时长应为 0–数 ms。
- **`[lat]` 口径**：`[lat] ≈ (lag−1)·源间隔 + age + Finish`。DDA 冒烟里源 19.9fps（50.3ms）、lag=2、
  age≈50.3、Finish≈5–7 → 期望 ≈105–108ms，实测 107.8ms（§4）→ 口径闭合。
- **A/B**：同一 exe 用 `XMX_WGC_DRAIN=0` 关 drain 做对照（`[grab] gap` 应回到 50–120ms）。
  注意 WGC 下 `mult=0`（自适应）在 drain 后可能因 `UpdateSourceTime` 只看到保留帧把 `源窗口` EMA 抬高
  → `lround(120/sfps)` 可能跳 3x；**A/B 时务必显式 `--mult 2`（或 config `mult=2`）**（见 §6）。

## 3. 编译

```powershell
# 只编副本；脚本自行设置 TMP/TEMP=tmp\gcc-tmp
powershell.exe -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-opt\build-mingw.ps1
# 结果: 构建成功 1,357.5 KB → xmx-framegen-opt\xmx_framegen.exe
```

本次构建 exit 0、无涉及改动文件的 warning。

## 4. 实测 smoke（re9 仍在跑、GPU 约 90%；数字只作功能/合理性检查，**不作性能对比**）

> 注：两次 DDA 冒烟在时间上与 ab-runner 的 A/B 有交叉（lead 已确认污染时间线 23:33:50 / 23:39:27）；
> 这里只用它们验证「字段出现 + 数值口径合理」，A/B 结论以干净时段为准。

> 本环境限制：agent 启动的 exe 拿不到 WGC（§4.3 `CreateForWindow 0x80070005`），所以 **WGC 零拷贝下的
> drain / `[grab] gap` / `[lat]` 未能在本 session 实测**；DDA 路径完整验证了打点字段、口径与计数。
> 旧代码 DDA 下没有 `[lat]`（`else if (capture.zero_copy())`）；本次让 DDA 也用 `LastPresentTime` 算 `[lat]`
> → DDA smoke 能直接检验口径修正是否闭合。

### 4.1 DDA live（完整 10s，`--label opt-p0-smoke2`）

```powershell
py310\python\python.exe -X utf8 tools\gpu_live.py --project xmx-framegen-opt --no-build --seconds 10 --label opt-p0-smoke2 --allow-busy
```

结果：5 个 2s 窗；源 ~19.9fps / 50.3ms 间隔（re9 占 GPU 下 DDA 只有 ~20 对/s）；`渲染 19.6–20.2 fps → 输出 2x (39–40 fps)`；
NPU 后端、异步 depth=3 lag=2、推理 3.27ms、CB1 wait 0。

```
[lat] 源帧→present 平均 107.81 ms / 最大 117.39 ms (n=40；WGC SystemRelativeTime / DDA LastPresentTime → RenderPair 返回)
[grab] gap avg 1.57–1.86 ms / max 3.50–11.40 ms / min 0.38–0.63 ms (n=40) | drain 窗内丢 0 帧/0 次 | 累计丢 0 帧 / 累计 0 次 / 单次最多 0 / 额外轮询 0 / 触顶 0
[pace] present 间隔 ms: <4:40 4-10:0 10-20:0 20-40:0 >40:40 | avg 25.09–25.23 / p50 0.08–0.59 / p90 53.0–53.7 / max 56.7–58.4 | >12ms 40/80 | 调用阻塞 avg 0.31–0.44 / max 2.50–3.83 ms (n=80)
[ifnet-npu] 推理 avg 3.27 ms (n=30, max 3.88) | CB1 wait avg 0.00 ms（提交→wait 50.3 ms, depth=3）
[capture] 轮询 ~1000 次 / 新帧 40 / 等 D3D11 拷贝 0.1–0.5 ms / 源窗口 0.0 ms (0.0 fps)
[main] 渲染 19.9 fps -> 输出 2x (40 fps), 等帧+拿图 0.0/呈现 6.7/栅栏 0.0 ms, 单帧 7.08 ms
```

判读：
- **`[lat]` 口径闭合**：107.8 ≈ lag=2 的 1 源间隔(50.3) + `提交→wait`(50.3) + Finish(~5–7) → 与预算一致；
  `[grab] gap` ~1.8ms 很小（DDA LastPresentTime→Grab 合理）→ DDA 源时间戳与 QPC 同基（旧代码 DDA 无 [lat]）。
- **`[grab]`**：n≈40/窗（=成功 Grab 数），gap avg 1.6–1.9 / max 3.5–11.4 ms（DDA 合理）；drain 恒 0（DDA 不走 WGC drain，符合预期）。
- **`[pace]`**：80 present/2s ✓（19.9 对/s × 2 帧 × 2s ≈ 80）；DDA 20fps 下每对 2 张背靠背 → `<4` 40 次（间隔 0.1–0.6ms）
  + `>40` 40 次（对间隔 ≈53ms）；FIFO present 调用阻塞 avg 0.3–0.4 / max 2.5–3.8 ms。字段/分位/直方图工作正常。
- 首跑（`opt-p0-smoke`，4 窗）数值一致（[lat] 108.1/107.9/108.8/107.9；gap avg 1.76–1.95），
  但 t≈9.9s 被其他 agent 的 `Stop-Process xmx_framegen` 误杀（rc=-1）；已用上面的 5 窗重跑替代。

### 4.2 （留档）首跑 DDA 摘要

`[main] 渲染 19.8 fps → 输出 2x (40 fps)`；`[lat] 108.13/107.89/108.83/107.94`；`[grab] gap 1.95/1.76/1.90/1.95`；
`[pace] <4:38-40 >40:38-40, 调用阻塞 0.23–0.35/2.57–3.36ms`；`drain 0`。与 §4.1 重跑一致。

### 4.3 WGC 零拷贝 smoke：环境不可用（`CreateForWindow 0x80070005`）

命令：`py310\python\python.exe -X utf8 xmx-framegen-opt\tools\opt_p0_smoke_wgc.py --seconds 12 --drain 1`

日志（新起的 opt exe，WGC 初始化阶段）：
```
[main] WGC 目标窗口: "RESIDENT EVIL requiem" hwnd=00000000001f0e36 rect=0,0 1920x1080
[wgc-zc] CreateForWindow 0x80070005
[capture] 零拷贝初始化失败，退回 WGC+拷贝模式
[wgc] step1c CreateForWindow hr=0x80070005 item=0000000000000000
[wgc] CreateForWindow 0x80070005
[capture] WgcCapture::Init 失败
[main] WGC 初始化失败，退回桌面复制采集
```
→ 未进入 `GrabTexture`/drain；之后实际是 DDA 回退跑了 12s（19.7fps，drain 0）。这与仓库既有记录一致：
`RESIZE_FIX.md:21,212`「WGC 测试窗口在本机 CreateForWindow 返回 0x80070005」、`NPU_ASYNC.md:225`「本 session 拿不到可 WGC 捕获的窗口」。
→ **WGC 实测留给 lead/用户端**（lead 正在对照 installed v7 是否也 0x80070005，见 §4.5）。
- 脚本已改进：若日志没有 `[capture] WGC 零拷贝模式`（WGC 不可用→回退 DDA），立即终止，不再白跑 12s 污染 A/B。
- 脚本默认 `--mult 2`（避免 mult=0 自适应被 EMA 影响）；不改 config.ini；持 `tmp/gpu-bench.lock`；只 terminate 自己的 pid。

### 4.4 待 WGC 跑时看什么（判据）

- `[wgc-zc] 有界 drain: 单次最多丢 12 帧` 出现在 `[capture] WGC 零拷贝模式: 10 张池纹理 ...` 之后；
- 满池窗口（旧 `[capture] 轮询/新帧 ≈1.0`）：`[grab] gap` 从 ~50–120 掉到 ≲1 源间隔；`[lat]` 同幅下降；`drain 窗内丢 >0 帧`；
  `[capture] 轮询/新帧` 升至 >1（空转多了）；
- `XMX_WGC_DRAIN=0` 对照（同 exe、同 `--mult 2`）：drain 计数 0、gap 回到 50–120ms；
- `[pace]`：看 `>12ms` 次数/分位/直方图与 drain 前对照（需 ABAB + 同场景）。

### 4.5 环境对照（WGC 0x80070005 是否环境因素）— **未定论**

尝试用同一 agent shell 起 installed v7 exe（cwd=`%LOCALAPPDATA%\xmx-framegen`，config `capture=wgc, fg=0, lag=2`）：
- 直接 `subprocess.Popen` 与 `cmd.exe /c start "" exe` 两种方式各跑 >45s：**进程确实起来了**（诊断脚本枚举到
  其窗口：`stats`(XmxFgStats, 可见) + `xmx-framegen overlay`(隐藏) ），但 **45s 内 installed 的
  `xmx-framegen.log` 0 行新增**（连 `[main] 已读配置` 都没有；`size0` 后无任何字节；文件时间戳未变），
  也没有 `[main] 运行中`。同一时刻该 log 可写（append-open OK）、ACL 正常，且 ab-runner 的 shell 用同 exe 同
  log 跑是正常的（23:44–23:47 有 37KB 新增）→ 从我的 shell 起 installed exe 的日志落盘/启动行为异常，
  **无法判定 installed 是否能 WGC**（未看到 CreateForWindow 结果）。
- 未继续追（避免再抢锁/干扰 quality-impl / ab-runner 的测量）；WGC 0x80070005 的归属（环境 vs opt 构建）
  留给 lead/用户侧验证。我的 opt exe 在同一 shell 下 DDA 路径日志/渲染完全正常（§4.1）。
- 结论：**按「DDA smoke + WGC 未实测」交付**；上面 §4.4 给了 WGC 跑时的判据。若 lead 侧 WGC 可跑、
  请用 `xmx-framegen-opt/tools/opt_p0_smoke_wgc.py --drain 1` 与 `--drain 0` 各 12s（或直接用 opt exe
  `--capture wgc --window "RESIDENT EVIL" --mult 2`），看 `[grab] gap` / `drain` / `[pace]` / `[lat]`。

## 5. 验收清单（给 lead / 后续 A/B）

1. 日志出现 `[grab] gap ...`、`[pace] present 间隔 ...`、`[lat] ... DDA LastPresentTime / WGC ...`；
2. WGC 满池窗口：`drain 窗内丢 >0 帧`，`[grab] gap` 小（≲1–2 源间隔），`[lat]` 同幅下降，`轮询/新帧` 上升；
3. `XMX_WGC_DRAIN=0` 对照：drain 计数 0、gap 回到 50–120ms（同场景/同 `--mult`/同源状态）；
4. `[pace]` 直方图/分位/`>12ms` 用于前后「丝滑」对照；
5. 不回归：`XMX_WGC_DRAIN=0` 时行为 == 旧逻辑（仅多打点 + `[lat]` 口径修正）；DDA live fps/推理/CB1 wait 不变；
   `--mult 1`、`XMX_NPU_SYNC=1` 等路径编译/运行不崩（`src_ts` 默认 0）。

## 6. 风险 / 注意点

1. **`UpdateSourceTime` 只看保留帧 → `源窗口` EMA 可能被抬高**：丢 k 帧时 dt≈k 倍源间隔，0.8/0.2 EMA 会
   短时升高 → `mult=0` 自适应可能把 `lround(120/sfps)` 跳到 3x（当前 installed config `mult=2` 固定，
   不受影响；副本 `config.ini` 是 `mult=0`，**WGC A/B 请用 `--mult 2`**）。若要长期默认开 drain，
   建议把 `source_frame_ms_` 改成「丢帧时按源时间戳差÷(丢掉+1)」或用最近中位（不属于本次 P0 范围）。
   另一个影响：`t_step = display_interval / src_interval_ms` 会随 EMA 抖动（该问题旧代码已有）。
2. **drain 的代价**：每次 Grab 多一次 `TryGetNextFrame`（无积压时返回空），积压时多 `CloseCaptureFrame`；
   `[loop] 采集` / `R_grab` 可能变长（从旧满池的 4–5ms 变到多少需 WGC 实测；预期总延迟净降）。
3. **画质**：丢旧留新 → 被保留的 prev/cur 时间跨度可能 >1 源帧（大位移时插值跨度变大、鬼影风险）。
   默认「有积压就丢」最激进；需要更保守可用 `XMX_WGC_DRAIN_MAX=1`（每次最多丢 1 帧，逐次追平）
   或 `XMX_WGC_DRAIN=0` 做对照。**建议 lead 做 drain on/off + 画质（quality-impl 的 A 档）联合评估**。
4. **`[lat]` 的语义**：仍到「RenderPair 返回（present 已提交）」为止，不含 FIFO/DWM/scanout；
   `lat` 用 pair 的 `src_ts`（Start 时快照），比旧口径更可信；WGC vs DDA 的 `src_ts` 基不同（SystemRelativeTime
   vs LastPresentTime），不要跨捕获模式直接比绝对值。
5. **`[pace]` 的间隔是 present 调用开始时刻差**；若某次 present 阻塞很久，下一次的开始时刻相应后移。
   阻塞时长单列在 `调用阻塞`。`>40` 桶包含 ≥40ms（含成对 burst 后的正常对间隔 20–33ms 落 `20–40`）。
6. 本次没有改 main/installed、没有改 `xmx-framegen/` 任何文件；`xmx-framegen-opt` 除上面 7 个源文件 +
   `OPT_P0.md` / `OPT_P0.diff`（vs main 的 unified diff，可 cherry-pick）+ `tools/opt_p0_smoke_wgc.py` /
   `tools/opt_p0_probe_wgc_env.py` / `tools/opt_p0_diag_launch.py` + smoke 日志 + 重编 exe/build 中间物外未动其他
   （config.ini 未改，hash 与 main 一致；`capture=dda, mult=0, lag=2, fg=1`）。
7. 未做（超出本次 P0）：swapchain 8→4、lag=1、present=immediate、`[lat]` p50/p90（只有 avg/max）、
   `[present]` 每次调用耗时分布（只在 `[pace]` 里给了 avg/max）、`mult`/EMA 修复。

## 7. 复现命令

```powershell
# DDA live smoke（锁由 gpu_live 自己拿/放；需无其它 xmx_framegen.exe 在跑）
py310\python\python.exe -X utf8 tools\gpu_live.py --project xmx-framegen-opt --no-build --seconds 10 --label opt-p0-smoke --allow-busy

# WGC 零拷贝 smoke（drain 开 / 关 A/B；脚本自己拿锁、只终止自己启动的 exe、不改 config）
py310\python\python.exe -X utf8 xmx-framegen-opt\tools\opt_p0_smoke_wgc.py --seconds 12 --drain 1
py310\python\python.exe -X utf8 xmx-framegen-opt\tools\opt_p0_smoke_wgc.py --seconds 12 --drain 0
```
