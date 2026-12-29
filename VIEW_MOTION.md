# VIEW_MOTION.md — 转视角「帧与帧衔接不线性/跳动」专项（task-38）

> **历史快照（原文 v9 组件报告 / opt8，2026-12-17）** — 结论仅代表当时版本；**当前 = v9，见 `README.md` §一**。
> 本文旧默认/旧 exe 已过时：v9 合入 `XMX_T_MODE=3` 并**修正 `SynthTBase=0`**（t0=1−D/T̄）；span_guard/view trace 未合并；默认 3。保留作证据，勿按本文配当前版本。

- 作者：view-motion（task-38）；时间：2026-12-17 01:17
- 对象：main v8（exe SHA256 `A279F3D9…CF6C`，未改），实测 exe = opt8 `xmx-framegen-opt8/xmx_framegen.exe`（SHA256 `F037D9DC…C127`）
- 现状：1080p borderless（120 Hz），源 41–44 fps，`mult=2` → 输出 82 fps，WGC 零拷贝，NPU IFRNet async，drain 丢 17–28%
- 产物：本文件 + `tmp/opt-view/opt8_view_motion.diff`（opt8 相对 main 的完整 diff）+ `runs/<case>/log.txt`（5 例 × 12 s 实测）+ `summary.json` / `analyze_all.txt`
- **TL;DR**：主因不是「t 用真实 dt」这件事本身，而是 `t_step = D/dt` 把合成帧永远放在「prev 之后 D=8.33 ms」——但一对 2 帧是 burst 进 FIFO、相邻两个 vsync 显示（synth→cur 间隔 D），prev→synth 的显示间隔约 `T̄−D≈16 ms`。于是每对都是 **先 ~0.5x 慢半拍、再猛跳进真实帧**：dt=16.7→1.0x，dt=33.3→**3.0x**，dt=50→**5.0x**。drain 让 42–48% 的对 dt>24 ms，t 主区间在 0.11–0.53 跳（0.5/0.25/0.17…；偶发 0.81 来自 ~10 ms 短 dt），转视角时就是「慢、猛跳、慢、猛跳」。
  改法（opt8 已实现 + 实测）：**t 用「对节拍」而不是本对 dt**：`t = 1 − D/T̄`（T̄ = RenderPair 调用间隔 EMA ≈ 源对周期 24–26 ms → t≈0.66–0.69），使 prev→synth 与 synth→cur 两步速度相等（`XMX_T_MODE=3`）。代理仿真：速度 CV **0.92→0.41**、对内速度比 p90 **7.85→1.00**、离群帧 **66%→4%**；不降输出帧数（仍 2x/82 fps）、零额外 GPU 成本。
  跨度保护（dt>24→frames=1 直通）实测 **输出 77–91 → 54–58 fps（−28%）**，线性度并不比 mode3 好 → **不建议默认开**。

---

## 0. 结论先行

1. **当前公式的数字账（解析，不依赖实测）**：`t_step = D / dt`（`FrameTimeStep`，`vk_renderer.cpp:2153`；`main.cpp:1331-1363` 传真实源帧间隔）⇒ 合成帧内容位置 `t·dt = D = 8.33 ms`，与 dt 无关。显示端是「一对 2 帧在 Finish 里背靠背 present」：`[pace] present 间隔` p50 5–9 ms（对内）、p90 31–37 ms（对间）→ 对内两帧占相邻 vsync（间隔 D），对间空 `G≈T̄−D≈16 ms`。因此每条 hop 的内容速度：
   - `prev→synth = D/G ≈ 0.52x`（**恒定慢半拍**，每一对都如此）
   - `synth→cur = (dt−D)/D`：dt=16.7→**1.00x**；25→**2.00x**；33.3→**3.00x**；50→**5.00x**；>60→**6–8x**
   → 只要这一对跨了 2–3 个源帧（drain），就是「0.5x → 3–5x」的双拍；转视角时大位移把 3–5x 的速度差放大成明显跳动。
2. **t 确实在跳，但「固定 0.5」不是解**：实测 trace（3 个非 guard 例，n≈480 对/例）`dt>24 ms` 占 **42–48%**；`dt≤20` 约 50%、`20–40` 约 36%、`>40` 约 12%。当前 t 值 ≈ 0.5（dt≈16.7）、0.33（25）、0.25（33.3）、0.20（41.7）、0.17（50），最小 0.11。固定 0.5 的代理 CV=0.55（仍 37% 离群帧），比现状好但比 mode3（0.41 / 4.4%）差很多。
3. **正解 = 把 t 对齐到「一对的显示节拍」**：`t = 1 − D/T̄`（T̄=对周期 EMA）。两条 hop 都等于「这一对的平均速度」：dt=16.7→0.68x/0.68x，33.3→1.36x/1.36x，50→2.04x/2.04x。**对内不再有速度跳变**（intra-pair ratio = 1.00）；剩下的 0.68↔1.36↔2.04 变速只发生在「对边界」，是 2 帧/对 + 源 dt 不齐的物理下限。无 drain 稳态（60→120，dt≈16.7）时 `t=1−D/T̄=0.5`，**与现行为完全重合**，零回归风险。
4. **112×64 大位移 flow 是第二嫌疑（已量化，未做视觉 A/B）**：相机转动窗口里每对最大 |flow| = **p50 22–39 px / p90 68–76 px / max 137–201 px**（屏幕 px）；按 17.14×16.875 px/格 ≈ **1.3–2.3 格中位 / 4–8 格 p90–max**（112×64 网格；静止窗口全部 <8 px）。IFRNet 分支对 t=.5 的输出做线性流外推 + A2 mask 重加权，**没有**大位移/前向一致性兜底；flow 差 1 格就错 17 px。它会把 mode3 已经修好的节奏再叠加错位/鬼影，建议下一步做「flow 超阈 → 本对直通」的 A/B，而不是现在默认开。
5. **跨度保护（dt>24ms → frames=1）实测代价大、收益不明确**：`guard24` 42% 的对被直通（mean frames/pair 1.58），输出 **77–91 → 54–58 fps**；仿真 CV .43（≈end 的 .43），并不比不带 guard 的 mode3（.41）好，还丢帧。`equal+guard` 也仅 CV .50（其 dt 序列）/ 输出 55–67 fps。→ **不默认开**；只作对照/应急开关保留。

---

## 1. 现场数据

### 1.1 源间隔 / t（v8 日志 + opt8 实测）

| 来源 | dt p50 | dt avg | dt>24 占比 | mean t（trace） | 备注 |
|---|---|---|---|---|---|
| v8 旧日志（snapshot 157–162 窗） | 16.7–25.0 | 22.3–25.9 | — | 0.366–0.416 | p90 33.3 / p99 50.0；EMA 误差 avg 25–41% |
| opt8 base 12s（496 对） | 18.3 | 24.6 | 42% | 0.386（t 实测 mean） | t min 0.11 / max 0.81 |
| opt8 end 12s（494 对） | 20.7 | 25.0 | 48% | 0.623（实测 mean） | mode1 |
| opt8 equal 12s（478 对） | 19.8 | 25.6 | 46% | 0.672（实测 mean） | mode3 |
| opt8 guard24（435 对） | 18.6 | 25.3 | 42% | — | frames=1 占 184/435=42% |
| opt8 eq_guard24（474 对） | 17.9 | 25.1 | 42% | — | frames=1 占 199/474=42% |

- dt 分布（base 6 窗合并 490 对、可算 dt 的 488 对）：`≤20ms 269 (55%) / 20–40ms 170 (35%) / >40ms 49 (10%)`；end、equal 类似（49–50% / 35–39% / 12–14%）。
- drain 实际丢帧（`[grab]` 窗内）：base 16–23 帧/2s（新帧 80–91）→ **17–22%**；旧日志 9–31 帧/2s（17–28%）。
- 120 Hz 下 `D=8.333 ms`：当前 `t_step = D/dt` 的取值 → dt 16.7→.50、25→.333、33.3→.25、41.7→.20、50→.167、78.6→.106（clamp 下限 .05）。
- `[pace] t` 日志的 `t_step avg`（0.37–0.42）是窗口平均，掩盖了 0.10–0.53 的逐对跳变；`[view-trace]`（opt8 新加）才有逐对值。

### 1.2 present 形态（burst）

- `[pace] present 间隔 ms`（base）：avg 12.4–12.6 / p50 6.5–8.6 / p90 30.9–33.6；`<4/4–10` 桶 ≈ 80–95 / 160，`20–40` 桶 ≈ 43→34 / 160。
- 即：同一对的两次 `vkQueuePresentKHR` 背靠背（<10 ms），下一对在 20–40 ms 后才 present。FIFO 下 → 同一对两帧落在相邻 vsync（D≈8.33），对间有空 vsync（平均 G≈T̄−D≈16 ms）。
- 不能从 `[pace] present` 直接读「显示端实际间隔」（它是 CPU 调用时刻）；本报告用 `D`+`G=T̄−D` 的一阶显示模型做代理仿真，见 §3。

### 1.3 flow 幅度（opt8 `[view]`，从 out4 CPU 侧 7168 格算每对 max|flow0|,|flow1|，换成 1080p px）

| 窗口（相机在转） | flow p50 | p90 | max | >24 px | >64 px |
|---|---|---|---|---|---|
| base 窗 4 | 12.6 | 64.7 | 114.4 | 32/80 (40%) | 9/80 (11%) |
| base 窗 5 | 21.5 | 42.6 | 75.2 | 41/91 (45%) | 1/91 (1%) |
| base 窗 6 | 35.1 | 72.1 | 137.5 | 56/82 (68%) | 12/82 (15%) |
| end 窗 5 | 39.3 | 75.6 | 89.8 | 62/79 (78%) | 14/79 (18%) |
| end 窗 6 | 35.9 | 71.3 | 76.4 | 56/79 (71%) | 10/79 (13%) |
| equal（基本静止；首窗 1 对 171.7px 离群） | 3.8 | 4.6 | 5.4* | 0 | 0* |

- 1 格 = `1920/112=17.14 px`（x）、`1080/64=16.875 px`（y）。上表 p50 22–39 px ≈ **1.3–2.3 格**，p90 68–76 px ≈ **4 格**，max 137–201 px ≈ **8–12 格**。
- 静止例子（equal）全 <8 px，说明本指标能区分「转视角」与「静止」。**转视角时 40–78% 的对 >24 px、11–18% 的对 >64 px** → 112×64 flow 的精度/范围确实是转视角时的现实风险（但缺少「flow 错多少」的 GT，未量化成位移误差）。
- 现有保护：IFRNet 分支（`interp.frag` pad==2）有 A1 ring-clamp、A2 mask odds 重加权、A3 静态早退、A5 mask sharp；**没有**块匹配分支的「大位移压向 cur」「前后向一致性」「flow_dev」；flow 按 `2t / 2(1−t)` 线性外推，t 越大外推倍数越大。
- 质量探针（`tmp/opt-ideas/quality.md`，1080p GT shift013）支持「t 增大时 A2 reweight 必要且有益」：t=.585 现状 29.22 dB、+reweight → +0.15 dB；t=.65 +0.59 dB；t=.75 +1.94 dB。mode3 的 t≈.66–.69 正落在这个区间（A2 默认开），理论上不劣化、反而应获益。

---

## 2. 根因判断

### A. 主因（确定，公式级）：`t=D/dt` 与 burst 显示节拍错位 → 每对「0.5x 慢半拍 + 3–5x 猛跳」

- 代码：`main.cpp:1331-1363` 用本对真实 `dt`（slot 连续才用，异常回退 EMA）；`vk_renderer.cpp:2153-2157` `t_step=D/src_interval`；`RecordPresentCommands` 2x 时 `t=t_base+t_step`（`vk_renderer.cpp:2054-2093`）。
- 内容增量：prev→synth = `t·dt = D = 8.33 ms`（恒定，不管 dt）；synth→cur = `dt−D`。
- 显示增量：prev（上一对的 cur）→synth ≈ `G=T̄−D≈16 ms`；synth→cur ≈ `D=8.33 ms`。
- ⇒ 速度：**0.52x（恒定）→ (dt−D)/D**。dt=16.7 时 1.0x 尚可；drain 后 dt=33.3/50 → **3x/5x**。这不是 t 抖动的随机噪声，而是每一对都「慢—快」的结构性双拍；对间 dt 抖动（16.7↔33↔50）让 3x/5x 交替出现，转视角时位移大 → 非常显眼。
- 这也解释了为什么「t 用真实 dt」反而更糟的直觉是错的：真实 dt 只让第一跳恒等于 D；让第二跳暴露 `(dt−D)/D`。真正要对齐的是**显示节拍**，不是本对源间隔。

### B. 次因（确定，物理限制）：drain 使对跨度 16.7/33/50 交替，2 帧/对装不下线性内容

- 42–48% 的对 dt>24 ms。2 帧/对、显示 D=8.33 固定 → 每对平均内容速度 = dt/T̄：0.68x/1.36x/2.04x。无论 t 怎么取，**对平均速度和 dt 成正比**（这是不可消除的）。能做的只是「对内匀速」→ 让两次 hop（prev→synth、synth→cur）速度相等（mode3 恰好做到）；或减少帧数（guard，代价见 §4）。
- 另一个方向（未做、改动大）：时间驱动调度——按「当前墙钟相对 prev 源帧时间戳」算 t，并控制 present 时刻（一帧一 vsync / 用实测 display 时间）。这需要显示端反馈，属于 `pacing.md` 的 P3/H2 范畴。

### C. 放大因素（强嫌疑，未做视觉验证）：大位移 flow 112×64 / 17px 量化

- 转视角时 flow p50 22–39 px、p90 68–76 px（§1.3），17px 一格的场 + 17× 双线性放大 + 每对独立推理 → flow/mask 误差直接是 17–34 px 级错位；t=.25→.75 时外推倍数从 0.5×→1.5×，误差同样放大 3 倍。
- 但 12 s 的 5 例里流量与 t mode 强混淆（base/end 在转、equal/guard 静止），**无法从本次数据判断 flow 对「跳」贡献多少**。建议先保留 `[view]` flow 指标，后续在用户转视角时对「大 flow 直通」做 A/B（见 §5）。
- 其它观感项（质量 C 档已覆盖，未在本专项重复验证）：112×64 flow/mask 边缘 17px 软边、合成帧 bilinear warp 比真帧软、res 低频等。

---

## 3. 线性度代理仿真（可复现：`analyze_view.py`）

显示模型（一阶，已写进脚本）：每对 = 2 帧相邻 vsync（间隙 D=8.333）；对间间隙 `G=T̄−D`（T̄=该 trace 的平均 dt，守恒：Σ内容=Σ显示）；frames=1 的对 = 1 帧、间隙 T̄。
速度定义 `s = content_step / display_gap`；指标：
- **CV** = 所有输出帧速度的标准差/均值（越小越线性）；**bad%** = 速度落在 0.55×–1.8× 均值之外的帧占比；**intra_p90** = 对内两步速度比（max/min）的 p90（1.00=对内绝对匀速）；**p90/max** = 速度 p90/最大。
- 输入：3 条非 guard trace 的逐对 dt（base/end/equal，各 ~480 对），其 `[view-trace]` 为实测 t；仿真对同一 dt 序列重放不同 t 策略。

| 策略 | t 定义 | CV | bad% | intra_p90 | 速度 p90 | 速度 max |
|---|---|---|---|---|---|---|
| **current（v8）** | `D/dt` | **0.92** | **66.4%** | **7.85** | 3.10 | 8.43 |
| end（mode1） | `1−D/dt` | 0.43 | 26.1% | 2.05 | 1.54 | 4.29 |
| **equal（mode3）** | `1−D/T̄` | **0.41** | **4.4%** | **1.00** | 1.62 | 3.18 |
| fixed05（mode2） | `0.5` | 0.55 | 36.9% | 2.02 | 2.05 | 4.71 |
| firstgap（对照） | `(T̄−D)/dt` | 0.84 | 41.5% | 9.41 | 2.08 | 7.46 |
| current/g24（guard） | `D/dt`, dt>24→1 帧 | 0.43 | 39.6% | 2.55 | 1.50 | 3.18 |
| end/g24 | `1−D/dt`, dt>24→1 帧 | 0.41 | 25.2% | 2.02 | 1.43 | 3.18 |
| equal/g24 | `1−D/T̄`, dt>24→1 帧 | 0.41 | 7.7% | 1.00 | 1.43 | 3.18 |

- **equal 是唯一把「对内速度比」压到 1.00 的**（对每一对，两次 hop 速度相同）且 bad% 最低。max 3.18 出现在极少数 dt>~60 ms 的对（平均速度本身 2.5x+，2 帧装不下，属物理下限）。
- 具体例子（T̄=24.7，G=16.4）：dt=33.3 → current `t=.25`：0.51x→**3.00x**；end `.75`：1.53x→1.00x；**equal `.66`：1.35x→1.35x**。dt=50 → current 0.51x→**5.00x**；equal `.66`：2.02x→2.02x。
- 例：base trace 前 14 对 dt = 0, 0, 33.3, 33.3, 16.7, 25.0, 16.7, 33.3, 16.7, 16.7, 16.7, 33.3, 16.7, 41.7；对应 t=.525,.25,.25,.25,.5,.333,.5,.25,.5,.5,.5,.25,.5,.2。可见 t 的「抖动」就是 dt 的镜像（不是 EMA 的错，v8 已修成真实 dt）。

---

## 4. opt8 实现 + 实测

### 4.1 代码改动（仅 `xmx-framegen-opt8/`；main 未动；无 shader 改动）

| 文件 | 改动 |
|---|---|
| `src/vk_renderer.h` | `set_t_mode` / `cur_t_step`；`ViewFlowStats`+`take_view_flow`；`t_mode_`、`view_flow_max_px_`、`SynthTBase` 声明 |
| `src/vk_renderer.cpp` | `FrameTimeStep`：mode1 `t=1−D/dt`、mode2 `1/frames`、mode3 `1−D/src_ms`；`SynthTBase`（2x 时 `1−2·D/src_ms`，使 `t=t_base+t_step` 一致）；`ViewAccumFlow`（out4→每对 max|flow|，CPU O(7168×2)，无 GPU 成本）；Finish/同步 NPU 路径累计；`take_view_flow` |
| `src/main.cpp` | 新增 env：`XMX_T_MODE=0/1/2/3`、`XMX_SPAN_GUARD=1`+`XMX_SPAN_GUARD_MS=24`、`XMX_VIEW_TRACE=1`；`ema_pair_ms`（RenderPair 调用间隔 0.8/0.2 EMA，mode3 用）；跨度保护（`real_dt_ms>阈值` → `frames=1`）；`[view]` 窗日志（dt 分桶/直通数/flow 分布）+ `[view-trace] dt= frames= t=` |
| 其它 | 未改 shader / 未改 main / 未改 config 逻辑；`build-mingw.ps1` 用 `powershell -File`（PS5.1；pwsh7 会因 native stderr 触发 `ErrorActionPreference=Stop`） |

- `XMX_T_MODE=3` 的 t 计算：`ema_pair_ms` 是 **RenderPair 调用间隔**的 EMA（≈对周期，T̄）；`t=clamp(1−D/T̄)`；对 2x 的 `t_base = 1−2D/T̄`（`t0_synth=t_base+t_step`）。无 drain 稳态 T̄≈dt≈16.7 → t=.5（=v8）。**只作用于 frames==2**；3x/4x 仍走旧公式（未改其语义）。
  （**v9 合并修正**：`SynthTBase=0` → `t0=t_step=1−D/T̄`；opt8 原式 `1−2D/T̄` 有代数 bug，见 `MERGE_V9.md` §2.4）
- 只读统计：`[view] t_mode=… span_guard=… 直通 forced/win_tn | dt<=20: … 20-40: … >40: … | flow(max/对) avg p50 p90 max | 桶 <8 8-24 24-64 >64`。注意 `直通 x/y` 的 y 是 `win_tn`（**未被直通**、按 t 渲染的对数），不是总对数。
- 开关默认全关：`XMX_T_MODE=0`、`XMX_SPAN_GUARD=0`，不设 env 时 opt8 行为与 main 相同。
  （**v9 更新**：`XMX_T_MODE` 默认已改 **3**（2x 生效）；`XMX_SPAN_GUARD` / view trace 未合并）

### 4.2 实测（5 例 × 12 s，installed 目录 WGC，`xmx_view.exe`，tmp/gpu-bench.lock 串行；`tmp/opt-view/view_suite.ps1`；config 逐字节恢复、sha `1DB1B3C2…59D7` 核对一致；未 kill re9）

| case | t mode / guard | t 实测 mean (min–max) | frames=1 | 输出 fps | 代理 CV / bad% / intra_p90 |
|---|---|---|---|---|---|
| **base** | 0 / off（v8 现状） | 0.386 (0.11–0.81) | 0 | 77–91（mean≈80） | **0.92 / 66% / 7.85** |
| **end** | 1 / off | 0.623 (0.34–0.89) | 0 | 75–88 | 0.43 / 26% / 2.05 |
| **equal** | 3 / off | 0.672 (0.45–0.76) | 0 | 75–80 | **0.41 / 4.4% / 1.00** |
| **guard24** | 0 / on (24 ms) | — | 184/435 (42%) | **54–58** | 0.43 / 40% / 2.55（=§3 current/g24） |
| **eq_guard24** | 3 / on (24 ms) | — | 199/474 (42%) | **55–67** | 0.41 / 8% / 1.00（=§3 equal/g24） |

- 输出 fps：base/end/equal 用 `[main] 渲染 fps × frames(=2)`（一致）；guard 例的 `[main] … 输出 1x/2x (N fps)` 取的是**窗口边界那一对**的 frames，不能用 → 用 `[main] 渲染 fps × 实测 mean frames/pair(1.58)` 重算（54–58 / 55–67）。
- guard 两行的 CV/bad/intra 是 §3 的聚合值（对 3 条基准 trace 重放 current/g24、equal/g24）；在 guard 例**自己的** trace 上重放（dt 分布略不同，435/474 对）得 current/g24 .51/43%/2.74、equal/g24 .49/8%/1.00 —— 结论一致：guard 不优于单独 mode3。
- t-mode 无性能开销证据：`[ifnet-npu] infer 3.3–4.9 ms`、`[lat] 80–104 ms avg`（各例波动随游戏活动）；equal 例源活动低（37.6–39.8 pair/s vs base 38.5–45.4），fps 差在活动噪声内；t 仅改一个 push constant，不改 pass/采样。**仍建议用户目视确认 + 同期 control**（剩余不确定性见 §6）。
- 本次 5 例的游戏流量不可控：base/end 在转视角（flow 大）、equal/guard 多静止（flow <8 px）→ 只能验证「行为/开销」，**不能**做「视觉线性度」A/B；线性度结论来自 dt trace 的代理仿真。

---

## 5. 建议（给 lead / 合并顺序）

1. **Cherry-pick `XMX_T_MODE=3`（equal-speed t）为默认（2x 时自动启用）**：最小改动 = `main.cpp` 的对间隔 EMA + `timing_ms` 传给 `set_timing`；`vk_renderer` 的 `t_mode_`/`FrameTimeStep`/`SynthTBase`（diff 中约 40 行；guard 代码可不带）。预期：CV 0.92→0.41、对内速度比 7.85→1.00、离群帧 66%→4%；无 fps/延迟/GPU 开销；60→120 稳态 t=.5 不变。
   - 若只想先小步：`XMX_T_MODE=1`（end，`t=1−D/dt`）CV .43，但 intra 2.05（仍是「快→匀」两段）。mode3 更干净。
   - 不建议 `XMX_T_MODE=2`（固定 .5）：CV .55 / bad 37%，只比现状好一点。
2. **不要默认开 `XMX_SPAN_GUARD`**：42% 对被直通、输出 77–91→54–58 fps（−28%），CV 不比 mode3 好（.43 vs .41），离群帧 40% vs 4%。保留为 A/B 开关。
3. **flow 大位移**：先看 `[view] flow` 实况（转视角时 p50 22–39 px、p90 68–76 px、11–18% 对 >64 px）。下一步（未实现）建议在 Finish 里用 out4 的 max|flow| 做 per-pair 直通（阈值 48–64 px，≈3–4 格），与 mode3 同期 A/B；注意它与 span guard 一样会掉输出（转视角时 11–18% 直通 → 约 −5–8% 帧）。**不要**先动 flow 分辨率（112×64 是模型/权重语义，改 224×128 需重导出 + 4× NPU，收益未证）。
4. **更大改法（下一轮）**：时间驱动 t/显示节拍（用 `DwmGetCompositionTimingInfo` 或 present 反馈量实际显示时刻；或改 present 策略让一对两帧不必背靠背）；`mult=1` 零成本对照（无插帧、每源帧 1 帧：内容步长=源间隔，绝不 3–5x 跳，代价 41–44 fps）；`mult=3` 改变对/显示对齐。这属于 pacing 同学的范围，先做 mode3 看用户体感。
5. **用户验法**：转视角场景（如 RE9 切视角/奔跑转身），对比 `XMX_T_MODE=0`（现状）与 `XMX_T_MODE=3`；关注「每对第二帧是否还猛跳」「慢半拍是否消失」；若仍见错位/鬼影 → 才上 flow guard。日志看 `[view] t_mode=3`、`[pace] t`、`[main] fps`、`[lat]`、`[view] flow`。

---

## 6. 局限 / 未证

- **没有显示端实测**（没有 DXGI/DWM 的 present 时间戳）：D、G 是「burst present + 输出/内容守恒」的一阶模型；`[pace] present 间隔` 是 CPU 调用时刻。若实际对内两帧不是相邻 vsync（FIFO bufferbloat），G/D 假设会变，mode3 的 t=1−D/T̄ 也会偏移（但 CV 仍应明显优于 current；需要 DXGI frame statistics 才能定准）。
- **没有视觉/画质指标**：5 例的游戏活动与 t-mode 混淆（base/end 转视角、equal/guard 静止），无法做同场景 A/B；代理仿真只衡量「内容速度均匀性」，不衡量 flow 错位/鬼影。建议 lead 安排用户体感或固定回放（若可录制）复验。
- **flow 只统计幅度**：max|flow| 是每对 out4 的最大值；没有 GT → 无法给 flow 误差/准确率，无法确认「大 flow 是否被低估」。`>64 px` 对占比是风险信号不是结论。
- 5 例每例仅 12 s、单次（无 repeat）；fps 噪声 ±10% 与游戏活动强相关；t-mode 只是改常量，预计不影响吞吐，但严格结论要 `--repeat N` 同期 control。
- `XMX_T_MODE=1/3` 的 `t_base=1−2·D/T̄` 仅在 frames==2 时生效；3x/4x 未改（当前场景 `mult=2`）。（v9 已改 `SynthTBase=0`、`t0=1−D/T̄`）
- `win_tn` 计数：`[view] 直通 forced/win_tn` 的分母是**未直通的对**；`[pace] t` 的 `n`、`t_step avg` 在 guard 时也只统计 frames>1 的对（guard 例的 t_step avg 0.46–0.49 是「幸存对」的均值，不是全局）。

---

## 7. 复现 / 文件索引

- 工程：`xmx-framegen-opt8/`（自 main v8 拷贝；exe SHA `F037D9DC…C127`；`build-mingw.ps1` 已验证，用 `powershell -File` 跑）
- diff：`tmp/opt-view/opt8_view_motion.diff`（main→opt8；3 文件：main.cpp +63/−3、vk_renderer.cpp +76/−4、vk_renderer.h +13）
- 实测：`tmp/opt-view/view_suite.ps1`、`cases.txt`（`-Seconds 12`）、`runs/<case>/log.txt`、`session.json`（5 例全 ok、config restored 全 true）
- 分析：`analyze_view.py`（汇总 + 代理仿真）、`analyze_all.txt`、`summary.json`、`agg.txt`、`sum2.txt`
- 旧日志佐证：`tmp/opt-view/log-snap-0105.log`（v8/opt6 运行期快照）
- 成功判据（供合并后回归）：`[view] t_mode=3`；`[view] dt 分布` 不变；`[main] 渲染 fps` 与对照持平（±5%）；`[lat]` 不升；`[ifnet-npu] infer` 不升；`[view] flow` 仅信息量。
