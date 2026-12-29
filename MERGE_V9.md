# MERGE_V9 — opt7 NPU 异步 + opt8 t-mode3 + opt6 alpha255 overlay env

> task-40 / **merge-v9** · 2026-12-17 20:07–20:30
> 基线：`xmx-framegen-opt7/`（= 主项目 v8 `A279F3D9…` + NPU async/staging；exe `284CF72F…805B`）
> 产出：**`xmx-framegen-v9/`**（exe 见下）；数据/脚本：**`tmp/merge-v9/`**；diff：`tmp/merge-v9/v9_vs_opt7.diff`
> **最终 exe：`xmx-framegen-v9/xmx_framegen.exe`，1,412,414 B，SHA256 `FF6F56B7B26C1AA3192B710E8E501C14FAAF91C1F4F3AD0544D3ACD480B998B1`**
> （`%LOCALAPPDATA%\xmx-framegen\xmx_v9.exe` = 同一 hash；测完 config 已逐字节恢复 `29CEAC8B…A596`，lock 已释放）

---

## 0. 一屏结论

1. **合并完成**：opt7（NPU async/staging/延迟 present）+ opt8 t-mode（默认 `XMX_T_MODE=3`，t=1−D/T̄）+ opt6 overlay env（默认 **alpha=255**，`XMX_OVERLAY_ALPHA` / `NOREDIR` / `DWM` 可调）。
   构建成功（minGW），5 轮 24 条 installed-dir WGC 实测（16 s/条，稳态 2 s 窗中位；另有 1 条 12 s 冒烟），其中 A3 前景失效作废并重跑；**其余 23 条全部 `fg_bad=0`、`[main] 输入穿透自检 命中窗口=0x1f0e36`（re9）**。
2. **默认值**：`present` 仍 **FIFO**（config 开关可改 immediate，代码默认不变）；`XMX_OVERLAY_ALPHA` 默认 **255**；`XMX_T_MODE` 默认 **3**；
   `XMX_NPU_DEFER_PRESENT` 改为**按 present 模式自动**：**FIFO → 1（同 opt7），非 FIFO（immediate/mailbox）→ 0**（实测 immediate 下 defer=0/1 fps 相同，defer=1 只白加 1 对 ≈17 ms 显示延迟）。
3. **发现并修了 opt8 t-mode 一个代数 bug（重要）**：opt8 原文 `FrameTimeStep=1−D/T` 且 `SynthTBase=1−2D/T`，`RecordPresentCommands` 的
   `t0 = t_base + t_step = 2−3D/T`（40–50 fps 源时 0.9–1.25 → clamp 0.95），**不是** VIEW_MOTION 声称的 `t=1−D/T`。
   v9 改为 2x 时 `SynthTBase=0` → `t0=t_step=1−D/T`；并让 `[pace] t` 打印实际生效的 `t_step avg` 与 `T̄ avg` 以便核对
   （r5：`T̄ avg 17.3 → t_step 0.519`，`1−8.333/17.3=0.518` ✓；`XMX_T_MODE=0` 对照为 `D/T=0.488`）。
4. **本轮场景比 opt7/opt6 当时轻**：源帧 EMA 在测试中从 60 掉到 46–51 又回到 57–60（r5 全为 57–60）；`[loop2]` 显示每 2 s 有
   **~1.1–1.4 s 在 `sleep1` 等帧**（主循环 55–65% 空闲）→ **fps = 源帧率顶住**。因此 opt6 重载场景的「alpha255+immediate 42→52」在本轮
   没有干净的复现条件（r5 默认 FIFO 本身已 57.5–57.8 fps）。可确定的是 **present 阻塞 7.1→0.9 ms、[lat] 下降**、**alpha254 的交付比 5/5 轮更低**。
5. **r5（最终 exe，全部有效）**：默认 FIFO = 57.5–57.8 fps / srcEMA 57.1–59.7；immediate = 57.3–57.7 / 59.4–59.8；
   immediate+alpha254 = 54.9 / 58.5；immediate+defer=1 = 58.0 / 60.0；TMODE0 对照 58.0 / 60.0。
   与 v8 基线（41.8 fps / srcEMA 41–44 / epoch 7.9 / lat 94–119）相比：**绝对 fps 不可直接比（场景不同）**；同轮相对与机制证据见 §3。
6. **建议默认配置**：保持代码默认（FIFO，alpha255，t_mode3，defer auto）；要压 present 阻塞/低延迟时把 `config.ini` 改
   **`present=immediate`**（alpha255 已默认，不必设 env）→ defer 自动 0、无撕裂以外副作用；怕撕裂就留 `present=fifo`（defer 自动 1）。
7. **风险**：重载场景 v9 未直接测到（本轮源 46–60）；t_mode3 只对 2x 生效（3x/4x 仍旧 D/dt）；t-mode 的「丝滑」是代理仿真结论，
   没有视觉/GT 验证（且 opt8 运行时实际喂给 shader 的 t 并不是它模拟的 t，v9 已修正但需用户转视角目视确认）；immediate 有撕裂可能。

---

## 1. 最终 exe / 构建

| build | 变更 | SHA256 | 用途 |
|---|---|---|---|
| opt7 底 | — | `284CF72F3BE8…805B` (1,410,521 B) | 合并起点 |
| v9 build-1 | opt7 + t-mode3（opt8 原式）+ alpha255 | `261014FD44…32C6` | r1/r2（9 条） |
| v9 build-2 | + defer 按 present 模式自动（FIFO=1 / 非 FIFO=0） | `89D56FEA6E…F543` | r3/r4（8 条；A3 作废） |
| v9 build-3 | + 修正 t-mode3 代数（`SynthTBase=0`） | `B93A613304…F91A5` | 未单独测（随即加日志字段重建） |
| **v9 final** | + `[pace] t` 增加 `T̄ avg` 实测字段（只读日志） | **`FF6F56B7B2…98B1`** (1,412,414 B) | r5（7 条）+ 交付 |

- 构建：`powershell -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-v9\build-mingw.ps1`（PS5.1；失败时的 stderr 只是 OpenVINO 的 `#pragma message`）。
- 相对 opt7 源码 diff：`src/main.cpp` +71/−13、`src/vk_renderer.cpp` +37/−6、`src/vk_renderer.h` +4（完整 diff：`tmp/merge-v9/v9_vs_opt7.diff`）。
- 另外拷入 `VIEW_MOTION.md`（opt8 报告）、`OPT_PRESENT.md`（opt6 报告）到 v9 根目录；`OPT_NPU_ASYNC.md` 沿用 opt7 的。
- 未改 shader / capture / ifnet_npu / build 脚本 / weights / openvino。

---

## 2. 合并内容与冲突解决（全部手工移植，未 auto-patch）

opt7 已把 v8 的同步 `RenderPair` 拆成 `StartNpuPair` / `FinishOneNpuPair`（t_step/t_base 在 Start 时快照进 `NpuPendingPair`），
所以 opt8 的 diff 不能直接打。逐点对应如下：

### 2.1 opt8 t-mode → main.cpp / vk_renderer.{h,cpp}

| opt8 位置 | v9 落点 | 说明 |
|---|---|---|
| `PacingOpts.t_mode`、env `XMX_T_MODE`（默认 0） | 同 + **默认 3**；`XMX_T_MODE=0` 回旧公式 | `[pacing] t_real=%d t_mode=%d …` |
| `ema_pair_ms / last_pair_wall`（RenderPair 调用间隔 EMA 0.8/0.2，4–200 ms） | 同；另在 `rebuild_for_resize` 复位 | 只影响 mode3 的 T̄ |
| `timing_ms = (t_mode==3 && ema_pair_ms>1) ? ema_pair_ms : src_ms_used` → `set_timing` | 同 | 同时 `[pace] t` 的 `t_step avg` 改记**实际生效 t0**（mode3 = 1−D/T），新增 `T̄ avg`、`t_mode`、`T_ema` |
| `renderer.set_t_mode(pacing.t_mode)` | 同（pacing 解析后） | |
| `FrameTimeStep`：mode1/3 `1−D/src`（仅 2x）、mode2 `1/frames` | 同 | 3x/4x 仍走旧 `D/src` |
| `SynthTBase`：`1−frames·D/src` | **修正为 2x 时 0**（见 §0.3/§2.4） | 否则 t0=2−3D/T clamp 0.95 |
| 4 处 t 使用：NPU async 的 `t0_synth`/`StartNpuPair t_base`；sync 路径 `t0_synth`；`RecordPresentCommands(…, synth_t_base_, …)` | 全部换成 `SynthTBase(frames)`；async 把 `t_base=SynthTBase(frames)` 快照进 `P.t_base`，Finish 里用快照重录 | `t_step` 也在 Start 快照，保持 t 序列一致 |
| `XMX_SPAN_GUARD*` / `XMX_VIEW_TRACE` / `ViewFlowStats` / `ViewAccumFlow` / `[view]` 日志 / `cur_t_step` | **不移植**（默认关的可选诊断；省得碰 opt7 的 async 热路径） | span_guard 在 opt8 实测 −28% fps，本就不建议默认 |
| `[pacing]` 日志 | 加 `t_mode=%d`；`[pace] t` 加 `t_mode/T_ema/T̄ avg` | 用于核对 mode3 生效 |

### 2.2 opt6 overlay env → main.cpp

- 新增 `EnvIntDef`；`CreateOverlay`：
  - `XMX_OVERLAY_ALPHA`（**默认 255**；1..255 clamp；`254`=旧 v8 行为）→ `SetLayeredWindowAttributes`；
  - `XMX_OVERLAY_NOREDIR=1` → 追加 `WS_EX_NOREDIRECTIONBITMAP`；
  - `XMX_OVERLAY_DWM=bitmask`（1/2/4 → `DwmSetWindowAttribute` 3/12/13，同 opt6）；
  - 新增一行 `[overlay] 窗口样式: layered=%d alpha=%d noredir=%lu dwm_mask=%d`（每次启动一行，便于核对）。
- 保留 `WS_EX_LAYERED|WS_EX_TRANSPARENT|WS_EX_NOACTIVATE|WS_EX_TOOLWINDOW|WS_EX_TOPMOST`、WDA、`WM_NCHITTEST→HTTRANSPARENT`（自检不变）。
- **未移植** opt6/opt4 的 `[perf2]` GPU timestamp 打点（与 opt7 async 重构冲突，且对吞吐/延迟不是必需）。
- 更新旧注释「alpha 254 否则采不到新帧」：WGC CreateForWindow 下不成立（OPT_PRESENT §0.2），默认改 255。

### 2.3 `XMX_NPU_DEFER_PRESENT` 默认：按 present 模式

```cpp
// v9: npu_defer_present_ 默认 = (present_mode_ == 0 /*FIFO*/)
npu_defer_present_ = npu_async_infer_ && env_flag("XMX_NPU_DEFER_PRESENT", present_mode_ == 0);
```
- **immediate+alpha255**：r1/r2 显式对照（defer=1：58.7/59.0 fps；defer=0：59.1/58.5）无 fps 收益；defer=1 只是把 `presblk` 移出 `[perf] 合成`
  且**真实显示延迟 +1 对（~17 ms）**（`[lat]` 口径不含这段）。→ 非 FIFO 默认 **0**。
- **FIFO**：不设 env 时仍 defer=1（opt7 原行为）。r2 `A2_FIFO`(defer1) vs `A2_FIFO_NODEFER`(defer0)：fps 59.0 vs 59.0，
  但 epoch **1.24 vs 4.03 ms**、`[lat]` **54.0/68.7 vs 56.7/84.7** → defer 在 FIFO 下仍值（r5 场景阻塞变小 0.8–2.4 ms 时差距收窄）。
- env `XMX_NPU_DEFER_PRESENT=0/1` 仍可任意覆盖（r5 `D5_IMM_DEFER1` 验证 override 生效）。

### 2.4 opt8 t-mode 的 bug 与修正（详细）

opt8 代码：`FrameTimeStep(2x)=clamp(1−D/T)`（T=本对 dt 或 T̄），`SynthTBase(2x)=1−2·D/T`。
而 `RecordPresentCommands` 里 `p.t = clamp(t_base + (i+1)*t_step)` → 2x 的合成帧 t0 = `2 − 3·D/T`：
- T=16.7 ms（60→120 稳态）→ 0.50（和旧公式一致，所以 60 fps 场景看不出问题）；
- T=24.7（40 fps 源）→ 0.99 → clamp **0.95**；T=33.3 → 1.25 → **0.95**；T=50 → 1.5 → **0.95**。
  ⇒ 合成帧几乎贴着当前帧，而不是文档/仿真里的 t=1−D/T̄（0.66–0.69）。opt8 的 `[view-trace] t=` 来自 `cur_t_step()` = `FrameTimeStep()`，
  所以它记录的「t 实测 0.672」**不是**实际传给 shader 的 `pc.t`，仿真验证的也是 `FrameTimeStep` 值。
- v9 修正：2x 的 mode1/3 → `SynthTBase=0`，于是 `t0 = t_step = 1−D/T`（= 等速公式）。3x/4x 不变。
- 验证（r5 新增 `T̄ avg` 字段）：`t_step avg` 与 `1−8.333/T̄ avg` 逐轮吻合（A5 0.519 vs 0.518；B5 0.516 vs 0.518；B5b 0.524 vs 0.526；
  C5 0.540 vs 0.542；D5 0.515 vs 0.516）；`XMX_T_MODE=0` 对照 `t_step avg 0.488 ≈ D/17.4=0.479`（逐对平均与平均之比略差）。✓
- 这条是**行为变更**：v9 的首个合成帧比 opt8 实际运行时更靠中间（t≈0.5–0.67 而不是 0.95），与 VIEW_MOTION 的等速目标一致；但**无视觉 A/B**，见 §5。

### 2.5 默认/环境变量总表（v9）

| 键 | 默认 | 说明 |
|---|---|---|
| `present` (config) | `fifo` | 未改；建议重载场景用 `immediate` |
| `XMX_OVERLAY_ALPHA` | **255**（v8/opt6 是 254） | 254 回退旧行为；1..255 |
| `XMX_OVERLAY_NOREDIR` | 0 | 1=加 WS_EX_NOREDIRECTIONBITMAP |
| `XMX_OVERLAY_DWM` | 0 | bitmask 1/2/4 |
| `XMX_T_MODE` | **3** | 0=旧 D/dt；1=1−D/dt；2=1/frames；3=1−D/T̄（2x） |
| `XMX_T_REAL` / `XMX_FPS_GUARD*` | 1 / on（opt7 原样） | 未改 |
| `XMX_NPU_ASYNC_INFER` | 1（on） | 0=旧同步 Infer（v8 行为） |
| `XMX_NPU_DEFER_PRESENT` | **auto：FIFO=1，非 FIFO=0** | 0/1 强制覆盖 |
| `XMX_NPU_VERIFY_LEGACY` / `XMX_NPU_DUMP_DIR` | off / — | opt7 原样 |
| `XMX_NPU_EARLY` | off（opt7 原样） | |

---

## 3. 实测

### 3.1 方法 / 有效性

- **installed 目录 + WGC 零拷贝**：`%LOCALAPPDATA%\xmx-framegen\xmx_v9.exe`；workspace 起 exe 是 `0x80070005`，没试。
- config 基线逐字节备份 `tmp/merge-v9/config.orig.ini`（192 B，SHA256 `29CEAC8B775882A40CB6C812517D99E19668BC23E96695250C6289469859A596`；fg=0,mult=2,lag=2,present=fifo,capture=wgc,window=RESIDENT EVIL）。
  每条 run `fg=1` + 用例改动；**每条后逐字节恢复并校验**；收尾再次核对 config hash == 基线（`29CEAC8B…`）。
- 串行：`tmp/gpu-bench.lock`（`run_suite.ps1` mkdir+owner.txt）；起前/每例前确认无 `xmx*` 进程；**未 kill re9 24700**；结束后 lock 不存在。
- **前景**：每条先 `ShowWindow(DSH, SW_MINIMIZE)` + `SetWindowPos(re9, HWND_TOPMOST)` + `SetForegroundWindow(re9)`；观察期每 200 ms 轮询
  `GetForegroundWindow()==re9`；日志 `[main] 输入穿透自检 … 命中窗口=00000000001f0e36`。
  有效性：`meta.fg_bad==0 && hit_window_is_re9`。**`runs_r3/A3_FIFO` 因 `fg_bad=3`、命中窗口=0x10252（不是 re9）作废**（仅此 1 条），已重跑为 r5。
- 每条 16 s（`runs_smoke` 12 s 仅冒烟）；指标 = 稳态 2 s 窗中位（去首窗）；`fps` = `[main] 渲染 fps`（对/s），输出 fps = 2×。
  24 条（+1 冒烟）记录见 `tmp/merge-v9/runs_*/<case>/{log.txt,meta.json}`，汇总 `summary_r{1..5}.json` / `summary_v9.json`。
- 日志字段说明：`epoch`=`[npu-async] epoch`（=`[perf] 合成`，不含并行 presblk）；`CB1wait`=`[npu-async] CB1wait`（=`[ifnet-npu] CB1 wait avg`）；
  `presblk`=`[npu-async] 并行 presblk`（defer=0 时为 0，阻塞已计入 epoch）；Grab=`[loop] 采集 ms/iter`；`[lat]`=源帧→RenderPair 返回；
  **v9 没有 `[queue]` 日志标签** → 用 `[npu-async]`（CB1wait/其他）、`[fence]`（均 0）、`[loop2]`（render/grab/sleep1/rel/other）看队列/流水线；
  `[quality]` 全部为 `A1 ringclamp=1 A2 mask_reweight=1 A3 static_exit=1 A5 mask_sharp=0.00（默认）`（未改画质，全部 run 相同）。
- 场景：20:09 截图 `tmp/merge-v9/shot_after_smoke.png` = 游戏内实验室（非暂停菜单）；全程未操作游戏。**源帧 EMA 在 46–60 间波动**
  （r1 57.1–59.9；r2 58.9–60.0；r3 47.4–56.2；r4 48.6–59.9；r5 57.1–60.0），变化是游戏活动/画面负载，不是 config 引起（同一配置连续 run 也会漂移）。

### 3.2 r5（**最终 exe FF6F56B7**，7 条全部有效；16 s/条，稳态中位）

| case | 配置 | fps | 输出fps | srcEMA | 新帧/2s | drain/2s | epoch | CB1wait | presblk | Grab | [lat] avg/max | t_step avg | T̄ avg | T_ema |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| **A5_FIFO** | 默认：alpha255+FIFO，defer=1 | 57.5 | 115 | 57.1 | 116 | 0 | 3.20 | 0.00 | 0.79 | 0.02 | 53.9 / 71.3 | 0.519 | 17.3 | 17.9 |
| **A5b_FIFO** | 同上（重复） | 57.8 | 116 | 59.7 | 116 | 0 | 2.87 | 0.00 | 2.38 | 0.02 | 53.0 / 75.8 | 0.517 | 17.3 | 16.9 |
| **B5_IMM** | alpha255+immediate，defer=0（自动） | 57.7 | 115 | 59.8 | 116 | 2 | 4.19 | 0.00 | 0.00 | 0.19 | 53.8 / 99.9 | 0.516 | 17.3 | 17.0 |
| **B5b_IMM** | 同上（重复） | 57.3 | 115 | 59.4 | 115 | 1 | 3.97 | 0.00 | 0.00 | 0.20 | 54.9 / 82.8 | 0.524 | 17.6 | 17.4 |
| **C5_IMM_A254** | immediate+`XMX_OVERLAY_ALPHA=254`，defer=0 | 54.9 | 110 | 58.5 | 110 | 0 | 4.17 | 0.00 | 0.00 | 0.07 | 56.8 / 85.5 | 0.540 | 18.2 | 17.9 |
| **D5_IMM_DEFER1** | immediate+alpha255+`XMX_NPU_DEFER_PRESENT=1` | 58.0 | 116 | 60.0 | 116 | 2 | 3.30 | 0.00 | 0.75 | 0.03 | 52.2 / 83.1 | 0.515 | 17.2 | 16.5 |
| **T0_FIFO_TMODE0** | FIFO+`XMX_T_MODE=0`（旧 t 对照） | 58.0 | 116 | 60.0 | 117 | 0 | 3.08 | 0.00 | 1.05 | 0.01 | 53.1 / 67.9 | 0.488 | 17.4 | 17.2 |

- 7 条 `fg_bad=0`、命中 re9、config 恢复 exact。`[npu-async]`：async=1；A/A5b/T0 `defer=1`，B/B5b/C `defer=0`（自动），D `defer=1`（override）。
- 每 2 s 的 `[loop2]`（A5/B5 例）：render ~583–637 ms、grab 86–157 ms、**sleep1 1062–1196 ms**、rel 25–133、other 5–62 → 主循环大半在等帧。
- 源帧 57–60 时，FIFO 和 immediate 的 fps 均≈源（57.3–58.0）；presblk 目标达成（immediate 0 vs FIFO 0.8–2.4；重载轮 5–7.1）。
- alpha254（C5）交付 54.9 < alpha255（B5 57.7 / B5b 57.3），且 srcEMA 相同量级（58.5 vs 59.4–59.8）；见 §3.4。

### 3.3 全部有效 run 的分组中位（跨轮；**跨轮源帧率不同，绝对 fps 仅参考，`fps/src` 更可比**）

| 组 | n | fps | srcEMA | fps/src | epoch | CB1wait | presblk | Grab | [lat] avg | [lat] max | t_step |
|---|---|---|---|---|---|---|---|---|---|---|---|
| A 默认 FIFO+alpha255（defer=1） | 5 | 57.5 | 57.1 | **0.983** | 1.29 | 0.00 | 5.30 | 0.07 | 53.98 | 75.76 | 0.492 |
| immediate+alpha255，defer=0 | 6 | 57.5 | 59.4 | 0.970 | 4.12 | 0.00 | 0.00 | 0.20 | 54.31 | 91.37 | 0.491 |
| immediate+alpha255，defer=1 | 5 | 58.4 | 59.9 | 0.980 | 3.22 | 0.00 | 0.82 | 0.02 | 51.01 | 74.64 | 0.491 |
| immediate+alpha254（defer 0/1 混合） | 5 | 53.5 | 58.5 | **0.910** | 3.98 | 0.00 | 0.00 | 0.07 | 58.74 | 96.73 | 0.446 |
| FIFO+alpha255，defer=0（r2 1 条） | 1 | 59.0 | 59.9 | 0.985 | 4.03 | 0.00 | 0.00 | 0.20 | 56.69 | 84.68 | 0.492 |
| TMODE0 对照（r5） | 1 | 58.0 | 60.0 | 0.967 | 3.08 | 0.00 | 1.05 | 0.01 | 53.11 | 67.93 | 0.488 |

> 分组的 build 混合：`A1/A2/B1/B2/C1/C2` 是 build-1（`2610…`；当时 immediate 默认 defer=1）；`B3/B4/C3/C4/D3/D4` 是 build-2（`89D5…`，defer 自动）；
> `A5/A5b/B5/B5b/C5/D5/T0` 是 final `FF6F…`。defer 状态按日志的 `[ifnet-npu] OPT_NPU_ASYNC` 实际值归类，不按 build 猜。
> 详情逐条表见 `tmp/merge-v9/runs_*/` 或运行 `py310\python\python.exe tmp\merge-v9\summarize_v9.py`。

各轮（fps / srcEMA / (fps÷src)）：
- **r1**（build-1）：A1 56.5/57.1 (.989) · B1 58.7/59.9 (.980) · C1 56.0/57.8 (.969) · D1 59.1/59.4 (.995)
- **r2**（build-1）：A2 59.0/60.0 (.983) · A2_NODEFER 59.0/59.9 (.985) · B2 59.0/60.0 (.983) · D2 58.5/60.0 (.975) · C2 51.4/58.9 (.873)
- **r3**（build-2，源在上升）：A3 **作废**（fg） · B3 48.4/47.4 (1.021) · C3 51.0/56.2 (.907) · D3 55.1/55.9 (.986)
- **r4**（build-2，源 48.6→59.9 漂移）：A4 45.1/48.6 (.928) · B4 48.4/51.5 (.940) · C4 53.5/58.8 (.910) · D4 58.4/59.9 (.975)
- **r5**（final）：见 §3.2（全部 .938–1.007）

### 3.4 能说什么 / 不能说什么

**有证据的**
- **alpha255 vs 254**：5/5 个同轮对照 `fps/src` 都更低（C1 .969 vs B1 .980；C2 .873 vs B2 .983；C3 .907 vs D3 .986；C4 .910 vs D4 .975；
  C5 .938 vs B5 .965），中位 `.910 vs .970`（−6.2%）。方向与 opt6「alpha255 省 DWM blend（GPU 7.5→1.9%）」一致；本轮没有单独采 DWM GPU，
  所以只能说**交付率/帧率一致地更好**。默认 255 合理。
- **immediate 把 present 阻塞压下去**：`[npu-async] 并行 presblk` → 0（defer=0）或 0.75–0.94（defer=1）；`[pace] 调用阻塞 avg` immediate 0.36–1.09 ms（多数 0.4–0.5，2 次/对）vs FIFO
  r1/r2/r4 为 1.8–3.5 ms（r5 FIFO 因空闲多只 0.8–1.0 ms）。`[lat]`：r1/r2/r4 的 FIFO avg 61.8/54.0/82.8 → immediate 50–55；r5 两者都 ~53–55（空闲多）。
- **t_mode3 生效且修正后 = 1−D/T̄**：见 §2.4 的 r5 对照；`[pacing] t_mode=3` 出现（`XMX_T_MODE=0` 时 `t_mode=0`）。`TMODE0` 的 `t_step avg 0.488` vs mode3 0.516–0.540（本轮 T≈17–18，差异小；
  在 40–50 fps 源（T≈20–25）理论差 0.33 vs 0.67，即 opt8 的仿真区间）。
- **defer present**：immediate 下无 fps 收益（B/D 同量级），只增 1 对延迟 → 非 FIFO 默认 0；FIFO 下 defer=1 仍把 epoch 1.24 vs 4.03、lat 54/69 vs 57/85（r2 同轮同源 59–60）改善，
  且在 r1/r2/r4 FIFO 阻塞 5.3–7.1 ms 时把这段藏进 infer 窗口 → FIFO 默认 1。
- **无回归**：所有有效 run `[ifnet-npu] 异步流水线: 开启（depth=3, lag=2）`、`async_infer=1`；`[quality]` 默认值不变；无推理/渲染失败日志；`[fence]` 等栅栏 0；`npu_infer` 3.4–4.8 ms（与 opt7 3.5–4.3 同量级）。
  低帧保护未触发（源 46–60）。

**不能说的（诚实边界）**
- 本轮**没有**复现 v8 的 41–44 fps 重载场景：没有同轮 v8/opt7 对照，也没有 42→52 的对照；opt6 的 52.0/59.5 是 opt6 自己的同轮数据，只能引用。
  因此「v9 在重载下 ≥52 fps」是**推断**（v9 ⊇ opt6 的 alpha255+immediate，且 opt7 的 async 曾把 epoch 7.9→1.9、present 阻塞相近），需在重载场景复测。
- 无视觉/画质评估：t-mode3 修正后合成帧 t 从 opt8 实际约 0.95 变到 1−D/T̄；等速结论来自 `VIEW_MOTION.md` 的代理仿真（它假设的 t 正是 v9 现在实际用的 t，但仿真≠观感）。
- 无 DWM GPU / 撕裂 / 功耗测量；单机、单游戏、16 s/条、源漂移大、样本少。

---

## 4. 建议默认配置（给用户/前端）

代码默认（不改 config 时）：`present=fifo`、`mult` 自适应/已设、alpha=255、t_mode=3、async on、depth=3、lag=2、defer auto(FIFO=1)。
实测里 r5 的 FIFO 默认已 57.5–57.8 fps@src 57–60；若玩重载场景（源 40 左右）或想降低 present 阻塞/延迟：
（注：`xmx-framegen-v9/config.ini` 仍是 opt7 的 dev 配置（capture=dda 等），不用于 installed WGC 测试；测试用的是 `%LOCALAPPDATA%\xmx-framegen\config.ini` 基线，见 §3.1。）

```ini
# config.ini（只改这一行；alpha255 已是默认，无需 env）
present=immediate
```
- 该配置下：defer 自动 0（不白加 1 对延迟）、alpha 255（无 DWM blend）、`[lat]` 最低（r1/r2/r4 ~50 ms）、`[pace] 调用阻塞` 0.4–0.5 ms/次。
- 若出现撕裂/不适 → 改回 `present=fifo`；则 alpha255（省 DWM GPU）+ defer=1（藏 present 阻塞）自动生效。
- 回退开关：`XMX_OVERLAY_ALPHA=254`（旧 overlay）、`XMX_T_MODE=0`（旧 t）、`XMX_NPU_DEFER_PRESENT=0/1`、`XMX_NPU_ASYNC_INFER=0`（v8 NPU 同步路径）。
- **注意**：`present=immediate` 会不等 vsync（可能撕裂）；opt6 只测了 1080p WGC 场景；DDA/其他游戏未验。

---

## 5. 风险 / 限制 / 未做

1. **t-mode3 修正 = 相对 opt8 的行为变更**。我确信 opt8 的 2x t0 会被算成 2−3D/T（clamp 0.95）；若 lead 想严格保持 opt8 行为，可把
   `SynthTBase` 改回 `1−frames*D/src`（v9 diff 中一处），但那就是「合成帧贴 cur」而不是 1−D/T̄。建议保留 v9 的修正，并在真机转视角时目视确认。
   只对 2x 生效；3x/4x 未改（`mult=3/4` 时 t 仍 D/dt，t_mode3 不生效）。
2. **重载场景未复测**（本轮源 46–60，r5 57–60）：52 fps 预期来自 opt6 重载场景；需用户在重载下用 v9 复测（`present=immediate` 与 `fifo` 各 30 s，看 `[capture] 源窗口` 与 `[main] 渲染 fps`）。
3. **immediate 撕裂**；opt6 只做过截图非撕裂检查；默认仍是 FIFO，需用户主动开。
4. **alpha255**：WGC 下已验证（本轮所有 run `[overlay] alpha=255`，采集源 57–60、点击穿透命中 re9）；DDA/layered=0 未测；
   `[overlay] 窗口样式` 日志现在每次启动打一行（便于核对）。
5. **`[lat]` 口径**：defer=1 时不含延迟 present 的等待/1 对额外显示延迟；比较 immediate defer=1 vs 0 时请看 `epoch+presblk`、`[loop2]`、DWM/实际显示，不能只看 `[lat]`。
   r1/r2 的 B（defer=1）与 r3+ 的 B（defer=0）不是同一配置，跨轮比较请注意（本文按日志实际 defer 值分组）。
6. **没有 `[queue]` 日志**；用 `[npu-async]`/`[fence]`/`[loop2]` 替代（`[fence]` 全 0，CB1wait 0，`[loop2]` sleep1 1.1–1.4 s/2 s → 源限速）。
7. 测试期间 `sleep1` 很大（主循环空闲）→ 本轮对「吞吐优化」区分度低；场景重载时才是真正考验（且届时 `drain` 丢帧/`[lat]` 会变差）。
8. 未移植 `[perf2]` / span_guard / view trace / flow 统计（按任务可跳过）；未改 shader、capture、NPU bridge、权重。

---

## 6. 复现 / 文件索引（`tmp/merge-v9/`）

- 脚本：`run_suite.ps1`（lock/config 备份恢复/DSH 最小化/re9 置顶/200ms 前景轮询/命中窗口校验/`meta.json`）；
  `analyze_v9.py`（2 s 窗解析）；`summarize_v9.py`（分组中位）；`cases_smoke.txt`、`cases_r1..r5.txt`。
- 原始：`runs_smoke/`（12 s 冒烟）、`runs_r1/`（4）、`runs_r2/`（5）、`runs_r3/`（4；A3 作废）、`runs_r4/`（4）、`runs_r5/`（7）；
  每条 `log.txt` + `meta.json`（含 `fg_bad/fg_fix/hit_window/hit_window_is_re9/config_restored_exact/exe_sha256`）。
- 汇总：`summary_r1..5.json`、`summary_v9.json`（r5）、`smoke_console.log`、`r1..r5_console.log`。
- 源：`v9_vs_opt7.diff`（opt7→v9 完整 diff）、`config.orig.ini`（installed 基线 192 B）、`shot_after_smoke.png`（游戏内截图）。
- 复现命令：
```powershell
# 构建
powershell -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-v9\build-mingw.ps1
# 跑一轮（自动抢 tmp\gpu-bench.lock、备份/恢复 installed config、逐条校验前景+命中窗口）
powershell -NoProfile -ExecutionPolicy Bypass -File tmp\merge-v9\run_suite.ps1 -CasesFile tmp\merge-v9\cases_r5.txt -Seconds 16 -OutSub runs_r5
py310\python\python.exe tmp\merge-v9\analyze_v9.py "tmp\merge-v9\runs_r5\*\log.txt"
py310\python\python.exe tmp\merge-v9\summarize_v9.py
```
- 关键日志核对（r5）：`[overlay] 窗口样式: layered=1 alpha=255 noredir=0 dwm_mask=0`；`[pacing] t_real=1 t_mode=3 …`；
  `[ifnet-npu] OPT_NPU_ASYNC: async_infer=1, defer_present=<0/1>…`；`[pace] t: … T̄ avg 17.3 ms | t_step avg 0.519 … t_mode=3 T_ema=17.9ms frames=2`；
  `输入穿透自检 … 命中窗口=00000000001f0e36`；`[quality] … （默认）`。
