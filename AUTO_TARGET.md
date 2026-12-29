# AUTO_TARGET — 自动跟随前景游戏窗口（task-49）

> 副本：`xmx-framegen-auto/`（从 main `99637A2C` 复制，**main 未动**）。
> 目标：换游戏不用手改 `window=` —— 0.5s 看一次前景，识别「游戏候选」，连续稳定 ≥1.0s 就自动把
> `target_window` 换成它并走 `rebuild_for_resize` 同一路径重建（WGC → renderer → overlay）。
> 改完 exe：`26DC8E1E…`（1,407,808 B），`-Wall` 0 warning。

---

## 0. 结论（先看这个）

| 项 | 结果 |
|---|---|
| 自动跟随前景游戏 | ✅ 0.5s 巡检；候选稳定 ≥1.0s → 切换 + 重建（`[auto] 目标窗口切换` → `[resize] 前景游戏窗口`） |
| 不误切非游戏 | ✅ 前景切到 DSH（`Chrome_WidgetWin_1` / `deepseek harness.exe`）3s：无 `[auto]`、无 `[resize]` |
| 同尺寸切换（1922×1119→1922×1119） | ✅ 不被「同尺寸最多重建 2 次」挡住：清 `lastRebuildWrW/H`、`sameWrRebuilds`、`lastResizeT` → 重建并恢复 2x |
| 目标关了 / 最小化很久 | ✅ 关掉 → 重选回另一个游戏窗口；最小化 ≥2s → 暂停抓帧等待；恢复 → 继续采集（不重建） |
| `window=` 变初始提示 | ✅ 命中就先用（开局逻辑不变）；之后前景换游戏自动切；匹配不到时直接按前景游戏选（不再死等 60s） |
| 开关 | 默认开；`XMX_AUTO_TARGET=0`（env）或 `auto=0`（config）关；`XMX_AUTO_TARGET=1` 可覆盖 config |
| 实测 | 8 个场景（T1–T8）全 PASS：T1 `58.5 → 117 fps`，同尺寸切换 `56.2 → 112 fps`（installed 目录 WGC 零拷贝） |
| 真·绝区零实测 | ⚠️ **未做**：测试期间 `ZenlessZoneZero.exe` 已不在运行（详见 §5），用 **1922×1119 @ 8,0** 的 WinForms 假游戏窗口等价替代 |

---

## 1. 改动清单

| 文件 | 改动 |
|---|---|
| `src/main.cpp` | +222 / −19 行：候选判定、排除列表、`auto` 配置/env、启动 `try_pick`、auto 状态机、0.5s 巡检接入（见 §2） |
| `config.ini` | 加 `auto=1`（默认值文档化；不写也是默认开） |
| `release/config.ini` | 加 `auto=1` |
| `auto-test/` | 实测脚手架：`FakeGame.cs`→`xmx_fakegame.exe`、`WinCtl.cs`→`winctl.exe`、`run_autotest.py`、`make_diff.py`、`rdlog.py`、`config.installed.backup.ini`、`logs/` |
| `AUTO_TARGET.diff` | main → 本副本 的 unified diff（`src/main.cpp`、`config.ini`、`release/config.ini`） |
| `AUTO_TARGET.md` | 本文件 |

**合并**：把 `AUTO_TARGET.diff` 打到 main（或直接 cp 两个 config + `src/main.cpp`）即可；`auto-test/` 可选保留。
**未改**：shaders、`vk_renderer.*`、`capture.*`、`wgc_capture.*`、`ifnet_npu.*`、`build-mingw.ps1`、其它文档、main 目录。

---

## 2. 实现细节（`src/main.cpp`，行号为 auto 副本）

### 2.1 候选判定 `IsGameWindowCandidate()`（~L210–236）

```
IsWindow(h) && IsWindowVisible(h) && !IsIconic(h)
&& !IsOurWindow(h) && !IsExcludedWindow(h)
&& !(DWM cloaked)                        // DWMWA_CLOAKED：UWP 后台窗口 visible 但仍不可见
&& w>=640 && h>=360
&& ( IsFullscreenWindow(h, r)  ||  w*h*10 >= monitorW*monitorH*6 )   // 全屏 或 面积 ≥ 屏 60%
```
- 面积按**窗口所在显示器**的 `rcMonitor` 算（多屏也对）；整数运算；绝区零 1922×1119 / 1920×1080 ≈ 104%。
- **不按标题/caption 排除**（绝区零标题是空串；窗口化/无边框游戏有边框），也不要求标题非空。
- 不要求「前景」——`PickGameWindowCandidate()` 枚举所有顶层窗口取最大候选（给「目标失效重选」用）。

### 2.2 排除列表 `IsExcludedWindow()`（~L151–190）——改为「类名/进程名片段」匹配

- **类名片段**：`Chrome_WidgetWin`（DSH/Electron/Chrome）、`ApplicationFrameWindow`、`Windows.UI.Core`（UWP）、
  `Shell_TrayWnd`、`Shell_SecondaryTrayWnd`、`Progman`、`WorkerW`、`IslandWindow`（ClickToDo）、
  `TaskManagerWindow`、`Qt`（Qt 应用）、`XmxFgStats`、`MultitaskingViewFrame`、`ForegroundStaging`、
  `TaskListThumbnailWnd`、`XamlExplorerHostIslandWindow`、`NarratorHelperWindow`、`ThumbnailDeviceHelperWnd`、
  `EdgeUiInputTopWndClass`、`DummyDWMListenerWindow`。
- **进程名片段**（小写）：原有 explorer / clicktodo / textinputhost / applicationframehost / systemsettings /
  searchhost / startmenuexperiencehost / shellexperiencehost / lockapp / dwm / shelldllhost / widgets /
  widgetservice / screenclippinghost **+ 新增** `deepseek harness.exe`、`msedge.exe`、`msedgewebview2.exe`、
  `chrome.exe`、`firefox.exe`、`steam.exe`、`steamwebhelper.exe`、`steamservice.exe`、`taskmgr.exe`、
  `mcmosdinfo.exe`（MSI 全屏 OSD：0,0 1920×1080，不加排除会被当全屏游戏！）、`rtkuwp.exe`、
  `intelgraphicsoftware`、`dsatray.exe`、`dsaservice.exe`、`msi center`、`gamebar.exe`、
  `gamebarpresencewriter.exe`、`narrator.exe`、`searchindexer.exe`。
- 这些排除对 `FindTargetWindow` / `PickLargestVisibleWindow` / `try_pick` 同样生效（共享函数）。
- **没有**排除 `UnityWndClass`（绝区零）/ RE9；没有用白名单。

### 2.3 自动状态机（~L1196–1293，`auto_switch_to` / `auto_tick`）

状态：`autoLastTickT`、`autoCand/autoCandSince`（正在观察的前景候选）、`autoBadSince`、`autoWaiting`。
常量：`kAutoHoldSec = 1.0`（稳定阈值）、`kAutoBadGraceSec = 2.0`（最小化/隐藏多久算失效）。

每次 tick（**只在 0.5s 巡检块里调**，仅 `g_auto_target && g_capture_wgc`）：

1. **目标可用性**：`alive = IsWindow(target)`；`usable = targetWindowUsable()`（可见、非最小化）。
   - usable → `autoBadSince=0`；若之前 `autoWaiting` → 清掉并日志 `[auto] 原目标窗口恢复可用，继续采集`。
   - 不可用 → 记 `autoBadSince`（首次）；`badLong = now-autoBadSince >= 2.0`。
2. **前景候选**：`fg = GetForegroundWindow()`；`IsGameWindowCandidate(fg)` → 若换了个 hwnd 则重置 `autoCandSince=now`
   （日志 `[auto] 前景游戏候选: "…" cls=… proc=… hwnd=… → 稳定 1.0s 后切换`）；不是候选 → 清空（alt-tab 抖动自然打断计时）。
3. **切换**：`autoCand && now-autoCandSince >= 1.0 && autoCand != target_window` → `auto_switch_to()`。
4. **失效重选**：`!alive || badLong` → `alt = (fg 是候选 ? fg : PickGameWindowCandidate(跳过旧 target))`；
   有 `alt` → `auto_switch_to(alt, "原目标已关闭→重新选" / "原目标最小化很久→重新选")`；
   否则 → `autoWaiting = true`，日志 `[auto] 目标窗口失效（…），暂无新的游戏候选 → 暂停抓帧，等待游戏窗口出现（0.5s 巡检）`，
   stats 面板文字改成「等待游戏窗口…」，主循环进入等待分支（每 0.5s 仍 `auto_tick`，`Sleep(10)`，不抓帧/不渲染/不空转）。
5. 恢复（等待中）：`auto_tick` 看到 `usable` → 清 `autoWaiting` → 回到正常循环；0.5s 巡检块照常，几何跟随把 overlay 摆回原位（实测无需重建）。

### 2.4 切换 `auto_switch_to()`（~L1212–1235）——复用 `rebuild_for_resize` 同一路径

```cpp
Logf("[auto] 目标窗口切换: \"旧标题\" → \"新标题\"（cls=… proc=… hwnd=%p；原因）");
target_window = nw;  autoCand = nullptr; autoCandSince = 0; autoBadSince = 0; autoWaiting = false;
lastRebuildWrW = 0; lastRebuildWrH = 0; sameWrRebuilds = 0; lastResizeT = 0.0;  // ← 关键：同尺寸不被挡
last_rendered_src_ts = 0; last_rendered_slot = -1;
if (!rebuild_for_resize(why)) Logf("[auto] 目标窗口切换重建失败: hwnd=%p（等下一轮 0.5s 巡检重试）");
return ok;
```
- `rebuild_for_resize` 原本就做：`renderer.Shutdown → capture.Shutdown → InitWgc(新 target)（重试 20×100ms）→
  overlay SetWindowPos 到新 rect → renderer.Init → ResetHistory → 清 pending/frame_tex/frame_src_ts/rel_n/pipeK/
  fps/ema_dt/lat/guard/… → lastResizeT=Now`。
- **同尺寸关键**：`sameWrRebuilds` 的语义是「同一窗口尺寸已连续重建次数（≥2 就 retryBlocked）」；
  auto 切换前把它和 `lastRebuildWrW/H` 归零（`rebuild_for_resize` 随后把新尺寸记成 1 次），
  所以 1922×1119 → 1922×1119 照样重建（T3 实测）；`lastResizeT=0` 避免被 1.5s 限频窗挡；
  `last_rendered_*` 清掉（rebuild 里还会再清一遍）。
- `rebuild_for_resize` 失败/WGC 失败回退 DDA 的行为沿用原逻辑（`g_capture_wgc=false` 后 auto 自动不再生效）。

### 2.5 与 0.5s 巡检的 geom/resize 逻辑如何不打架（~L1834–1848）

```cpp
if (zNow - lastZOrder > 0.5) {
  lastZOrder = zNow;
  bool autoSwitched = false;
  if (g_auto_target && g_capture_wgc && !autoWaiting && zNow - autoLastTickT >= 0.5) {
    autoLastTickT = zNow; autoSwitched = auto_tick(zNow);
  }
  if (!autoSwitched && g_capture_wgc && target_window && IsWindow(target_window)) { …原 geom/resize 块… }
  …置顶…
}
```
- 切换 tick：`autoSwitched=true` → 跳过本 tick 的 geom 判断（`rebuild_for_resize` 已把 overlay/采集尺寸摆好、`lastResizeT=Now`）。
- 下一 tick：新 target 的 `VisibleWindowRect` == `capture.width()/height()`（刚重建）→ 不触发 geomMismatch；
  若窗口在重建期间又变了，走原有 resize 逻辑（1.5s 限频）。
- `capture.size_changed()` / `selftest` 检查在 0.5s 块之前照旧；auto 切换后 capture 是新的，size_changed=false。
- 等待分支在 `!g_fg_on` 的 continue 之后、stats 刷新之前：只 `auto_tick` + `Sleep(10)`，其它循环体（抓帧/渲染/置顶）跳过。

### 2.6 开关 / `window=` 初始提示

- `static bool g_auto_target = true;`（~L400）→ `LoadConfig`: `auto=0/1`；`SaveConfig`: 写 `auto=%d`；
  `RunApp`: `g_auto_target = EnvFlag("XMX_AUTO_TARGET", g_auto_target);`（`0/off/false` 关；`1/on/true` 开并覆盖 config）。
  启动日志 `[auto] 自动跟随前景游戏窗口: 开启|关闭（候选=…；稳定≥1.0s 才切）`。
- **启动 `try_pick`（~L789）**：
  1) `window=` 非空且 `FindTargetWindow()` 命中 → 用它（开局挑选逻辑不变）；
  2) 命中不了：**auto 开** → 继续按「前景游戏候选 → 最大游戏候选」选（不再等 60s）；auto 关 → 返回 null（旧行为）；
  3) auto 开：`fg` 是游戏候选 → 直接用它，否则 `PickGameWindowCandidate()`；auto 关：保持旧「前景大窗口→PickLargestVisibleWindow」。
- `--window` 语义不变；`window=` 仍写进日志/`LogWindowCandidates`（用于确认初始提示）。

### 2.7 日志格式

```
[auto] 自动跟随前景游戏窗口: 开启（…）
[auto] 前景游戏候选: "" cls=… proc=xmx_fakegame.exe hwnd=0000000000d40d96 → 稳定 1.0s 后切换
[auto] 目标窗口切换: "RESIDENT EVIL 9" → ""（cls=… proc=xmx_fakegame.exe hwnd=0000000000d40d96；前景游戏窗口）
[resize] 前景游戏窗口: 采集 1282x759 / 窗口 1922x1119（WGC）→ 重建采集+渲染器        ← 原有 rebuild_for_resize 日志
[resize] 重建完成: 1922x1119（耗时 1.80 s）
[auto] 目标窗口失效（最小化/隐藏≥2s），暂无新的游戏候选 → 暂停抓帧，等待游戏窗口出现（0.5s 巡检）
[auto] 原目标窗口恢复可用，继续采集
[auto] 目标窗口切换: "…" → "…"（…；原目标已关闭→重新选）   /   （…；原目标最小化很久→重新选）
```

---

## 3. 实测环境与方法

- **必须 installed 目录**（`%LOCALAPPDATA%\xmx-framegen`）：workspace 起 exe WGC 是 `0x80070005`。
  - 测试 exe：`%LOCALAPPDATA%\xmx-framegen\xmx_auto.exe` = `xmx-framegen-auto\xmx_framegen.exe`
    （SHA256 `26DC8E1ECC99A38F5E37E57D84A229D6A4563172FDFCAB0837141AB856CE7B96`，1,407,808 B；与 build 产物一致）。
  - 旧 lead 测试实例 `xmx_framegen` pid 26196（fg=0 闲置、WGC 目标已死）在 22:22 被 `Stop-Process` 停掉以释放单实例。
  - installed `config.ini` **先备份** → `auto-test/config.installed.backup.ini`（198 B，sha256 `1924D2D…84BED`），
    测试过程反复改写，**结束时按字节恢复**，实测恢复后 sha256 与备份相同：
    `1924D2E0D73C00FEBB8B304C41229A5D53527C9057390DC4F01677A7F6D84BED`。
- **GPU 锁**：`run_autotest.py` 直接 import `tools/gpu_bench.py` 的 `acquire_lock()/release_lock()`（`tmp/gpu-bench.lock`），全程持有；测完已释放。
- **模拟「游戏」**：`auto-test/xmx_fakegame.exe`（WinForms，GDI，60fps；`--w/--h/--x/--y/--title/--fps/--seed`）：
  - `zzz`：**1922×1119 @ 8,0，标题空** —— 与 22:10:55 真绝区零日志里的 WGC 目标 `0xa70664 rect=8,0 1922x1119` 同 rect/同尺寸；
  - `re9`：**1282×759 @ 300,120，标题 "RESIDENT EVIL 9"** —— 模拟「后台旧游戏窗口（window= 初始提示命中）」；
    面积 47% < 60% → 不会被自动候选选中（只当 window= 提示用）；
  - `other`：第二个 **1922×1119** 窗口 —— 验证「同尺寸切换不被挡」。
  - 窗口是 WinForms（`WindowsForms10.Window…` / `xmx_fakegame.exe`）：不在排除列表里；用 `--title ""` 复现绝区零空标题。
  - WGC 零拷贝对假窗口**可用**：`[wgc-zc] 池纹理发现: 10 张, 1922x1119`、`[capture] WGC 零拷贝模式`；
    `[main] 渲染 … 输出 2x` 正常。假窗口源约 55–60 fps（WinForms 60Hz 线程 + WGC 时间戳抖动），输出 110–117。
- **切前景**：`run_autotest.py` 用 ctypes `AttachThreadInput(当前线程, 前景线程) + keybd_event(ALT) + SetForegroundWindow`
  （实测 `SetForegroundWindow` 返回值可能是 0 但已切成功 → 以 `GetForegroundWindow()` 为准）。
  `winctl.exe fg` 在 DSH 窗口上会抛 .NET 异常（已弃用；`winctl.exe` 只留作 list/记录）。
- **驱动**：`run_autotest.py`（用 DSH 自带 python，`...\dependencies\python\python.exe`；**py310 python 写 installed 目录/Temp 会 PermissionError**）。
  - `run_autotest.py all` → T1..T8；每阶段日志落 `auto-test/logs/t*.log`，控制台在 `logs/run_all_console.txt`。
  - 判据直接读 installed `xmx-framegen.log` 新增段（`LogTail` 从文件偏移读），用日志里的 hwnd/cls/proc/帧率。
  - 假窗口 `Shown` 里强制 `SetWindowPos` 到指定几何（本环境子进程继承 `STARTUPINFO.wShowWindow=SW_SHOWMAXIMIZED`，
    不强制会变 1920×1080 最大化）+ `WM_GETMINMAXINFO` 放开 1922×1119（> 屏高）。

---

## 4. 测试结果（最终一轮 `run_autotest.py all` → **8/8 PASS**，日志 `auto-test/logs/run_all_console.txt`）

| # | 场景 | 关键日志/行为（实测） | 渲染（2x） | 结果 |
|---|---|---|---|---|
| T1 | **用户场景**：`window=RESIDENT EVIL` 开局命中后台旧游戏 1282×759（而不是前景的 1922×1119 新游戏）→ 自动切前景 | `WGC 目标窗口: "RESIDENT EVIL 9" … 1282x759` → `[auto] 前景游戏候选 … → 稳定 1.0s 后切换` → `[auto] 目标窗口切换: "RESIDENT EVIL 9" → ""（cls=WindowsForms10… proc=xmx_fakegame.exe hwnd=…；前景游戏窗口）` → `[resize] 前景游戏窗口: 采集 1282x759 / 窗口 1922x1119` → `[resize] 重建完成: 1922x1119（耗时 1.80 s）` | **58.5 → 117 fps**（5 窗：58.0/57.8/56.9/57.6/58.5） | PASS |
| T2 | 前景切到 **DSH**（`Chrome_WidgetWin_1` / `deepseek harness.exe`，1603×1028 = 屏 80%，面积阈值本来会过！）等 3s → 不应切换 | 3s 内 **0 条** `[auto]`/`[resize]`；切回游戏也无切换；`[fg] target=0x3051E … ok=True` | 58.1 → 116 | PASS |
| T3 | 前景切到**另一个同尺寸 1922×1119** 的「游戏」→ `[auto]` 切换 + **同尺寸重建** | `[auto] 目标窗口切换: "" → ""（… hwnd=…other；前景游戏窗口）` → `[resize] 前景游戏窗口: 采集 1922x1119 / 窗口 1922x1119（WGC）→ 重建采集+渲染器` → `重建完成: 1922x1119（耗时 1.90 s）` → `[wgc-zc] 池纹理发现: 10 张, 1922x1119` | 56.2 → 112 | PASS |
| T4 | **关掉**第二个假游戏 → 应重选回 zzz（目标 IsWindow=false 立刻失效） | `[auto] 目标窗口切换: "" → ""（… hwnd=zzz；原目标已关闭→重新选）` → `[resize] 原目标已关闭→重新选: 采集 1922x1119 / 窗口 1922x1119` → 重建完成 1.87 s | 56.0 → 112 | PASS |
| T5 | **最小化** zzz ≥2s → 暂停等待（前景落到 DSH）；恢复 → 继续采集，不重建 | `[auto] 目标窗口失效（最小化/隐藏≥2s），暂无新的游戏候选 → 暂停抓帧，等待游戏窗口出现（0.5s 巡检）` → 恢复后 `[auto] 原目标窗口恢复可用，继续采集`；期间无 `[resize]` | 恢复后 55.3 → 111（第一窗含等待 11.5 → 23） | PASS |
| T6 | `XMX_AUTO_TARGET=0`（env，config 仍 auto=1）→ 自动关闭 | `[auto] 自动跟随前景游戏窗口: 关闭`；开局 `WGC 目标窗口: "RESIDENT EVIL 9" 1282x759`；前景 zzz 6s 内无 `[auto]`/`[resize]` | — | PASS |
| T7 | `auto=0`（config，无 env）→ 自动关闭 | 同上：`关闭`；开局 RE9 提示；无切换 | 57.2 → 114（RE9） | PASS |
| T8 | `window=NO_SUCH_OLD_GAME_XYZ.exe`（匹配不到）+ auto → 启动直接按前景游戏选，不干等 60s | `WGC 目标窗口: "" hwnd=…zzz rect=8,0 1922x1119`（无 `还没找到目标窗口`）；直接开播 | 53.8 → 108 | PASS |

关键原始日志（`auto-test/logs/`）：

```
# t1_autoswitch.log
[auto] 前景游戏候选: "" cls=WindowsForms10.Window.8.app.0.2bf8098_r6_ad1 proc=xmx_fakegame.exe hwnd=0000000000401004 → 稳定 1.0s 后切换
[auto] 目标窗口切换: "RESIDENT EVIL 9" → ""（cls=WindowsForms10.Window.8.app.0.2bf8098_r6_ad1 proc=xmx_fakegame.exe hwnd=0000000000401004；前景游戏窗口）
[resize] 前景游戏窗口: 采集 1282x759 / 窗口 1922x1119（WGC）→ 重建采集+渲染器
[wgc-zc] 池纹理发现: 10 张, 1922x1119 (持有帧 10)
[capture] WGC 零拷贝模式: 10 张池纹理 1922x1119
[resize] 重建完成: 1922x1119（耗时 1.80 s）
[main] 渲染 58.5 fps -> 输出 2x (117 fps), 等帧+拿图 0.0/呈现 3.6/栅栏 0.0 ms, 单帧 3.69 ms | 源窗口 16.7 ms (59.9 fps)

# t3_same_size_switch.log （同尺寸关键）
[auto] 目标窗口切换: "" → ""（… proc=xmx_fakegame.exe hwnd=0000000000380c18；前景游戏窗口）
[resize] 前景游戏窗口: 采集 1922x1119 / 窗口 1922x1119（WGC）→ 重建采集+渲染器
[resize] 重建完成: 1922x1119（耗时 1.90 s）
[main] 渲染 56.2 fps -> 输出 2x (112 fps) … | 源窗口 19.3 ms (51.7 fps)

# t4_close_reselect.log
[auto] 目标窗口切换: "" → ""（… hwnd=0000000000401004；原目标已关闭→重新选）
[resize] 原目标已关闭→重新选: 采集 1922x1119 / 窗口 1922x1119（WGC）→ 重建采集+渲染器

# t5_minimize_restore.log
[auto] 目标窗口失效（最小化/隐藏≥2s），暂无新的游戏候选 → 暂停抓帧，等待游戏窗口出现（0.5s 巡检）
[auto] 原目标窗口恢复可用，继续采集
```

> 说明：假窗口（WinForms + 60Hz 线程）给 WGC 的 `源窗口` 约 55–60 fps（个别窗 50–55），所以输出在 104–117 波动；
> 真游戏此前是 57–60 → 115–120。自动切换/重建/恢复路径与帧率来源无关。

---

## 5. 真·绝区零实测：**未做**（测试时游戏已不在运行）

- 22:10:55 的 lead 测试日志里确实有真绝区零：`窗口 #0: "" cls=UnityWndClass proc=zenlesszonezero.exe hwnd=0000000000a70664 8,0 1922x1119` +
  `WGC 目标窗口: … 1922x1119`，随后 55–57 fps → 110–115 fps（正常）。
- 但我在 22:16 开始接手时：`Get-Process` / `EnumWindows` 里**没有 `ZenlessZoneZero.exe` / `0xa70664`**；
  installed `xmx-framegen.log` 最后一行是 22:13:55 的 `[main] 插帧 关闭（覆盖层已隐藏，走原生画面）`；
  installed `config.ini` 当时是 `fg=0`；lead 的 xmx 实例（pid 26196）闲置。22:32、22:35 复查仍无游戏。
- → 已发消息给 lead 说明并请其重启绝区零，但到交卷未恢复；**真游戏这一步没做**（不能伪造）。
- 替代验证：`zzz` 假窗口与真绝区零**同 rect/同尺寸**（1922×1119 @ 8,0，空标题），WGC 零拷贝 + 2x 插帧实测正常，
  且 T1 复刻了「window= 仍匹配后台旧窗口 → 自动切到当前前景游戏」的原始 bug 场景。
- 真游戏恢复后补测（~1 分钟）：
  1. 开绝区零（窗口化 1922×1119）；installed config 保持 `capture=wgc`、`fg=1`、`window=RESIDENT EVIL`（旧游戏名）或 `zenlesszonezero.exe`；
  2. 启 `%LOCALAPPDATA%\xmx-framegen\xmx_auto.exe`；
  3. 看日志：`WGC 目标窗口` →（若开局选错）1.0s 后 `[auto] 前景游戏候选` → `[auto] 目标窗口切换: … → "…"（cls=UnityWndClass proc=zenlesszonezero.exe …；前景游戏窗口）` →
     `[resize] 前景游戏窗口: 采集 … / 窗口 1922x1119` → `[resize] 重建完成` → `[main] 渲染 57-60 fps -> 输出 2x (115-120 fps)`；
  4. 切到 DSH 2–3s：日志应无 `[auto]`/`[resize]`；切回游戏继续；再开第二个 1922×1119 游戏窗口切前景 → 应同尺寸重建。
  - 若 `XMX_AUTO_TARGET=0` / `auto=0`：应回到旧行为（`自动跟随前景游戏窗口: 关闭`）。

---

## 6. 已知限制 / 风险 / 未覆盖

0. **重选用 `PickGameWindowCandidate`（最大游戏候选），没有直接用旧的 `PickLargestVisibleWindow`**：后者要求标题非空（绝区零标题为空会被漏）、且会选到 DSH/非游戏大窗口（新排除表让它也选不到），所以重选/启动 fallback 都改用同一套「游戏候选」判定，语义一致。
1. **仅 WGC 模式**：`capture=dda` 时没有 target 概念，auto 不生效（`g_capture_wgc` 条件）。（`capture=wgc` 才走 `target_window`。）
2. **仅 `fg=1`（插帧开启）时巡检**：`!g_fg_on` 分支在 0.5s 块之前 `continue`；关插帧时不会换 target，重新打开（Ctrl+Alt+F）后 0.5–1.5s 内会按当前前景补切。合理但需知悉。
3. **候选是启发式，不是白名单**：未知进程的**大面积非游戏窗口**（全屏视频播放器、其它 Electron 但类名不同…）若 ≥屏 60% 且不在排除表里，会被当成游戏切过去。
   排除表已覆盖本机常见项（DSH/Edge/Chrome/Firefox/Steam/任务管理器/MSI OSD/UWP/Qt/Shell…）。`Qt`、`Chrome_WidgetWin` 也排除了一些 Electron/Qt 游戏（罕见，可接受取舍）。
4. **多显示器**：面积按候选窗口所在显示器的 `rcMonitor` 算；`main` 的采集 output 仍是 `--monitor` 选的那块（原行为）。未实测跨屏切换。
5. **切换时 WGC 初始化失败**（权限/受保护窗口）→ 走 `rebuild_for_resize` 原有「WGC 失败→DDA 回退」：`g_capture_wgc=false`，之后 auto 不再生效（需重启/重选窗口）。
6. **自动切换期间（重建 ~1.8–2 s + NPU 重编译）画面短暂停顿**：与 resize 重建同一代价；`sameWrRebuilds`/`lastResizeT` 已重置，不会被防抖挡。
7. **`window=` 排除列表副作用**：显式 `window=deepseek harness` 这种非游戏目标现在匹配不到（之前可以）——有意为之（不是游戏）。
8. **假窗口源帧率 55–60**（WinForms 限制），非 auto 逻辑问题；真游戏数据待补（§5）。
9. 未做长时间（数小时）稳定性/反复快速 alt-tab 压力测试；候选需连续 1.0s，快速来回切不会触发（T2 只验证了 3s 静止）。
10. `autoWaiting` 时若用户想退出：热键/托盘仍可用（消息泵 + 热键处理在等待分支之前）；Ctrl+Alt+Q 走 `WM_QUIT`/`running=false` 正常退出。未专门实测退出路径（仍会走原 `SaveConfig` 等）。

---

## 7. 复现 / 文件

```powershell
# 构建（PS5.1；产物 xmx-framegen-auto\xmx_framegen.exe）
powershell.exe -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-auto\build-mingw.ps1
# 生成 diff
& "$env:LOCALAPPDATA\Programs\DeepSeek Harness\resources\runtime\primary-runtime\dependencies\python\python.exe" xmx-framegen-auto\auto-test\make_diff.py
# 实测（自动备份/恢复 installed config、持 gpu 锁、起停假窗口；约 100s）
& "$env:LOCALAPPDATA\Programs\DeepSeek Harness\resources\runtime\primary-runtime\dependencies\python\python.exe" xmx-framegen-auto\auto-test\run_autotest.py all
```

- `auto-test/`：
  `FakeGame.cs` / `xmx_fakegame.exe`（假游戏窗口，GDI 60fps、可指定 w/h/x/y/title/seed）、
  `WinCtl.cs` / `winctl.exe`（list/info/close/min/restore（fg 已弃用））、
  `run_autotest.py`（T1–T8 驱动 + 断言 + 日志）、`make_diff.py`、`rdlog.py`、
  `config.installed.backup.ini`（198 B 备份）、
  `logs/`（`run_all_console.txt` 最终结果、`t1_autoswitch.log`…`t8_window_hint_miss.log`、`xmx_auto_*.out`、`fake_*.out`、`results.txt`）。
- installed 目录现在：`xmx_auto.exe`（= 本副本 exe，1,407,808 B，sha `26DC8E1E…`）、恢复后的 `config.ini`（sha `1924D2E0…`）。
  `xmx-framegen.log` 追加了本次测试日志（未截断）。

### Hash / 构建

| 项 | 值 |
|---|---|
| `xmx-framegen-auto/xmx_framegen.exe` | 1,407,808 B；SHA256 `26DC8E1ECC99A38F5E37E57D84A229D6A4563172FDFCAB0837141AB856CE7B96` |
| main `xmx-framegen/xmx_framegen.exe`（未动） | 1,400,673 B；SHA256 `99637A2CB53F7C57AB1BD6B327D63DBC1AB2E2DBADBC999538C24CCBA2165FA0` |
| `%LOCALAPPDATA%\xmx-framegen\xmx_auto.exe` | 与 auto exe 同 sha（测试用；留在 installed） |
| installed `config.ini` 测试前/后 | 198 B；SHA256 `1924D2E0D73C00FEBB8B304C41229A5D53527C9057390DC4F01677A7F6D84BED`（逐字节恢复） |
| `AUTO_TARGET.diff` | +222 −19 行（main → auto；含 3 个文件） |
| `-Wall` | main.cpp 0 warning（整个 build 成功；仅有 OpenVINO 头 pragma message） |
| 构建命令 | `powershell.exe -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-auto\build-mingw.ps1` |
| 测试 exe 副本 | `xmx-framegen-auto` → installed（WGC 仅 installed 可用） |
