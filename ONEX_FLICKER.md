# ONEX_FLICKER — 1x（手动 1x / XMX_FPS_GUARD_FORCE=1）卡顿+闪动：根因与修复

2026-12-21 · onex-flicker · 副本 `xmx-framegen-onex/`（源自 main v11.11）

- 旧 exe（main v11.11，`261E566D…B94C`，1,602,974 B）：`261E566D2C58C76128CF0605530BBC25285CD25EF009974787545782342CB94C`
- 新 exe（副本，1,606,107 B）：`B44A9166F8E61EFCEEED73A3B67060C0ECC6EFB05F339C3D2BA4BFDE7A34190A`
- 改动：仅 `src/main.cpp` + `src/vk_renderer.h`（`ONEX_FLICKER.diff`，10,873 B）。main / installed 未动。
- 运行时验证目录：`%LOCALAPPDATA%\xmx-onex`（exe+weights+openvino；原因见 §3.1）。
- 原始数据：`onex_live/`（`*.on.csv`、`*.log`、`summary.txt`、`summary.json`、`trace.txt`）；
  作废的一次运行在 `onex_live_bad_dda/`（见 §3.1）。

## 0. 一句话结论

**1x 没有走 interp/flow，也没有 `pending_present_` 交替的问题。** 「1x 也卡、会闪」来自
**guard / 手动 1x 仍然走旧的「overlay 单帧重呈」路径**：游戏 PresentMon 实测稳定 **60.15 fps** 时，
overlay 自己的 swapchain 只出了 **55.22 fps**，显示间隔 **p90 33.35 ms、≥33 ms 占 19.6%**
（约每 5 帧一个 33 ms 空档 = 可见的顿/闪）；同一窗 drain 只丢 9 帧/1 次、主线程 present 0.2–0.8 ms、
worker 阻塞 <1 ms，**不是 present 阻塞、也不是 drain 丢帧**。缺的 ~5 fps 发生在 **WGC 交付**：
FrameArrived 只有 ~108 次/2 s（54/s），而游戏自己在 60.15 fps 出 present。
修复：**手动 1x 与 `XMX_FPS_GUARD_FORCE=1` 并入 v11.3 已有的「原生直出」状态机**
（隐藏 overlay、停 Grab/RenderPair/present，让游戏自己上屏）→ re9 恢复 **60.16 fps**、477/477 帧都显示、
回到 `Hardware Composed: Independent Flip`，与 fg=0 原生基线（60.15 fps）相同。

## 1. 代码审查（1x 路径）

结论：**旧 1x 没走插帧/光流；没有发现帧序错位/重复/旧帧；`pending_present_` 不在 1x 路径上。**

| 检查点 | 代码事实 | 结论 |
|---|---|---|
| 1x 是否跑 interp/flow | `RenderPair()`：`want_synth = frames > 1`；`frames==1` 时 `if (want_synth)` 整段光流/XMX/IFRNet 跳过；`RecordPresentCommands(frames=1)` 只画最后一张，`p.use_flow=0; p.t=1.0`；`interp.frag` 在 `pc.use_flow==0` 首行 `outColor=vec4(cur)` 直接输出 `uCur`（`shaders/interp.frag:57-60`）。 | **不走**；1x = uCur 直通，仅经过 interp 管线做一次全屏拷贝 draw。 |
| 1x 的 NPU pending | `RenderPair()` 在 `frames==1` 时先 `while(npu_q_n_>0) FinishOneNpuPair()`（只在 2x→1x 切换那次收尾），再走旧单帧路径。稳态 1x `npu_q_n_==0`、`npuin 0.00`。 | 只有切换时的一次性 drain；不是稳态源。 |
| `pending_present_` 延迟 present | 仅在 `!present_worker_on_` 且 `frames>1` 时设置（`vk_renderer.cpp` 3496-3505 段）；1x 根本不会设。默认 `present_worker_on_=true`，且本机日志显示独立 present 队列已启用（family1）。 | **无关**；1x 不会交替。 |
| `XMX_PACE2X` | `Pace2xBeforePresent()` 第一行：`if (!pace2x_on_ || count != 2) return;`，worker 只在 job.count==2 时调用。 | **1x 无 2x 节拍 wait**。 |
| 帧序/旧帧 | `c=pipeK%kSlots; Grab(c); ++pipeK; r=(pipeK+kSlots-lag)%kSlots`；lag=1 时 r==c（拿到的同一帧）。每槽先 `TryWaitFence/WaitFence`，零拷贝再 `TryRetirePresent(r)` 成功后才 `SetSlotTexture(uCur)`；present CB 之后等该槽 present fence 才回收 WGC 纹理。主线程记录 `等帧+拿图 0.0ms / 栅栏 0.0ms`，没有等不到/重绑竞态。 | 未发现错位/旧帧/重复。PM 上旧的 1x overlay swapchain 439 帧**全部**有 display-change（NA=0）、`<4ms` 仅 1 次（非 burst 重复），表现是「间隔空洞」而不是「同一帧连出」。 |
| 采集 | WGC 零拷贝 10 池纹理 1922×1119；`Grab` 有界 drain 最多丢 12 帧；`drain_dropped` 在全 13 s 日志切片只 **9 帧 / 1 次**（约 0.6%），远不够解释 60→55。 | drain 不是主因。 |

**旧 1x 路径还有一个浪费**：`RecordPrevCopy` / `uPrev` 直采在 frames==1 时仍被 main 绑定、`prev_hold_tex` 仍被 pin 到
下一次 present 完成（1x 的 `use_flow=0` 根本不读 uPrev）→ 多占 WGC 池帧、多一些 GPU/描述符工作；不是根因，但说明
「1x 走 overlay 重呈」本身就不是零成本。

## 2. 根因：旧 1x 的 overlay 单帧重呈（不是 interp / 不是 present 阻塞）

### 2.1 installed 现场（用户 1x 段，`%LOCALAPPDATA%\xmx-framegen\xmx-framegen.log` 217474–218120）

- 217552 `[pacing] … force=1` → 这是 `XMX_FPS_GUARD_FORCE=1` 强制 guard（217558 的
  `[guard] … 真源 EMA 58.8 fps < 12.0 → 直通 1x` 文案里的 58.8<12 是强制路径的无害假文案）。
- 218037 `[main] 渲染 53.5 fps -> 输出 1x (54 fps), 等帧+拿图 0.0/呈现 0.3/栅栏 0.0 ms, 单帧 0.25 ms | 源窗口 20.1 ms (49.9 fps)`
- 218040 `[grab] … drain 窗内丢 0 帧/0 次 | 累计丢 11 帧/3 次`；`worker阻塞 avg 0.07 / max 1.55 ms`；
  `[pace] p50 16.86 / p90 24.64 / max 35.51 ms | >20ms 23/108`。
- 关键对照：**v11.3 就已经为 backoff level2 写过**「1x 经 overlay 重呈 52–58 fps、p90 19–25 ms、
  源 56–60 掉 5–10%，用户体感掉到 1x 很卡」→ 所以把 level2 改成「隐藏 overlay、停 Grab/RenderPair/present」的
  原生直出（`main.cpp` 3317 原注释、README v11.3）。但 **guard（含强制）/手动 1x 从未接到这个状态机**——
  它们只是把 `frames` 算成 1，然后照旧走 overlay 单帧路径。这就是漏网的同款问题。

### 2.2 本次 live（RE9 前台，PresentMon 2.5.1，8 s 窗口；同机同 config）

条件：副本 config `fg=1 mult=2 xmx=1 ifnet=1 npu=1 layered=1 wda=1 hide=0 copy=1 capture=wgc present=fifo lag=1 auto=1`；
env `XMX_LAT_PRESET=zero`；args `--capture wgc --mult 2`（guard 用例再设 `XMX_FPS_GUARD_FORCE=1`）或 `--mult 1`。
启动后 settle 3–5 s，再 PresentMon `--timed 8` 抓 `re9.exe` + xmx（旧 exe 名是 `xmx_framegen_v1111.exe`，也一并抓）。

| 用例 | re9 Present fps | re9 BetweenPresents p50/p90 | overlay swapchain | overlay BetweenPresents p50/p90/p99/max | overlay display p90 | display ≥33ms | display NA（未显示） |
|---|---:|---|---|---:|---:|---:|---:|
| native_a（无 overlay） | **60.15** (480/7.96s) | 16.61 / 17.18 ms | — | — | — | — | 0/480 |
| native_b | **60.12** (476/7.90s) | 16.59 / 17.43 ms | — | — | — | — | 0/476 |
| **old_guard1x**（旧 exe） | **60.15** (478/7.93s) | 16.62 / 17.15 ms | **55.22 fps** (439/7.93s) | 16.79 / 24.40 / 26.34 / 34.87 ms | **33.35 ms** | **19.6%** | 0/439 |
| **new_guard1x**（修后） | **60.16** (477/7.91s) | 16.61 / 17.18 ms | 无 present（原生直出） | — | — | — | 0/477 |
| **new_mult1**（`--mult 1`，修后） | **60.16** (479/7.95s) | 16.63 / 17.10 ms | 无 present（原生直出） | — | — | — | 0/479 |
| new_2x（默认 2x 对照，未改） | 45.88 (364/7.91s) | 21.74 / 24.51 ms | 83.5 present/s（真 swapchain n=661） | 8.82 / 18.85 / 34.37 / 64.37 ms | 25.03 ms | — | re9 207/364 NA；xmx 自身 73/661 NA |
| new_mult1_toggle（F-toggle off→on 自检） | **60.12** (598/9.93s) | 16.65 / 17.23 ms | 无 present | — | — | — | 3/598（toggle 瞬间） |

补充（old_guard1x 的 overlay swapchain 单列，剔除 PresentMon 给 Vulkan 附带的 `SwapChainAddress=0x0`、
`SyncInterval=-1` 的 130 条 DWM 伪记录 — 它们不是我们的 present）：

> **PM 解析注意**：`summary.txt` 的 `xmx_framegen` 组是**未过滤**的（把 `SwapChainAddress=0x0` 的 DWM 合成伪记录也加进去了）：
> old_guard1x 全量 569 行 → 真实 swapchain 0x180F… 439 行（55.22 fps）；new_2x 全量 914 行 → 真实 swapchain 0x1E11… 661 行
> （83.5 presents/s，另 253 条 0x0 伪记录）。**上表 overlay 行只引用按真实 swapchain 过滤后的数字**；
> 2x 的 `[main]` 日志 cadence 写 100–107 fps，与 PM 真 swapchain 83.5 presents/s 不一致（Vulkan present 事件采样口径，
> 未影响 1x 结论）— 2x 的既有表现不在本次修复范围，也未改。

- overlay **439 presents / 7.932 s = 55.22 fps**；BetweenPresents **p50 16.79 / p90 24.40 / p99 26.34 / max 34.87 ms**，
  ≥20 ms = **16.6%**、≥25 ms = 7.3%。
- display-change **p50 16.66 / p90 33.35 / p99 58.34 / max 75.02 ms**；**≥20 ms 24.8%、≥33 ms 19.6%**；
  `MsUntilDisplayed` p50 20.61 / p90 45.35 ms。→ 每 5 帧左右一次 33 ms 空档，肉眼就是周期性顿/闪。
- 同期 re9 本身 60.15 fps、BetweenPresents p90 17.15 ms（**游戏自己没掉帧**）；但 re9 的 478 个 present 里
  仅 155 个拿到 display-change（其余 323 个 NA，因为被 opaque overlay 盖住、由 overlay 上屏）。
  两次 old_guard1x 复测：re9 = **60.15 fps**（另一次旧 PM 未抓旧 exe 的 8 s 窗 = 58.74 fps）→ 不是游戏源被拖慢。
  installed 日志里“源EMA 42.6–60 摆、源窗口 49.9”是 **WGC 交付时间戳 EMA**（`capture.source_frame_ms()`），
  不是游戏 PresentMon 实测；它摆多少由 WGC 交付抖动决定。
- overlay 自己的 `MsGPUBusy` p50 **3.31 ms**、`MsGPUTime` p50 16.49 ms、`MsGPUWait` p90 13.99 ms（GPU 饱和排队），
  `MsInPresentAPI` p50 0.30 ms。即：**GPU 已被游戏+overlay 占满，overlay 的 copy/present 在 GPU 队列里等**，
  WGC `FrameArrived` 随之只有 **~108 次/2 s = 54/s**；我们主线程 0.2–0.8 ms 完成、没卡在 present。
- old 日志（13 s 切片，6 个 2 s 窗）：`[main] 渲染 50.4→56.0 fps，输出 1x 50/54/55/56/55/55 fps`；
  `等帧+拿图 0.0 / 呈现 0.2–0.8 / 栅栏 0.0 ms`；`worker阻塞 avg 0.06 / max <1 ms`；`[pace] p90 24.9–25.3 ms，>12ms 100%`；
  `[grab] drain 累计丢 9 帧/1 次`。**缺的 ~5 fps 在 WGC 交付 → overlay 呈现这一段；不是 present 阻塞、不是 drain 丢帧、不是 interp/flow。**

### 2.3 缺失 4–6 fps 的归属（回答任务 3）

1. **不是游戏源**：同一 8 s 窗里 re9 PresentMon = 60.15 fps（p90 17.15 ms），与 fg=0 基线 60.15/60.12 相同。
2. **不是 Drain**：13 s 才丢 9 帧（~0.6%），只解释 0.3 fps 量级。
3. **不是主线程/present worker/acquire/pace**：等图 0.0 ms、呈现 0.2–0.8 ms（CPU 侧）、栅栏 0.0 ms、worker 阻塞<1 ms；
   `XMX_PACE2X` 1x 不走。
4. **是 WGC 交付 + overlay 重呈**：`FrameArrived` 54/s（正常 WGC 应 ~60/s）；同时 overlay swapchain 实测 55.22 fps，
   `MsGPUBusy` 3.3 ms、GPU 排队等待 p90 14 ms → 在 GPU-bound 的 RE9 上，overlay 每帧全屏 copy + DWM 合成
   把 WGC/合成带节奏地拖到 ~55 fps，并造成 33 ms 显示空洞。
5. **修法验证**：不用重呈，让游戏直接上屏（= F 关掉的原生路径），re9 立刻回到 60.16 fps / 0 漏显示 / Independent Flip。

## 3. 修复（仅副本）

### 3.1 先踩到的坑：工作区 exe 跑 WGC 会 E_ACCESSDENIED

从 `xmx-framegen-onex\xmx_framegen.exe`（Documents 工作区）直接运行：日志
`[wgc-zc] CreateForWindow 0x80070005` → `WgcCapture::Init 失败` → `WGC 初始化失败，退回桌面复制采集（仅本次运行）`
→ DDA 1920×1080、源 0.0、out 19 fps（完全无效）。把 exe+weights+openvino 放到
**`%LOCALAPPDATA%\xmx-onex`**（Medium IL、与其它 xmx-* 同约定）后 WGC 零拷贝 10 张 1922×1119 正常。
这 8 s 作废数据在 `onex_live_bad_dda/`，未计入。**注意：如果后来的人从工作区直接起副本 exe，会复现该 DDA 回退，
不是性能回归。**

（另：给 PS 5.1 的测试 harness 写了 UTF-8 无 BOM 的中文注释 → PS 5.1 按 GBK 读会把顶层的 `$exeNew` 赋值吞掉
（诡异 `$exeNew=null`）；该 .ps1 现在带 BOM。产品 exe 不受影响。）

### 3.2 改动（`src/main.cpp`、`src/vk_renderer.h`；详见 ONEX_FLICKER.diff）

1. **新纯函数 `OnexWantNativeBypass(fgOn, forceMult, guardForce, backoffLevel)`**：
   `fgOn && (forceMult == 1 || guardForce == 1 || backoffLevel == 2)`。
2. **把 v11.3 的 `nativeBypassActive` 状态机从「仅 level2」扩展成「level2 ∪ 手动 1x ∪ guard_force」**：
   - 进入：`release_pending_frames()`、**`renderer.AbortNpuPendingForBypass()`**（新增 public 包装，转调私有
     `AbortNpuPending`；否则退出直通后 `TryRetirePresent` 会撞在途 Npu 槽自旋 1 s 误重建）、`ResetHistory()`、
     `prev_hold_tex=-1`、`ShowWindow(SW_HIDE)`；日志 `[native-bypass] 进入原生直通： 手动1x / guard1x(XMX_FPS_GUARD_FORCE=1) …`。
   - 停留：`pause_housekeeping` + `update_stats(0.0)` + `Sleep(1); continue`，不 Grab/RenderPair/present。
   - 退出（手动 1x 改回 2x 等）：`focus_reset_runtime(tn, keep_gpu_backoff=true)` + stall 标记重置 +
     `ShowWindow(SW_SHOWNOACTIVATE)`，日志 `[native-bypass] 原生直通退出（backoff_level=%d mult=%d guard_force=%d）`。
   - level2 hold 到期逻辑：若仍被 onex 选中则继续直通（只把 backoff 状态推进到 level1），不弹 overlay；
     否则照旧走 2x 短探测。
   - toggle 处理：`nativeBypassActive = false`（强制下一轮重新判定/重新隐藏 overlay；修「关→开 1x 时
     ShowWindow 显示后没人再隐藏」的状态）。
   - 日志前缀：原 `[re9-degrade] 进入原生直通…` → `[native-bypass] 进入原生直通…`；退出同理。
     **lead 合并文档时注意 grep 新 tag**（原 `[re9-degrade]` 其他 2x 探测/失败日志未改）。
3. **`--onex-selftest [--onex-selftest-out <txt>]`**：13 条 fg/mult/guard_force/backoff 判定表
   （manual 1x、guard_force=1、level2 → native；mult 2/3/4、level1、fg=0 → overlay）；写 `onex_selftest.txt`。

### 3.3 没有改/刻意不覆盖

- **真·低帧自动 guard**（源 EMA <12 fps 持续 2 s 触发 `gov.guard_on`，非 force）仍走旧 overlay 1x 路径：
  该 guard 退出依赖源 EMA 回升，若停抓就测不到，需要额外的 probe 状态机（未在本次时间盒内做；低帧 <12 fps 下
  overlay 成本小，且它不是用户 60fps 的场景）。**强制 guard_force 与手动 1x 已覆盖。**
- 自动 cadence 在 ratio<2 时算出 1x 的极高源帧率场景（>display 刷新附近）仍走 overlay；同样留后续。
- 2x/3x/4x 路径、NPU 推理、shader 均未改。

## 4. 验证

1. **离线 selftest（新 exe，副本目录）**：
   - `--onex-selftest` → **PASS (cases=13 fails=0)** → `onex_selftest.txt`（13/13 OK）。
   - `--lowfps-selftest` → **PASS (fails=0)**（回归）；`--cadence-selftest` → **PASS (fails=0)**。
2. **live A/B**（§2.2 表）：old_guard1x 55.22 fps / display ≥33ms 19.6% vs new_guard1x 60.16 fps、new_mult1 60.16 fps、
   native 60.15/60.12 fps；`new_guard1x` 日志只有
   `[native-bypass] 进入原生直通： guard1x(XMX_FPS_GUARD_FORCE=1) → 隐藏 overlay，停 Grab/RenderPair/present…`，
   之后无 `[main] 渲染`/`[pace]`/`[grab]` 行（完全停抓）。
3. **toggle 自检**（`XMX_TOGGLE_TEST_AT=8,10`，new_mult1，10 s PM）：日志
   `[main] 插帧 关闭` → `[main] 插帧 开启` → `[native-bypass] 进入原生直通： 手动1x` 再次出现；
   re9 60.12 fps（598/9.93s）、全部 <20 ms BetweenPresents，仅 toggle 瞬间 3 个 Composed: Flip 的 NA。
4. 证据文件：`onex_live/summary.txt`（各 case 全量统计）、`onex_live/new_guard1x.log`、`onex_live/new_mult1_toggle.log`、
   `onex_live/old_guard1x.on.csv`（含 `xmx_framegen_v1111.exe` 的 0x180F… swapchain 行）、`onex_live/trace.txt`。

## 5. 风险 / 限制 / 后续

- 手动 1x 或 guard_force=1 现在**隐藏 overlay、呈现原生画面**（语义就是「不插帧直通」；与 F 关闭一样，不改
  `g_fg_on`/config）。视觉上：切 1x 后画面变成原生输出、延迟更低；监控面板仍在独立窗口。**这是预期行为。**
- 从 1x 切回 2x 未做 hotkey live 测试（没有现成的 mult 切换测试钩子）；但退出分支 = v11.3 level2 同一段
  `focus_reset_runtime + ShowWindow + ResetHistory` 路径，已由 toggle 自检验证「隐藏→恢复→再隐藏」和
  toggle 重新进入。**合并后请用户用托盘/热键 1↔2 实测一次。**
- 强制 guard 文案（`真源 EMA x < 12.0` 但 x 可能 60）是旧日志瑕疵（强制路径），不是这次引入的 bug。
- 2x/3x/4x 不在本次修改范围；本次 new_2x 对照显示 2x 仍吃 GPU（re9 45.9 fps、xmx 真 swapchain 83.5 presents/s、
  日志 cadence 2.38–2.78x → 100–107 fps），未改，不作为回归依据。

## 6. 需要用户怎么配合

1. **先不要动 main/installed**：这是副本修复，等 lead 审/合并；本副本可执行文件在
   `xmx-framegen-onex\xmx_framegen.exe`，运行时目录 `%LOCALAPPDATA%\xmx-onex`。
2. 让 **RE9 保持前台**（PM 8 s 窗内不能切走，失焦保护会暂停）。测 1x 用：
   - 托盘/热键选「1x（不插帧）」或 `--mult 1`，或测试 env `XMX_FPS_GUARD_FORCE=1`；
   - 预期日志 `[native-bypass] 进入原生直通： 手动1x …` 或 `guard1x(XMX_FPS_GUARD_FORCE=1)`，之后没有 `[main] 渲染` 行。
3. **看画面/说感受**：现在 1x 应=原生画面（overlay 消失），应和按 F 关闭一样顺；请对比
   「旧 1x（有 overlay 时 55 fps、周期 ~33 ms 空档）」是否那种顿/闪消失。对比可看 PM：`MsBetweenPresents` p90
   由 24.4 → 17.2 ms，display ≥33 ms 由 19.6% → 0%。
4. 切 1↔2 用托盘/热键各一次，确认切回 2x 后恢复 overlay/插帧（日志 `[native-bypass] 原生直通退出…` 后
   `[main] 渲染` 重现）。

## 7. 产物清单

| 文件 | 内容 |
|---|---|
| `ONEX_FLICKER.md` | 本文 |
| `ONEX_FLICKER.diff` | main v11.11 → onex 的 src/main.cpp + src/vk_renderer.h 统一 diff |
| `xmx_framegen.exe` | 新 exe（B44A9166…190A，1,606,107 B） |
| `xmx_framegen_v1111.exe` | 原 v11.11 exe（261E566D…B94C，1,602,974 B） |
| `onex_selftest.txt`, `lowfps_selftest.txt`, `cadence_selftest.txt` | 离线自测输出 |
| `onex_live/summary.txt`, `summary.json` | 各 case PM 统计（§2.2 表由此生成） |
| `onex_live/*.on.csv`, `*.log`, `*.meta.json` | live 原始数据（PM 2.5.1 CSV + 新/旧 exe 日志切片） |
| `tools/onex_flicker_live.ps1` (BOM), `tools/onex_pm_stats.py` | 复现 harness + PM 解析 |
| `onex_live_bad_dda/` | 工作区 Windows WGC 0x80070005→DDA 的作废运行（留证，不计入） |
