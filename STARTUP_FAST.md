# STARTUP_FAST — 启动前几十秒卡顿：depth1 慢窗 → 假探测失败链 → 直接 depth3（v11.10 副本，2026-12-21）

工作副本：`xmx-framegen-startup\`（= 快照自 `xmx-framegen\` v11.10 main exe
`BA2A95B03C5ECF1233FF366CA918148747062882EB501C275A3AD0BACA857A7C`；main/installed 未改）。
改了 `src/main.cpp` + `src/lowfps_governor.h`（`STARTUP_FAST.diff`，238 行 diff / +165 −19）。

## 0. TL;DR

- **现场（installed log 213148 起，RE9 前台）**：启动 → depth1（`异步流水线: 开启（depth=1, lag=1）`）→ 20fps、
  `epoch 48.66ms / CB1wait 42.27` → 约 6.3s 才第一次 `压力退避 触发(窗级)` → `进入原生直通` hold 2.5s →
  接下来 **不是真的短探测**，而是 3 次「还没渲染任何 2x 就被记一次 probe fail」的假失败 → 5s → 10s →
  23.6s 才第一次真 depth1 短探测（pair 44.8ms>25）→ 切 depth3 → 再 hold 20s → **t=43.67s** depth3 探测成功
  → out 87 → 98 → 106 …
- **根因是 4 个叠加**：
  1. 启动首张 `srcgap 200ms @t=0.02s` 被当成源暂停 → `srcpause_recover` → **6s 窗级判定宽限**（前 6s 白等）；
  2. present-stall 的 `stall_reset_due` / `stall_cooldown_until` 在进原生直通时不作废：hold 到期
     `BeginProbe` 后它们才被执行 → `focus_reset_runtime(keep_gpu_backoff=true)` →
     `ResetSoftKeepBackoff` 把「一对 2x 都没跑过的探测」记成 probe 失败（**假失败**）→ hold 5s、10s；
  3. `depth 1→3` 只在短探测失败之后才做，而且切完还要再等 20s hold 才用它探测；
  4. `depth1` 起步在 GPU 饱和的 RE9 上必然 20fps（CB1wait ~42ms）——这是触发源，不是错。
- **修法（默认开，env 可 A/B）**：启动窗（默认 30s）内 depth1 连续 2 对 pair 超阈（`max(25ms,1.5×源间隔)`）
  **或** 第一个 severe 窗 → 直接 `depth 1→3` + `gov.Reset()` 回 cadence，不再走 1x hold 循环；
  启动前 5s 的 srcgap 不触发 srcpause grace；进原生直通时清掉 stale stall 标记；depth1 短探测失败
  → 切 depth3 后**立刻** `BeginProbe`（不等 hold）。depth3 的阈值放宽沿用 v11.5 原值（抽成 `switch_npu_depth3()`）。
  轻载/正常场景仍 depth1（快路只在真的 severe/连续慢对才触发）。
- **live（RE9 前台，3 次重启，from process launch）**：old **18.8 / 18.8 / 49.0s**（中位 18.77s；最差那次复现
  了 installed 的假失败链）；new **3.72 / 3.45 / 3.36s**（中位 **3.45s**，最差 3.72s）→ 中位 **5.4×** 快。
  `启动期 out 最低`：old 40/40/45 → new **106/106/104**（首个 `[main] 渲染` 窗就不低于 90）。见 §5。

## 1. 现场时间线（installed v11.10 log 213148–213400）

墙钟可用 `[srcgap] t=… wall=…` 反推 tRunStart：

| 锚点 | t（since tRunStart） | wall |
|---|---|---|
| `[srcgap] t=0.02s wall=01:30:20.498 dt=200.0ms`（213233） | 0.02s | 01:30:20.498 → t0 = 01:30:20.478 |
| `[srcgap] t=23.62s wall=01:30:44.104 dt=9837.8ms`（213284） | 23.62s | 01:30:44.104 |
| `[srcgap] t=43.67s wall=01:31:04.156 dt=19852.3ms`（213291） | 43.67s | 01:31:04.156 |

| t | 行 | 事件 |
|---|---|---|
| 启动 | 213148 | `已读配置 fg=1 … mult=2 npu=1` |
| | 213219 | `[ifnet-npu] 异步流水线: 开启（depth=1, lag=1）` |
| 0.02s | 213233–213234 | `[srcgap] … dt=200.0ms` → `[srcpause] 源暂停恢复 #1 … 宽限 6000ms`（**6s 判定被屏蔽**） |
| ~0.5s | 213239–213241 | `渲染 20.2 fps → 输出 2.02x (41 fps)`、`单帧 50.31 ms`；`[perf] epoch 48.66 ms | CB1wait 42.27` |
| ~2–6.3s | 213246/255/265 | 三个 `[lowfps] 本窗 2×40 平均 2.00x → 输出 40/40/39 fps`；`[lowfps] 压力退避` 一次也没有（`now < srcpause_grace_until`） |
| ~6.3s | 213264 | `[present-stall] 2s 窗渲染 19.5 fps < 20 → 标记复位` → **`stall_reset_due = true`** |
| ~6.3s | 213267 | 第一个 `[lowfps] 压力退避 触发(窗级): win out<期望 → level=2 … 保持 2.5s 探测失败 0`（grace 到期） |
| | 213268 | `[re9-degrade] 进入原生直通 … hold 剩 2.5s`（`continue` 直到 hold 到期，期间 stall 分支永远走不到） |
| ~8.8s | 213269–213270 | hold 到期：`focus_reset_runtime(keep)` 打 `软复位保留 … 探测失败=0` → `BeginProbe` → `原生直通结束 → 2x 短探测` |
| **~8.8s** | 213271–213273 | 残留 `stall_reset_due` → `present-stall 触发 → toggle 式软复位` → `ResetSoftKeepBackoff` 看见 `backoff_probe=true`，**没渲染过任何 2x 对** → `探测失败=1 剩余=5.0s` → 进原生直通 hold 5s |
| ~13.8s | 213274–213277 | 5s hold 到期 → `BeginProbe` → **残留 `stall_cooldown_until`** 的「软复位冷却结束（500ms）」→ `focus_reset_runtime(keep)` → 又是 probe → `探测失败=2 剩余=10.0s` |
| ~23.6s | 213281–213286 | 10s hold 到期 → 真 depth1 短探测：`2x 短探测失败(depth1): pair 44.8 ms > 25 → level=2，hold 20.0s，探测失败=3` → `depth 1→3 再试`（v11.5 原路径），进原生直通 hold 20s |
| **43.67s** | 213291–213292 | 20s hold 到期 → depth3 探测成功：`渲染 43.4 fps → 输出 2x (87 fps)`、`CB1wait 3.69 / epoch 10.44` |
| ~45–49s | 213299–213310 | `本窗 2×88 → 输出 87`，下一窗 `98`，再 `106/105/108…` → 稳态 |

数字对得上：`6.3 + 2.5 + 5 + 10 + 20 ≈ 43.7s`。`2.5+5+10+20=37.5s` 是纯 hold；全在 tRunStart 之后，不含初始化。

## 2. 根因为什么会「2.5→5→10→20」而不是 9.9s 那种好启动

- **6s grace**：启动第 2 张源帧的 `srcgap` 是初始化造成的（200ms）。`[srcpause]` 规则把它当菜单暂停 →
  `focus_reset_runtime` + `srcpause_grace_until = now+6s`。`ObserveWindow` / `ObservePair` /
  watchdog 在 grace 内全被 `now >= srcpause_grace_until` 拦住 → 前 3 个 2s 窗（out 41/40/39）连
  `压力退避` 都没资格判。**（好启动 9.9s 那次，多半是首个 srcgap 没被算成 pause/grace 提前到期）**
- **stall_reset_due 泄漏**：depth1 的 19.5fps 既触发「2s 窗 <20 → stall_reset_due=true」，又在同一窗尾
  `ObserveWindow` → level2（`backoff_until=+2.5s`）。下一轮进原生直通时 `continue` 把 stall 分支跳过
  整个 hold；hold 到期时先 `focus_reset_runtime(keep)` + `gov.BeginProbe(tn)`（level2→level1 probe），
  然后才落到 `if (stall_wd_on && stall_reset_due)` → 软复位 → `ResetSoftKeepBackoff` 看 `backoff_probe`
  → **probe_fails++（1）hold=5s**。**没有渲染一对 2x**。
- **stall_cooldown_until 泄漏**：上面那次软复位设 `stall_cooldown_until=+0.5s` 并 `continue`；因为原生直通
  hold 期间每轮在 bypass 分支 `continue`，这个 cooldown 直到 5s hold 到期的 `BeginProbe` 之后才被看见
  （「软复位冷却结束（500ms）」）→ 又一次 `focus_reset_runtime(keep)` → 又是 probe → **fails=2 hold=10s**。
- 这两次假失败之后（fails=2）才轮到真正的 depth1 短探测 → 44.8ms 失败 → fails=3 → hold 20s + `depth 1→3`。
  即：**37.5s 里其实只有 1 对是真探测**，其它 hold 全是陈旧 watchdog 标记搅出来的。

对比：若只清 stale 标记（不加快路），仍要 `6.3 + 2.5 + 真 probe 失败 → +20s → ~30s`。
若只加快路、不改 grace，则第一个窗要到 6.3s 才能判 → 依然慢。**三个都要修**。

## 3. 修法（`STARTUP_FAST.diff`）

| # | 位置 | 改了什么 |
|---|---|---|
| 1 | main.cpp ~2947 | `switch_npu_depth3()` lambda：`set_npu_async_depth(3)` + call-site 相同的阈值放宽（`bo_win_drop_frac=2.0`、`bo_pair_acq_ms=1e9`、`bo_win_mild_lag=1e9`、`bo_win_steps_ms=25.0`，**v11.5 §10.3 原值**）。三条切 depth3 的路径共用 |
| 2 | main.cpp ~3820（对级，~3803 之前） | **启动期逐对快探**：启动窗内（默认 30s）、`backoff_level==0`、depth1、`frames>=2`、`pair_wall_ms > max(25ms, 1.5×源帧间隔)` → 连续 2 对 → 切 depth3 + `gov.Reset()` + 清 `stall_reset_due` + 清零本窗统计 → 下一窗就是干净 depth3。轻载 pair 4–6ms 不触发；30fps 轻载：阈值放到 50ms → 不触发 |
| 3 | main.cpp ~4295（窗级） | **启动期首窗 severe 快路**（兜底）：`LowfpsWindowReasonIsSevere(bo_why)`（out/pair lag/steps/presblk 四类，不含 mild/drop）且 `backoff_level==2 && probe_fails==0`、在启动窗内、depth1 → 切 depth3 + `gov.Reset()` + 清 `stall_reset_due`，**不进 native bypass 的 1x hold**；日志 `[startup-fast] 启动期 depth1 首窗严重掉队 …` |
| 4 | main.cpp ~3486 | **启动 srcgap 不算源暂停**：`(tGapNow - tRunStart) < 5s` 的离群 srcgap 不调 `srcpause_recover`（不设 6s grace）；`stall_srcgap_until=+2.5s` 的 watchdog 静默照旧。5s 后的菜单/加载 srcgap 行为完全不变 |
| 5 | main.cpp ~3252 | 进原生直通时 `stall_reset_due=false; stall_cooldown_until=0.0;`（修假失败；进 level2 已是更强的处置） |
| 6 | main.cpp ~3805 | depth1 短探测失败切 depth3 后 **立刻 `gov.BeginProbe(now)`** → level1 probe（上限 2.5s），**不再等 5/10/20s hold**（下一次 depth3 2x 探测就在下一对） |
| 7 | lowfps_governor.h ~66 | 新 inline `LowfpsWindowReasonIsSevere()`（severity 分类，main/selftest 共用） |
| 8 | main.cpp ~1736 | selftest **K1/K2/K3**：K1 启动 severe→Reset→下一对 cadence；K2 probe fail→depth3 立即 BeginProbe→存活回 level0；K3 mild/drop 不算 severe（不触发快路） |

env（仅 A/B；不设=默认开）：`XMX_STARTUP_FAST=0` 关快路（含 srcgap skip）、`XMX_STARTUP_FAST_S=30` 启动期秒数、
`XMX_STARTUP_GAP_SKIP_S=5` 启动 srcgap 跳过秒数。`XMX_NPU_DEPTH` 显式设 3 的老坑不变（仍然可用但会丢阈值放宽）。
**轻载/正常场景**：不动（depth1 默认路径、阈值、cadence 全保留）；只有启动窗内真的出现 severe/连续慢对才切 depth3。

## 4. build / selftest

```powershell
powershell.exe -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-startup\build-mingw.ps1
# 构建成功，C++ 重编 1 / 跳过 5，~20s
py310\python\python.exe -c "import subprocess; subprocess.run([r'xmx-framegen-startup\xmx_framegen.exe','--lowfps-selftest'],cwd=r'xmx-framegen-startup')"
```

- 新 exe：`xmx-framegen-startup\xmx_framegen.exe`，**1,597,934 B**，
  sha256 **`3E7B2305B8D486EE436BC14CFCACA3A1E86474100A98F91E85E1A1134F785211`**。
- `--lowfps-selftest` → **PASS (fails=0)**（含 `[K1]/[K2]/[K3]`，见 `lowfps_selftest.txt`）；
  `--cadence-selftest` → **exit 0 PASS**（`cadence_selftest.txt`）。
- 对照（未改）：`xmx-framegen\xmx_framegen.exe` sha256 `BA2A95B0…7A7C`；`xmx_framegen_startup\xmx_framegen_old.exe`
  是它的副本（同 hash，用于 live A/B）。
- selftest 原文：
  - `[K1] startup severe window → depth3 shortcut → gov.Reset → cadence next pair (level=0)`
  - `[K2] depth1 probe fail → depth3 immediate BeginProbe → survive → level0 (fails=0)`
  - `[K3] mild window → why=8 level=1 (not severe → no depth3 shortcut)`

## 5. live（RE9 前台，3 次重启；from process launch）

测量脚本 `startup_live.py`（同拿 `tmp\gpu-bench.lock`；拿锁后杀光 xmx；只轮询前台不抢焦点；
每 40–50ms 读日志给 `[main] 渲染 … 输出 … (N fps)` 打时间戳）。**t90** = 第一次出现
**连续 4 个 `[main] 渲染` 窗 out≥90**（≈8s 不回落的）里第一个窗的时间（相对进程启动）。

**全部 6 次有效**（WGC 零拷贝 `WGC 零拷贝模式: 10 张池纹理 1922x1119`，`init_depth=1`，fg 全程 re9）。
口径：`t90` = 从进程启动（脚本调用 Start-Process 前记 t0）到第一次出现 **连续 4 个 `[main] 渲染` 窗 out≥90**
（≈8s 不回落的）里第一个窗的时间；`out_min` = 本次所有 `[main] 渲染 … (N fps)` 的最小输出。
数据：`startup_live_results.json` / `startup_live_summary.json` / `runs/<label>.result.json` + `runs/<label>.log`。

| trial | 启动就绪 `运行中` (s) | depth3 切换 (s) | **t90 (s)** | 启动期 out 最低 | 压力退避 / 原生直通 / 软复位触发 |
|---|---:|---:|---:|---:|---|
| old1 (=v11.10) | 1.288 | 24.977 | **48.960** | 40 | 1 / 4 / 1 |
| old2 | 1.063 | 9.749 | **18.762** | 40 | 1 / 2 / 0 |
| old3 | 1.085 | 9.730 | **18.768** | 45 | 1 / 2 / 0 |
| new1 | 1.352 | 1.689 | **3.719** | 106 | 0 / 0 / 0 |
| new2 | 1.144 | 1.460 | **3.451** | 106 | 0 / 0 / 0 |
| new3 | 1.117 | 1.344 | **3.360** | 104 | 0 / 0 / 0 |

- **old 中位 t90 = 18.768s**（18.762 / 18.768 / 48.960；两次 18.8s、一次 49.0s）；**new 中位 t90 = 3.451s**
  （3.360 / 3.451 / 3.719）→ **中位 5.4×**，最差对最差 **13.2×**。**new 3 次全部 <4s**（目标 <10s）。
- **旧版为什么不稳定**：old1 走了 installed 现场的假失败链（srcpause #1 6s grace → level2 2.5s →
  `stall_reset_due` 泄漏 → probe 假失败 5s → cooldown 泄漏 → 10s → 真 depth1 探测 47.5ms → depth3 + 20s → 49.0s），
  `软复位触发=1`（`软复位保留` 行=6）。old2/old3 同一窗被 `低帧抑制: … 但源EMA 36.4 fps → 不计 stall`（`stall_lowfps_now` 恰为真）→
  没触发软复位 → 不做假失败 → 2.5s hold → depth1 探测 48.1/39.5ms 失败 → depth3 + 5s → 18.8s。**即旧版
  18.8s 与 49.0s 两档的差别只来自一个 watchdog 的时机**；两档都远慢于目标。
- **new 的现场（new1 行 89）**：
  `[startup-fast] 启动期 depth1 连续 2 对 pair > 37 ms（本对 52.2 ms）→ 直接 depth 1→3 + 回 cadence | 源EMA 40.9 fps`
  —— 首次 `srcgap t=0.03s dt=441.6ms` 后**没有** `[srcpause]`（6s grace 不再发生）；随后第一窗
  `[main] 渲染 40.7 fps -> 输出 平均 2.61x (106 fps)`、`CB1wait 4.14ms`、`epoch 14.82ms`；再 107 / 111 / 108 fps。
  new2/new3 同一路径（连续 2 对 pair >43 / >37 ms，1.344–1.460s 切 depth3）。3 次 new 的
  `压力退避触发=0 / 原生直通=0 / 软复位=0 / [srcpause]=0 / [startup-fast]=1 / init depth=1`。
- 复现：`powershell.exe -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-startup\startup_live.ps1`
  （顶层 pwsh 上下文：能 `Get-Process` 杀 xmx + `Start-Process`；`startup_measure.py` 只读日志/测时；
  锁 `tmp\gpu-bench.lock`，`OpenProcess` 判活，释放校验 owner；测完 Start-Process 恢复 installed）。
  live 用的 app 在 `%LOCALAPPDATA%\xmx-startup`（workspace exe 是 Low IL → WGC CreateForWindow 0x80070005
  → 回退 DDA 的假数据，必须拷到 LOCALAPPDATA 的 Medium IL 目录；本轮 6 次全部确认 WGC 零拷贝生效）。

## 6. 风险 / 局限

- 快路只在**启动窗**（默认 30s，`now - tRunStart`）内生效，且只有 depth1 + severe/连续慢对才切；轻载不会切。
  30s 后才出现的重载场景仍走 v11.5 的 `level2 native → 2.5s hold → 短探测`（但现在短探测失败会立刻 depth3，不再 20s）。
- 切 depth3 后**不回退 depth1**（v11.5 既有局限）；轻载启动时不会切（pair 4–6ms、窗不 severe）。
- 逐对快探阈值 `max(25, 1.5×源间隔)` 是对 v11.5 `XMX_RE9_SHORT_PROBE_MS=25` 的启动版扩展；源 30fps 轻载
  （pair ~33ms，1.5×33=50）不会误切。若源 fps 读数抖动导致误差，窗级快路仍兜底。
- 没有实测「非 RE9」「轻载 60fps」下的切错率（本轮 live 只 RE9 重载）；可用 `XMX_STARTUP_FAST=0` 回 v11.10 行为。
- 本轮只写 `xmx-framegen-startup\`，main/installed 文件未动；live harness 会短暂 kill/恢复 installed 实例（其他 agent 同）。
