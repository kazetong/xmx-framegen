# OPT_PRESENT — 可见 overlay 的 present 阻塞 / DWM 合成：窗口样式 × present 模式（opt6）

> **历史快照（原文 v9 组件报告 / opt6，2026-12-17）** — 结论仅代表当时版本；**当前 = v9，见 `README.md` §一**。
> 本文旧默认/旧 exe 已过时：**v9 已把 alpha 默认改 255**；`present=immediate` 仍非默认；defer 改 auto。保留作证据，勿按本文配当前版本。

> task-36 / present-opt · 2026-12-17 · 只改副本 **`xmx-framegen-opt6/`**（main / opt7 / opt8 / opt9 未动）。
> exe：`xmx-framegen-opt6/xmx_framegen.exe`，SHA256 **`3019EC7A3A826CA8EFF9E5F47C3E31F45C744ACEADD26AE776A0899D29AACF51`**（1,375.2 KB）
> 代码基础：main v8（`A279F3D9…`）+ opt4 的 `[perf2]` 打点（`src/main.cpp`、`src/vk_renderer.cpp/.h`，仅打点/日志，行为同 v8）
> + 本任务新增的 overlay 窗口样式 env（`src/main.cpp`，默认值 = v8 行为）。
> 数据/脚本：`tmp/opt6-present/`（`present_suite.ps1`、`run_round.ps1`、`cases3/4/5.txt`、`runs_round3/`、`runs/`=round4、`runs_round5/`、`summary_round3/4/5.*`、`round5_run.log`）。

---

## 0. 一屏结论

1. **窗口样式不是 present 阻塞的开关。** round4 干净矩阵（1920×1080，re9 前台/topmost，fg_refocus=0）：
   `alpha=255`、`wda=0`、`WS_EX_NOREDIRECTIONBITMAP`、`DWMWA_TRANSITIONS_FORCEDISABLED|EXCLUDED_FROM_PEEK|DISALLOW_PEEK`
   单独开 → **present 阻塞仍 6.0–7.3 ms/对**（BASE 4.3–5.0），fps 41.8–44.7，没有稳健收益。
   round3 里 `alpha=255` 53.8 / `NOREDIR_NL` 54.0 是**假阳性**（见 §5 污染：DSH GUI 盖住 overlay = 等效 hide）。
2. **但 `alpha=255`（不透明 layered）有一个确定收益：DWM 合成 GPU 从 7.1–7.7% → 1.7–1.9%**（= hide 的 1.8–1.9%）。
   v8 的 `alpha=254` 让 DWM 每帧全屏 blend 覆盖层，白吃 ~6 个 GPU 百分点；alpha=255 时 DWM 跳过 blend，re9 3D 从 87.5–88.5% 升到 91.8–94.4%。
   **WGC 窗口采集不受影响**（new 84–86/2s、srcEMA 42.1–42.4，与 BASE 同量级）——
   旧注释“alpha 255 → DWM 停止合成 → 采不到新帧”在 **WGC CreateForWindow** 下不成立（它抓游戏窗口自己的内容，不靠桌面合成图）。
3. **唯一达到 ≥48 fps 的配置：`present=immediate` + `XMX_OVERLAY_ALPHA=255`**（round4，单条）：
   **52.0 fps、present 阻塞 1.42 ms/对、epoch 5.42、CB1 wait 0.01、Grab 0.72、srcEMA 59.5（源回到 60）、[lat] 65/108 ms、drop 6.8%**。
   - 单开 immediate（alpha 254，opt4 PMI）= 41.9 fps / 阻塞 3.20 / Grab 10.56 → 无收益；
     单开 alpha 255（FIFO）= 41.8–42.8 fps / 阻塞 6.0–6.4 → 也无收益。→ **两者要一起用**（round5 有 alpha254+immediate 对照）。
   - **round5 是「暂停菜单」轻场景**（截图证实）：BASE 42.0 → PMI(alpha254) 51.9 → ALPHA255_PMI 57.4 / 53.1，ALPHA255(FIFO) 53.2，HIDE 48.7。
     轻场景里 immediate 或 alpha255 **各自**都能把 42→52–53；gameplay 重场景（round4）alpha255 单开不够、必须配 immediate。跨轮场景不同（HIDE round4 43.3 → round5 48.7）→ **只能同轮内比较**。
4. **HIDE=1 的 48.1 fps / 0.79 ms 在现环境未复现**（round4 gameplay HIDE=43.3 / 5.69；round5 菜单 HIDE=48.7 / 1.67）。独立 probe 证明 hide=1 确实把窗口隐藏了
   （`IsWindowVisible=False`），且 46 fps / 阻塞 2.10 / Grab 0.21 / `[loop]` 空转 635 iter/2s。
   → 可见 overlay 的代价 ≈ +3~5 fps；**6.48 ms 的 present 阻塞不能全归给“可见性”，FIFO/vsync 排队本身是大头**（immediate 才是解药）。
5. **踩坑（重要，影响所有后续实测）**：01:03 用户和 DSH 交互后，**DeepSeek Harness 窗口会抢到最前并盖住游戏**（中心 1282×822，
   `WindowFromPoint(960,540)=0x303fe Chrome_RenderWidgetHostHWND`），且最小化后 ~5 s 会自己恢复。
   修法（已写进 `present_suite.ps1`）：测试批次 `ShowWindow(DSH, SW_MINIMIZE)` + **`SetWindowPos(re9, HWND_TOPMOST)`**
   （overlay 后创建仍在其上）+ `SetForegroundWindow(re9)`，观察循环每 200 ms 轮询 `GetForegroundWindow`。
   round4/5 全部 `fg_refocus=0` 且 `[main] 输入穿透自检` 的“命中窗口”= `0x1f0e36`（re9）→ 干净样本。**命中窗口≠re9 的 run 一律作废。**
6. **建议**：① `alpha=255` 可作默认（确定省 DWM GPU ~6pt、无采集副作用；**点击穿透不变**：`WS_EX_LAYERED|WS_EX_TRANSPARENT|WS_EX_NOACTIVATE|WS_EX_TOOLWINDOW|WS_EX_TOPMOST` 都在，且 `WM_NCHITTEST→HTTRANSPARENT` 自检命中 re9）；
   ② 要 `fps ≥48` 必须把 `present` 设 `immediate`（config 现有键）**并** `XMX_OVERLAY_ALPHA=255`；immediate 有撕裂风险，建议留开关（默认仍 FIFO）而不是改默认。
7. 未做（时间不够）：present 拆成 2 次/跨轮（stagger）、present worker 线程、per-call present 阻塞拆分（现在只有每对汇总）、`layered=0` 的干净对照（round3 只有污染样本）、round4 HIDE 为何 ≠ probe/opt4（疑似 re9 topmost 改变队列行为）。

---

## 1. 实验设置

- 环境同 opt4：Core Ultra 7 258V / Arc 140V / Intel AI Boost NPU；**re9 pid 24700**（`RESIDENT EVIL requiem`，borderless 1920×1080，120 Hz，未动游戏）。
- **installed 目录跑 WGC 零拷贝**：`%LOCALAPPDATA%\xmx-framegen\xmx_present.exe`（opt6 exe 拷贝）。workspace 直接跑 CreateForWindow 是 `0x80070005`，不用。
- config 逐字节备份/恢复：`tmp/opt6-present/config.orig.ini`（SHA256 `29ceac8b…9a596`，192 B）；**每条 run 后校验**（meta.config_restored_exact 全 true；收尾 config = 29ceac8b…）。
- 串行：`tmp/gpu-bench.lock`（mkdir+owner.txt）。整组持锁（`run_round.ps1` 抢锁 → 可选 build → suite → 释放），与 npu-async / view-motion / wgc-probe 按 lock 轮转；起前确认无 `xmx*` 进程；**不 kill re9**。
- 每条 15 s；`analyze_prof.py`（opt4 同口径：2 s 窗、去首窗、中位）。
- 打点（opt4 的 `[perf2]`）：`present 调用阻塞` = Finish 里 `PresentSwapImages`（2 次 `vkQueuePresentKHR`）墙钟 / 对；`epoch` = wait+infer+录/提交；
  `Grab` = `[loop]` 采集 ms/iter 换算；`[grab]`/`[pace]`/`[lat]`/`[capture]` 原样。GPU 用 `Get-Counter` 1s 采样（含 **dwm**、re9、xmx）。
- **前景校验**（本任务加的，必须保留）：每条 meta 记录 `fg_refocus`；`[main] 输入穿透自检` 记录“命中窗口”。
  round4/5：`fg_refocus=0`、命中窗口 = `0x1f0e36`（re9）→ 有效。round2/3：`fg_refocus` 30–35 或命中 DSH → **作废**。

---

## 2. Round4 干净矩阵（1920×1080；re9 topmost；DSH 最小化；全部 fg_refocus=0）

`cases4.txt`，每条 15 s，opt6 exe `3019EC7A`。`alpha` 通过 `XMX_OVERLAY_ALPHA`；`immediate` 通过 config `present=immediate`。
（n=稳态窗数；数字为稳态 2s 窗中位。）

| case | 配置 | n | fps | srcEMA | new/2s | deliv/2s | drop% | **present阻塞** | epoch | wait | ov | loop 渲染 | loop 采集 | present blk avg/max | present p50/p90 | [lat] avg/max | DWM GPU% | re9 3D% |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| BASE | 默认 (alpha254,FIFO) | 9/10 | 40.4 | 38.7 | 82 | 95 | 13.4 | **4.31** | 7.91 | 1.80 | 3.47 | 4.27 | 2.05 | 2.15/27.7 | 6.3/34.8 | 94/119 | 7.1–7.7 | 87.5–87.8 |
| BASE2 | 默认 | 9/10 | 40.4 | 44.1 | 82 | 98 | 15.3 | **5.00** | 7.99 | 1.93 | 3.56 | 5.03 | 1.98 | 2.50/32.5 | 6.6/34.0 | 95/126 | 7.1–7.6 | 88.3–88.5 |
| ALPHA255 | alpha255,FIFO | 9/10 | 42.8 | 42.4 | 86 | 115 | 23.4 | 6.41 | 6.75 | 0.99 | 3.53 | 8.10 | 3.10 | 3.20/25.0 | 8.7/32.7 | 92/125 | **1.9** | 91.8–94.4 |
| ALPHA255_B | alpha255,FIFO | 9/10 | 41.8 | 42.1 | 84 | 110 | 24.3 | 6.00 | 7.39 | 2.15 | 3.66 | 9.58 | 3.52 | 2.98/25.2 | 8.2/32.8 | 94/128 | **1.9** | 94.2–94.3 |
| ALPHA255_WDA0 | alpha255,FIFO,wda0 | 9/10 | 42.2 | 47.6 | 85 | 112 | 22.8 | 6.01 | 7.58 | 2.16 | 3.50 | 8.58 | 3.61 | 3.01/28.6 | 7.0/31.9 | 94/119 | 1.9 | 93.4–93.7 |
| **ALPHA255_PMI** | **alpha255,immediate** | 9/10 | **52.0** | **59.5** | 104 | 112 | **6.8** | **1.42** | **5.42** | **0.01** | 3.54 | 1.37 | 0.72 | **0.71**/34.6 | **4.9/23.7** | **65/108** | 1.7–1.9 | 90.7 |
| HIDE | hide=1 | 8/9 | 43.3 | 46.1 | 88 | 104 | 15.8 | 5.69 | 6.00 | 0.68 | 3.52 | 3.70 | 1.54 | 2.84/31.2 | 6.9/30.2 | 86/124 | **1.8–1.9** | 94.1–94.3 |

- `[lat]` 列：`[lat] 源帧→present 平均/最大 ms`。ALPHA255_PMI 的 [lat] 从 94 → 65 ms，drop 19 → 6.8%，srcEMA 38.7–44.1 → 59.5（**游戏源回到 60**）。
- 对照：opt4 的 v8 BASE（4 条中位）= 41.8 fps / 阻塞 6.48 / epoch 7.37 / Grab 5.24（口径略有差异：Grab 换算方式），
  round4 BASE 40.4 / 4.31 / 7.91 → 同量级（噪声 ±1.5 fps）。
- 备注：round5 覆盖了 `runs/` 里 4 条同名（BASE/ALPHA255/ALPHA255_PMI/HIDE）的 round4 原始 log；round4 指标保留在 `summary_round4.json` / `windows_round4.csv`（其余 3 条 raw 仍在 `runs/`）。
- 点开变量：
  - **alpha 255 单开**：fps +1.4~2.4（噪声边缘），present 阻塞不变（6.0–6.4），**DWM GPU 7.5→1.9%**（确定），re9 3D +4~6pt。
  - **wda=0**：无变化（41.1 round3 污染 / 42.2 round4 alpha255 内）；WDA 不是原因。
  - **NOREDIRECTIONBITMAP**（round3，污染）：layered=1 时 42.5（无差）；layered=0+noredir 54.0 是假阳性。
  - **DWM 属性 7**（TRANSITIONS_FORCEDISABLED|EXCLUDED_FROM_PEEK|DISALLOW_PEEK，round3 污染）：41.9 → 无差。
  - **immediate + alpha254**：opt4 PMI 41.9 fps / 阻塞 3.20 / Grab 10.56（无收益）；round5 复测见 §4。
  - **immediate + alpha255**：**52.0 fps / 1.42 ms** ← 唯一 ≥48。

---

## 3. Round3（**污染样本，仅作反例**）

`cases3.txt`（8 条）：此时 DSH 会抢前台（`fg_refocus` 30–35/条；开机 hit test 命中 `0x303fe`=DSH 或 `0x10474`），
DSH 盖住屏幕中心 = 等效于把 overlay 遮住 → 个别 run 出现假高 fps。**全部作废，只用来解释“为什么一开始 alpha255 看起来有效”**：

| case | fps | present阻塞 | 说明 |
|---|---|---|---|
| BASE | 42.2 | 6.76 | 污染；与 opt4 41.8 同量级 |
| WDA0 | 41.1 | 5.84 | 无差 |
| LAYER0 | 44.7 | 7.29 | 无稳健收益（此时 DSH 覆盖 → 噪声） |
| HIDE | 42.0 | 6.25 | 污染（hide 本应更低） |
| ALPHA255 | **53.8** | 4.54 | **假阳性**（shot.png：DSH 在前台盖住游戏） |
| NOREDIR_NL（layered=0+noredir） | **54.0** | 5.08 | **假阳性**（同上） |
| NOREDIR_L（layered=1+noredir） | 42.5 | 7.08 | 无差 |
| DWM7 | 41.9 | 6.45 | 无差 |

教训：**只看 `[perf2]` 会误判**；必须同时看 (a) `GetForegroundWindow()==re9` / hit test 命中窗口, (b) 截图 / DWM GPU%。round4 里同样配置全部回落到 41.8–42.8。

---

## 4. Round5（复测 / 隔离 alpha 与 immediate）

`cases5.txt`：BASE、PMI（alpha254）、ALPHA255_PMI（×2）、ALPHA255、HIDE；setup 同 round4（re9 topmost、`fg_refocus=0` 全部）。
**但这一组时游戏停在「暂停菜单」**（`runs/*/shot.png` 证实：暂停菜单静止画面，OSD FPS 60）——不是 round4 的 gameplay 场景，
数字**不能与 gameplay 直接对比**，只作「轻场景 / 隔离 alpha 与 immediate」参考。

| case | 配置 | n | fps | srcEMA | new/2s | deliv | drop% | **present阻塞** | epoch | wait | loop渲染 | loop采集 | blk avg/max | [lat] avg/max | DWM GPU% |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| BASE | 默认 (alpha254,FIFO) | 10/11 | 42.0 | 43.2 | 84 | 102 | 16.7 | 5.04 | 7.22 | 1.24 | 4.56 | 2.32 | 2.52/27.9 | 90/155 | 7.6–8.3 |
| PMI | alpha254,immediate | 9/10 | 51.9 | 50.8 | 104 | 104 | 0.0 | 0.91 | 5.83 | 0.01 | 1.23 | 0.32 | 0.45/12.6 | 66/153 | 5.0 |
| **ALPHA255_PMI** | alpha255,immediate | 8/9 | **57.4** | 59.5 | 115 | 115 | 0.0 | **0.93** | 5.98 | 0.01 | 1.19 | 0.18 | 0.46/10.3 | 56/93 | 1.7–1.8 |
| ALPHA255_PMI_B | alpha255,immediate | 9/10 | 53.1 | 54.2 | 107 | 112 | 5.3 | 1.15 | 5.67 | 0.01 | 1.26 | 0.56 | 0.57/27.4 | 64/119 | 1.7 |
| ALPHA255 | alpha255,FIFO | 8/9 | 53.2 | 52.5 | 106 | 114 | 5.6 | 3.98 | 5.32 | 0.47 | 2.41 | 0.96 | 1.99/20.5 | 68/109 | 1.6–1.8 |
| HIDE | hide=1 | 8/9 | 48.7 | 47.4 | 98 | 101 | 0.0 | 1.67 | 5.00 | 0.01 | 0.98 | 0.10 | 0.83/14.3 | 66/97 | 1.6 |

- **DWM 证据重复（round4+round5 一致）**：alpha254 → 7.6–8.3%（BASE）或 5.0%（PMI；immediate 时 blend 略少）；**alpha255 → 1.6–1.8%**；hide → 1.6%。
  → alpha=255 把 DWM 合成 GPU 降到 hide 水平，**稳定可复现**。
- 轻场景（菜单）里 immediate（PMI 51.9）和 alpha255（FIFO 53.2）**各自**都把 42→52–53；两个一起 53.1–57.4。
  重场景（round4 gameplay）alpha255 单开只 41.8–42.8（DWM 省了但 FIFO 阻塞仍在）→ 必须 alpha255 + immediate 才 52.0。
- **不能跨轮比较**：同配置 HIDE round4 43.3 → round5 48.7（游戏暂停后场景轻了）；BASE 40.4→42.0。以后 A/B 必须同轮、同场景（固定暂停/存档点）。
- 同轮相对收益（round5 菜单）：`ALPHA255_PMI` 57.4 / `ALPHA255` 53.2 / `PMI` 51.9 / `HIDE` 48.7 / `BASE` 42.0。

---

## 5. 机制（由数据能说到什么程度）

**A. 可见 overlay 的 present 阻塞（~6.5 ms/对）不是 WS_EX_LAYERED 的 alpha blend 本身。**
- alpha 255（消除 blend）→ DWM GPU **7.5%→1.9%**（省 ~6pt，确定）；但 FIFO 下 **present 阻塞仍是 6.0–6.4 ms/对**、fps 42.8/41.8。→ blend 成本 ≈6pt GPU，但不是那 6.5 ms 的成因。
- WDA=0、NOREDIR、DWM peek attrs 都无差；`layered=0` 只有污染样本（44.7/7.29，无稳健收益）→ 不是“layered 窗口走了 DWM blt 路径”这一条能解释。
- **immediate 才把阻塞 6.4→1.4 ms**（且 wait 2.2→0.01、Grab 3.1→0.72、epoch 7.4→5.4、srcEMA→59.5）。→ 阻塞主体是 **FIFO 的呈现排队/vsync 反压**：可见（且被 DWM 合成）时，每次 `vkQueuePresentKHR` 要等合成/显示消费；隐藏窗口（probe：block 2.10、Grab 0.21）或 immediate（不等）才消失。
- opt4 的 HIDE=0.79 在现环境未完全复现（round4 HIDE 5.69，probe 2.10）；但 DWM GPU（1.8–1.9%）和 Grab（probe 0.21）证明了隐藏/不透明确实把 DWM 那条路去掉了。**推测** round4 的 re9 `HWND_TOPMOST` 改变了合成/队列路径 → HIDE 的 block 没有掉到 0.79；这也提醒 alpha255 单独只解决了 blend，不解决 FIFO 反压。

**B. 为什么 immediate 单开（alpha254）没用，而 immediate+alpha255 = 52 fps？**
- alpha254 + immediate（opt4 PMI）：block 3.20，但 **Grab 10.56**（WGC 交付慢）、srcEMA 43 → 对间隔 23.9 ms，fps 41.9。
- alpha255 + immediate（round4）：block 1.42、**Grab 0.72**、srcEMA 59.5 → 源回到 60，fps 52、drop 6.8%、[lat] 65 ms。
- 解释（与 DWM GPU 证据一致）：alpha254 时 DWM 要每帧 blend 全屏 overlay（7.5% GPU），在 120Hz 合成 + re9 吃 88% GPU 的共享 iGPU 上抢不到 deadline → WGC 帧交付慢 / 游戏被压回 40。
  immediate 让主循环不再等 FIFO，但 alpha254 的 blend 成本仍在（→Grab 10.56 的墙）；换成 alpha255 后 DWM 不再 blend（1.9%），DWM/WGC/re9 都不再互相拖，源回到 60，主循环 ~52 fps。
- **注意**：这个“alpha 必须配 immediate 才显效”只在 round4 单条 + round5 复测里验证；机制归因是**证据链推断**（DWM GPU% + Grab + srcEMA 三条同向），不是 VTune 级定位。

**C. 残留**：即使 alpha255+immediate，表现是 52 而不是 60（srcEMA 59.5）：`[pace]` present p50 4.9 / p90 23.7，仍有 24% 窗口 >12ms；且 `loopR` 换算 RenderPair ≈7.4 ms/对、Grab ≈3.9 ms/对。剩余瓶颈不在本任务范围（NPU async + copy 在 opt7；采集上限在 opt9/wgc-probe）。

---

## 6. 代码改动 / 开关 / 回滚

> **v9 更新**：alpha 默认已改为 **255**（`XMX_OVERLAY_ALPHA=254` 回退）；`present=immediate` 仍非默认；`XMX_NPU_DEFER_PRESENT` 改 auto（FIFO=1 / 非 FIFO=0）。本文默认 254 是 opt6 当时值。

**只改 `xmx-framegen-opt6/src/main.cpp`**（在 opt4 打点之上）：
- `XMX_OVERLAY_ALPHA=N`（opt6 默认 **254** = v8 行为；**v9 默认已改 255**）：layered 窗口 `SetLayeredWindowAttributes` 的 alpha（1..255）。
  **推荐 255**（不透明；DWM 不 blend；与 v8 的 254 同样保持 WS_EX_LAYERED 点击穿透）。
- `XMX_OVERLAY_NOREDIR=1`（默认 0）：`WS_EX_NOREDIRECTIONBITMAP`（0x00200000）。
- `XMX_OVERLAY_DWM=bitmask`（默认 0）：1=DWMWA_TRANSITIONS_FORCEDISABLED，2=DWMWA_EXCLUDED_FROM_PEEK，4=DWMWA_DISALLOW_PEEK。
- 另：`present=immediate` 是 config 现有键（`g_present`），本任务未改代码。
- **无 env / 默认 config 时行为 = v8**（alpha254、FIFO、WDA/layered 原样）→ 回滚 = 不设 env。
- 注意：`main.cpp` 的 `CreateOverlay` 里 alpha 原写死 254，现在由 env 读；日志 `[overlay] 窗口样式: ...` 仅在设了 DWM mask 时打印（alpha 可由 env 确认）。
- 构建：`powershell -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-opt6\build-mingw.ps1`（成功，1,375.2 KB）。

**推荐落地（给 lead 合并 v9 时）**：
1. 默认 `alpha=255`（或 WGC 下默认 255）：`SetLayeredWindowAttributes(hwnd,0,255,LWA_ALPHA)`；保留 `WS_EX_LAYERED|WS_EX_TRANSPARENT|WS_EX_NOACTIVATE|WS_EX_TOOLWINDOW|WS_EX_TOPMOST`，点击穿透与 `WM_NCHITTEST→HTTRANSPARENT` 自检不变；WGC 下不需要 WDA（但 WDA 也无害，保留）。
2. `present=immediate` 保持 config 可切；配合 alpha255 才有 fps 收益。给用户/前端的建议配置：`present=immediate` + `XMX_OVERLAY_ALPHA=255`（若做成默认，则加 env 回退 `XMX_OVERLAY_ALPHA=254` + `present=fifo`）。
3. **验证门槛**：把 `fg_refocus=0` + hit test=re9 + DWM GPU% 写进以后每轮 §验收（见 §7）。

**风险 / 未验**：
- `present=immediate` = 不等 vsync → 可能撕裂（FIFO 下无撕裂）。round4 的 ALPHA255_PMI 截图正常（1920×1080 游戏画面 + OSD FPS 60）；主观撕裂未验。
- `alpha=255` + 非 WGC（DDA 全屏）没测；DDA 依赖 WDA 排除 overlay，alpha 不影响。
- 只测 re9 1080p 一个场景；GPU 被游戏吃 88–94%。
- 仅 round4 gameplay 一条有效 PMI 样本（52.0）；round5 是暂停菜单轻场景（57.4/53.1），不能替代 gameplay 重复；fps 噪声 ±2–3。
- HIDE / `layered=0` / worker / stagger 未深挖（见 §0.7）。
- **未改** 渲染/合成/画质；`[perf2]` 打点与 opt4 相同（12 timestamp/对，影响 <0.01ms）。

---

## 7. 复现（一条命令）

```powershell
# 确保 lock 空闲；run_round.ps1 自己抢锁（含可选 -Build），suites 内做 DSH 最小化 + re9 topmost + fg 轮询
powershell -NoProfile -ExecutionPolicy Bypass -File tmp\opt6-present\run_round.ps1 `
  -CasesFile tmp\opt6-present\cases4.txt -Seconds 15 -GpuSample -Build
# 分析（先备份上一轮 summary，analyze_prof.py 会覆盖 summary_runs.*）
& py310\python\python.exe tmp\opt6-present\analyze_prof.py
```
- 手动复核 hide：`powershell -File tmp\opt6-present\probe_hide.ps1 -Hide 1`（输出 overlay `visible=False`、`[perf2]` 行、config 还原 sha）。
- `run_round.ps1` 抢锁/构建设置：`$ErrorActionPreference='Continue'` 包原生 stderr（PS5.1 2>&1 会当 ErrorRecord）。
- **坑**：`-GpuSample:$GpuSample` 传给 `powershell -File` 会被当字符串 → 用 `if` 拼参数数组（已修）。
- **坑**：DSH GUI 抢前台（§0.5）：`focus_re9.ps1` 单独用不够，必须 re9 topmost + 轮询；否则 HIDE/alpha255 会被 DSH 遮挡伪造出 54 fps。
