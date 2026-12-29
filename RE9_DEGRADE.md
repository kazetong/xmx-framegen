# RE9 帧生成「卡一下后回不来」— 诊断 + 修复候选（re9-degrade, 2026-12-20）

现场：v11.1 `xmx_framegen.exe` sha256 `80B129BA…4F70`；RE9 1920×1080，120Hz；RIFE-NPU
128×256，`XMX_LAT_PRESET=zero` → lag=1 / depth=1，WGC 零拷贝，FIFO+present-worker，
UI 守卫默认开。日志：`%LOCALAPPDATA%\xmx-framegen\xmx-framegen.log`。本文引用的是 **15:44 快照**
（182208 行 → `analysis/re9_degrade_snapshot.log`）、**live 后 16:01 快照**（184842 行 →
`analysis/re9_degrade_after_live.log`）与 **第二轮 16:08 快照**（185426 行 →
`analysis/re9_degrade_after_live2.log`）的行号，均为**绝对行号**；live 测试后行号会继续增长。

## TL;DR

* **真因 = 游戏场景把 GPU 占满后，低帧 cadence 进入一个坏固定点**（假设 b+d，不是 a/c）。
  RE9 单独就能把 Arc 140V 的 3D 引擎吃到 **94–99%**（xmx 插帧关着、6 次 Windows GPU Engine
  计数器采样，见下）；加入插帧后 GPU 排队，**`CB1wait` 从 1.1ms → 43ms**（等自己 CB1 的 GPU fence），
  每对 50ms → 只有 19.8 对/s × 2.3 帧 = **45–47fps**（源帧此时是 50fps，插帧后比原生还差）。
* **不是** overlay 1922×1119 / DWM present 阻塞：日志的「呈现 51.6ms」是
  `renderer.last_present_ms()`＝Finish 入口到 submit 的**墙钟**，其中 43.9ms 是 `CB1wait`；
  真正的 present 侧 `worker阻塞 avg 0.9/max 8.4ms、等交换链锁 0.00、等图 0.01、presblk 0.00`。
  好段是 **1920×1080**；第一次 resize 到 1922×1119 在 181696（15:41:48），**晚于** 15:41:14 的掉档。
* **不是状态没清**：软复位（181692）、rebuild（181750，0.78s）、失焦 46.86s 回前台（182048）、
  **新进程重启**（15:49:04）都试了 —— 新进程当前场景下**第一窗就坏**（19.7 对/s，46fps）。
* **为什么回不来**：源 50fps 时 frac 节拍按源间隔给 2.3 帧/对；但每对实际要 50ms（CB1wait 43ms），
  对/s 只有 19.8 → out=46 < 源 50。`frac_on=1` 又让 `stall_lowfps_now()` 把绝对「渲染 <20fps」
  判据全部抑制（`累计低帧抑制 137 次`），而唯一能降负载的**压力退避默认是关的**
  （`XMX_LOWFPS_BACKOFF=0`，72 条 `[lowfps]` 全是 `退避=0`）→ 没有任何出口。
* **修复候选（已编译/已 live，未部署）**：默认开压力退避；**2x 探测失败一次就把 1x 保持时间翻倍
  2.5→5→10→20s**；修两个 1x↔2x 边界窗误判（见 §5）。1x 直通实测 **55–58fps（单帧 0.2–0.3ms，
  CB1wait 消失，源窗口回 55–60fps，drop 0–3/2s）**；2x 探测窗 41–47fps。
  **第一轮末的残余（16:04–16:08 第二轮已修，见 §8）**：长 1x 保持后回 2x 探测时会出现单对
  ~510ms → present-stall 软复位 → `gov.Reset()` 把探测失败 streak 清零，又回到 2.5s 起步。
  第二轮查出 510ms = **NPU 闲置 5–10s 后首推 497ms**，用 1x 期间 1.5s 一次 `NpuKeepAlive()`
  + 软复位保留 streak（`ResetSoftKeepBackoff`）修掉。**最终 exe `5BCD657A…360C`**：
  live 2 分钟触发 2.5→5→10→20×5，**0 次软复位、0 次慢 NPU infer**；1x 窗 52 个中位 55fps。

## 1. 日志事实（好段 vs 坏段）

好段 RE9（15:40:42–15:41:14，行 181369–181509；中位数）：

```
181379 [main] 渲染 59.5 fps -> 输出 平均 2.01x (119 fps) … 源窗口 16.7 ms (60.0 fps)
181381 [perf] npuin 0.13 | prevcopy 0.00 | epoch 4.26 ms | 合计 4.39 ms | NPU infer 3.66 / CB1wait 0.25 / presblk 0.00 (n=119)
181381 [grab] drain 窗内丢 0 帧/0 次 ; [lat] 3.9ms
```

坏段（从 15:41:14.333 起）：

```
181510 [srcgap] t=316.10s wall=15:41:14.333 dt=166.7ms fg=re9.exe match=1
181520/181521 [srcgap] … dt=200.0ms / 208.3ms
181522 [main] 渲染 22.2 fps -> 输出 平均 2.84x (63 fps) … 单帧 63.91 ms | 源窗口 20.1 ms (49.7 fps)
181524 [perf] … epoch 34.44 ms … NPU infer 5.15 / CB1wait 28.21
181551 [main] 渲染 20.2 fps -> 输出 平均 2.05x (41 fps) … 单帧 45.67 ms
181553 [perf] … epoch 47.36 ms … CB1wait 41.89
181691 [present-stall] 本对呈现 169.7 ms > 150 → 标记复位
181692 [present-stall] 触发 → toggle 软复位（清 history/gov/EMA；第 1 次）
181696 [resize] 窗口尺寸变化: 采集 1920x1080 / 窗口 1922x1119（WGC）→ 重建
181750 [resize] 重建完成: 1922x1119（耗时 0.78 s）
182052 [main] 渲染 19.9 fps -> 输出 平均 2.30x (46 fps) … 单帧 50.46 ms … 源窗口 19.5 ms (51.4 fps)
182054 [perf] … epoch 49.03 ms … NPU infer 4.32 / CB1wait 43.44
182065 [perf] … epoch 48.09 ms … NPU infer 4.25 / CB1wait 43.04
182068 [pace] p50 0.46 / p90 52.03 ms … worker阻塞 avg 0.67 / max 5.94 … 等锁 0.00 … 等图 0.01
182071 [lowfps] 2×27 3×13 | 平均 2.33x → 46 fps | 源EMA 49.1 | 退避=0 | 真源span均 50.6 ms drop 62
182062 [present-stall] 低帧抑制: 1s 窗渲染 19.4 fps < 20 但源EMA 53.2 fps（frac=1 guard=0）→ 不计 stall
```

2s 窗中位数（`analysis/re9_timeline.txt` 全部 177 窗可复算）：

| 段 | 行 | pairs/s | out | CB1wait | epoch | infer | 单帧 | 源窗口 | drop/2s | p90 | lat |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| A 好 RE9 15:40:42–15:41:14 | 181369–181509 | 55.0 | 117 | 1.1 | 6.4 | 3.7 | 4.3 | 16.7 ms(60fps) | 1 | 16.9 | 5.5 |
| B 掉档–软复位前 | 181511–181690 | 20.2 | 44 | 42.2 | 47.4 | 4.1 | 49.9 | 18.3 | 67 | 50.7 | 50.7 |
| C 软复位+rebuild 后(1922×1119) | 181753–182049 | 19.9 | 45 | 43.3 | 48.2 | 4.2 | 50.0 | 19.5 | 64 | 51.2 | 52.6 |
| D 失焦 46.86s 回前台后 | 182052–182197 | 19.7 | 47 | 43.0 | 48.2 | 4.4 | 49.1 | 20.2 | 60 | 52.7 | 54.3 |

（A 段含 13 窗，其中 181387/181453/181482/181491 有游戏自身 hitches；纯稳态窗 59.5→119fps。C/D
与 B 完全同一形状：变化只有 CB1wait 一项数量级跳变。）

## 2. 假设逐条

**(a) 1922×1119 overlay 比屏幕大 → DWM 慢？ 否。**
* 15:40:39 切到 RE9 时先是 `原目标已关闭→重新选: 采集 1922x1119 / 窗口 1920x1080 → 重建 1920x1080`
  （181305–181359）；好段全程 1920×1080。**第一次 1922×1119 是 181696**，在掉档 34 秒后。
* 改回 1922×1119 后（C 段）和 B 段数字一样（pairs 19.9 vs 20.2；CB1wait 43.3 vs 42.2）。
* 而且 1922×1119 = `DwmGetWindowAttribute(DWMWA_EXTENDED_FRAME_BOUNDS)` 的真实窗框
  （8,0 1922×1119；1920+2 × 1080+39 的不可见边框），像素只多 3.7%；之前 ZZZ 同尺寸跑 117fps。
* 「present 慢」的读数不是 present：`last_present_ms()` 包含 CB1 的 `vkWaitForFences`。
  worker 真正在 `vkQueuePresentKHR` 的阻塞 avg 0.5–0.9 / max 8ms（182068），`presblk 0.00`，
  `等锁 0.00`、`等图 0.01`，p50 present 间隔 0.46ms。**没有 present/DWM 背压**。

**(b) GPU 负载/场景变了？ 是（主因）。**
* 用户 fg 关掉后（15:48，xmx 28188 在跑但不再 present）：Windows `GPU Engine(*)\Utilization Percentage`
  6 次采样 `pid_13004` 的 3D 引擎合计 **93.6 / 96.5 / 97.5 / 99.1 / 99.2 / 99.2 %**，xmx 0.0%
  （一次 8.1% 是 stats 刷新），其他进程 ~2–4%。→ 游戏自己已经 GPU-bound 在 ~50fps 跑。
* 好段：源 16.7ms/60fps、pair 59.5/s、out 119、单帧 4.3ms、CB1wait 0.2–1.1ms。
* 坏段：源 19–20ms/~50fps（是 WGC 真源到达 EMA，含被 drain 的帧），pair 19.8/s，out 46，
  单帧 50ms，其中 **CB1wait 43ms**；`epoch−CB1wait≈5ms` 和 `NPU infer 4.2ms` 与好段基本不变
  → 慢的只是「等自己的 GPU 工作完成」，不是 CPU/NPU。
* 与 (b) 一致的因果：live 用 `XMX_LOWFPS_BACKOFF=1` 切到 1x 直通时**源窗口立刻回到 59.8fps**，
  out 58；一旦回 2x 探测又掉到源 50fps、out 43（见 §4）。1x 的 pair 成本只有 0.14–0.3ms。
  所以是**插帧的 GPU 负载把本来 94–99% 占用的 GPU 推过饱和线**（不是 GPU 时钟/驱动坏）。

**(c) 重建后某状态没清？ 否。**
`rebuild_for_resize` 清 renderer/history/EMA/gov（main.cpp 2254–2308），并且实测：
181692 soft reset → 181750 rebuild 0.78s → 仍是 19.9 对/s / CB1wait 43ms（C 段）；
182041 失焦 → 182048 回前台（暂停 46.86s，已清 cadence/guard/EMA）→ D 段同形；
**15:49:04 新进程**（同 exe/config，新 session）→ 第一窗 20.0 对/s→46fps、CB1wait 42.97
（after-live 182371 等行）。**新进程同样立刻坏 → 不是残留状态**。

**(d) drain 反馈回路？ 间接而非真因；v10.16 已把「源 fps 被自己消费率带偏」修掉。**
`wgc_capture.cpp` 853–871 对每个取到（含 drain 丢弃）的帧都 `UpdateSourceTime`，所以
`源EMA 45–55` 是游戏真源到达率（`源窗口` 16.7–20ms），不是我们的消费速率。
drain 丢 60–65 帧/2s 是「pair 只有 20/s、源 50/s」的结果，不是原因。低帧 cadence 的问题是
它拿 `dt=源间隔` 按每对 2.3 帧算，但没把「自己 pair 实际只跑得动 20/s」反馈回来。
退避本来能捕捉（`out<0.55×期望 / pair_lag / steps_hi` 三个都成立），但它**默认关**。

## 3. 为什么恢复不了（坏固定点）

* 源 50fps ⇒ `acc += dt/8.33ms ≈ 2.4` ⇒ 每对 2–3 帧（平均 2.3x），cap=4。
* 但每对 50ms（CB1wait 43ms + 其它 5ms）⇒ **19.8 对/s**，out = 19.8×2.3 ≈ **45–46fps < 源 50**。
* 低帧抑制 `stall_lowfps_now()` 在 `frac_on=1` 时把所有「绝对渲染 fps<20」「单对呈现」判据关掉
  （LOWFPS_STAB）：日志 **`累计低帧抑制 137 次`**（181550 第一次 → 182204 累计 137），
  present-stall 一次也不复位（除 181691 的 169.7ms 那一次）。
* 压力退避默认关：`pacing.lowfps_backoff = EnvFlag("XMX_LOWFPS_BACKOFF", false)`（main.cpp 原 1791），
  72 条 `[lowfps]` 全部 `退避=0(...累计0)`。
* 唯一能降 GPU 负载的动作（1x 直通）没有触发路径 → **20 对/s、46fps 的稳定坏固定点**。

## 4. Live 复现与对照（15:49–16:01，RE9 用户配合保持前台）

所有 live 都是 `%LOCALAPPDATA%\xmx-framegen` 目录（workspace 路径 WGC 会 0x80070005，已知），
config 临时 fg=1，测完恢复 fg=0；**未 kill RE9**。

| 时间/会话 | 内容 | 结果（2s 窗中位） |
|---|---|---|
| 15:49:04 起（after-live 182286）| 原版 v11.1 重启，无 env | **立刻** 19.7 对/s、46fps、CB1wait 43.38；无退避（原版默认关）|
| 15:49:35 起（182514）| 原版 + `XMX_LOWFPS_BACKOFF=1`（只开退避）| 每窗触发：1x 窗 **55–58fps**（单帧 0.14–0.26ms；源回 59.8）↔ 2.5s 后 level1 2x 探测窗 **43–45fps**；循环，33 窗 33 次触发 |
| 15:54:05（183152）| 候选 v1（默认开退避 + 指数保持）| 首次触发 2.5s → 探测失败 5s → 10s → **20s**（多次）→ 被软复位打断 |
| 15:56–15:59（183498–184467，v2–v4）| 修 boundary 期间的迭代 | 2.5→5→10→20 后软复位 / 或边界窗误判回 2.5（见 §5）|
| 16:00:00 起（184468，**最终 exe 63D4…**）| 最终构建 | 2.5→5→10 后 [present-stall] 510ms 软复位 → 回 2.5（序列重复）；1x 窗 52–59fps、2x 探测 40–47fps |

关键 live 行（after-live）：182371 原版立刻坏；182608 第一次 `压力退避 触发 → level=2`，
182609 `输出 1x (52 fps) … 单帧 0.21ms`；182627 `渲染 57.7 fps → 1x 58fps … 单帧 0.14ms |
源窗口 16.7ms (59.8fps)`；184561 `保持 2.5s 探测失败 0`；184579 `保持 5.0s 探测失败 1`；
184612 `保持 10.0s 探测失败 2`；184650 `[present-stall] 触发 → toggle 软复位 … 清 history/gov/EMA`；
184664 又 `保持 2.5s 探测失败 0`（streak 被清）。

被软复位的直接原因（184646–184651）：`[main] 渲染 42.0 fps … 呈现 510.2/单帧 510.37 ms` →
`[present-stall] 本对呈现 510.2 ms > 150 → 标记复位` → 软复位 500ms → `focus_reset_runtime` 里
`gov.Reset()`（main.cpp 2803 / 1992–1994）→ **backoff_probe_fails / 探测标志被清** → 下一个窗又从
2.5s 起步。每次长 1x 保持后回到 2x 探测，都出现一次 ~500ms 单对；**这是本候选头号残余**。

## 5. 改动（xmx-framegen-re9 副本；`RE9_DEGRADE.diff`）

`src/lowfps_governor.h`（新逻辑都在这个纯逻辑头，`--lowfps-selftest` 可测）：
1. **默认开压力退避**：main.cpp 1828 `EnvFlag("XMX_LOWFPS_BACKOFF", true)`（原 false）。
   v11.1 zero 的 1x 是 0.14–0.3ms/对，旧 StellarBlade「1x 不省时间」的默认关理由不适用。
2. **指数 1x 保持**（新状态 `backoff_probe` / `backoff_probe_fails`、cfg `backoff_escalate=true`,
   `backoff_hold_max_s=20`）：level2(1x)→到期→level1(2x) 探测，探测窗严重掉队 → 下一次 level2
   保持 `2.5×2^n`（2.5→5→10→20s 封顶）；探测窗安然度过（level1→0）清零。env
   `XMX_LOWFPS_BACKOFF_ESCALATE=0`、`XMX_LOWFPS_BACKOFF_MAX_S=20`。
   selftest 新增 **F2**（`PASS (fails=0)`，exit 0；`--cadence-selftest` 也 PASS）。
3. **边界窗修正（必须先有，否则探测永远不成立）**：
   * `expected_out` 用本窗 `avg frames = frames/pairs` 封顶（1x↔2x 切换的边界窗只有 1 对 2x，
     avg≈1.0，但 level1 的 cap=2 → 旧式把 55fps 当「<0.55×120=66」误判 out_short）。
   * 只有 `avg_frames>1.5` 的 `cadence_win` 才使用 severe/mild 判据（否则边界窗里那 1 对 2x 的
     epoch=46.7ms 会被当整窗 `steps_ms`→误判探测失败→直接锁 20s）。没有跑满的窗不下结论。
   * level1 探测边界窗（非 cadence 窗）给 `backoff_until` 续 2.5s，保证下一个完整 2x 窗被评估，
     不会 level1 提前到期→level0→fails 清零→又 2.5s 起步。
4. 触发日志尾部加 `| 保持 %.1fs 探测失败 %d`（main.cpp 3698）；F2 自测在 main.cpp 1406–1438。

**产物**：第一轮 `63D449961CAE5716E66A2375CC33A53089128EBC9CDF9F6BEEDCA25C4A29093D`（1,569,331 B）
已被第二轮 **`5BCD657A9B6C40DFA62672EF7EF82F6E41FBC9B2374452A4B4FC195241C5360C`（1,574,431 B）**
替换；见 §8。以下 §5–§7 描述第一轮，第二轮改动另列 §8。
installed exe 仍 `80B129BABF6BC55C03722E3C9439818FE16E147376F0604E03EE7A52C7254F70`（未动）。
`xmx-framegen-re9\{openvino,weights}` 是指向 installed 的 junction（WGC 需 installed 目录跑）；
测试用的 installed 临时 exe `xmx_framegen_re9fix.exe` 已删；**installed config 已恢复 fg=0**，
xmx 测试进程已停（`xmx 28188` 在 15:49 由我正常关闭）；RE9 13004 未动。

## 6. 效果 / 残余 / 建议

**效果（live，最终候选）**：
* 1x 保持窗：**52–59fps**（源 50–60 跟随），单帧 **0.2–0.3ms**，CB1wait 消失，present p50 16.7ms，
  drain 0–3 帧/2s；对比原版 45–47fps、单帧 50ms、drain 60–65/2s。
* 2x 探测窗 40–47fps（仍旧坏）；live 序列 2.5→5→10s 保持被软复位打断；
  没有软复位的早期构建曾真实走到 20s 并保持多次（§4）。
* 退避默认开仍可用 `XMX_LOWFPS_BACKOFF=0` 一键回原版行为；`ESCALATE=0` 只关指数保持。

**残余（必须让 Lead 知道，未修）**：
1. 长 1x 保持 → 2x 探测首对 ~510ms `[present-stall]` → 软复位 `gov.Reset()` 清掉 streak → 回 2.5s。
   要稳：软复位时**保留** `backoff_probe_fails/backoff_probe`（或把它移出 gov、用独立「GPU 饱和」
   持久抑制），或者查 1x→2x 首对 510ms（`prev_image_` 懒分配？NPU 流水线重启？）——都没做。
2. 这是「**优雅降级到 1x**」而不是「恢复 120fps」。GPU 94–99% 被游戏占满时，纯代码没有
   50→100fps 的余量；真要 100+ 得减游戏画质/降插帧 GPU 成本（present pass 是主要 GPU 成本）。
3. 边界窗逻辑比较绕（3 个 gating）；建议 Lead 评审后 cherry-pick 并与现有 selftest 全跑。
   若只要最小可部署：**仅把 `XMX_LOWFPS_BACKOFF` 默认改 true** 也已有实测价值
   （1x 55–58fps，2.5s 一探测 2s 掉回 43），但抖动大，不建议作为最终形态。

**复现**：
* 离线：`py310\python\python.exe xmx-framegen-re9\analysis\re9_parse.py tmp\re9-degrade-log-snapshot.log`
  （或 `xmx-framegen-re9\analysis\re9_degrade_snapshot.log`）。
* selftest：`xmx-framegen-re9\xmx_framegen.exe --lowfps-selftest`（写 `lowfps_selftest.txt`，应 PASS）、
  `--cadence-selftest`。
* live：把最终 exe 复制到 `%LOCALAPPDATA%\xmx-framegen\` 下任一名字后从该目录启动（workspace 起
  会 WGC 0x80070005）；config fg=1，RE9 前台。`XMX_LOWFPS_BACKOFF=1` 可只验原版退避；
  `XMX_LOWFPS_BACKOFF_ESCALATE=0` 可关指数保持。

## 7. 关键文件

| 文件 | 说明 |
|---|---|
| `RE9_DEGRADE.diff` | src/main.cpp、src/lowfps_governor.h、src/vk_renderer.h、src/vk_renderer.cpp 的 unified diff（第二轮 373 行）|
| `RE9_DEGRADE_evidence.txt` | 已摘录的关键日志行（带绝对行号）|
| `RE9_DEGRADE_v11.3.diff` | **v11.2→v11.3** 的 diff（相对已部署 main；156 行，2 文件 main.cpp + lowfps_governor.h）|
| `RE9_DEGRADE_v11.5.diff` | **v11.4→v11.5** 的 diff（相对已部署 main；152 行，4 文件 main.cpp/lowfps_governor.h/vk_renderer.cpp/vk_renderer.h）|
| `analysis/re9_degrade_snapshot.log` | 15:44 的 182208 行原日志快照（Lead 数据）|
| `analysis/re9_degrade_after_live.log` | 16:01 的 184842 行日志（第一轮 live）|
| `analysis/re9_degrade_after_live2.log` | 16:08 的 185426 行日志（第二轮 live，最终 exe）|
| `analysis/re9_degrade_after_live3.log` | 16:43 的 191280 行日志（**v11.3** live：原生直通 + 短探测）|
| `analysis/re9_degrade_after_live4.log` | 17:05 的 193818 行日志（**v11.5** live：depth1 探测失败 → depth3 自适应 → 2x 恢复 103fps）|
| `analysis/re9_parse.py` / `re9_timeline.txt` | 177 个 2s 窗解析/中位数表 |
| `lowfps_selftest.txt` | 最终构建 selftest 输出（PASS, fails=0，含 F2/F3）|

## 9. v11.3（16:37–16:43）：退避 = 真·原生直出 + 一对短探测

### 9.1 用户反馈确认（v11.2 log，session 190949–191142）
* level2 的「1x 经 overlay 重呈」确实不是免费：191104 `[main] 渲染 52.3 fps -> 输出 1x (52 fps) … 单帧 0.51 ms | 源窗口 19.1 ms (52.3 fps)`；191110 `本窗 1×105 → 52 fps | 源EMA 52.3 | drop 3`；191111 源 59.2→out 54；191125 源 59.9→out 57；`[pace]` p50 16.7–16.85 / p90 19–25ms、>20ms 17/115。**源 56–60 而 out 52–58（掉 5–10%）+ 抖动**。
* 探测窗仍整窗 2s：191094 `渲染 19.9 fps -> 输出 2x (40 fps) … 单帧 46.01 ms`、191096 `CB1wait 43.36`；191132 `54.7 fps -> 1.03x (56 fps) … 单帧 29.90`、191134 `epoch 17.43 / NPU infer 4.17 / CB1wait 12.86 (n=3)`（这次 2x 开始变 30ms，但仍不达标）；随后 191139 用户切走 focus→插帧关闭。
* ⇒ 方向 1：level2 直接 **隐藏 overlay、停 Grab/RenderPair/present，让游戏自己上屏**（= F 关闭的「走原生画面」路径）；方向 2：把 2x 探测从「整窗 2s」缩成「**一对**，pair_wall 一慢就回退」。

### 9.2 v11.3 改动（`RE9_DEGRADE_v11.3.diff`，156 行，2 文件）
`lowfps_governor.h`：
* `BeginProbe(now)`：level2 到期 → level1/probe=true/backoff_until=now+2.5s。
* `ProbeFailNow(now)`：探测对 pair_wall 超阈值 → `probe_fails+1` → **level2、hold=2.5×2^fails（≤20s）**；不再等 2s 窗。
`main.cpp`：
* 主循环（focus 段之后 / present-stall 之前）新增 `nativeBypassActive` 分支：`g_fg_on && gov.backoff_level==2` 时
  `ShowWindow(hwnd, SW_HIDE)`、`release_pending_frames()`、`renderer.ResetHistory()`、`prev_hold_tex=-1`，停 Grab/RenderPair/present；
  `pause_housekeeping` 回收 rel 纹理 + auto_tick，每 0.5s update_stats。**不动 g_fg_on / 不写 config**。
* `NowSeconds() >= gov.backoff_until` → `ShowWindow(SW_SHOWNOACTIVATE)`、`focus_reset_runtime(tn, keep=true)`、`gov.BeginProbe(tn)`、
  stall grace 重置 → 继续正常采集。外部 Reset/focus/toggle 把 level2 清掉时自动恢复 overlay 并清 flag。
* RenderPair 之后：`gov.backoff_level==1 && gov.backoff_probe && frames>=2 && pair_wall_ms > re9ShortProbeMs`
  （默认 25ms，env `XMX_RE9_SHORT_PROBE_MS`）→ `ProbeFailNow` → 打 `[re9-degrade] 2x 短探测失败: pair .. ms > 25 → level=2，hold ..s，探测失败=N`，下一循环进原生直通。
  整窗 `ObserveWindow` 判据仍在（探测若持续到 2s 窗仍会兜底）。
* selftest 新增 **F4**（BeginProbe/ProbeFailNow 一对失败 → 5→10→20s 封顶）通过；`--lowfps-selftest` PASS (fails=0)，`--cadence-selftest` PASS。
* **v11.3 exe**：1,577,299 B，sha256 `5582DBA77B0D8E88AF69ED76DF9E8D26A3CCF284DF174A5286B6DA3E8A32064C`；
  `xmx-framegen-re9\RE9_DEGRADE_v11.3.diff`（相对已同步的 v11.2 main）。

### 9.3 v11.3 live（16:41:23–16:42:55；after_live3 191143–191280，2 分钟）
* 191143 启动（installed 临时 exe，fg=1）→ 191245 第一次 level2 触发 → **191246 进入原生直通**（`归还 pending 0，在途 rel=3，hold 剩 2.5s`）
  → 191248 原生直通结束 → 191250 `2x 短探测失败: pair 45.9 ms > 25 → level=2，hold 5.0s，探测失败=1`
  → 191253/191256 `55.0ms → hold 10.0s f2` → 191259/191262 `47.0ms → hold 20.0s f3`
  → 之后每 20s：191265/191267 `40.3ms f4` → 191270/191273 `47.6ms f5` → 191276/191279 `38.7ms f6`。
  （`[srcgap] wall` 16:42:02.342 → 16:42:22.391 → 16:42:42.452，间隔 19.84–19.85s；`srcgap dt=19837..19850ms` 正是 20s 原生期。）
* 统计（191142..191280 138 行）：**进入原生直通 7 次 / 短探测 6 次 / 短探测失败 pair 45.9,55.0,47.0,40.3,47.6,38.7ms**；
  **软复位 0、present-stall 本对 0、NPU infer >50ms 0、`输出 1x (` 窗 0、`输出 2x (` 窗 0** —— 不再有 1x overlay 重呈的 2s 窗与 2x 探测的 2s 窗。
  每次探测只有 ~1 对 2x（~40–55ms 一次，20s 一次），其余全部原生直出（不抓不渲不 present）。
* 结论：GPU-bound 时稳态 = 原生直出（~60fps、无 xmx 负担） + 每 20s 一次 40–55ms 的单对探测；对比 v11.2 的 1x overlay 52–58fps 抖动 + 每 20s 2s 掉档，已消除"掉到 1x 很卡 + 探测整窗掉帧"。
* 残余：① 单对 2x 探测仍有 ~40–55ms（1 帧级）卡顿每 20s 一次；若 0 容忍可再加「源 fps 稳定 60 才探」但 v11.2 log 源 EMA 56–60 不足以区分；② 原生直出期间没有 xmx 日志/帧率采样（只有每次 probe 后 source EMA），失去画质/延迟遥测；③ selftest 不模拟 WGC；④ 只有 `level2`（backoff）走原生直通，guard(<12fps)/frac 等其它 1x 仍走 overlay 路径。
* 测完状态：xmx 已停、installed config **fg=0**、installed exe 仍 v11.2 `5BCD657A…360C`（未动）、临时 installed exe 已删、RE9 13004 未动。**未同步到 main，等 Lead 决定。**

## 10. v11.5（16:53–17:05）：GPU 99% 下找回 2x = **NPU 异步流水线 depth 1→3（自适应）**

### 10.1 v11.4 现场（xmx 7348，session 191340–191620）
* 用户「RE9 插帧还是会失效」：level2 原生直通后再也不回 2x；`短探测失败` 5 次（pair 31.3 / 43.9 / 44.5 / …ms，均 >25），`进入原生直通` 6 次，停在 20s hold 探测失败=4；源 55.6fps，GPU 99%。v11.4 仅让 focus 回来也保留退避（main 22 行 diff）。
* `[perf] epoch 45–49ms = CB1wait 30–44 + NPU infer 4 + …`，**`npuin` 的 GPU 时间只有 0.1–0.2ms** → 我们的 GPU 工作量很小，慢在**等 CB1 fence（我们的 CB1 在 GPU 队列里排在游戏帧后面）**。

### 10.2 两个实验（v11.4 + 实验 build `6E10D2…`，17:00–17:01 live）
**A. VK_KHR_global_priority HIGH —— 无效（不默认开）。**
* vulkaninfo：`VK_KHR_global_priority rev1`、`VK_EXT_global_priority rev2`、`globalPriorityQuery=true`；`[vk-prio] has_gp=1 family0 priorityCount=4 high=1; presentFamily=1 high=1`；`[vk-prio] global priority HIGH（main=HIGH present=HIGH）` 确认生效。
* live：2x 窗仍 **22.2 对/s → 48fps**、单帧 49.5ms、**CB1wait 40.44ms**；短探测 29.9 / 43.3ms 仍失败。→ 和 medium 没差。最终 v11.5 默认 **medium**，HIGH 只留在 env `XMX_VK_PRIORITY=high`（纯 A/B）。

**B. XMX_NPU_DEPTH=3 —— 有效。**（用 v11.4 原 exe 直接 env，无需改代码）
* `XMX_NPU_DEPTH=3 XMX_LOWFPS_BACKOFF=0` live：**对/s 42.5–44.8 → out 99–100fps**（源 48–56，2.25–2.35x）、单帧 9–15ms；**CB1wait 1.18–3.45ms**（`提交→wait age 45.7ms, depth=3` — 等的是 3 对前提交的 CB1，早跑完了）；epoch 10.9–12.3ms：`10.92 = CB1wait 1.78 + copy .14 + start .07 + inferwait 3.99 + outcopy .12 + 其它 4.82`；NPU infer 3.9–4.1ms 不变。
* depth2：out 74–93、CB1wait 9.1–10.1ms、epoch 17–18ms（不如 depth3）。
* depth3 + backoff 默认开（env 从启动设 depth=3）：只被 `win drain drop`（drop 14/101=14%>12%）/`pair acquire` 轻级钉在 level1 frames=2 → **out 87–90fps**（仍是 2x），不触发 level2/native；CB1wait 2.7–3.5ms。
* **结论：CB1wait 40ms 不是优先级问题，是 depth=1「Start 后立刻等自己刚提交的 CB1」；让 2 对在途（depth3）把排队时间藏进流水线，2x 就回来了。不需要先砍 GPU 工作量。**

### 10.3 v11.5 自适应（最终候选 `28CDFA00…22DB5`）
* 默认 zero 仍 depth1 低延迟；**`2x 短探测失败(depth1)` → `Renderer::set_npu_async_depth(3)`** + 放宽 depth3 下的轻级误报（`gov.cfg.bo_win_drop_frac=2.0`、`bo_pair_acq_ms=1e9`、`bo_win_mild_lag=1e9`：depth3 下 drop~14%、pair均~23ms 是流水线正常代价）→ 下一次 hold 到期用 depth3 再探测。
* 短探测的 pair_wall 判据**只在 depth1 生效**（depth3 刚起步的 acquire 等待不误杀）；探测窗里的「轻级」不算失败（`ObserveWindow`: `!severe && level1 && probe → return 0`）→ 好窗不会被又钉回 level1。
* 新增 `Renderer::npu_async_depth()` / `set_npu_async_depth(int)`；不改 config/env。selftest F2/F3/F4 PASS（`--lowfps-selftest` PASS fails=0）、`--cadence-selftest` PASS。
* **live（17:03:52–17:05:0x，after_live4 193552–193818，RE9 前台，默认 env 无 XMX_*）**：
  `193648 win out<期望 → level=2` → `193649 进入原生直通` → `193651 结束` → **`193654 短探测失败(depth1): pair 25.5ms > 25 → hold 5.0s 探测失败=1`** → **`193655 depth 1→3 再试`** → `193656 进原生（5s hold）` → `193658 结束` → **depth3 探测成功**：`193661 [main] 渲染 45.5 fps → 输出 2x (91 fps)`、`193663 CB1wait 3.01ms / epoch 8.73ms`，随后 `退避=0` normal cadence：`193686 本窗 2×72 3×20 → 平均 2.22x → 101 fps 源EMA 54.6`、`193688 43.0fps → 2.47x 106fps` …
  **17 个渲染窗 out 中位 103fps（min 96 / max 106）**，**CB1wait 中位 1.40ms（min 0.37 / max 3.01）**，单帧 5–18ms；`进入原生直通` 仅 2 次（都在 depth 切换前）、`depth 1→3` 1 次、`短探测失败` 1 次，之后**无触发、无 native、无软复位**（整段 `压力退避 触发` 仅 1 次=初次掉档）。
* **最终 exe**：1,579,611 B，sha256 **`28CDFA008BEF174D559FE0966452DADA67DD0A7D37199A377BF409AB6BB22DB5`**；相对已部署 v11.4 的 diff：**`RE9_DEGRADE_v11.5.diff`，152 行 / 4 文件**（main.cpp 30、lowfps_governor.h 13、vk_renderer.cpp 96、vk_renderer.h 13）。

### 10.4 残余 / 注意
* 自适应后 **depth3 不回落 depth1**（场景变轻仍 depth3，延迟比 zero 多约 2 个源帧）；后续可按 source≈60 且 CB1wait<2ms 回落（未做）。
* depth3 下 WGC drop 仍 ~14%/窗（池多持有 2 帧）→ 已把对应轻级阈值放宽；极端场景 drop 更大可能触发其它判据。
* 也可以更简单地在出问题后手动 `XMX_NPU_DEPTH=3`（实测 out 99–100）；但默认常开会让轻载延迟变高，所以本候选是自适应。
* HIGH 优先级代码保留在 vk_renderer.cpp（默认 medium，仅 `XMX_VK_PRIORITY=high` 才开，纯 A/B）；若不要可删（diff 的 vk_renderer.cpp 96 行主要是它）。
* 测完：xmx 停、installed config **fg=0**、installed/main exe 仍 v11.4 `ED5AD81B…16EF` 未动、installed 临时 exe 已删、RE9 13004 未动。**未同步 main，等 Lead 决定。**

## 8. 第二轮（16:04–16:08）：残余已修

### 8.1 510ms 真因 = **NPU 闲置 5–10s 后首推 497ms**（不是 CB1wait，也不是 prev_image_）

第一轮最终 live 的慢对（184645，软复位之前，正好是 10s 1x 保持后的首对 2x 探测）：
```
184645 [perf] npuin 0.00 | prevcopy 0.00 | epoch 510.22 ms | 合计 510.22 ms | NPU infer 497.29 (max 497.29) / CB1wait 12.34 / presblk 0.00 (n=1, defer=0)
```
`CB1wait` 只有 12.34ms（正常）；**`NPU infer 497.29ms`** 是那个 510ms；`[vk] prev_image_[8] 懒分配`
（184653）出现在软复位**之后**（EnsurePrevImage 只是 RecordPrevCopy 的后果），不是原因。
after-live 全部 >50ms 的 NPU infer：183801 / 184030 / 184645 / 184746，全是「长 1x 保持 +
首对 2x 探测」；2.5s / 5s 保持后的探测是 4.2–4.6ms 正常 → **idle 阈值在 5–10s 之间**，
OpenVINO NPU 首推冷启动 ~0.5s。

### 8.2 改动（本轮 4 个文件）
* `vk_renderer.h/.cpp` 新 public `bool Renderer::NpuKeepAlive()`：只在 `ifnet_rife_npu_` 时，用
  flow_nw×flow_nh 的全 0 输入同步跑一次 `FlowInfer`（RifeGpu::Infer）。`main.cpp` 在
  `renderOk && frames==1 && gov.backoff_level==2 && renderer.ifnet_rife_npu()` 时每 **1.5s** 调一次。
  实测 `[re9-degrade] NPU keep-alive #1..#3 ok 4.01 / 5.05 / 4.99 ms`（只在首次 3 次/慢/失败时打日志）。
* `lowfps_governor.h` 新 `bool ResetSoftKeepBackoff(double now)`：present-stall 软复位专用 Reset——
  清 cadence/guard/frac；**level2 保留 level2 + 剩余 backoff_until**；若是 level1 的 2x 探测
  （`backoff_probe`）→ **把这次软复位记作一次探测失败**：`probe_fails+1` → hold=2.5×2^fails
  （封顶 20s）→ level2。`main.cpp` 的 `focus_reset_runtime(tNow, keep_gpu_backoff=false)` 加参数，
  **两处 present-stall 软复位调用点**（触发 2824 行附近、冷却结束 2843 行附近）传 true；
  普通失焦/回前台/重建仍 `gov.Reset()`。成功后日志
  `[lowfps] 软复位保留 GPU 饱和退避: level=.. 探测失败=.. 剩余=..s`。selftest 新增 **F3**（PASS）。
* `--lowfps-selftest`：**PASS (fails=0)**，含 F2/F3；`--cadence-selftest`：PASS（exit 0）。
* **最终 exe**：`xmx-framegen-re9\xmx_framegen.exe`，**1,574,431 B**，sha256
  `5BCD657A9B6C40DFA62672EF7EF82F6E41FBC9B2374452A4B4FC195241C5360C`；diff 373 行（4 文件）。

### 8.3 第二轮 live 结果（16:06:00–16:08:01；after_live2 184843–185426）
* 启动 184843（fg=1，installed 临时 `xmx_framegen_re9fix.exe`，hash 5BCD…）→ 首窗 2.5s 退避，
  触发序列：**184937 2.5s/f0 → 184957 5.0s/f1 → 184991 10.0s/f2 → 185036 20.0s/f3 →
  185118 20.0s/f4 → 185201 20.0s/f5 → 185283 20.0s/f6 → 185363 20.0s/f7**（共 8 次；之后 20s 保持循环）。
* **软复位 0 次**（`触发 → toggle` 0 行）、**`[present-stall] 本对呈现 ...` 0 行**；
  **>50ms 的 NPU infer 行 = 0**（第一轮在 10s/20s 保持后每次都有 497ms）。keepalive 后 20s 保持后的
  首对 2x 推理也仅 4.3–4.6ms（CB1wait 43ms 依旧 → 2x 探测窗仍掉帧，但**不再触发看门狗**）。
* **1x 窗 52 个：out 中位 55fps（min 50 / max 59）**，单帧 0.13–1.2ms，源 EMA 46–60 跟随，
  drain 0–1/2s，present p50 16.7–16.8ms，worker阻塞 0.08ms。
* **2x 探测窗 6 个：40 / 44 / 39 / 40 / 40 / 53 fps**（仅 2s/次，20s 一次）；例 185…：
  `[perf] ... NPU infer 4.33 / CB1wait 43.40`，`[lowfps] 本窗 2×54 → 2.00x 53fps ... 保持 20.0s 探测失败 7`。
* 稳态 = **20s 1x(~55fps) ↔ 2s 2x 探测(~40fps)** 的锯齿（加权 ~53fps；原版 46fps 恒定），
  **不再被软复位打断**；实测观察 2 分钟、8 次触发。软复位保留 streak 的路径本轮 live 未触发
  （0 软复位），由 F3 selftest 覆盖。
* 测完：xmx 已停、installed config **fg=0**、installed exe 未动（`80B129BA…4F70`）、
  installed 临时 exe 已删、RE9 13004 未动；after_live2 日志存 `analysis/re9_degrade_after_live2.log`。

### 8.4 仍存在
* 2x 探测窗仍 39–53fps（GPU 饱和下的必然，见 §6.2）→ 每 20s 有 2s 的掉档；若要探测也顺滑必须
  降 GPU 负载（不是本 bug）。稳态 1x ~55fps 显著好于原版 46fps，且不再出现 500ms 单对卡顿/软复位。
* 两个新 env：`XMX_LOWFPS_BACKOFF=0` 回原版（全关）；`XMX_LOWFPS_BACKOFF_ESCALATE=0` 关指数保持。
