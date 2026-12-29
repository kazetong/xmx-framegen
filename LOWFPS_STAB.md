# LOWFPS_STAB — 低帧下 present-stall watchdog 误触发修复 + 低帧吞吐归因

> 子代理 `lowfps-stability`，2026-12-19 15:45–16:05。
> 副本：`xmx-framegen-lowfps/`（从 main `xmx-framegen/` 复制；**main / installed 未动**，没有做任何 live 跑测）。
> 新 exe：`xmx-framegen-lowfps/xmx_framegen.exe`，1,518,794 B，
> SHA256 `FC4E8E76386D79576AB0D6DDC28CFEA68AD26D3A6A22456723AF1D56D5750EEB`。
> 构建：**Windows PowerShell 5.1** `build-mingw.ps1 -Clean` → 成功（21.6 s，5 个 cpp 重编，0 warning；
> 只有 openvino 头既有的 `#pragma message` note）。自测：`--lowfps-selftest` PASS (fails=0)、
> `--cadence-selftest` PASS (fails=0)。
> diff：`LOWFPS_STAB.diff`（`src/main.cpp` 唯一改动）；新增离线工具 `tools/analyze_lowfps_stab.py`、
> `tools/replay_stall_wd.py`（未改 main 其它功能）。

## 0. 结论（先看这个）

| # | 结论 | 证据 |
|---|---|---|
| ① | **根因 = watchdog 绝对阈值在低帧下必然误伤。** 源帧 38–45fps 时游戏自身卡 233–992ms → 1s 窗只有 2 对（1.9fps<20）/ 单对呈现 159.7ms>100 → 软复位；软复位 `focus_reset_runtime` 清 gov/EMA/cadence，恢复后源仍低 → 再触发 → 8s 内二次触发就 `rebuild`。 | 15:38:39 起 28 窗里 19 个 `→ 标记复位` → **11 次软复位 + 8 次 rebuild**；整个鸣潮段 31 个 marker → 19 soft + 12 rebuild；前 127 窗 113 窗 out≥100。 |
| ② | **修法（默认开）**：srcgap>150ms 后 **2.5s watchdog 全域静默**并重整 1s 窗；低帧（源 EMA<50 / frac_on / guard / backoff）时 **关掉绝对「渲染 fps<20」窗判据**；单对 present / worker 阻塞阈值改为 **max(100,150,4×源帧 ms)×max(1,frames/2)**（32fps/frames=4 → 250ms；60fps/frames=2 → 100ms 逐项不变）。 | 代码：`src/main.cpp` `[lowfps-stability]` 标记处。 |
| ③ | **旧日志回放：31/31 旧触发全部被新判据抑制（post-15:38:39 19/19）→ 新判据 0 次误触发。** 抑制来源：22 次 srcgap-grace、4 次低帧窗判据关闭、5 次阈值放宽。 | `tools/replay_stall_wd.py` 输出 → `LOWFPS_STAB_REPLAY.txt`。**离线重放旧数值**，不是闭环重跑。 |
| ④ | **低帧吞吐崩溃不是 watchdog 直接造成，是 GPU 被游戏占满**：坏窗 `npuin 13.79ms + CB1wait 24.74 + infer 9.24 ≈ 47.8ms/对 → ~21 对/s`，好窗 `npuin 0.15 + CB1wait 0 + infer 9.10 ≈ 9.25ms/对`（此时 ~40.7 对/s 是被源 40fps 限制）。源 EMA 两组相同（40.0 vs 40.3）。 | 155 窗解析（`tools/analyze_lowfps_stab.py`）。 |
| ⑤ | **吞吐首选 `XMX_NPU_DEPTH=3`**（现有 env，不用改代码）：多一对在途 → 预计 CB1wait→0，pair wall 从 47.8 → ~14–20ms（受 npuin GPU 时间限制），对率 50–70/s → out 回 117–120；代价 lat +1 对（~25–45ms）。`XMX_NPU_TIER=112x64` 是应急画质换吞吐（未测）；**低帧 cap frames 没有数据支持**（好/坏窗 frames 平均 2.88 vs 2.76、presblk 0、epoch−cb1wait−infer ≈0.5ms → 帧数相关的每对成本极小；cap 2x 只把 out 63→~45）。 | 详见 §4。**这三项本次都没有 live A/B 数据，只有日志归因 + 队列模型。** |

---

## 1. 现场回放（installed 日志，`%LOCALAPPDATA%\xmx-framegen\xmx-framegen.log`）

解析脚本：`tools/analyze_lowfps_stab.py <log> <out.json>`；鸣潮段 = 第一处 `client-win64-shipping` 行（169484）起，共 **155 个 2s 窗**。
15:38:39 事故分界 = 171033 行（首个 `[srcgap] dt=233.3ms`，`t=4316.78s`）。

### 1.1 好窗 / 坏窗（15:38:39 之后，28 窗）

| 组 | 窗数 | out fps 中位 [min..max] | pair/s（渲染） | npuin ms | epoch ms | CB1wait ms | NPU infer ms | lat ms | pace p90 | worker max | drain drop /2s | 源 EMA |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 好窗 out≥100 | 11 | **117** [103..119] | 40.7 [34.8..46.9] | **0.15** [0.15..2.39] | 9.88 [9.20..13.84] | **0.00** [0..3.56] | 9.10 | 56.9 | 25.1 | 8.7 | **0** [0..13] | 40.0 |
| 坏窗 out<100 | 17 | **63** [30..99] | **22.4** [12.1..36.3] | **13.79** [1.95..41.65] | **34.33** [12.18..69.74] | **24.74** [1.71..59.94] | 9.24 | **128.2** | 46.3 | **60.9** | **36** [4..65] | 40.3 |

- 事故前 127 窗：113 窗 out≥100（中位 110）、14 窗 out<100（中位 78）——前段大部分是好的；
  之后 28 窗变成 11 好 / 17 坏，且明显交替（坏段中还有 11 个窗曾回到 103–119）。
- 全段 155 窗中位：out 108，render 33.8，src EMA 37.9，npuin 0.48，epoch 9.79，lat 70.7。
- 全段触发 marker 31 个 = `1s 窗 fps<20` 13 + `2s 窗 fps<20` 3 + `本对呈现>100ms` 14 + `worker阻塞 max>100ms` 1；
  其中 15:38:39 后 19 个 → **11 次 `触发 → toggle 式软复位` + 8 次 `软复位后 … 内再次阻塞 → rebuild`**。
- 典型误触发（old）：
  - 171035 `1s 窗渲染 1.9 fps < 20（n=2）`，前两行正是 `[srcgap] 233.3ms`、`991.6ms`（源 EMA 42.2→低）。
  - 171643 `本对呈现 159.7 ms > 100 ms`，此时源 EMA 32.0、frames=4。
  - 171626 `本对呈现 265.8 ms > 100`（src 45.4、frames=3）；171544 `124.7 ms`（src 41.4、frames=2）；172002 `worker阻塞 max 114.6 ms`（src 38.1、frames=3）。
  - 171154 `1s 窗 18.2 fps < 20`（src 36.5、frames=3、out 82）——完全正常的低帧分数节拍也被判死。
- 触发链的代价：每次软复位停 500ms + `focus_reset_runtime()` 清 gov/EMA/cadence/history（下一对重新从 fixed 模式起步）；
  冷却 500ms 结束后 1.5–2.5s 静默；8s 内再触发则 `rebuild_for_resize`（清空 WGC/换 swapchain/present worker，日志里单次 0.88s，NPU 模式更久）。
  于是「游戏卡一下」变成 5 分钟级 19 soft + 12 rebuild → 输出 30–67 回不去。

### 1.2 吞吐的账（为什么 pair rate 掉到 22/s）

- 坏窗：`epoch` 是 `FinishOneNpuPair` 的总墙钟减 presblk，**包含 CB1wait**（`vk_renderer.cpp:2793 tw0` 在 wait 之前，`:2898 epoch=(now-tw0)-presblk`）。
  `epoch 34.33 = CB1wait 24.74 + infer 9.24 + 其它 0.35`。
  每对墙钟 ≈ `npuin 13.79 + epoch 34.33 = 48.1ms` → 1000/48.1 = **20.8 对/s**（实测窗口 22.4 对/s，窗边界噪声）。
- 好窗：`npuin 0.15 + epoch 9.88 = 10.03ms` → 理论上限 100 对/s，实际 40.7 对/s ≈ 源 40.0fps → **受源到达率限制，不是我们的算力**。
- 源 EMA 相同（40.0 / 40.3）、frames 均值几乎相同（2.88 / 2.76）→ 不是源掉帧，也不是倍率变高。
- 对账：坏窗 render 22.4 对/s + drain 丢 36 帧/2s（18/s）≈ 40.4 帧/s = 源 40fps。**每对变慢 → WGC 池积压 → 有界 drain 丢一半源帧 → 输出 63**。
- 归因：`npuin`（CB1 的 GPU 采样/shuffle）和 CB1wait 同时从 0.15/0 飙到 13.8/24.7，而 infer 基本不变 9.2ms → **GPU 段被游戏挤占（排队）**。这就是 12-18 已观察到的「重载 GPU 饱和」形态。

---

## 2. 代码改动（`src/main.cpp` 唯一文件，diff 见 `LOWFPS_STAB.diff`）

新增 4 个 env（默认即新行为）：

| env | 默认 | 作用 |
|---|---|---|
| `XMX_STALL_WD_LOWFPS` | 1 | 0 = **完全回旧判据**（A/B 对照用） |
| `XMX_STALL_WD_LOWFPS_FPS` | 50 | 低帧阈值：源 EMA < 此值算低帧 |
| `XMX_STALL_WD_GAP_GRACE_MS` | 2500 | 源帧大空档（[srcgap] >150ms）之后 watchdog 全域静默时长 |
| （已有）`XMX_PRESENT_STALL_WATCHDOG=0` | 1 | 完全关 watchdog |

1. **srcgap grace（新）**：`[srcgap] … dt>150ms` 的日志块里设 `stall_srcgap_until = now + 2500ms`，
   清 `stall_streak`、`stall_win_t0/n`（丢弃含空档的 fps 统计窗）。grace 内：逐对判据（还在逐对分支顶部直接
   重置窗继续计数 → 不标 due）、worker 阻塞判据、2s 窗判据都不判。空档后 2.5s 内即使再有零星 `srcgap`，再次续期。
2. **低帧自适应**：`stall_lowfps_now()` = `源 EMA < 50 || gov.frac_on || gov.guard_on || gov.backoff_level>0`。
   - 低帧时 **1s 窗 & 2s 窗 绝对 `渲染 fps<20` 判据关闭**（低帧下 pair 率天生 20–30/s；实测好窗也常 18–20）。
   - 低帧时逐对 present 阈 / worker 阻塞阈 = `max(stall_block_ms(100), 150, 4×source_frame_ms) × max(1, frames/2)`：
     - 60fps（低帧条件不成立）→ 回原 **100ms**，逐项不变；
     - 32fps/frames=4 → max(150,125)×2 = **250ms**（159.7 → 不再触发）；40.7fps/frames=3 → **225ms**；
       41.4fps/frames=2 → **150ms**（124.7 → 不再触发）；38.1fps/frames=3 → 225ms（114.6 → 不再触发）。
     - 150ms 下限不是拍的：日志里 41–47fps、frames=2 的正常对本身达到 **103.3–125.8ms**（旧阈值 100 必误触发）。
3. **诊断日志（新）**：被放过的旧式触发会打
   `[present-stall] 低帧抑制: … → 不触发`（限频 2s），每 2s 窗末若有新增打
   `[present-stall] 累计低帧抑制 N 次（自上次 +k）→ 未触发软复位/rebuild`；触发日志现在带 `源EMA/frames/lowfps=`。
   这样用户下次玩时直接 grep `低帧抑制` 就能验证。
4. **未改**：软复位/rebuild 状态机、`focus_pause` 失焦暂停、cadence/governor、tier/depth 默认（深度仍默认 2，tier 仍 224×128）、config、shaders。
   `XMX_PRESENT_STALL_TEST_AT` 测试钩子保留（仍会强制触发软复位→rebuild 链，可单测状态机）。

---

## 3. 验证（离线）

- **自测**：`xmx_framegen.exe --lowfps-selftest` → `[lowfps-fix selftest] PASS (fails=0)`；
  `--cadence-selftest` → `[selftest] PASS (fails=0)`（副本里对应 `lowfps_selftest.txt` / `cadence_selftest.txt`）。
- **旧日志重放**（`tools/replay_stall_wd.py <installed log>`，结果 `LOWFPS_STAB_REPLAY.txt`）：
  把日志中 31 个 `→ 标记复位` marker 的现场数值（源 EMA、frames、呈现 ms、worker ms、窗 fps）
  代进新判据（时间用 [srcgap] 的 wall 锚点线性插值）：

  | 项目 | 数 |
  |---|---|
  | 旧判据本来会触发（= 日志 marker） | 31（其中 15:38:39 后 19） |
  | **新判据仍然会触发** | **0（post 0）** |
  | 被 srcgap 2.5s grace 抑制 | 22 |
  | 被「低帧关绝对 fps<20 窗判据」抑制 | 4 |
  | 被放宽后的单对/worker 阈值抑制 | 5 |
  | 按类型：1s-fps 13 / 2s-fps 3 / pair-present 14 / worker-block 1 | 全部 0 触发 |

  例：171643 `159.7ms @ src32.0 frames=4` 新阈值 250ms（且其在 grace 内）→ 抑制；
  171154 `18.2fps<20 @ src36.5` → 低帧窗判据关闭 → 抑制；
  170089 `103.3ms @ src46.5 frames=2` 旧会触发，新阈值 150ms → 抑制。
- **局限（必须说）**：这是**旧日志数值的判据重放**（开环），不是新 exe 在同样场景下的闭环实测；
  没有 live A/B —— 用户当时没在玩（15:45 后前台=DSH、fg=0，游戏 31512 仍在但未操作）。launched live 会抢焦点/扰动用户，已按 lead 指示不做。
- **installed 状态**：未改。`%LOCALAPPDATA%\xmx-framegen\xmx_framegen.exe` SHA256 = `A4813FD686B3865388BE515FBCA57A4167F18E766C523B90776968DF90AE220D`（v10.15），
  配置 `fg=0` 原值、xmx pid 26480 原进程仍在、游戏 31512 仍在；没有拿 lock、没有重启/换 installed。
  → 部署前 main 可 cherry-pick `src/main.cpp` 的 diff（或直接拷本副本 main.cpp），再 `-Clean` 构建。

---

## 4. 低帧吞吐：选项评估（**本次无 live 数据，以下为日志归因 + 队列模型**）

预算拆账（坏窗中位）：每对 `npuin 13.79 (GPU) + CB1wait 24.74 (GPU 排队) + infer 9.24 (NPU/CPU) ≈ 47.8ms` → 21 对/s → out 21×2.76 ≈ 63。源仍 40fps。

| 选项 | 预期作用 | 数据支持 | 建议 |
|---|---|---|---|
| **`XMX_NPU_DEPTH=3`**（已有 env） | 多 1 对在途：Finish 等最老那对时，CB1 已被再提前一对（多 ~22–45ms 余量）→ 24.7ms 的 CB1wait 应归 0；pair 墙钟 ≈ `npuin 13.79` 或 `infer 9.24+其它 0.5`（并存的话约 14–20ms）→ 50–70 对/s → out 117–120。代价：lat +1 对（~25–45ms）。 | ① 坏窗账本正好卡在 CB1wait；② 12-18 旧记录：重载 GPU 98% 时 depth3 out 中位 95/min 73 vs depth2 80/45–110 抖；轻载才 depth2 低延迟胜。当前 32–40fps 的场景更像重载。 | **首选先试**（无需改代码，重启时 env 带上）。需用户下次玩的 A/B 确认；不行再回 2。 |
| `XMX_NPU_TIER=112x64`（已有 env） | 像素少 4×：npuin（sampling/2×3×W×H f32）和 NPU infer(9.2) 都会大降；粗估 pair 墙钟可降 40–60% → 对率 35–50/s。 | 没有本场景数据；且 224 是 13:05 因画质（Canny −24.8%、PSNR +2.36dB）才定为默认。 | **应急/二线**（画质换流畅）；需 A/B；不建议默认。 |
| **低帧 cap frames（2x/3x）** | 每对少 present 几张 | **不支持**：好/坏窗 frames 均值 2.88 vs 2.76 几乎一样；presblk 0.00；`epoch−cb1wait−infer` = 34.33−24.74−9.24 = **0.35ms**（好窗 0.54ms）→ 每对中与 frames 相关的成本 <1ms。坏窗 pair 率 22/s 是 npuin/CB1wait 卡住；cap 2x 只能把 out 从 63 降到 ~45。 | **先不要**。`XMX_LOWFPS_CAP=3` 亦同。现有的窗口退避 `XMX_LOWFPS_BACKOFF` 默认关（`EnvFlag(...,false)`），开启后遇这种窗会退到 1x → out≈源 40，也不划算。 |
| 治本 | 游戏 GPU 占用（画质/帧率上限/电源）才是原因；watchdog 只是放大器 | 好窗 vs 坏窗 npuin 0.15→13.79、CB1wait 0→24.74（源相同） | 调游戏画质/帧率上限、或接受 3A 场景下的 GPU 竞争。 |

**建议部署顺序**：合 watchdog 修复（默认开）→ 在用户下次遇到「低帧」时先看日志有没有 `低帧抑制`（应不再重启/rebuild）；
若仍 out 只在 60 左右，让 xmx 带 `XMX_NPU_DEPTH=3` 重启做一次同场 A/B；仍不够再考虑 `XMX_NPU_TIER=112x64`。

---

## 5. 文件清单 / 风险

- 改：`src/main.cpp`（仅 watchdog 段；`LOWFPS_STAB.diff` = main→本副本）。
- 新：`tools/analyze_lowfps_stab.py`、`tools/replay_stall_wd.py`、`LOWFPS_STAB.md`、`LOWFPS_STAB.diff`、
  `LOWFPS_STAB_REPLAY.txt`、`lowfps_selftest.txt`、`cadence_selftest.txt`（后两个由最终 exe 重跑覆盖）。
- 构建：Windows PowerShell 5.1 `build-mingw.ps1 -Clean`：0 warning（注意：PS5.1 下不要在脚本里用 `*>` 重定向整个 build 的输出，
  否则 openvino 的 `#pragma message` 作为 native stderr 会被 `ErrorActionPreference=Stop` 当错；直接跑脚本/外层 pwsh 重定向即可）。
- 风险：
  1. 低帧下绝对 1s/2s「渲染 fps<20」判据关闭 → 只在低帧段「慢慢变慢」的 present 问题不再自动软复位；
     仍有逐对/worker 阈值（≥150ms×frames/2）+ guard + 失焦暂停。若真实 stall 发生在低帧段且单对 <阈值，会漏（接受，因为原判据 100% 误伤）。
  2. 150ms 下限 / 4×源帧 / grace 2.5s 都是从这一次日志拟合的起步值（env 可调）；需用户实际低帧场景再验证。
  3. DDA 回退模式 `source_fps()==0` → 自适应不生效（维持旧判据）；主场景 WGC 正常。
  4. 吞吐的 depth3/tier 只是模型推断，**未实测**；深度改动会增延迟，是否默认要 A/B 后定。
