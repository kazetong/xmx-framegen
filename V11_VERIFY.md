# V11_VERIFY — v11.0 默认链路端到端实测（installed 桌面快捷方式）

- 时间：2026-12-20 14:07:55 – 14:10:38（两轮独立 run）
- 执行：v11-verify（只读验证；未改 main / installed 的代码、配置；只新建本报告与 `V11_VERIFY_data/`，临时 runner 在 `tmp/`）
- **结论：PASS** —— 不设任何 XMX_* 环境变量，桌面 `xmx-framegen.lnk` → installed exe 走到 **默认 `rife_npu` + 默认 `zero`（lag=1, depth=1）**；**WGC 零拷贝成功**（无 0x80070005）；两轮各 14s 稳态：`[lat]` 平均中位 **5.63 ms**、out **117 fps**、infer **3.45 ms**、稳态 drain 共 0–1 帧。
- ⚠ 两个限制见文末「口径与限制」：本轮 WGC 源窗口 fps 只有 ~46（假窗自身 tick 仍 ~60），且 auto-target 是启动时直接选中（未走运行中切换）。

## 环境与本轮做法

| 项 | 值 |
|---|---|
| exe | `%LOCALAPPDATA%\xmx-framegen\xmx_framegen.exe` · SHA-256 `949B5E6A79907C75156D9564D07EDC3175B181583EF4F466CEFB15CFA615B0C2` · 1,560,163 B（两轮跑前/跑后一致） |
| 快捷方式 | Desktop `xmx-framegen.lnk` → 上述 exe，workdir `%LOCALAPPDATA%\xmx-framegen`；用 `Start-Process` 启动 lnk，无参数 |
| config | `fg=1 capture=wgc lag=1 auto=1 present=fifo mult=2`；前/后 SHA-256 均 `2CCBA0B361C81D89FAA56F6DF01E0B95B66EBF07B33210502F7DDCDF02866EDF`（未变） |
| env | `XMX_FG_BACKEND` / `XMX_LAT_PRESET` / `XMX_NPU_DEPTH` 在 Process / User / Machine 均为空 → 纯默认 |
| 假窗 | `powershell.exe -NoProfile -STA -File xmx-framegen-gpu\tools\fake_game.ps1 -Seconds 45|55 -HwndFile tmp\v11_fake.hwnd -TelemetryFile tmp\v11_fake.tele`（1920×1080 无边框 WPF） |
| 前置条件 | 启动 xmx 前 `GetForegroundWindow()==假窗 hwnd`，标题 `XMX Fake Game A - synthetic motion 60Hz`，0,0 1920x1080 |
| 时序 run1 | hwnd 14:07:56.878 → lnk 14:07:59.605 → 采样结束 14:08:16.964 |
| 时序 run2 | hwnd 14:09:42.942 → lnk 14:09:45.665 → 采样结束 14:10:03.038 |
| 日志切片 | run1 = 全局日志行 178215→178373；run2 = 178373→178531（各 158 行，连续无别人插队）；见 `V11_VERIFY_data/run{1,2}.session.raw.log` |

两轮的关键行行号相同（各 158 行）：

| 检查 | 实测日志（run1；run2 行号相同） | 判定 |
|---|---|---|
| 默认后端 | L54 `[backend] XMX_FG_BACKEND=rife_npu（RIFE flow+mask，NPU f16+NPU_TURBO 128×256）` | ✅ 默认生效 |
| RIFE 网格 / init | L63 `RIFE flow 网格 = 256x128（... NPU f16+NPU_TURBO+ol2_latency OV 5.1）`；L64 `RIFE init 总耗时 0.17 s`（run2 0.09 s）；L75 `IFRNet=on(RIFE-NPU)` | ✅ 真在跑 RIFE-NPU |
| 默认低延迟档 | L3 `[latency] XMX_LAT_PRESET=zero → lag=1, XMX_NPU_DEPTH 默认=1（...）`；L70 `[ifnet-npu] 异步流水线: 开启（depth=1, lag=1）`；L71 `defer_present=0` | ✅ lag=1 depth=1 |
| WGC 零拷贝 | L21 `[main] WGC 目标窗口: "XMX Fake Game A - synthetic motion 60Hz" hwnd=... rect=0,0 1920x1080`；L25 `[wgc-zc] 池纹理发现: 10/10 张, 1920x1080 (持有帧 10, 耗时 250 ms)`（run2 203 ms）；L27 `[capture] WGC 零拷贝模式: 10 张池纹理 1920x1080` | ✅ |
| 无 WGC 失败 | 两轮 `0x80070005`=0、`CreateForWindow 0x`=0、`WGC 初始化失败`=0、`退回桌面复制采集`=0、`零拷贝初始化失败`=0 | ✅ |
| 前台/目标 | 每轮 8/8 窗 `[fg] fg=game/powershell.exe hwnd_match=1 iconic=0 visible=1 paused=0`；L2 `[auto] 自动跟随前景游戏窗口: 开启` | ✅ 未失焦暂停 |
| 其它默认 | L51 `present mode = FIFO`；L47 独立 present 队列；L73 quality A1/A2/A3 =1；L70 depth=1 | 补充 |

## 稳态数据（主表）

口径：每轮 8 个 2s `[main] 渲染` 窗（W1–W8，对应同窗的 `[lat]` / `[grab]` / `[perf]`）。**W1 含启动 drain（run1 9 帧 / run2 6 帧）及初始化尾部，不计稳态；稳态 = W2–W8 = 7 窗 ≈ 14s**（符合要求的 10–20s）。`[lat]` 是窗内 `源帧→present 平均`；「中位」沿用 WGC_RIFE 口径 = 各窗均值的中位（日志不提供逐帧分布）。

| 指标（稳态 W2–W8，7 窗） | run1 中位 (min–max) | run2 中位 (min–max) | 两轮 14 窗合并中位 |
|---|---:|---:|---:|
| **`[lat]` 平均 ms** | **5.74** (3.94–7.63) | **5.53** (4.40–9.28) | **5.63** |
| `[lat]` 窗内最大 ms（各窗 max 的中位） | 14.72 (7.02–25.32) | 14.86 (7.32–25.35) | 14.79 |
| **out fps** | **117** (116–118) | **117** (116–118) | **117** |
| 输出倍率（平均 x/对） | 2.53 (2.42–2.72) | 2.60 (2.44–2.64) | 2.56 |
| **`NPU infer` ms**（窗均值） | **3.44** (3.44–3.47) | **3.46** (3.45–3.48) | **3.45** |
| `CB1wait` ms | 1.19 (1.04–1.37) | 1.23 (1.13–1.33) | 1.22 |
| `epoch` ms | 5.15 (5.08–6.08) | 5.22 (5.05–6.60) | 5.20 |
| `npuin` ms | 0.47 (0.40–0.58) | 0.52 (0.43–0.59) | 0.48 |
| **drain**（窗内丢帧） | **0 帧 / 0 次** | **1 帧 / 1 次**（W8） | **1 帧 / 1 次**（14 窗中 1 窗） |
| 累计 drain（含启动 W1） | 9 帧 / 1 次（全在 W1） | 7 帧 / 2 次（W1 6 + W8 1） | — |
| WGC 源窗口 fps（日志 `源窗口` 口径） | 48.7 (42.6–53.0) | 44.8 (38.1–51.5) | 46.0 |

若按 WGC_RIFE 的「最后 4 窗」口径：run1 `[lat]` 中位 6.50 ms、run2 7.41 ms（历史 wgc-rife 4 轮中位 7.18 ms，仅同量级参考，见下「限制」）。

### 每窗原始值 — run1

| 窗 | lat avg ms | lat max ms | out fps | src fps | ratio | infer ms | drain 帧 |
|---|---:|---:|---:|---:|---:|---:|---:|
| W1 | 4.93 | 8.64 | 114 | 45.4 | 2.49x | 3.47 | 9 |
| W2 | 3.94 | 7.02 | 117 | 48.7 | 2.42x | 3.44 | 0 |
| W3 | 6.73 | 16.95 | 118 | 45.9 | 2.72x | 3.45 | 0 |
| W4 | 5.25 | 12.85 | 117 | 42.9 | 2.53x | 3.47 | 0 |
| W5 | 7.26 | 21.34 | 118 | 52.3 | 2.49x | 3.44 | 0 |
| W6 | 5.19 | 14.72 | 117 | 50.2 | 2.48x | 3.44 | 0 |
| W7 | 5.74 | 13.40 | 118 | 53.0 | 2.66x | 3.47 | 0 |
| W8 | 7.63 | 25.32 | 116 | 42.6 | 2.70x | 3.44 | 0 |

### 每窗原始值 — run2

| 窗 | lat avg ms | lat max ms | out fps | src fps | ratio | infer ms | drain 帧 |
|---|---:|---:|---:|---:|---:|---:|---:|
| W1 | 6.39 | 8.88 | 111 | 54.0 | 2.40x | 3.45 | 6 |
| W2 | 5.53 | 14.86 | 117 | 42.8 | 2.47x | 3.46 | 0 |
| W3 | 4.40 | 7.32 | 117 | 41.6 | 2.60x | 3.45 | 0 |
| W4 | 5.52 | 13.03 | 118 | 48.6 | 2.52x | 3.48 | 0 |
| W5 | 7.24 | 21.37 | 118 | 46.1 | 2.63x | 3.45 | 0 |
| W6 | 5.25 | 8.81 | 118 | 51.5 | 2.44x | 3.45 | 0 |
| W7 | 7.57 | 25.33 | 117 | 44.8 | 2.64x | 3.46 | 0 |
| W8 | 9.28 | 25.35 | 116 | 38.1 | 2.60x | 3.46 | 1 |

## 口径与限制（不要过度解读）

1. **WGC 源窗口 fps 只有 ~46，假窗自身 tick 仍 ~60**：假窗 telemetry 的增量 tick 率（3–21s 中位）两轮均 **59.96 Hz**，但 xmx 日志里 WGC `源窗口` fps 稳态中位只有 **46.0**（38.1–53.0）。因此本轮 out 117 fps 是 **2.4–2.7x 的分数节拍**（`[lowfps]` 本窗 2×/3×/4× 混合），**不是干净的 60→120（2x）**；`[lat]` 5.63 ms 是「PowerShell/WPF 假窗 + 本机 WGC 源约 46 fps」条件下的数字，**不能与 wgc-rife 7.18 ms（xmx_fakegame.exe，源 57–60）等价对比**，只能算同量级 sanity。默认后端/默认档是否生效不受此影响。
2. **auto-target 只覆盖启动时选择**：假窗在 xmx 启动时已在前台且全屏，`try_pick()` 直接在启动时把它选为 WGC 目标（L21）；日志没有 `[auto] 目标窗口切换`。`[auto]` 已开启（L2），但**运行中「稳定≥1s 后切换」的路径本轮未触发/未验证**。
3. `[lat]` 不是逐帧中位数：日志只给窗内平均/最大/n，本报告的「中位」是 7 个 2s 窗均值的中位（与 WGC_RIFE 相同口径）。
4. run1 的假窗没等到 `-Seconds 45` 自然到点：runner 的等待窗只有 20s，提前约 3s 把假窗结束了（仅测试脚本时序，不是产品问题）。run2 改为 `-Seconds 55` 并放宽等待：假窗**自行退出，exitCode=0**（14:10:37.959）。两轮后均无残留。
5. 未设任何 XMX_* 环境变量；没有用 `%LOCALAPPDATA%\xmx-framegen-rife` 旧拷贝（日志里的模型/CACHE 路径均为 `%LOCALAPPDATA%\xmx-framegen\...`，L55–L58）。

## 收尾确认

- 采样结束即 `Stop-Process xmx_framegen`；run2 等假窗自然退出（run1 由 runner 结束）。
- 两轮结束后 `Get-Process`：xmx_framegen 0 个、fake_game.ps1 powershell 0 个（`run_meta.json` 的 `xmxRemaining`/`fakeRemaining` 均为 `[]`）；`tmp/gpu-bench.lock` 已释放（不存在）。
- `config.ini` 跑前/跑后 hash 相同，仍是 `fg=1 capture=wgc lag=1 auto=1 present=fifo`；installed exe hash 仍 `949B5E6A…B0C2`（1,560,163 B）。运行只让应用自己追加了 `%LOCALAPPDATA%\xmx-framegen\xmx-framegen.log`（两段共 316 行，已切片存档）。
- 未改 main 的源码/README/构建产物；未改 installed 的任何文件（只启动它）。

## 数据文件（`xmx-framegen/V11_VERIFY_data/`）

- `run1.session.raw.log`、`run2.session.raw.log` — 每轮新增的 158 行原始日志（含所有关键行；行号见表）
- `run1.run_meta.json`、`run2.run_meta.json` — exe/config hash、hwnd、启动/采样时间、进程残留、exit code
- `run1.fake.tele`、`run2.fake.tele` — 假窗 tick telemetry；`run{1,2}.fake.hwnd` — 假窗 hwnd
- `analysis.json` — 两轮解析结果：全部原始窗口指标 + 稳态/末4窗/合并统计 + evidence 计数
- `analyze_v11.py` — 上面的解析脚本（`py310\python\python.exe -X utf8 xmx-framegen\V11_VERIFY_data\analyze_v11.py` 可复算）

临时 runner：`tmp/v11_verify_run.ps1`（启动假窗→lnk→等 8 个 `[lat]` 窗→停 xmx→等假窗定时退出→写 meta）。
