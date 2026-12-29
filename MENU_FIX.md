# RE9 菜单「插帧卡死失效」— 源暂停被误判成 GPU 压力（re9-menu-fix, 2026-12-20）

副本：`xmx-framegen-menu\`（从 main v11.8 复制，main/installed 正式 exe 未改）。
产出 exe：`xmx-framegen-menu\xmx_framegen.exe`，1,586,822 B，
SHA256 `FF7D1706ABBBDAFF1281D67A4DF8E111804D1E83869F01E16D5C87672B922CC3`。
diff：`xmx-framegen-menu\MENU_FIX.diff`（325 行，2 文件 `src/main.cpp` + `src/lowfps_governor.h`，相对 main v11.8 / `BF2E1CCE…193D`）。

## TL;DR

开 RE9 菜单那一对，`pair wall` 绝大多数时间花在 **acquire 等图**（`acq`），不是 GPU 计算压力。
旧 `ObservePair` 只看 `pair_ms > 70` → level1；随后 present-stall 软复位（清 gov）→ 2s 窗 `out<期望`
→ level2 原生直通 → hold 指数升级 2.5→5→10→20s。菜单始终开着 → 每次 2x 短探测都失败 → hold 越来越长；
关菜单后还要等当前 hold（实测可到 20s）到期 + 探测，用户看到「插帧卡死失效」。

修：**把「源暂停」从压力退避里摘出来**。acq 主导（acq>200ms 且 ≥80% pair）或单对极端 stall（pair>200ms）
或 `[srcgap]` 离群大空档（>max(150ms, 4×稳态源 EMA)）→ 视为源暂停：`gov.NoteSourcePause()`（清
`backoff_level`/`backoff_probe_fails`/`guard`/`frac`/cadence）+ `focus_reset_runtime`（清窗口/EMA/history），
跳过本对 pair 级触发/短探测失败判定；恢复后 6s 宽限（每次 srcgap 离群再触发并续期）。
真低帧路径不变：42fps、acq 15–30ms 的 pair 不满足任何一条（acq<200ms、pair 40–60ms<200ms、无 150ms
空档）→ 原 `kBoPairAcq`/pair-wall/window 退避照旧（selftest H3 守住）。

env（默认开）：`XMX_SRCPAUSE_RECOVER=0` 回旧行为（A/B）；
`XMX_SRCPAUSE_ACQ_MS=200` / `XMX_SRCPAUSE_ACQ_FRAC=0.8` / `XMX_SRCPAUSE_STALL_MS=200` /
`XMX_SRCPAUSE_GAP_MS=150` / `XMX_SRCPAUSE_GRACE_MS=6000` / `XMX_SRCPAUSE_COOLDOWN_MS=1000`。

## 1. 现场（v11.8, `%LOCALAPPDATA%\xmx-framegen\xmx-framegen.log` 200124–200197，23:19:19–23:19:43）

```
200125 [lowfps] 压力退避 触发(对级): pair wall | frames=3 pair=407.9 ms presblk=0.0 acq=400.7 ms → level=1 (frames=2)
200126 [present-stall] 本对呈现 407.5 ms > 225 ms …（等图 400.7 / 单帧 407.9 ms）→ 标记复位
200127 [present-stall] 触发 → toggle 式软复位（停 … 500ms；清 history/gov/EMA）
200131 [srcgap] … dt=275.0ms
200132 [lowfps] 压力退避 触发(对级): pair wall | frames=3 pair=111.2 ms presblk=0.0 acq=0.0 ms → level=1
200140 本窗 2×32 3×2 | 平均 2.06x → 34 fps | 源EMA 39.2 | 退避=1 …
200142 [lowfps] 压力退避 触发(窗级): win out<期望 → level=2 (1x 直通) | out 34 fps | 保持 2.5s 探测失败 0
200143 [re9-degrade] 进入原生直通：level2 → 隐藏 overlay，停 Grab/RenderPair/present（hold 2.5s）
200147 [srcgap] dt=2442.7ms        ← 退避期间我们自己停抓造成的空档（不是源）
200156 保持 5.0s 探测失败 1
200162 [srcgap] dt=4933.9ms
200173 保持 10.0s 探测失败 2
200179 [srcgap] dt=9924.7ms
200197 退避=0  … 输出 95 fps → 之后 104 fps
```

关键数：`pair=407.9ms / acq=400.7ms / presblk=0.0` —— pair wall 的 98% 是「等图」acquire，不是 GPU 步骤
（同窗 `[perf]` npuin 0.19ms、NPU infer 5–6ms、CB1wait 0.67ms 都正常）。旧 `ObservePair` 条件
`pair_ms > 70` 照样触发 → present-stall watchdog 也看到 407.5>225 → 软复位（`ResetSoftKeepBackoff`
对 level1 非探测态=Reset，退避清了）→ 2s 窗 `win out<期望` → level2 原生直通 + 保持时间指数升级
（2.5→5→10→20s，v11.2/v11.5 为真 GPU-bound 场景设计的）。原 `[srcgap]` 处理只设 `stall_srcgap_until`
给 watchdog 静默，**没有清 governor 退避** → 200132 的 111.2ms pair 又进 level1 → 循环。

## 2. 改动

### 2.1 `src/lowfps_governor.h`（纯逻辑，--lowfps-selftest 覆盖）

* `LowfpsPolicyConfig` 新增：`srcpause_recover=true`、`srcpause_acq_ms=200`、`srcpause_acq_frac=0.8`、
  `srcpause_stall_ms=200`；状态 `uint32_t srcpause_count`。
* `IsSourcePausePair(pair,acq)`：`acq > 200ms && acq ≥ 0.8×pair` → 源暂停（等图主导）。
* `IsSourceStallPair(pair)`：`pair > 200ms` → 单对极端 stall 也算源暂停（live v2 增加，见 §3）。
* `IsSourceGapPause(gap, steady_ms, min_gap=150)`：`gap > max(150, 4×稳态源间隔 EMA)` → 离群空档。
  稳态 4fps（EMA 250ms）的 250ms 间隔 → 250<1000 → **不算**（guard 低帧路径不受影响）。
* `NoteSourcePause(now)`：`Reset()`（清 backoff_level/backoff_probe_fails/backoff_probe/guard/frac/cadence；
  `backoff_count` 累计保留），`srcpause_count++` 与 `srcpause_recover` 开关。
* `ObserveSourcePause(now,pair,acq)`：上述两条件任一 → NoteSourcePause 并返回 true。

### 2.2 `src/main.cpp`

* 启动读 env（`gov.cfg.srcpause_*` + 下面 4 个 main 侧变量），日志 `[pacing] 源暂停恢复=…`。
* `srcpause_recover(tNow, why)`：先记 `level/probe_fails` 旧值 → `focus_reset_runtime(tNow,false)` =
  `gov.Reset()` + 清窗口统计/`fps_t0`/`lowfps_win_*`/`hist`/EMA/`ResetHistory`（= 失焦暂停后的 restart 同款）→
  `srcpause_grace_until = now + 6000ms`、`srcpause_cooldown_until = now + 1000ms` →
  `stall_srcgap_until = now + stall_gap_grace_ms`（同一次暂停不再被 present-stall 软复位打一刀）→
  日志 `[srcpause] 源暂停恢复 #N (…): level a→b 探测失败 c→d；清窗口/EMA/history；宽限 6000ms`。
* pair 级（`renderOk` 分支，原 `ObservePair` 前）：`srcpaused_pair = 源暂停 (IsSourcePausePair ||
  IsSourceStallPair)` → `srcpause_recover`；**跳过** `ObservePair` 与 `ProbeFailNow`；否则在
  `tPairNow >= srcpause_grace_until` 才走原逻辑。
* `[srcgap]` 分支：`gapOutlier = IsSourceGapPause(sdt_ms, src_ema_steady_ms, gap_ms)`；仅当
  `gapOutlier && gov.backoff_level == 0 && !nativeBypassActive && now >= cooldown` 时 `srcpause_recover`
  （**backoff>0 不触发**：退避/原生直通期间我们停抓造成的 2.4/4.9/9.9s 空档不许洗掉探测失败 streak）。
  `src_ema_steady_ms` 每次成功 Grab 后快照 `capture.source_frame_ms()`（判「离群」而非稳态低帧）。
* 窗口级 `ObserveWindow` 调用加门：`now >= srcpause_grace_until` 才判（恢复宽限内不做窗级压力判定）。
* 宽限默认 6000ms：菜单 episode 里 `[srcgap]` 离群 150–300ms 每隔一会儿再来 → 每次再 `srcpause_recover`
  并续 6s，整个菜单都不退避；关菜单后源平稳 → 宽限到期前 cadence 已回 ~100。

### 2.3 selftest（`--lowfps-selftest` 新增 [H] 组，H1–H7）

* H1 现场数值 (407.9/400.7)：`IsSourcePausePair`=true、`ObserveSourcePause`=true → level=0、
  `backoff_probe_fails=0`、`srcpause_count=1`，下一对正常 cadence。
* H2 level2→level1 2x 探测中遇到源暂停 → 全清 (level0/fails0/probe=false)，之后 `ProbeFailNow` no-op。
* H3 真低帧：42fps acq 15–30ms / pair 45–60ms → **不**是 pause；`ObservePair(…,3,50,5,20)` 仍
  触发 (kBoPairAcq) → level1（v11.2–11.5 的退避不被退化）。
* H4 阈值边界：acq=200 或 <80% pair 不算暂停；`srcpause_recover=false` 时现场 pair 仍按旧 pair-wall → level1。
* H5 srcgap 离群：275ms vs 稳态 19.1ms → pause；稳态 4fps 的 250ms → 不算；<150ms 不算。
* H6 NoteSourcePause 清 guard/frac（source pause = restart）。
* H7 [v2] 725.1ms/acq17.2 → `IsSourceStallPair` true、`ObserveSourcePause` true → level0；
  pair 60/120ms 不算 extreme stall；开关关掉后不算。

## 3. Live 验证

### 3.1 Round 1（exe 1 `EF223451…FB947`，pid 17872，23:29:40 启动）

基线 201016–201034：`107 fps`、退避=0、源 EMA 48.1。
23:30:35.7 用户开菜单，**出现的第一击不是 acq 主导**：

```
201036 [lowfps] 压力退避 触发(对级): pair wall | frames=3 pair=725.1 ms presblk=0.0 acq=17.2 ms → level=1
201037 [present-stall] 本对呈现 725.0 ms > 225 ms（等图 17.2 / 单帧 725.1）→ 标记复位
201038 [present-stall] 触发 → toggle 式软复位（停 500ms …）
201041 [srcgap] dt=241.7ms → 没有 [srcpause]（gov.backoff_level=1 被 `==0` 条件挡住）
201042 [lowfps] 触发(对级): pair wall | frames=3 pair=126.7 ms acq=0.0 → level=1
201048 [perf] npuin 40.19 | epoch 45.71 | CB1wait 38.56 ms（菜单态 GPU 重）
201055 触发(窗级): win out<期望 → level=2 … 保持 2.5s 探测失败 0
→ 2.5→5→10→20s 循环 探测失败 1..10，23:35:29 起 20s hold 反复
```

Round 1 结论：**acq 规则没接住这一版菜单态**（pair 725ms 是 GPU 步骤慢+单对 stall，不是等图）。
23:33:57 的 `srcgap 283.3ms` 走 srcgap 路径触发了 `[srcpause] #18/#19`（level 0→0，生效），
但 1.5s 宽限过后 pair 124.7ms 又触发 level1 → 窗级 level2 → 又进入 20s hold。
（这一轮 23:30:50 还出现 18s 焦点丢失到 searchhost，是用户切窗口；与代码无关。）

### 3.2 Round 2（当前 exe `FF7D1706…22CC3`，pid 248，23:39:28 启动）

为避免再被该菜单态打穿：新增「单对极端 stall (pair>200ms) = 源暂停」+ 宽限 1.5s→6s（菜单期
`srcgap` 离群反复续期）。重启后 depth1→3 自适应走完，23:39:43 起回到 103–108fps 退避=0。

**Round 2 live = 通过（23:55:21 → 00:01:24，log 206022–207262）**：

* 此区间共 **89 个 2s 窗全部 `退避=0`**（out 70–116 fps；只有菜单切换那一个混合窗 70–85，其余
  101–116）；期间 **0 条 `压力退避 触发`、0 条 `[re9-degrade] 进入原生直通`、0 条 present-stall 触发**。
* 共 **85 次 `[srcpause] 源暂停恢复`**：srcgap 51 / extreme-stall 22 / acq-pause 12，**全部
  `level 0→0 探测失败 0→0`**（全程没进过退避）。
* 菜单 episode 例（23:56:08 起，log 206197–206476）：
  `206197 [srcgap] … dt=12649.7ms` → `#3` → `206208 [srcpause] #4 (extreme-stall: pair 1176.9 ms acq 38.5 ms)`
  → `#5…#27`（srcgap 175–417ms / extreme-stall 226–266ms / acq 283–550ms 交替）→ 最后 `#27` 在 23:57:12.393
  → 下一个 2s 窗 `[main] 渲染 27.0 fps -> 输出 平均 2.61x (70 fps)` → 再下一个 **`104 fps`** → `101` → `104`
  → `105` → … → 110–116 fps；`退避=0`。
* 后面 23:57:2x–00:00:xx 用户又做了几次开合（#28..#87；也夹着 4 次 alt-tab 焦点切换），每次都只是
  `[srcpause] … level 0→0`，输出 83→108→105→110→112→…→ 110 fps；**再没进过 level1/level2，也没再出现
  20s 原生直通 hold**。
* 对照 Round 1（同一 exe 的 acq-only 版）：一次开菜单 → level1 → 窗级 level2 → hold 2.5→5→10→20s 循环
  （2 分钟 5 轮，探测失败到 10）；Round 2：整段 4 分钟、85 次暂停恢复、0 次退避、out 一直 100±。

结论：Round 2 的「acq 主导 / 单对极端 stall / srcgap 离群 → 源暂停、清退避 streak + 6s 可续期宽限」
在 live 菜单开合下把 level1→level2→hold 链掐断了；关菜单后 1–2 个 2s 窗内回到 101–116fps。
残余：菜单开着时仍会出现大片 2s 窗 `out 70–85`（GPU 被菜单抢占 / CB1wait 30–40ms，插帧质量下降），
但那只是掉帧**不是**进入 1x 原生直通、更不会 hold 20s 回不来。

## 4. 风险 / 边界

* 这是启发式：菜单态不总是同一种签名（round 1 的 407.9/acq400.7；round 2 的 725.1/acq17.2 + 频繁
  srcgap）。若某次菜单开合在 6s 内既没有 acq 主导/极端 stall，也没有 >150ms 的离群空档，仍会走旧退避。
* `srcgap` 离群只在 `backoff_level==0 && !nativeBypassActive` 时触发暂停恢复（保护 v11.5 的 GPU-bound
  streak：退避/原生直通期间我们停抓造成的 2.4–24s 空档、以及 present-stall 软复位后的 400–433ms 空档
  不能洗掉探测失败 streak）。
* 菜单开着时每次 srcpause 都会 `ResetHistory`，下一对触发 `AbortNpuPending`（此时通常 0–2 个 pending，
  会把 pending 对丢弃）；频率由 `XMX_SRCPAUSE_COOLDOWN_MS`（1s）限制。
* 真低帧不变由 selftest H3 + 旧 E/F/F2/F3/F4 断言守住；`XMX_SRCPAUSE_RECOVER=0` 可整体 A/B 回旧行为。
* round 1 live 里菜单态 GPU 很重（CB1wait 38–40ms，npuin 40ms，out 47–51），源仍 35–58fps——
  这不是「游戏完全不出帧」，所以「pause = 不插帧」不能靠源 fps 阈值，只能靠 acquire/stall/srcgap 的形状。

## 5. 文件

| 文件 | 说明 |
|---|---|
| `xmx-framegen-menu\src\lowfps_governor.h` | 源暂停判定 + NoteSourcePause（selftest 纯逻辑） |
| `xmx-framegen-menu\src\main.cpp` | srcpause_recover / env / 三处触发点 / selftest [H] |
| `xmx-framegen-menu\lowfps_selftest.txt` / `cadence_selftest.txt` | PASS fails=0（exit 0） |
| `xmx-framegen-menu\MENU_FIX.diff` | 相对 main v11.8 的 diff（325 行 / 2 文件） |
| `xmx-framegen-menu\analysis\menu_fix_incident_v11.8_200112-200210.log` | 原 v11.8 事故段（23:19） |
| `xmx-framegen-menu\analysis\menu_fix_live_r1_201016-201548.log` | round 1 live 段 |
| `xmx-framegen-menu\analysis\menu_fix_live_r2_201790-*.log` | round 2 live 段 |
| `xmx-framegen-menu\analysis\live_r2_before_menu_lineno.txt` | round 2 基线行号 |
