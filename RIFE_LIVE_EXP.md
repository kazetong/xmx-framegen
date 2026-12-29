# RIFE-GPU live A/B（假游戏窗口；DDA 路径）— 2026-12-20

执行：rife-live-exp · 对象：独立副本 `xmx-framegen-gpu\xmx_framegen.exe`
（SHA-256 `653B47C612514102D33929338766E2D259B58A7A72C894CA13300EA8355EDB49`，1,555,512 B）
· 全程持 `tmp\gpu-bench.lock`（owner.txt `pid=16776 time=12:06:17`）· 未动 main / installed
（main / release / installed exe 收尾时仍为 `89A3292387577F13…`，installed `config.ini` 仍 `fg=0`）。

## 一句话结论

**在本次唯一可用的 live 路径（DDA 桌面复制；WGC 在本环境 0x80070005，见下）上，rife_gpu 真在工作：
60→120 达成，与默认 NPU IFRNet 同为 120.0 out fps；infer 中位 3.78 vs 6.53 ms（−42%），
[lat] 平均 61.1 vs 59.6 ms（+1.5 ms），drain 0/0，无崩溃。**
**但 WGC + auto-target 没测成：`[auto] 目标窗口切换` 没有拿到；不能把本结果当成 WGC/真游戏验收。**

## 环境与限制（重要）

- 本机从 workspace 起 exe，WGC `CreateForWindow` 恒 **`0x80070005`**（与 `AUTO_TARGET.md` §3 /
  `LATENCY.md` 记录的环境限制一致）。日志：
  `[wgc-zc] CreateForWindow 0x80070005` → `[wgc] CreateForWindow 0x80070005` →
  `[main] WGC 初始化失败，退回桌面复制采集（仅本次运行；config 的 capture 偏好保持 wgc）`。
  - 对 WPF 假窗口（`tools\fake_game.ps1`，有渐变/棋盘/旋转六边形/轨道点/文字，1920×1080 无边框）
    与 WinForms 假窗口（最终 A/B 用）都一样。
  - 也拷到 `%LOCALAPPDATA%\xmx-framegen-live-exp` 试过（临时目录，测完已删；**没碰 installed**），
    WGC 仍 0x80070005。不是目标窗口类型问题。
  - 后果：WGC 失败后 `g_capture_wgc=false`，**`[auto] 目标窗口切换` 不会发生**。尝试在 xmx
    运行时关掉假窗口 A、再开同场景假窗口 B 并置前 → 只有
    `[focus] 失焦 ≥500ms → 暂停 Grab/RenderPair/present` / `[fg] fg=other/powershell.exe hwnd_match=0 … paused=1`，
    不会切换。所以该机制本轮**未验证**。
  - 只验证了「候选过滤能选中该窗口」：日志有
    `[main] 窗口 #2: "XMX Fake Game Live" cls=WindowsForms10.Window… proc=xmx_fakegame.exe 0,0 1920x1080 [全屏]`
    和 `[main] WGC 目标窗口: "XMX Fake Game Live" hwnd=… rect=0,0 1920x1080`（未被任何排除条件拒绝）。
- 因此下表的 live 数据全是 **DDA（桌面复制）**：`[perf]` 有 `npuin/epoch`、`[lat]` 是
  `DDA LastPresentTime → RenderPair 返回`；不是 WGC 的 `SystemRelativeTime`。不能直接与 WGC 数字对比。
- 假游戏 = 复用 `tmp\friend-pkg\auto-test\xmx_fakegame.exe`（WinForms/GDI，1920×1080 无边框 @0,0，
  标题 `XMX Fake Game Live`，目标 60 fps；自身 paint 报告 **59.63 fps**（两次一致））。
  非真游戏、GPU 负载很轻（假游戏 paint avg 0.19–0.21 ms）。

## 方法与口径

- 同一假窗口场景连续跑两次（未随机、无 repeat）：先 `ifnet_npu`（**不设 `XMX_FG_BACKEND`**，默认 NPU），
  再 `rife_gpu`（env `XMX_FG_BACKEND=rife_gpu`）。均 `XMX_LOG_VERBOSE=1`；其余 config 原样：
  `fg=1 stats=1 mult=2 xmx=1 ifnet=1 npu=1 capture=wgc present=fifo lag=2 bench=0 auto=1`。
- 每轮：假窗口置前且保持（前台轮询 129 次全 OK、坏 0 次）→ 起独立 exe → `[main] 运行中` →
  连续 14 s → terminate → 解析；从 7 个 `[main] 渲染` 2 s 窗口里取**最后 4 个稳态窗口**统计。
- 启动行（确认后端）：NPU `[main] 运行中 … IFRNet=on(NPU) …`；
  RIFE `[main] 运行中 … IFRNet=on(RIFE-GPU) …`，且
  `[backend] XMX_FG_BACKEND=rife_gpu（RIFE flow+mask，GPU f16 288×160）` +
  `[rife-gpu] compile_model("GPU", INFERENCE_PRECISION_HINT=f16) 完成: 0.44 s (cache=on)`。

## 同期 A/B 数据（DDA live，4 个稳态窗）

| 指标（中位；括号内 min–max） | NPU IFRNet（默认） | RIFE-GPU（rife_gpu） |
|---|---:|---:|
| out fps | **120.0**（120.0–121.0） | **120.0**（120.0–120.0） |
| 渲染 pairs/s | 60.0（59.8–60.3） | 60.0（60.0–60.0） |
| 假游戏自身 paint fps | 59.63 | 59.63 |
| infer avg ms（4 窗 avg 的中位） | 6.53（6.50–6.62） | **3.78**（3.73–3.80） |
| infer 窗内 max 的中位 | 6.96 | 4.80 |
| `[perf]` npuin / epoch / 合计 ms | 0.18 / 15.99 / **16.50** | 0.22 / 16.01 / **16.42** |
| `[lat]` 源帧→present 平均 ms | 59.60（58.43–61.32） | 61.08（60.73–61.66） |
| `[lat]` 窗内 max 的中位（全窗最大） | 69.44（最大 82.69） | 66.13（最大 66.37） |
| 单帧 ms / 呈现 ms | 16.39 / 16.3 | 16.35 / 16.25 |
| 每对耗时（1000 / 渲染 fps） | 16.67 ms | 16.67 ms |
| drain 累计丢帧 / 次数 | **0 / 0** | **0 / 0** |
| `[fg]` game 窗 / 其它窗 | 7 / 0 | 7 / 0 |
| 压力退避 / guard 触发 | 无 | 无 |

- out fps = 渲染 pairs/s × mult(2.0)。**两者都从 60 fps 源做到 120 fps 输出**（120Hz 刷新率上限），
  RIFE-GPU 在这一轮没有掉帧/没有比 NPU 掉 out fps。
- **infer：3.78 vs 6.53 ms（−2.75 ms，−42%）** 是 RIFE-GPU 唯一明显收益；
  `[perf] 合计` 16.42 vs 16.50 ms（差 0.08 ms，<5% 噪声），双方都被渲染/呈现（~16.4 ms）主导，
  所以这轮「更快的 infer」**没有换来更高 out fps**（两者均已顶到 120）。
  `[lat]` 平均 61.1 vs 59.6 ms（+1.5 ms，+2.5%）：两者相近，RIFE 略高，不能称改善。
- RIFE 路径真的在算：`[rife-gpu] pair#0/240/480/720` 的 flow 非零（|flow| 0.02–0.43 px 量级）、
  mask mean 0.35–0.42、infer 3.30–4.32 ms；`[main] 运行中 IFRNet=on(RIFE-GPU)`。
- errors 只有 WGC 回退那 3 行（`[capture] 零拷贝初始化失败…`、`WgcCapture::Init 失败`、
  `WGC 初始化失败，退回桌面复制采集`）；无崩溃、无推理错误；进程均由 runner terminate 结束。

## 没做 / 不可外推

1. **WGC 路径 + auto-target 切换未验证**（0x80070005，见上）。
2. 假游戏不是 GPU 重负载游戏；DDA 口径的 ~60 ms 延迟含桌面复制的固有延迟，绝对数字不可当真游戏延迟。
3. 每后端只 1 次 × 14 s（4 稳态窗），顺序固定 NPU→RIFE，无 repeat/随机化；只能当方向性证据。
4. 可选的 installed v10.17 control 未做（installed config fg=0，未写任何 installed 文件）。
5. 画质/真游戏/长时间稳定性未测（GPU RIFE 的离线质量见 `GPU_RIFE_TIER.md`）。

## 产物（均在 `xmx-framegen-gpu\`）

- `live_exp\rife_live_dda.json` — 两轮指标 + 稳态窗统计
- `live_exp\dda_1_ifnet_npu.raw.log` / `live_exp\dda_2_rife_gpu.raw.log` — 原始日志段
- `live_exp\dda_1_ifnet_npu.fakegame.out` / `dda_2_rife_gpu.fakegame.out` — 假游戏 paint 报告
- `live_exp\readonly_baseline_hashes.json` — 开工时 main/release/installed hash 基线（未变）
- `tools\rife_live_dda.py` — 本轮 DDA A/B runner（复现：`py310\python\python.exe -X utf8 tools\rife_live_dda.py`）
- `tools\rife_live_ab.py` — WGC auto-switch 版 runner（A→B 切换；本环境因 WGC 0x80070005 卡在 fallback）
- `tools\fake_game.ps1` — WPF 假游戏（1920×1080 无边框、平滑 60 Hz 运动 + telemetry；尝试用）

## 收尾状态

- `tmp\gpu-bench.lock` 已释放（不存在）；`xmx_framegen` / `xmx_fakegame` 进程 0 个；假窗口全关。
- `xmx-framegen-gpu\config.ini` 已还原为开工基线：`fg=1 capture=wgc mult=2 auto=1 bench=0`。
- installed `config.ini` 仍 `fg=0`；main/release/installed exe hash 未变；临时 `%LOCALAPPDATA%` 试验目录与 `tmp\wgc-run` junction 已删除。
