# Vela 低延迟三档 → 独立 RIFE-NPU 版（2026-12-20，vela-latency）

对象：`xmx-framegen-gpu\` 独立副本（`XMX_FG_BACKEND=rife_npu`，128×256 NPU_TURBO）。
**main / installed 未动**：`xmx-framegen\xmx_framegen.exe` 与
`%LOCALAPPDATA%\xmx-framegen\xmx_framegen.exe` 仍 `89A3292387577F13…4E36`；
`xmx-framegen-gpu\release\` 已镜像新 exe。全程持 `tmp\gpu-bench.lock`（runner 自取自放），
按 lead 授权停了用户 12:19 起的 `xmx_framegen` PID 17268（只停 xmx，没动 ZZZ 1768）；
收尾 config 已还原为接手时 `fg=0 lag=2 auto=1`，无残留 xmx / xmx_fakegame 进程，无锁。

**新 exe**：1,560,163 B，SHA-256
`90D38225E1C2D9C7F40F978E8540CEC06CA8D6E231CD8F8797EC943CC07A4B5A`
（改前 `F95192009D77FE38…06A746` 在 `backup-vela-latency\` 留底；`release\` 同 hash）。
selftests 重跑：cadence **PASS**、lowfps **PASS**（`vela_cadence_selftest.txt`、
`vela_lowfps_selftest.txt`）。

---

## TL;DR

1. **Vela 0.28 的 `fg_latency` 三档不是新模型、不改插帧数值数学（没有外推的证据）**：
   `latMode`（层状态 `+0x14c`）的读点分两类：① **present pacer 的等待目标/等待路径**
   （pacer `0x10ca0`，调用 `clock_gettime`/`clock_nanosleep`；公式见 §1.2）；② **生成/呈现调度
   循环里的 10+ 处 `cmp latMode,#1` 分支**（0x2955c、0x2be50、0x2c4ec、0x2c86c、0x2c938、
   0x2f530、0x33424、0x334ec、0x399e8、0x39ce4、0x3a344、0x3a3f8、0x3bed0 …）——zerolag
   （=1）还会改「这一对什么时候生成/放哪个帧」，不是纯 pacer。**我没有看到任何与 flow/t/
   模型输出数值相乘/相加的分支**（没有 xref 进 shader 参数或 flow 数学）；能确认的是
   呈现/调度层。具体每个 `==1` 分支的语义未逐条解完（时间盒）。
   三档的 pacer 目标余量是：microlag ≈ 较高余量（默认），zerolag = 余量最小（下限 1.0 ms、
   上限 2.5 ms），buffered = 余量最大（2.5–5.5 ms）。release notes v0.26 的
   “Instant (0 ms) shows every real game frame immediately … while generating motion frames on the
   NPU in the background” 说的就是这个「少 hold 真帧」的呈现时序，不是数值外推。
2. **我们的 `[lat]` 52.4 ms（现默认 lag=2/depth=2，DDA 假窗口同期 control）的构成**：
   DDA gap 4.8 + lag 滞后 1 源帧 16.7 + 异步 depth=2 的在途 1 对 16.7 + Finish 10.9（其中 infer
   3.6、其余是 acquire/CB2/present 录制提交）≈ 49–52 ms（另有 ~2–3 ms 调度/口径差）；
   **lag/depth 的「hold 量」占了 33.4 ms**，infer 只占 3.6 ms。
3. **已经并进来（可开关，默认零变化）**：
   - `lag=1` + `rife_npu` 现在可行（present worker 后）：`[lat]` **52.4 → 36.62 ms**，out 120.0、
     infer 3.55、**drain 0/0**（-15.8 ms = 去掉 1 个源帧的 lag hold）。
   - 放开了 `XMX_NPU_DEPTH=1`（原先 env clamp 只收 2..4）：`lag=1 + depth=1` →
     **`[lat]` 23.1 ms**（-13.5 ms = 去掉 depth=2 的 1 对在途 age；代价 CB1 wait 0 → 1.8 ms）。
   - 新增 Vela 风格的 **一键 env 预置 `XMX_LAT_PRESET=zero|fast|buffered`**（见 §4）：
     `zero` = lag1+depth1 → **23.41 / 23.445 ms**（14s / 20s 两次重复），out 120.0、drain 0；
     `fast` = lag1+depth2 → 36.62 ms；`buffered` = lag2+depth2 → 52.4 ms（= 现行默认）。
   - 改完默认路径回归：lag2/depth2 = 52.845 ms、out 120、drain 0（与 control 52.4 同）。
4. **没并的**：Vela zerolag 语义里「真帧先放、合成帧后置（外推 t>1）」这一半没做——
   我们的 shader 把 `t` clamp 在 `[0.05,0.95]`，且 RIFE 分支的 mask logit `log((1-t)/t)` 在
   t>1 是 log(负数)=NaN；要做外推必须改 shader + 重新做画质评测（本轮时间盒内不做，
   见 §5 为什么）。Vela 的 `VELA_ANTI_LAG` 是改游戏/DXVK/VKD3D 换链限制（我们 out-of-process
   做不到也不该做）；`lowLatJit` 是 in-layer 的 sleep 闭环（我们没有 T/2 sleep，不适用）。

---

## 1. Vela 0.28 `fg_latency` 三档的二进制证据（`libVkLayer_VELA_npufg.so`，aarch64）

工具：`py310` + `tmp\vela-py`（capstone 5.0.9 / pyelftools 0.33）；脚本 `tmp\vela_lat_dis.py`、
`tmp\vela_lat_fields*.py`、`tmp\vela_lat_range.py`、`tmp\vela_xref2.py`；完整地址见
`tmp\vela_lat_dis.out.txt`、`tmp\vela_lat_r1..r4.txt`。ELFFile: `.text` 0x6630 + 0x74d6c，
`.rodata` 0x7b3b0；`.so` 1,378,344 B（= 12-16 拉下来的 0.28 层）。

### 1.1 latMode 的落点

| 位置 | 事实 |
|---|---|
| 字符串 | `LIVE FG LATENCY MODE = %d (%s)` @0x7bae8；`microlag` @0x7bab8、`zerolag` @0x7b3b0、`buffered` @0x7b3c0 |
| 解析 | `normalize_fg_latency` @0x6d20：`zerolag`（含 `0ms`/`0`）→1、`buffered`→2、其余（含 `microlag`）→0；ini 键 `fg_latency=`/`latency_mode=`/`latency=`，env `VELA_FG_LATENCY`/`VELA_NPUFG_LATENCY` 初值 |
| 状态 | 层状态结构 `latMode` = **`+0x14c`**（int）。live 应用 @0xfd94：读 old、`[+0x150]=new`，变化就清零 `+0x2628` 等 pacing 状态并打上面那行日志（@0xfdf8）；清状态细节说明它是运行期 pacing 状态，不是画面参数 |
| 读点 | **pacer 内**：`0x10d9c`、`0x10f20`、`0x11138`、`0x11fd4`（`0x10ca0` pacer，`0x11f78` 一条队列等待路径；另有 0xe8d0 写日志/live 读）。**生成/呈现调度循环里还有 10+ 处** `cmp wX,#1` 的 zerolag 分支：0x2955c、0x2be50、0x2c4ec、0x2c86c、0x2c938、0x2f530（`latMode!=2` 布尔）、0x33424、0x334ec、0x399e8、0x39ce4、0x3a344、0x3a3f8、0x3bed0，另 0x35060/0x38860 是写 status 的 latMode 字段。**没有发现读它去改 flow/t/模型数值**（这些分支是调度） |

说明：旧分析里「zerolag=0ms 外推」是猜测；这次把 latMode 的 xref 找出来后**没有**任何
外推/flow/t 数值分支与它相关（strings 也搜不到 extrapolate/future）。三档改的是 pacing +
呈现调度；「外推」没有证据。**更正**：我最早只看了 pacer 的 4 个读点就说“全部读只有
pacer”，随后按 `#0x14c` 全量扫发现生成循环里还有上面的 10+ 处 zerolag 分支；结论
「不是外推」不变，但「只改 pacing」改为「pacing + 生成/呈现调度」。

### 1.2 pacer 的三条目标余量公式（反汇编读出来的硬数字）

`0x11138` 起：`w0=[x19+0x14c]`（latMode），`d0=[x19+0x2540]`，`d1=[x19+0x2548]`，
`d2=[x19+0x2528]`（=status 里的 `emaFrameMs`，从同一 status-writer 调用点的参数序确认）。
之后每条分支都落回 `0x11184: fadd d0,d0,d1` + clamp `[lo,hi]`（`0x1118c..0x111a0`）→ `d3`：

| latMode | 名 | 公式（ms） | clamp |
|---:|---|---|---|
| 0 | microlag（默认，「Fast ~8 ms」） | `1.25*X(0x2540) + 0.05*emaFrameMs + Y(0x2548)` | **[1.4, 3.4]** |
| 1 | zerolag（「Instant 0 ms」） | `1.10*X(0x2540) + 0.04*emaFrameMs + Y(0x2548)` | **[1.0, 2.5]** |
| 2 | buffered（「Max Smooth / 1F」） | `1.50*X(0x2540) + 0.08*emaFrameMs + Y(0x2548)` | **[2.5, 5.5]** |

（常数来自 `.rodata`：0x7efa8=1.1、0x7efb0=0.05、0x7ef98=0.04，另 0x7ef78=0.08；1.4/3.4 是
立即数 FMOV/MOVK。所有分支都加 `Y(0x2548)`——这点和我最初只读一条分支的直觉不同，已按
`0x11184` 的共同汇合修正。）
- `X(0x2540)`：pacer 状态里的一个 EMA（`0x34704..0x34788` 用 0.15/0.85 更新，旁边还有它的
  |delta| EMA；量纲 ms，具体名字未在 status 字段里暴露，不硬命名）；`Y(0x2548)`：会衰减（每次 −0.04、≥0）并在误差分支里被增减的
  「hold credit」，上限 2.5–3.4。两者具体命名未在 status 字段里暴露，故这里只给地址与行为。
- 目标 `d3` 之后：`0x111b8: d0 = d10 − d11 − d3`，与 `+0.8 / −0.3` 阈值比较（`0x11784` / `0x11810`
  分支），加减累积器 `d9=[+0x2628]`（`0x111ac` 读、多处写、上限 ~1.8–4 ms）；最后
  `clock_nanosleep`（PLT 0x6310）睡到目标。**等多久**就是这三档唯一不同的东西。
- 另外两处门控：`0x10d9c` / `0x10f20`（latMode==2 跳过一段 `realFrames>30` 后的提前分支）、
  `0x11fd4`（latMode!=2 且 `mult>2` 才走的一条等 present 队列的路径，2x 不走）。都是 pacing
  细枝末节，不碰插帧公式。

### 1.3 与 Vela release 文案对上

- v0.26.0（2026-12-12，三档首发）：**Fast (~8 ms) 默认**；**Instant (0 ms) “shows every real
  game frame immediately with zero added generation delay while generating motion frames on the
  NPU in the background”**；Max Smooth 优先最稳 pacing（3x/4x）。
- v0.27.0：修 Instant 0ms 的撕裂/150 ms 卡顿；v0.27.4：Instant 下 “generated frames are not
  skipped unnecessarily”；v0.29.0 新增的自动 Low-Latency Reflex 是另一回事（pacing/显示时序，
  不是 fg_latency 三档）。
- 所以 **「microlag ~8ms / zerolag 0ms / buffered 1F」是相对「不加插帧」的呈现延迟档位**，
  实现=目标余量 + 真帧 release 时机；`latMode` 的 0/1/2 编号与 UI 一致（0=microlag、1=zerolag、
  2=buffered）。
- 指标：`hold`（日志）/`fgHoldMs`（status）是 `now − frameEntryMs` 的**测量**（present job
  从入队到两帧 present 完的整段），不是开关；300 帧后 GPU 饱和时它自己会涨到 40–66 ms。
  `1F` 是解耦 presenter 结构（0.15.0 起），≠ latency 档。我们的 present worker 已经是
  对应的结构件，所以本轮不搬 Vela 的 present_id/WaitForPresent2（那是接游戏 swapchain 的）。

### 1.4 `VELA_ANTI_LAG` / `lowLatJit`（不可直接用，只作参考）

- `VELA_ANTI_LAG=1`：启动时注入 `DXVK_CONFIG`（`dxgi.maxFrameLatency=2`、`d3d9.maxFrameLatency=2`、
  `dxvk.latencySleep=True`、关 NV low-latency2…）、`VKD3D_SWAPCHAIN_LATENCY_FRAMES=2`、
  UE `OneFrameThreadLag=0` 等，要重启游戏、改的是**游戏的 swapchain/驱动队列**——
  out-of-process overlay 做不了，也不该做（我们改不到游戏的 present 队列）。
- `VELA_NPUFG_LOWLAT_JIT`（默认开，15.6 源码有）：in-layer 的闭环 —— `emaGpuQueueMs>0 &&
  !lowFpsBypass && realFrames>30` 时 `targetQ=emaFrameMs*0.72`，`err>1.5` 就
  `jitCtrlMs += min(err*0.18,1.5)`，`err<−1.0` 回落，`nanosleep(jitCtrlMs)`（上限
  `min(18, emaFrameMs*0.55)`）；`VELA_ANTI_LAG` 开了就跳过避免双 pacing。0.28 的 pacing 更像
  §1.2 的目标余量了（`lowLat=1` 在 ACTIVE 里是能力位，不随档变）。
- **可借鉴的只有思路**：用**实测** GPU 等待/抖动来动态定余量。我们对应的是固定
  `XMX_NPU_DEPTH`：轻载时 CB1wait≈0 才敢 depth=1（本轮 1.8 ms wait、out 120 稳），
  重载（GPU 饱和）应回调 depth=2。本轮没做自适应（没有 ZZZ WGC 真游戏来验阈）。

---

## 2. 我们的 `[lat]` 账（现默认 lag=2 / depth=2，DDA 假窗口）

`[lat]`（main.cpp 3145–3157）= `QpcNow − 该 pair 在 Start 时快照的源帧时间戳`，在
`RenderPair` 返回后取；**口径到 present 提交返回，不含 scanout/合成器**。
拆法（`live_exp_vela\vela_live_ctl_lag2`，4 个稳态 2s 窗的中位）：

| 项 | 值 | 说明 |
|---|---:|---|
| DDA gap | **4.8 ms** | `LastPresentTime → Grab 完成`（`[grab] gap avg`；DDA 管道固有，WGC 不同） |
| lag hold | **16.7 ms** | `lag=2 ⇒ (lag−1)=1` 个源帧（60Hz） |
| depth age | **16.7 ms** | depth=2：Start 后隔 1 对才 Finish（日志 `提交→wait 16.6–16.7 ms`） |
| Finish 时长 | **10.9 ms** | CB1wait 0.5 + infer 3.6 + memcpy 0.2 + 其它(CB2/acquire/present 录制/提交) 6–10（`[npu-async]`）；`[perf] epoch` 14.3 是 Finish 的 CPU 段 |
| **计** | **≈49–52** | 观测 `[lat]` **52.4**（窗口中位 52.02–52.80）；余 ~2–3 ms 是调度/时钟口径 |

- 用现版日志交叉验证：`[main] 渲染` 的「呈现 ~10.9」= Finish，单帧 = 同；`infer 3.6` 很小 →
  **瓶颈不是 NPU，是 hold（lag+depth）**。lag=1 时每项：gap 5.2 + 0 + 16.7 + 8.35 ≈ 30.7 对
  观测 **36.62**；depth=1 时 0 + 8.8，观测 **23.1**（各项相加比观测少 ~4–6 ms，是
  `[grab]`/`[perf]` 窗口边界与四舍五入，不改变比例）。→ 想压延迟，**先砍 lag，再砍 depth**。
- 对比：改前 `RIFE_NPU_EXP` 的 58.41 ms 是 auto=1/假窗口前台那轮的 gap ~9.5；本轮同口径
  control 52.4 是 gap 4.8，属于 DDA 波动，**所以只同轮 A/B 比**（下表）。

---

## 3. 本轮 live A/B（DDA 假窗口，rife_npu，XMX_LOG_VERBOSE=1）

方法：`tools\vela_lat_live.py`（= `rife_live_npu.py` + `--tag/--env/outdir=live_exp_vela` +
`XMX_FOCUS_PAUSE=0`）。假窗口 = `tmp\friend-pkg\auto-test\xmx_fakegame.exe` 1920×1080 60fps
（自身 paint 59.5–59.7）。config：`fg=1 mult=2 capture=wgc present=fifo lag=<n>`，
`auto=0 window=XMX Fake Game Live`（用户 ZZZ 1768 在跑，前台常被它占→用显式目标+关失焦暂停），
`XMX_FG_BACKEND=rife_npu`；WGC 在本机照旧 0x80070005 → DDA。每轮取最后 4 个 2s 稳态窗。
`/` 分隔的两数是两次重复（zero preset 14s / 20s）。

| tag | lag | depth | 怎么开 | out fps | infer ms | epoch ms | CB1wait | **lat_avg ms（窗中位，min–max）** | drain | gap ms |
|---|---:|---:|---|---:|---:|---:|---:|---|---:|---:|
| ctl_lag2 | 2 | 2 | 无 env（control） | 120.5 | 3.61 | 14.3 | 0.5 | **52.40**（52.02–52.80） | 0/0 | 4.8 |
| fake_lag1 | 1 | 2 | config lag=1 | 120.0 | 3.55 | 8.79 | 0.0 | **36.62**（35.68–36.73） | 0/0 | 5.2 |
| fake_lag1_d1b | 1 | 1 | lag=1 + `XMX_NPU_DEPTH=1` | 120.0 | 3.49 | 9.91 | 1.78 | **23.10**（21.18–23.79） | 0/0 | 7.7 |
| fake_preset_zero | 1 | 1 | `XMX_LAT_PRESET=zero` | 120.0 | 3.49 | 9.64 | 1.72 | **23.41**（20.95–23.59） | 0/0 | 5.9 |
| fake_preset_zero_r2 (20s) | 1 | 1 | 同上 repeat | 120.0 | 3.51 | 9.83 | 1.68 | **23.45**（22.33–23.83） | 0/0 | 7.7 |
| fake_default_after | 2 | 2 | 无 env（改完回归） | 120.0 | 3.60 | 14.43 | 0.0 | **52.85**（50.12–54.12） | 0/0 | 5.6 |

- 全部轮：render 60.0、out 120.0、**drain 0/0**、无 backoff/guard、无重建；`error_count` 3 恒为
  已知 WGC 0x80070005 回退三行（`[capture] 零拷贝初始化失败`…）。`fg_ok`：lag1 起多轮 129/0
  （假窗口拿到前台）；ctl_lag2 是 fg_bad 129（显式目标+暂停关），改完的 default_after 是
  fg_ok 92 → 52.85 vs 52.40 一致，排除了前台因素。
- 旁证（**不计入上表**）：第一次 `lag=1` 用 auto=1 跑，auto-target 选中了用户正在跑的
  `zenlesszonezero.exe`（日志 `[fg] fg=game/zenlesszonezero.exe hwnd_match=1`）：out 120.0、
  infer 3.8、`[lat]` **36.1**、drain 0（`live_exp_vela\vela_live_lag1.json`）。之后我都改
  `auto=0 window=XMX Fake Game Live`，不再碰 ZZZ。
- 一次有效但作废的深度试验：改 `depth` clamp 之前传 `XMX_NPU_DEPTH=1` 被旧代码 clamp 成 2
  （日志 `depth=2, lag=1`），得到 39.97 ms——只是 lag1/d2 的噪声；已不列。改后日志
  `depth=1, lag=1` 才生效（23.10）。
- 局限：DDA 假窗口（本机 WGC 从 workspace 起恒 0x80070005，同 `RIFE_LIVE_EXP.md`），不是
  WGC/真游戏；每档 1–2 轮、4 个稳态窗，无随机化；**画质未重测**（本轮没改 shader/模型，图像
  数学不变，仅时序）。**建议用户在 ZZZ WGC 上再确认 lag=1/depth=1 的实际手感/稳定性**。

---

## 4. 改了什么（`VELA_LATENCY.diff`，3 个文件，默认零变化）

1. `src\vk_renderer.cpp`（+3 −1）：`XMX_NPU_DEPTH` 的接受范围 `2..4` → **`1..4`**
   （默认 `d` 仍从 2 起；不设 env 行为不变）。depth=1 时每对 `StartNpuPair` 后
   `q_n(=1) > depth−1(=0)` → 立刻 `FinishOneNpuPair`，**没有在途 age**，代价是每次等
   CB1 fence（这轮 1.7–2.2 ms）。
2. `src\main.cpp`（+23）：`LoadConfig` 后读 `XMX_LAT_PRESET`（仅显式设 env 时）：
   - `zero` / `zerolag` / `instant` / `0` → `g_lag=1`，且若没显式 `XMX_NPU_DEPTH` 则
     `_putenv_s("XMX_NPU_DEPTH","1")`；
   - `fast` / `microlag` → `lag=1`，depth 默认 2；
   - `buffered` / `smooth` / `1f` → `lag=2`，depth 默认 2（= 现行默认）。
   `XMX_NPU_DEPTH` 已显式设则永远优先。打日志
   `[latency] XMX_LAT_PRESET=zero → lag=1, XMX_NPU_DEPTH 默认=1…`。
   （这是 Vela 命名的一键对照；不是 Vela 的实现。注意 preset 改的是内存里 `g_lag`，
   若该次运行里 xmx 的 SaveConfig 写盘，可能把 lag 写回 config —— 副本既有行为。）
3. 新增 `tools\vela_lat_live.py`（`rife_live_npu.py` 的副本 + `--tag`、`--env K=V` 透传、
   `live_exp_vela` 输出目录、`XMX_FOCUS_PAUSE=0`）。`tools\rife_live_npu.py` 未改。

**怎么用**（独立副本，不改 main/installed）：
```powershell
$env:XMX_FG_BACKEND='rife_npu'
$env:XMX_LAT_PRESET='zero'        # 实测 23.4 ms；fast=36.6；buffered/不设=52.4
.\xmx_framegen-gpu\xmx_framegen.exe
# 等价细调：config lag=1 + $env:XMX_NPU_DEPTH='1'（或 lag=1 + depth=2 → 36.6）
```
日志确认：`[latency] XMX_LAT_PRESET=zero → lag=1, XMX_NPU_DEPTH 默认=1`、
`[ifnet-npu] 异步流水线: 开启（depth=1, lag=1）`。
**默认（不设 env、config lag=2）不变**：depth=2、lag=2、`[lat]` 52.85（回归已测）。

备份：`backup-vela-latency\`（改前 exe `F95192…`、`main.cpp` `702C1B78…`、
`vk_renderer.cpp` `8102168C…`、`config.handoff.ini`）。新源 hash：main `62BA28A7…`、
vk_renderer `6FE0AA21…`；diff `F87E9D62…`。

---

## 5. 为什么没做 Vela zerolag 的「真帧先放 / 合成帧后置 / 外推」

- 我们现在的 present 顺序（`RecordPresentCommands` 2549–2590）是**合成帧先（t=0.5…）、真帧最后
  （use_flow=0, t=1）** 同一 batch。Vela 的 Instant = 真帧立刻放，生成帧后台慢慢来；要照搬，
  要么把真帧先画（改成 `idx[0]` 真帧、后面合成帧），要么按 t>1 外推。前者会让显示序列变成
  `…, cur, mid(prev,cur), …` = **时间倒流**（实际观感是倒退/重复）；后者才是对的方向，但
  `shaders\interp.frag` 的 RIFE 分支 `tt=clamp(pc.t,0.05,0.95)` 且 mask logit 校正
  `lg += log((1-tt)/tt)` 在 tt>1 是 log(负)=NaN，flow 缩放 `fk.y=clamp((1-tt)*2,0,4)` 也把
  负数截成 0。**要外推得改 shader + 重新做 14-case 画质评测 + 真游戏验证**，不在本轮
  40–60 min 时间盒内，不敢瞎改（而且我们的 `[lat]` 口径只到提交返回，改 order 也测不出来，
  要另做显示时序的测量）。
- 下一个可做的（留给后续）：按 Vela §1.2 的「用实测 GPU 等待/抖动定余量」做自适应
  depth（轻载 depth1/重载 depth2），门槛用日志里的 `CB1wait`（本轮 depth1 是 1.7–2.2 ms，
  CB1wait 大就升 depth2）；以及有 WGC 真游戏机会时测 23.4 ms 档的手感/画质。

---

## 6. 产物 / 收尾

- `VELA_LATENCY.md`（本文）、`VELA_LATENCY.diff`、`VELA_LATENCY_data.json`（各轮摘要机器可读）。
- `live_exp_vela\vela_live_{ctl_lag2,fake_lag1,fake_lag1_d1b,fake_preset_zero,fake_preset_zero_r2,fake_default_after}.json`
  + 同名 `*_dda_1_rife_npu.raw.log` / `.fakegame.out`；`vela_live_lag1.json`（ZZZ 旁证）。
- `backup-vela-latency\`、`tools\vela_lat_live.py`、`vela_cadence_selftest.txt`、
  `vela_lowfps_selftest.txt`。
- 收尾：config.ini = 接手原样（`fg=0 stats=1 mult=2 xmx=1 ifnet=1 npu=1 layered=1 wda=1
  hide=0 copy=1 mutex=1 plaincopy=0 capture=wgc diag=0 bench=0 present=fifo lag=2 auto=1`，
  无 window 行）；无 xmx/xmx_fakegame 进程；`tmp\gpu-bench.lock` 不存在；
  `xmx-framegen\xmx_framegen.exe` 与 installed exe 仍 `89A32923…4E36`。
  `xmx-framegen-gpu\release\xmx_framegen.exe` 已换成新 exe（`90D38225…`）。
