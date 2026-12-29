# AUTOTARGET_FIX — 候选加固 + WGC 失败不盲回退 DDA + capture 偏好持久化

2026-12-19 18:20；副本 `xmx-framegen-autotarget`（从 `xmx-framegen` 复制，main / 其它副本未动）。
构建：Windows PowerShell 5.1 `xmx-framegen-autotarget\build-mingw.ps1 -Clean` → 「构建成功」。

- **新 exe**：`xmx-framegen-autotarget\xmx_framegen.exe`
  SHA256 `89A3292387577F13E66B4DE824A679735FAE45AB45CD36204C136E5DFC1D4E36`
- **diff**：`AUTOTARGET_FIX.diff`（只改 `src/main.cpp`、`src/wgc_capture.h`、`src/wgc_capture.cpp`、`src/capture.h`）
- **selftest**：`--cadence-selftest` rc=0、`--lowfps-selftest` rc=0（输出已刷新到副本里的 txt）
- **installed 最终**（短测后）：新 exe 同上 sha；`config.ini` 199B/SHA256 `56AFF9D04C4DB47A41160D5910778430943B47D1EB0ACE50080FEA351FABBD2A`
  = 原字节 + `capture=wgc` + `fg=1`（其余不变）；pid 31952 正常运行。
  最终日志 174680 `WGC 目标窗口: "PEAK" hwnd=…09d1116`；174686 `WGC 零拷贝模式: 10 张池纹理 1922x1119`；
  174748 `渲染 53.1 fps → 输出 118 fps`；174740 `[fg] fg=game/peak.exe hwnd_match=1 paused=0`。
- ★ **DDA 持久化 bug**：`SaveConfig()` 现在只写 `g_capture_pref_wgc`（用户配置的 capture 偏好），
  不再写运行期回退后的 `g_capture_wgc`。WGC 失败→DDA 只是本次运行临时状态；下次启动仍按 config 试 wgc。
  另：启动时若 `capture=dda` 会打 `[auto] 注意：当前 capture=dda…只在 WGC 模式生效` 提示（没有加 DDA 跟随）。
  插曲实测：18:19 用户按 F → 174660 `插帧 关闭` 后读 config = `fg=0, capture=wgc`（旧版会写成 dda）。

## 1. 现场（tmp\stuck_1802.txt 172877–173112）

`PEAK (` / cls=Ghost / proc 空 / 1920×1080 的幽灵窗被当作「前景游戏候选」→ 切换 →
`CreateForWindow 0x80070057` 对同一 hwnd 连试 ~16+ 次（首次还含零拷贝纹理发现 12s）→
`WGC 重建失败 → 回退桌面复制采集（DDA）`（耗时 19.40 s）→ target 仍是幽灵窗 → `hwnd_match=0` 失焦暂停；
再按 F 时 `SaveConfig` 把 `capture=dda` 写进 config → 重启永远 DDA、auto-target（只在 WGC 模式生效）失效。

## 2. 改动

### 2.1 候选筛选加固（`GameWindowCandidateRejectReason`，日志与筛选同源）

旧 `IsGameWindowCandidate` 只有一个 bool；现在统一走 `GameWindowCandidateRejectReason(HWND)`（nullptr=通过），
按顺序返回原因，并在 auto_tick 对前景、在 PickGameWindowCandidate 对最大被拒大窗各打一次去重日志：
`[auto] 拒绝 "<标题>" (class=<cls> proc=<proc> hwnd=<p> reason=<reason>)`。

新增拒绝条件（旧逻辑只看可见/非最小化/非我方/排除表/cloak/面积）：

- `proc-empty`：`GetWindowThreadProcessId` 无 pid，或 `OpenProcess`/`QueryFullProcessImageNameW` 取不到 exe → 拒（18:02 幽灵窗就是 proc 空）。
- 类名黑名单补充：精确 `Ghost`、`IME`、`MSCTFIME UI`、`CiceroUIWndFrame`；子串 `MSCTFIME`、`CiceroUIWndFrame`、`tooltips_class32`
  （原有 Chrome_WidgetWin / ApplicationFrameWindow / Windows.UI.Core / Shell_TrayWnd / Progman / WorkerW / … 保留）。
- 样式：`!WS_VISIBLE`（`style-not-visible`）、`WS_EX_TOOLWINDOW`（`exstyle-toolwindow`）、`WS_EX_LAYERED`（`exstyle-layered`）、
  `GW_OWNER!=0`（`owned`）→ 拒。
- 无标题（`GetWindowTextLengthW<=0`）→ `no-title`；**例外** Unity/Unreal 类（绝区零等空标题游戏的既有事实，不能一刀切）。
- 原因串还有 `null / not-window / not-visible / iconic / ours / blacklisted-wgc / class-excluded / proc-excluded / cloaked /
  too-small / no-monitor / area<60%`。`PickGameWindowCandidate` 记录面积最大被拒大窗的 reason（原来静默）。

### 2.2 WGC InitWgc 失败 → 立刻拉黑 → 重新选目标（不再 20 连试 / 盲回退 DDA）

- 文件级 `g_autoBadTargets`（hwnd + until，默认 TTL 60s，`XMX_AUTOTARGET_BAD_TTL_MS` 可调；过期或窗口消失即清）、
  `g_autoLastGoodTarget`（最近一次 InitWgc 成功的窗口）。
- `WgcCapture::last_create_for_window_hr()` / `Capture::last_create_for_window_hr()`（新增只读接口）：
  记录这次 Init/InitZeroCopy 的 CreateForWindow HRESULT（0=未失败）用于日志。每次 Init 前清零。
- `rebuild_for_resize` 的 `for attempt<20` 重试循环删除，改成最多 4 轮（1 次重建最多换 3 个目标）：
  1) `InitWgc` 一次；失败 → `capture.Shutdown()` → `MarkAutoTargetBad(target_window)`（立刻，第一次失败就拉黑）→ 日志
     `[auto] WGC InitWgc 失败 → 拉黑 hwnd=…（… CreateForWindow hr=… TTL 60s）`；
  2) 重新选目标：**上一个好目标**（还在/仍是合法候选/未拉黑）→ 前景合法候选 → 最大合法候选；
     日志 `[auto] WGC 失败后重新选目标（回上一个好目标|前景合法候选|最大合法候选）: …`，换目标时清同尺寸重建计数；
  3) 所有候选都不可采集：`autoWaiting=true`、`stats.SetText(等待游戏窗口)`、日志
     `[auto] WGC 重建失败：已拉黑本次目标（TTL Ns），暂无其他合法候选 → 暂停抓帧等待（不进入 DDA 回退；耗时 X s）`，**return false 不进 DDA**。
     auto 关闭（XMX_AUTO_TARGET=0）时保留旧 DDA 回退（仍是单次、有界），仅本次运行临时状态；
  4) TTL 过期后 `auto_tick` 的 usable 分支发现 `capture.valid()==false` →
     `[auto] 目标窗口恢复可用（capture 已关闭）→ 重建 WGC 后继续采集` → auto_switch_to(同 target) → 重建成功恢复。
- autoWaiting 的流程漏洞补丁（本次测试抓到的）：rebuild 失败后主循环同轮还会继续 Get/Grab 空 capture →
  `[main] 采集失效，尝试重建` → `capture.Recreate()`（DDA 路径 device_ 空）失败 → `重建失败，退出`。
  修：① `rebuild_due && g_auto_target && autoWaiting` 时清 rebuild_due（不走指数退避重试）；
  ② 异步流水线前 `if (autoWaiting) continue;`；③ z-order 几何跟随加 `!autoWaiting`。
- `targetWindowUsable()` 增加 `!IsAutoTargetBlacklisted(target_window)`；`IsGameWindowCandidate` 内含黑名单判定
  （所以前景循环也不会再选拉黑的窗口）。

### 2.3 capture 偏好持久化（`SaveConfig`）

- 新 `g_capture_pref_wgc`：`LoadConfig` 读 capture 时同步设；`--capture wgc|dda` 也同步设。
- `SaveConfig()` 写 `g_capture_pref_wgc`（不再写运行期 `g_capture_wgc`）。启动/重建的任何 WGC 失败回退只改 `g_capture_wgc`（本次运行）。
- DDA 模式下启动日志提示（auto-target 只在 WGC 生效；提示把 config 改回 wgc）；`g_capture_wgc=false` 的 toggle 不再污染 config。

### 2.4 测试钩子（默认无作用）

- `XMX_AUTOTARGET_TEST_WGC_FAIL=1`：rebuild_for_resize 的第一次 InitWgc 强制失败（一次性；不真的调 WGC），
  走「失败→拉黑→重选→回好目标/等待→TTL 后重建」全链路。
- `XMX_AUTOTARGET_BAD_TTL_MS=<ms>`：黑名单 TTL（默认 60000；clamp 0.5–600s）。

## 3. 实测（installed 临时换 candidate exe + 临时 config capture=wgc fg=1；持 tmp\gpu-bench.lock；未 kill PEAK）

日志 `%LOCALAPPDATA%\xmx-framegen\xmx-framegen.log`（行号为本次追加）：

| 测试 | 日志行 | 结果 |
|---|---|---|
| ① 正常选 PEAK 主窗 | 173320/173332/173338、173391；重启后 174680/174686/174740/174748 | `WGC 目标窗口: "PEAK"` → `WGC 零拷贝模式: 10 张池纹理 1922x1119` → `渲染 48.9 fps → 输出 111 fps`（后续 117–118）→ `[fg] fg=game/peak.exe hwnd_match=1 paused=0`；重启前 173320 候选列表 PEAK 第一 |
| ② Ghost 模拟窗口被拒 | 173490 | 用 ctypes helper 建 `class=Ghost / title="PEAK (" / 1920×1080` 并 SetForegroundWindow 成功 → `[auto] 拒绝 "PEAK (" (class=Ghost proc=python.exe hwnd=… reason=class-excluded)`，**没有目标窗口切换**（随后按失焦保护暂停，helper 退出后 173509 自动回前台恢复 117fps）。proc 为空无法用普通进程造出（测的是 class 拒因；proc-empty 分支为同一 reject 函数新增可见） |
| ③ WGC 失败不 19s DDA | 173819–173878 | `XMX_TEST_REBUILD_AT=12` + `XMX_AUTOTARGET_TEST_WGC_FAIL=1` + TTL=3000：173821 强制失败 → 173822 拉黑 → 173824 `…暂停抓帧等待（不进入 DDA 回退；耗时 0.08 s）`；无 `回退桌面复制采集（DDA）`、无 `采集失效`/`重建失败，退出`、无 20 连试。3.0s 后 173825 恢复→173832 10 张池纹理→173878 `重建完成: 1922x1119（耗时 0.67 s）`→173881 `渲染 52.3 fps→115 fps`、173882 `fg=game…` |
| ④ 失败后「回上一个好目标」 | 174041→174046→174052/174097 | helper 建 `UnityWndClass / "PEAK Backup"` 全屏候选并置前 → 174041 切过去 → 174044 钩子强制失败 → 174045 拉黑 → 174046 `WGC 失败后重新选目标（回上一个好目标）: "PEAK"` → 174097 `重建完成 … 耗时 0.77 s`。TTL 5s 过期后候选重试（174102–174171，helper 窗口不出帧 → 12.78s 才回 WGC+拷贝，属正常候选而非幽灵）；helper 退出后 174174→174229 自动切回 PEAK（0.78s）、174230 回前台恢复 117fps |
| ⑤ SaveConfig 不再污染 capture | 18:19 用户按 F：174659–174660 | toggle 后读 installed config = `fg=0, capture=wgc`（旧版此处会写 dda）；随后按 lead 要求写回 `capture=wgc fg=1` 并重启：174680 进 PEAK 正常 |
| 最终态 | pid 31952 | 新 exe sha `89A3…4E36`；config `capture=wgc fg=1`（199B sha `56AF…BD2A`）；174680→174767 PEAK WGC 10/10、117–118fps、paused=0 |

selftest 输出（副本 `cadence_selftest.txt` / `lowfps_selftest.txt`）已刷新；两个 rc=0。

## 4. 风险 / 未覆盖

- 真实 Ghost 窗已消失，无法自然复现 CreateForWindow 0x80070057；③④ 用钩子把「第一次 InitWgc 失败」注入后验证了
  后续状态机（无 DDA、耗时 0.08s、TTL 后恢复）；CreateForWindow HRESULT 读取接口只是新增诊断，不影响原 Init 路径。
- 新过滤可能误伤「真正游戏」：`WS_EX_LAYERED` 游戏、owned 窗、非 Unity/Unreal 且空标题的窗口会被拒。
  若用户报告某游戏选不上，先看 `[auto] 拒绝 … reason=` 这一行再决定是否放宽（本次要求明确包含这些项）。
- `proc-empty` 分支（GetWindowThreadProcessId/OpenProcess/QueryFullProcessImageName 失败）是新增代码路径，未有真实窗口验证
  （测试 helper 的 proc=python.exe）；Ghost 用例实测命中的是 class-excluded。两者走同一个 reject 函数、同一条日志。
- 启动阶段（首次 `capture.InitWgc`）仍沿用旧逻辑：失败一次就本次会话 DDA（config 偏好不再被改，下次启动还会再试 wgc）；
  没把启动阶段也接到「黑名单+重选」（本次事故走的是 rebuild 路径）。
- 没有把 DDA 模式改成 auto-follow（只在启动日志明确提示「capture=dda → auto 只在 WGC 生效」）。
- 用户短测期间按了 F（18:19，fg 被切 0）——已按 lead 要求最终设回 fg=1；未杀 PEAK（pid 4364 仍存活）。
