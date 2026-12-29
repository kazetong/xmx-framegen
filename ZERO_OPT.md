# ZERO_OPT — 低延时（zero）档 23.6 ms 的拆账与优化试验（2026-12-20，zero-opt）

对象：`xmx-framegen-gpu\`（`XMX_FG_BACKEND=rife_npu`，`XMX_LAT_PRESET=zero` → lag=1 / depth=1）。
**收尾 exe 仍为 `90D38225…4B5A`（源码/exe 已还原，没并任何默认改动）**；未动 main / installed。
全部 live 数据是 DDA 假窗口（`tmp\friend-pkg\auto-test\xmx_fakegame.exe` 1920×1080，`vela_lat_live.py`，每轮
7 个 2s 窗，取最后 4 个稳态窗；`XMX_LOG_VERBOSE=1`、`XMX_FOCUS_PAUSE=0`）。每轮持 `tmp\gpu-bench.lock`，runner 自取自放。

---

## 0. 先纠正一个口径：12:39 的「WGC 真游戏」其实是 DDA

`xmx-framegen.log` 第 5183–5640 行（12:39，`[fg] fg=game/zenlesszonezero.exe`，35 个窗）不是 WGC：

```
[wgc-zc] CreateForWindow 0x80070005
[capture] 零拷贝初始化失败，退回 WGC+拷贝模式
[wgc] CreateForWindow 0x80070005  … WgcCapture::Init 失败
[main] WGC 初始化失败，退回桌面复制采集（仅本次运行；config 的 capture 偏好保持 wgc）
[ifnet-npu] 异步流水线: 开启（depth=1, lag=1）
```

**所以 23.57 ms 与假窗口的 20.6 ms 是同一条 DDA 路径**（都是 `LastPresentTime → RenderPair`），
差别只是 gap（ZZZ 会话 gap 中位 7.82 vs 本轮 5.4）。本轮环境里 WGC `CreateForWindow` 仍恒
`0x80070005`，**WGC 的 `SystemRelativeTime → grab` 延迟本轮没有数字**（不能把 DDA gap 当 WGC gap 用）。
另注：`[main] 渲染 … 等帧+拿图 x ms` 是**最后一个样本**（`last_acquire_ms_`），不是窗均；
窗均要用 `[pace] 等图 avg`（= AcquireSwapImages 均耗时）或 `[npu-async] 其它`。

---

## 1. zero 档的账（本轮 zbase，4 稳态窗；单位 ms）

`[lat]` = `QpcNow − Finish 那一对在 Start 时快照的源帧 ts`；逐窗恒等式（4/4 窗闭合，≤0.01）：

> **lat = gap + copy + render**
> gap=[grab] gap avg（源帧 ts→Grab 完成）；copy=[loop2-pair] copy（WaitCopy）；
> render=[main] 渲染「单帧」（= RenderPair 墙钟，= 等图 + CB1 等栅栏 + infer + npuin/prevcopy + 录制/提交）

| win | lat avg | lat max | gap | copy | render | 等图(acq) | CB1wait | infer | npuin+prevcopy | out |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 1 | 21.62 | 38.03 | 6.20 | 6.13 | 9.29 | 3.38 | 1.93 | 3.50 | 0.98 | 120 |
| 2 | 19.25 | 32.61 | 4.33 | 6.67 | 8.24 | 2.47 | 1.74 | 3.54 | 0.60 | 119 |
| 3 | 21.15 | 36.67 | 5.79 | 5.64 | 9.71 | 4.37 | 1.34 | 3.51 | 0.85 | 121 |
| 4 | 20.04 | 32.70 | 4.95 | 6.14 | 8.95 | 3.36 | 1.61 | 3.50 | 0.88 | 120 |
| **中位** | **20.59** | **34.69** | **5.37** | **6.13** | **9.12** | **3.37** | **1.68** | **3.50** | ~0.9 | **120** |

`render` 内部（`[npu-async]`，窗 1）：`epoch 8.90 = CB1wait 1.70 + copy 0.06 + start 0.04 +
inferwait 3.46 + outcopy 0.07 + 其它 3.57`，其中 `其它 = 等图 3.38 + 真正的录制/提交 ~0.19`；
另外 `[perf]` 的 `npuin 0.2–0.5 / prevcopy 0.5–0.7` 在 epoch 之外。

- **节拍**：`iter = 16.67 ms/对` = 120 Hz FIFO，且每对 2 张 present（synth 先、真帧后）；
  worker 每次 `vkQueuePresentKHR` 阻塞 avg **7.8 ms**（242 次/2s，正好打满 120 Hz）。
  每对有用工作 `copy 6.1 + render 9.2 = 15.3`，剩下的 `sleep1 0.6–1.2 + grab 0.45 + peek 0.08` 刚好填满 16.67。
- **抖动**：窗均 lat 的 4 窗范围 19.25–21.62；单对 `lat_max` 中位 34.7（32.6–38.0）。
  抖动主要来自 gap（均 5.4，窗 max 16–22）和等图（均 3.4，max ~10）；
  CB1wait 1.3–1.9、infer 3.5 很稳。`[pace]` 窗 p90 10.1–13.2 ms（`>20ms` 0–9/241 次）。
- **12:39 ZZZ 会话（DDA，35 窗，同等 zero preset）**：lat 中位 **23.57**（p10 21.37 / p90 26.44，
  窗均 min 20.63 / max 28.14），gap 中位 7.82，CB1wait 1.29，infer 3.65，out 中位 120（min 113），drain 0。
  与 zbase 的差 ≈ gap 差（7.8−5.4≈2.4）+ 少许，其它项同量级。
- 另一轮 zbase2：lat 20.43（18.94–21.70），gap 5.22，copy 6.01，render 9.25，acq 3.94，cb1 1.33，infer 3.50。

**账的结论**：真正不可省的 infer 只有 3.5 ms + CB1wait ~1.7；**gap（DDA 交付）~5.4、
D3D11 拷贝等待 ~6.1、等交换链图 ~3.4** 是大头，而这三项里有相当部分是**显示节拍**决定的（见 §2）。

---

## 2. 试过的可压项（同期 A/B，全部 DDA 假窗口 / 每轮 14s / 4 稳态窗）

| tag | 设置 | lat_avg 中位（4 窗 min–max） | lat_max 中位 | out | drain | 结果 |
|---|---|---:|---:|---:|---|---|
| zbase | zero（control，试验 exe 默认路径=与 90D 相同） | **20.59**（19.25–21.62） | 34.69 | 120 | 0 | baseline |
| zbase2 | zero（repeat） | **20.43**（18.94–21.70） | 36.49 | 120 | 0 | baseline 稳定 |
| zearly | zero + `XMX_NPU_ACQ_EARLY=1` | 20.84（19.90–22.12） | 36.31 | 120 | 0 | 无收益 |
| zearly2 | 同上 repeat | 23.84（21.09–23.98） | 32.39 | 120 | 0 | 无收益（更差是 gap 8.0 噪声） |
| zmbox | config `present=mailbox` | 21.12（19.27–21.38） | 36.27 | 120 | 0 | 驱动 `mailbox 支持=0` → 实际仍是 FIFO（等同 control） |
| zimm | config `present=immediate` | **9.83**（9.46–10.34） | 18.93 | **150** | 0 | 不是合法 120 输出，仅证明节拍是瓶颈 |

### 2.1 `XMX_NPU_ACQ_EARLY=1`（env-gated 代码改动，试验后已还原）

思路：`AcquireSwapImages`（窗均 2.5–4.4 ms、max 10 ms）挪到 `FlowInferBegin` 之后、`FlowInferEnd`
之前，让它和 3.5 ms 的 NPU infer 并行（候选改动在 `ZERO_OPT.diff`，**仅记录，未应用**）。

实测（`[npu-async]`）：
- control：`inferwait 3.46 + 其它 3.57（其中等图 3.38）`，epoch 8.90；
- acq-early：`inferwait 0.84`，但 `等图 avg 3.38 → 6.06`，epoch 8.99 → **总时间一点没少**。
- lat：20.84 / 23.84 vs 20.59 / 20.43 → 无收益。

→ **不是 infer 挡着，是等图（显示节拍）会吸收所有被省出来的时间**：把等图提前，它就多等同样多。
默认保持原顺序；`XMX_NPU_ACQ_EARLY` 未并入（源码/exe 已回 90D38225…4B5A）。

### 2.2 `present=mailbox`（config）— 驱动不支持

日志 `[vk] present mode = FIFO (mailbox 支持=0, immediate 支持=1)` → 实际还是 FIFO，数值与 control 同。

### 2.3 `present=immediate`（config）— 只是证明节拍是瓶颈，不能采用

lat **9.83**（gap 1.83、copy 2.65、render 5.23、acq 0.01、cb1 1.07、infer 3.62），
但 **out 147–154 fps（150）**，iter 13.2–13.7 ms（不再被 120 Hz 卡住）：
`[pace]` p50 0.1 ms（一对两张几乎同刻 present）、worker 阻塞 0.2 ms、sleep1 4.7 ms。
120 Hz 屏上 150 fps = 多产 25%、DWM 只能挑着显示（synth 帧大概率被真帧顶掉）+ 可能撕裂 →
**不是可交付的 zero 档**，没改默认。

### 2.4 没做 / 排除

- `XMX_NPU_DEFER_PRESENT=1`（把 present 再拖一对）：已有默认 0（worker 开时 defer 默认关），会加 hold，未试。
- `XMX_NPU_EARLY`：depth=1 时 Start 后本来立刻 Finish，early 无意义。
- `XMX_NPU_DEPTH=2`：lag1/d2 已知 36.6 ms，不回头。
- `XMX_PRESENT_WORKER=0 / PRESENT_QUEUE=0`、换交换链张数（固定 8 张，旧 OPT_PACING 已测 4–8 无差别）未重复。
- 分数节拍/低帧逻辑：60fps 稳态下 `frames=2、acc=0、均 dt 16.7`，无异常；未动。

---

## 3. 还能往哪压（判断，供 lead 决策）

1. **zero 档的 remaining 大头是「显示节拍」**：4 窗的 15.3 ms 有用工作里，等图 3.4 ms 是纯等
   （FIFO + 每对 2 present 的 120 Hz 节奏）；immediate 全部塌缩到 9.8 ms 就是证据。
   要不破坏 120 fps/不丢 synth，就得动**呈现时序设计**（Vela zerolag 式「真帧先放、合成帧后置」/
   外推，或自写 vblank pacer 把 wait 放到采集之前）——已随 Instant 删除，本轮 40–60 min 时间盒内不做。
2. 若只想要数字：`present=immediate` 立刻 −10 ms，但 out 150 ≠ 120 Hz，synth 可能被丢，不建议当作交付档。
3. **采集侧 gap 5–8 ms 是 DDA 固有**（`LastPresentTime`→`AcquireNextFrame` 交付）；WGC 路径本轮
   `CreateForWindow` 恒 0x80070005，没有可用数据。WGC 若在真游戏上可用，其 gap（SystemRelativeTime）
   可能不同，应另测。
4. 小项（本轮没做）：`sleep1 0.6–1.2 ms` 是等下一张源帧的空闲（不是延迟）；`npuin/prevcopy ~0.9 ms` 可看
   但收益 ≤1 ms；D3D11 copy 6.1 ms 在 FIFO 稳态下也受显示节拍牵连（immediate 时只 2.65），
   即便换拷贝方式也可能被等图吸收。

---

## 4. 产物 / 复现

- `tools\zero_opt_analyze.py`：把 raw log 按 `[main] 渲染` 切窗、取末 4 稳态窗的
  gap/copy/render/acq/cb1/infer/npuin 等中位，并输出 `ZERO_OPT_data.json`。
- `ZERO_OPT_data.json`：上面所有轮 + 12:39 ZZZ 会话的统计。
- `ZERO_OPT.diff`：**仅记录**的 `XMX_NPU_ACQ_EARLY` 试改（已还原，不在当前源码）。
- `live_exp_vela\`：`zbase/zbase2/zearly/zearly2/zmbox/zimm` 的
  `*_dda_1_rife_npu.raw.log`、`.fakegame.out`、`vela_live_*.json`。
- 复现 baseline：
  `py310\python\python.exe -X utf8 xmx-framegen-gpu\tools\vela_lat_live.py --order rife_npu --seconds 14 --tag zbase --env XMX_LAT_PRESET=zero`
  （acquire-early 试验另加 `--env XMX_NPU_ACQ_EARLY=1`；需要试验 exe，现已还原）
  mailbox/immediate 试验：临时改 `xmx-framegen-gpu\config.ini` 的 `present=`，跑完即还原（已还原为 fifo）。

## 5. 收尾状态（核对过）

- `xmx-framegen-gpu\xmx_framegen.exe` = `90D38225E1C2D9C7F40F978E8540CEC06CA8D6E231CD8F8797EC943CC07A4B5A`
  （试验 exe `5AD31C55…E9BD8` 已弃；`backup-zero-opt\xmx_framegen.exe.pre` 留底同 90D）。
- 源码 hash：main `62BA28A7F14AA2488964D9535449CA4032F9D7B194707426EA290BE611A765B0`、
  vk_renderer `6FE0AA216F1C0A1D0578F70EB8736841135CF8D11555BFBF0951BB9DC753469F`（= VELA_LATENCY 版，试验改动已回退）。
- `config.ini` 原样：fg=1 lag=1 capture=wgc auto=1 mult=2 present=fifo …；无 xmx / xmx_fakegame 进程；
  `tmp\gpu-bench.lock` 不存在；ZZZ PID 1768 仍在；`xmx-framegen\xmx_framegen.exe` 与 installed 仍 `89A32923…4E36`。
- 未改 release\（开工时发现 `xmx-framegen-gpu\release\xmx_framegen.exe` 是 13:20 的 434E5B…，不是 90D；没动它）。
