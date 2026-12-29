# FOCUS_PAUSE — 失焦保护 + present 阻塞看门狗（xmx-framegen-focus）

副本：`xmx-framegen-focus`（从 main `xmx-framegen` 复制，`build-mingw.ps1 -Clean` 用 Windows PowerShell 5.1 构建）。
main / installed 的源码和 exe 没有改；installed 只在短测期间临时换过 focus exe，**已还原**。

- focus exe SHA256：`A4813FD686B3865388BE515FBCA57A4167F18E766C523B90776968DF90AE220D`（xmx-framegen-focus\xmx_framegen.exe）
- installed 原 exe SHA256：`375B78C00BCC347855CEF4AE1DB8BAF7096620735DA55960A84FB47BF9F410CC`（已还原，config 也按字节还原）
- 双 selftest：`--cadence-selftest` exit 0，`--lowfps-selftest` exit 0
- 补丁：`FOCUS_PAUSE.diff`（只动 `src/main.cpp`、`src/wgc_capture.h`、`src/wgc_capture.cpp`、`src/capture.h`，全为新增行）

## 1. 诊断日志（验证用，默认一直打）

- `[fg] fg=game/<proc> hwnd_match=1 iconic=0 visible=1 paused=0 forced=0 | evt=N grabpoll=N`
  - 每个 2s 统计窗一行；暂停窗每 2s 也打一行（`paused=1`）。
  - `hwnd_match`：严格 `GetForegroundWindow()==target`，或 `IsChild(target,fg)/IsChild(fg,target)`，或同 `GA_ROOT`（borderless/child 兼容）。自己不抢焦点。
  - `fg=` 前缀 `game/` 或 `other/`，proc 名小写、空格→`_`、非 ASCII→`?`。
  - `evt` = 本窗 `FrameArrived` 事件增量（`WgcCapture::frame_signals_total()` 新只读接口）；
    `grabpoll` = 本窗 `capture.grab_attempts()` 增量（主循环 TryGetNextFrame 轮询数）。
- `[srcgap] t=<运行秒> wall=HH:MM:SS.mmm dt=<源帧时间戳差>ms fg=<proc> match=0/1 forced=0/1`
  - 相邻两张 Grab 到的源帧 `SystemRelativeTime` 差 >150ms 才打一行；只读，零开销。
- 失焦/恢复/看门狗事件行：`[focus] ...`、`[present-stall] ...`（见下）。

## 2. 失焦保护（XMX_FOCUS_PAUSE，默认开）

状态机在 main loop 的 0.5s 面板刷新之后：
- 连续 `GetForegroundWindow() != target`（或 target 被最小化/遮挡且 fg 不是我们自己的窗口）≥ `XMX_FOCUS_PAUSE_MS`（默认 500ms）
  → `focus_paused=true`：
  - 归还所有 `pending[]` 里已 Grab 未渲染的 WGC 池纹理（`release_pending_frames()`；没提交过 present，无需 fence）；
  - `renderer.ResetHistory()`、`prev_hold_tex=-1`、`gov.Reset()`、清 cadence/guard/退避/统计窗/EMA（`focus_reset_runtime()`）；
  - `capture.reset_source_stats()` 清 WGC 源帧 EMA（否则失焦期 20–30fps 的旧 EMA 会带进恢复窗）；
  - 暂停分支 `continue`：**不 Grab、不 RenderPair、不 present**；消息泵/热键照常；0.5s `auto_tick` 照常
    （Alt-Tab 到另一个游戏能自动换 target）；`rel_tex[]` 只做非阻塞 `TryRetirePresent` 回收；
  - 面板显示「失焦暂停」；日志 `[focus] 失焦 ≥500ms → 暂停 ...`；`[fg] ... paused=1`。
- 回前台（fg 重新 == target/子链）→ 同一调用立刻 `focus_paused=false`：清 cadence/guard/低帧统计/EMA，
  `ResetHistory`，下一对重新起步，日志 `[focus] 回前台 → 恢复渲染/present ...`。
- env：`XMX_FOCUS_PAUSE=0` 关闭（旧行为，只打日志）；`XMX_FOCUS_PAUSE_MS=500`；
  `XMX_FOCUS_TEST=1` 强制当作失焦（测试钩子，其他逻辑同真实失焦）。

## 3. present 阻塞看门狗（XMX_PRESENT_STALL_WATCHDOG，默认开）

Lead 13:26 的新证据：**前台=ZZZ 也发生** 呈现 284.7ms / worker阻塞 83.5→137.9ms / 渲染 25.2→29.7fps、
npuin 4.2→14.3、CB1wait 17.24；用户按 F 关→开恢复 112→116fps。故除失焦外再做自愈：

判据（任一，逐对 / 2s 窗）：
- 单对 `renderer.last_present_ms()`（「呈现」）> `XMX_PRESENT_STALL_MS`（默认 100ms）；
- 2s 窗 `[pace]` 的 `worker阻塞 max` > 100ms（`take_present_pace` 里判）；
- 1s 窗 / 2s 窗渲染 fps <20。

处置（两级，自动复现用户按 F 的恢复路径）：
1. **toggle 式软复位**：`stall_reset_due` → 停 Grab/RenderPair/present `XMX_PRESENT_STALL_COOLDOWN_MS`（默认 500ms），
   归还 pending 帧、`focus_reset_runtime()`（ResetHistory/gov/EMA/统计），然后恢复；
   日志 `[present-stall] 触发 → toggle 式软复位（停 ... 500ms；归还待渲染帧 N，在途 rel N；...）`。
2. **升级 rebuild**：软复位后 8s 内再次 stall → `rebuild_for_resize("present-stall watchdog")`
   （renderer.Shutdown → PresentWorkerStop join → capture.Shutdown → InitWgc → renderer.Init；
   即重建 swapchain + present worker 队列 + WGC），日志 `[present-stall] ... → rebuild ...`
   + `[resize] present-stall watchdog ...` + `[resize] 重建完成: ...`。
   rebuild 后清 `sameWrRebuilds`（不占 resize 预算）并给 2–4s 静默期（避开 rebuild 后的预热慢帧）。
- env：`XMX_PRESENT_STALL_WATCHDOG=0` 关；`XMX_PRESENT_STALL_MS=100`；`XMX_PRESENT_STALL_COOLDOWN_MS=500`；
  `XMX_PRESENT_STALL_TEST_AT=<秒>[,<秒>...]` 测试钩子：到点强制标记一次 stall 复位（验证升级链用）。

## 4. 现场短测（installed 临时换 focus exe，持 tmp\gpu-bench.lock，未杀游戏/未切前台）

日志：`%LOCALAPPDATA%\xmx-framegen\xmx-framegen.log`，行号 147517→148836 一带。

| 段 | 时间 | 结果 |
|---|---|---|
| 正常玩（fg=game，新 exe） | 13:32:07–13:32:26 | `[fg] fg=game/zenlesszonezero.exe hwnd_match=1 ... paused=0`；`[main] 渲染 56.2 fps → 输出 2.11x (118 fps) … 呈现 8.2ms`；118/118/117/117/118/117 fps |
| 自然失焦（fg=DeepSeek Harness，无测试钩子） | 13:31:20 起 | `[srcgap] t=0.01s dt=258.3ms fg=deepseek_harness.exe match=0` → `[focus] 失焦 ≥500ms → 暂停 … hwnd_match=0 … 归还待渲染帧 1，在途 rel=4` → `[fg] fg=other/deepseek_harness.exe hwnd_match=0 paused=1 … 暂停 2.0s`；暂停期无 `[main] 渲染`/`[pace]` 行；面板「失焦暂停」 |
| 强制失焦（XMX_FOCUS_TEST=1，fg=game） | 13:31:51–13:32:06 | `[focus] 失焦 ≥500ms … hwnd_match=1 forced=1；归还待渲染帧 1，在途 rel=4` → `[fg] fg=game/… hwnd_match=1 paused=1 forced=1 | evt=44 grabpoll=184 | 暂停 2.0s` → 后续 `evt=0 grabpoll=0`；**暂停期没有再出现 `[main] 渲染`、`[pace]`、`[perf]`**（= 无 RenderPair/present，也就没有 561ms 单帧） |
| 看门狗测试（XMX_PRESENT_STALL_TEST_AT=6,9） | 13:33:45–13:34:12 | 钩子#1 → 软复位 500ms → `[ifnet-npu] 历史重置：丢弃 1 个 pending NPU 对` → 恢复；静默期后真实 `本对呈现 159.3ms > 100ms` → 软复位后 2.2s 内再次 → `rebuild`（`重建完成 0.86–1.25 s`）→ 钩子#2 → 软复位 → 18fps 窗 → rebuild … 该段内共 **软复位 4 次、rebuild 4 次**（其中 2 次由钩子触发）后回到 `117 fps / 呈现 7.7–8.2ms / worker阻塞 max 7.31ms / 等图 0.01ms` 稳定 |

注意：自然失焦段在 6s 时有人按了 F（日志 `[main] 插帧 关闭`），所以「自然失焦→回前台自动恢复」这一条没有在本次窗口内完整发生
（恢复逻辑和强制失焦用的是同一个状态机出口；正常重启后验证了 117–118fps）。

## 5. 结论与风险

- **验证结论**：`[fg]`/`[srcgap]` 落地后，正常前台 2s 窗全是 `fg=game hwnd_match=1 paused=0`（117–118fps，呈现 7.5–8.5ms）；
  失焦窗 `hwnd_match=0` 且一旦暂停就真的没有 RenderPair/present 输出（不再有 561ms 单帧 / worker 阻塞）。
  即「失焦 → 游戏降帧 + 我们的 FIFO present 被堵 → 流水线被拖崩」这条链，失焦保护可以直接掐断（暂停，不是加速）。
- **13:26 的前台 stall 不是失焦**：watchdog 用钩子验证了 软复位 →（8s 内再次）→ rebuild 的升级链在 installed 上能自动走通，
  最终回到 117fps（等图 0.01ms，worker阻塞 max 7.31ms）。
- **风险/未解**：钩子触发后 stall 在静默期过了又复发了 2–3 轮（呈现 100–160ms、18fps 窗），watchdog 连做 4 次 soft + 2 次 rebuild 才稳；
  说明「reset 本身会复发」或「那段时间环境在抖动」，本次没有做「不干预」对照，无法证明 watchdog 比自然恢复更快。
  另：`evt=0` 出现在暂停后，是 WGC 帧池 10 张都被在途 present 的池纹理占住（预期；回前台 present 完成后可退）。
- 建议 Lead：先合诊断 `[fg]/[srcgap]`（零风险）→ 失焦保护（默认开）→ watchdog 先用 `XMX_PRESENT_STALL_WATCHDOG` 灰度，
  其阈值/升级冷却（8s）在真实 13:26 类 stall 上再 A/B；如复发太勤可调 `XMX_PRESENT_STALL_MS` / 关 watchdog。

## 6. 改动文件（都在 xmx-framegen-focus/src）

- `main.cpp`：+`IsTargetForegroundNow()`、`ProcLabelForLog()`；focus 状态/`focus_reset_runtime`/`pause_housekeeping`/
  `release_pending_frames`；stall 状态机 + 判据 + `[fg]`/`[srcgap]` 日志；rebuild_for_resize 清 `lastSrcGapTs`。
- `wgc_capture.h/.cpp`：`ResetSourceStats()`、`frame_signals_total()`（读 FrameArrived 计数）。
- `capture.h`：`reset_source_stats()`、`frame_signals_total()` 透传。
- 构建：`powershell.exe -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-focus\build-mingw.ps1 -Clean` → 「构建成功」。
