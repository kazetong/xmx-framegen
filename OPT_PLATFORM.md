# OPT_PLATFORM — Windows 平台层 GPU 省电审计（overlay / DWM 合成 / WGC / swapchain）

2026-12-20 21:43–22:10 · 子任务 `opt-platform` · v11.6（exe SHA 8F04FFE8…BFA7）
只读 main/installed；运行副本 `%LOCALAPPDATA%\xmx-fp-platform`（从 installed 全拷，config 逐 case 改后还原）。
新增证据：PresentMon 2.5.1（RivaTuner 自带）+ 原 `gpu-footprint\gpumon.py` 1 Hz PDH，同期采。

## 0. TL;DR（最重要：归因要改）

1. **那 ~2pt 的 DWM 3D 不是「overlay 被 DWM 合成」，而是 WGC 捕获本身**（WGC 的拷贝记在 dwm.exe 的 3D 引擎上）：
   - `diag=1`（**只采集**：不渲染/不 present，xmx 3D≈0；re9 仍 Hardware Composed: Independent Flip）→ **DWM 3D = 2.76**（baseline xmx off 0.51）
   - `hide=1`（overlay 隐藏，WGC/render/present 照常；re9 回 Hardware Composed IF）→ **DWM 2.66**、xmx 3D 4.23
   - 默认可见 overlay（layered=1）→ **DWM 2.97**、xmx 3D 4.11
   → **可见 overlay 的合成净增只有 ~0–0.4 pt；WGC 捕获 ~2.2–2.5 pt 是主项**。
2. **MPO/DirectFlip 已经在用，继续挖没有量级**：可见 overlay 时 xmx 自己的交换链就是
   `Hardware Composed: Independent Flip`（DXGI 记录 781/853 = 91.5%，MPO 平面）+ `Hardware: Independent Flip` 70；
   re9 被挤成 `Composed: Flip`。`layered=0` 完全不影响（re9 仍 Composed: Flip，DWM 2.67）。
   即使把 re9 的 MPO 平面「救回来」（hide=1 就是这样）DWM 也只从 2.97→2.66。
3. **也不存在「xmx 3D 1.22pt 的 WGC 固定税」**：diag=1 时 xmx 3D < 0.05。1x 的 1.22 是 present/render
   路径（输出 blit），不是采集。WGC 的固定税在 DWM 进程里（~2.2pt）。
4. **唯一有量级的平台层 lever = 把 WGC 帧池分辨率降下来**（成本 ∝ 像素）：
   1280×720 → 捕获 ~0.96 pt（**省 ~1.3 pt**）；960×540 → ~0.54（**省 ~1.7 pt**）。
   旧「缩采探针」已证可行（v10.11：1280×720/960×540 零拷贝正常、fps 54.7/56.7、lat 66.1/61.3），
   但**画质未评**、且当前代码没有这个开关。可行性：中。
5. WGC 其余公开旋钮：`MinUpdateInterval`（只限频；现交付 56/s ≈ 源 59/s，不是限因 → 0）、
   `DirtyRegionMode`（24H2+；全屏 3D 画面几乎全脏 → 预期 0～很小；要写 COM 接口，低优先）。
6. present/swapchain 侧（FIFO 8 图、每对 2 次 present、present worker 独立 queue）：
   **GPU 无收益可挖**（DWM 成本对输出 fps 不敏感且来自 WGC；`XMX_PRESENT_QUEUE=0` 只动 CPU 同步）。DDA 换采集未测成（焦点被抢，3 次无效）。

## 1. 环境 / 方法

- OS: Windows 11 家庭中文版 build **26300.10251**（24H2+ 的 WGC 新接口在）；GPU: Intel **Arc 140V** 16GB，
  driver **32.0.101.9261**（2026-11-27）；显示 1920×1080@120Hz；**HAGS on**（HwSchMode=2）；
  `HKLM\SOFTWARE\Microsoft\Windows\Dwm\OverlayTestMode` **不存在 → MPO 未被全局禁用**。
- 工具：**PresentMon 2.5.1**（`…\RivaTuner Statistics Server\Plugins\Client\PresentMonDataProvider\PresentMon-2.5.1-x64.exe`），
  `--process_name re9.exe xmx_framegen.exe --timed N --terminate_after_timed`，CSV 里 `PresentMode` 列。
  同时 `gpu-footprint\gpumon_cli.py` 1 Hz 采 `\GPU Engine(*)\Utilization Percentage`（按 pid×engine 均值，取 on 窗）。
- 流程（`run_pm_case.ps1`，持 `tmp\gpu-bench.lock`；Medium IL 用 `Start-Process` 起 xmx；每次只杀自己的 xmx PID）：
  focus re9 → PresentMon pre 3–5 s → 起 xmx（副本，v11.6 默认）→ 等「运行中」+ ≥85fps 自适应（depth3）→ settle 9 s
  → PresentMon on 10 s（re9 + xmx 两个进程）→ 杀 xmx → 还原 config。每 case 后核对 fg；**只接受整窗 fg=re9.exe 的 case**。
- 4 个有效 case（各 1 次，每窗 11 个 1 Hz PDH 样本，全 11/11 fg=re9.exe）：
  `lay1`（默认 layered=1）、`lay0`（layered=0）、`hide1`（hide=1）、`diag1`（diag=1）。
  另有 `dda1/dda2/dda3`（capture=dda）3 次 **均作废**：xmx 启动后 Windows 把前景切到 re9.exe 的另一个窗口
  （`fg=other/re9.exe hwnd_match=0`）→ focus-pause 隐藏 overlay、停 Grab → 采样窗内不是工作状态
  （`dda3` on.csv 空）；期间还有一次 DSH 变前台（DWM 7.35，明显受污染）。**DDA 的 GPU 成本待安静桌面重测**。
- 日志：每个 case 前 6 行 `[re9-degrade]` 是**启动期** depth1→depth3 探测（3 个默认 case 完全一样），
  在 `adapted=True` 后 settle 9 s 才开始测；on 窗内 `退避=0`。diag/hide 下无 degrade。

### 1.1 PDH 结果表（on 窗 11×1s 均值，单位 = GPU 3D 引擎百分点；末列 neural = NPU%）

| case | 配置 | re9 3D | xmx 3D | **dwm 3D** | xmx neural |
|---|---|---:|---:|---:|---:|
| 基线 xmx off（本轮 4 个有效 case 启动前 5 样本；与 gpu-footprint 的 0.50 一致） | — | 91.4–96.7 | 0 | **0.51–0.54** | 0 |
| `lay1` | 默认 layered=1 | 90.76 | 4.11 | **2.97** | 13.88 |
| `lay0` | layered=0 | 90.77 | 4.27 | **2.67** | 13.37 |
| `hide1` | hide=1（overlay 隐藏） | 91.09 | 4.23 | **2.66** | 13.63 |
| `diag1` | diag=1（只采集） | 95.24 | **0.00** | **2.76** | 0 |

（其他小项：27776:3d 0.43–0.57、17696:3d 0.24–0.27、1100:3d 0.20 — 与 footprint 一致；`diag1` re9 95.24 与 xmx 3D 0 说明它回到了接近原生。）

1 Hz 时间序列也对得上：`lay1` 在 xmx 启动前 DWM=0.50–0.53，xmx 起来后（WGC 会话开始）→2.9–3.1；
`diag1`（自始不 ShowWindow、不 render/present）同样 0.52→1.81→2.89，跳变只跟 WGC 会话启动同时发生。

**读法**：`diag1` 没有任何 xmx GPU 工作、没有任何 present、overlay 不显示，却仍有 DWM +2.25 pt
→ WGC 捕获 = ~2.2 pt。`hide1` 中 re9 已回 `Hardware Composed: Independent Flip`，DWM 仍 2.66 → 与 MPO/composition 无关。
`lay1` 比 `hide1` 只多 0.31 pt（约 1 个样本量级的噪声上限）→ overlay 合成 ≈0–0.3 pt。

### 1.2 PresentMon `PresentMode`（on 窗；只算 `PresentRuntime=DXGI` 的真 present 行）

| case | re9.exe | xmx_framegen.exe |
|---|---|---|
| 基线 pre（全部 4 个 case 的 pre 一致） | **Hardware Composed: Independent Flip** 100% | — |
| `lay1` | **Composed: Flip** 502 / 502 | **Hardware Composed: Independent Flip** 781（91.5%）；Hardware: Independent Flip 70；Composed: Flip 2（共 853） |
| `lay0` | **Composed: Flip** 476 / 476 | HComposed IF 803（94.1%）；H IF 48；Composed 0（共 851） |
| `hide1` | **Hardware Composed: Independent Flip** 467 / 467 | Composed: Flip 849 / 849 |
| `diag1` | **Hardware Composed: Independent Flip** 585 / 585 | **无 DXGI present 行**（只有 127 条 `PresentRuntime=Other` 记账，见下） |

⚠ PresentMon 还会输出 `PresentRuntime=Other`（`SwapChainAddress=0x0`、`SyncInterval=-1`、`MsInPresentAPI=0`）的行：
`lay1` 316、`lay0` 297、`hide1` 291、`diag1` 127 条，模式多为 `Composed: Flip/HComposed IF`。
它们**不是真 DXGI present**（可理解为 display-change/补记账）。`diag1` 的 127 条 xmx 行全是这种；
日志的「呈现 0.0 ms」+ xmx 3D≈0 + 没有 `[perf]` 也证明 diag 没走 RenderPair/present。上面的表只统计 DXGI 行。
PresentMon 帧间隔 p50（on 窗）：lay1 xmx 8.79 ms（≈114/s），re9 19.39 ms（≈52/s）；baseline pre re9 16.54 ms（≈60/s）；
diag1 re9 16.91 ms（≈59/s，说明 diag 下源没掉帧）。`MsInPresentAPI` p50 xmx≈8.1 ms（FIFO 阻塞，CPU 侧；不是 GPU 占用）。

**结论**：可见的全屏 topmost overlay 并没有「吃不到 MPO」——**xmx 自己就是 Hardware Composed: Independent Flip**；
被挤掉 MPO 的是下面的游戏（re9：HComposed IF → Composed: Flip）。这和文档的「other desktop contents on top →
DWM 可以 leverage MPO 维持 independent flip」一致：MPO 给了 overlay。`layered=0` 不改变任何一条。

## 2. 方向评估（可能收益 / 可行性）

| 方向 | 预期省 (pt) | 可行性 | 依据 / 风险 |
|---|---:|---|---|
| **WGC 帧池缩采 1280×720**（改 `CreateFreeThreaded` 的 size） | **−1.2～−1.3** | 中（需改码；质量未评） | 捕获成本 ∝ 像素：2.25pt × 921600/2150718 = 0.96pt。旧探针（CAPTURE_EFF, v10.11）：1280×720/960×540 零拷贝正常，fps 54.7/56.7（未见明显收益）、lat 66.1/61.3、drain 3.6/2.8、画质未评。720p 捕获会让**所有输出帧（含真实帧）变软**；需做质量验收/折衷分辨率（如 0.8×→省~0.4pt） |
| WGC 帧池缩采 960×540 | −1.7 | 中 | 0.53pt；质量损失最大 |
| WGC `DirtyRegionMode`（24H2+，UniversalApiContract 1245184） | 0 ~ −2.2（**RE9 运动画面预计 ≈0**） | 低-中（新 COM IFC + 脏区 accumulation） | enum: ReportOnly=0 / ReportAndRender=1（`GraphicsCaptureDirtyRegionMode`）。全屏 3D 画面几乎每像素都变 → 脏区≈整屏；只在暂停菜单/静态画面可能省。不优先 |
| WGC `MinUpdateInterval` | 0 | 易 | 只限频。当前 WGC 交付 ~56/s = 源 59/s，本来就未到 120；不是限因。默认~16ms 也与源相符 |
| MPO/DirectFlip/`WS_EX_NOREDIRECTIONBITMAP`/去 layered | ≤0.3（已拿到大部分） | 已测/不可控 | 见 §1.2：xmx 已是 HComposed IF；hide→visible 只差 0.31；layered=0 无差。DWM 的选择无法从应用侧强制 |
| present: FIFO 8 图 / 每对 2 次 / `XMX_PRESENT_QUEUE=0` / worker | 0 | — | DWM 成本对输出 fps 不敏感（footprint 1x/2x/2.6x 都 2.5–2.8；这里 diag 无 present 仍 2.76），WGC 捕获是源帧率的函数；present 是 xmx 3D（render/blit）的事，是 opt-audit/algo 的盘 |
| DDA（capture=dda） | 未知 | 低-中 | 本轮 3 次均因焦点被抢**无效**；旧数据 DDA latency 36–52ms 显著差于 WGC。要答「DDA 是否更省 DWM」需安静桌面重测 1 个 case（PDH + latency） |
| 未公开 `DwmGetDxSharedSurface` 直读窗口 shared surface | 理论 −2.2 | 低（不可维护） | 社区工具 wincapture 用它做 DWM 窗口捕获；Win11 新版本上多人报 hSurf=0/黑屏；非公开 API，崩溃/失效风险高。不建议 |
| WGC pool 10→2/3、D3D11On12→原生 D3D11 device | 0？ | — | pool 16/20 无差（旧探针）；池大小不改变每帧 DWM 拷贝；设备类型不影响 DWM 侧拷贝成本（未测，预期 0） |
| 全局禁用 MPO（OverlayTestMode=5） | 0（反可能更差） | 需重启/动系统 | 当前 MPO 正常启用；禁掉只会丢 MPO 路径。不要为省 GPU 动它 |
| **原生直出**（hide overlay、停 WGC，v11.6 level2） | **−3.2～−3.4**（WGC 2.2 + xmx3D） | 已有 | 回到原生 60fps 的路径。真正最大的「平台层省法」，但不是新收益 |

## 3. 文档/知识研究要点（带链接）

- MS [For best performance, use DXGI flip model](https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/for-best-performance--use-dxgi-flip-model)：
  DirectFlip 三种形态（同尺寸 / panel fitter / **MPO**）；「其他内容盖上来时 DWM 可以… leverage MPO to maintain the independent flip mode」。
- MS [Multiplane overlay hardware requirements](https://learn.microsoft.com/en-us/windows-hardware/drivers/display/multiplane-overlay-hardware-requirements)：MPO 平面需支持缩放/alpha/裁剪，DWM swapchain 为 plane 0。
- Special K [SwapChain Science](https://wiki.special-k.info/en/SwapChain)：`Hardware Composed: Independent Flip` = 游戏帧在独立 hardware plane 上扫出；DWM 只在 MPO 支持时能维持 independent flip。
- [ForceComposedFlip](https://github.com/fernandoenzo/ForceComposedFlip) / [punktfunk composed_flip.rs](https://git.unom.io/unom/punktfunk/src/commit/26c43c39a38223e3e010d022fbcb313720102924/crates/punktfunk-host/src/capture/composed_flip.rs)：
  **一个 1×1 topmost layered 窗口就足以让目标失去 independent-flip**（「any visible window on the output disqualifies independent-flip → DWM composites」）。
  → 我们的全屏 overlay 使 re9 失 independent-flip 是这个机制；但实测这不是 2pt 的来源。
- [CapFrameX MPO check](https://github.com/cxworld/capframex/blob/a1feff8fcf79e165ef9a8132cbef0f4255017595/scripts/MpoCheck/README.md)：
  用 PresentMon 看「overlay 在上时游戏是否还保持 hardware plane」。—— 本轮正是用 PresentMon 的 PresentMode 直接看的。
- MS [GraphicsCaptureSession.DirtyRegionMode](https://learn.microsoft.com/en-us/uwp/api/windows.graphics.capture.graphicscapturesession.dirtyregionmode) /
  [GraphicsCaptureDirtyRegionMode](https://learn.microsoft.com/en-us/uwp/api/windows.graphics.capture.graphicscapturedirtyregionmode)：
  ReportOnly=0 / ReportAndRender=1，ContractVersion UniversalApiContract 1245184（24H2+）。
- MS [GraphicsCaptureSession.MinUpdateInterval](https://learn.microsoft.com/en-us/uwp/api/windows.graphics.capture.graphicscapturesession.minupdateinterval)：只设最小送帧间隔。
- `DwmGetDxSharedSurface` 直读窗口表面：仅见社区工具（wincapture README），非公开、Win11 上失败报告多（hSurf=0/黑屏）。

## 4. 下一步（若继续，按性价比）

1. **WGC 缩采 A/B（唯一有量级）**：只改 `InitZeroCopy` 的 `CreateFreeThreaded(rtDev, fmt, kMaxTex, size)` 的 `size`
   → 1280×720，测 PDH（预期 DWM 2.7→~1.4）与质量/延迟。若质量不可接受，再试 0.8× 小步。
   ⚠ 需要顺带处理 renderer 用 capture.width()/height() 的采样缩放（旧探针说可行）。
2. 安静桌面下重测 `capture=dda` 的 GPU 成本（1 case）；若 DWM 明显少且 latency 可接受才值得谈。
3. `DirtyRegionMode`（低优先，预期 RE9 0）：先只做 IsPropertyPresent 查询日志证实可用，再决定。
4. **不建议**再投：MPO/DirectFlip 调参、layered/noredir/WDA 属性、swapchain 图数/present 模式/queue/worker、WGC pool 数。

## 5. 局限

- 每条件 1 次现场、1 Hz PDH、11 样本；条件间是「同场先后」不是严格 ABBA。但 2pt 级差（0.5 vs 2.7）远超噪声；
  0.3pt 的 overlay 合成差**只能算 ≤0.4pt 的上限，不可当作精确值**。
- 期间其他 agent 也在跑 live（lock 串行）；`dda*` 被外部 focus 切换污染作废；4 个有效 case 的 on 窗 fg 全为 re9（11/11）。
- 未改源码、未新增 env；`layered/hide/diag/capture` 均为 v11.6 已有 config 键。
- main/installed 未动：exe SHA256 两边均 `8F04FFE8791168C7…`；installed `config.ini` mtime 仍 20:52:38（layered=1,hide=0,diag=0,capture=wgc）；
  `%LOCALAPPDATA%\xmx-fp-platform\config.ini` 已还原为原样；lock 已释放、无残留 xmx（只杀过自己的 PID）。

## 6. 产物 / 复现

`tmp\opt-platform\`：
- `run_pm_case.ps1`（持锁→focus→PresentMon pre→起副本 xmx→等自适应→settle→PresentMon on→PDH→杀自己 PID→还原 config）
- `parse_pm.py`（单 case PresentMon PresentMode 分布 + PDH 末 10 样本）；`summarize_cases.py`（按 meta 时间窗聚合 → `summary.txt`）
- `raw\<case>.{pre,on}.csv`、`.mon.jsonl`、`.log`、`.meta.json`；有效 case：`lay1 lay0 hide1 diag1`；`dda1..3` 无效。
- 运行副本：`%LOCALAPPDATA%\xmx-fp-platform\`（v11.6 installed 拷贝；未动 `%LOCALAPPDATA%\xmx-framegen` 与 `xmx-framegen\`）。
- 复现一条：`pwsh -File tmp\opt-platform\run_pm_case.ps1 -Label lay1 -Pre 5 -Settle 9 -Dur 10`（需 RE9 前台）+ `py310\python\python.exe tmp\opt-platform\parse_pm.py lay1`。
