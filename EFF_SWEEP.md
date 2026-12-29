# xmx-framegen v11.5 高效挡位小矩阵 — RE9 / Arc 140V

2026-12-20 18:19–18:35 · 19 个 live case（每例 on 窗 18 s）· 未改 main / installed
（`xmx-framegen\xmx_framegen.exe` 与 `%LOCALAPPDATA%\xmx-framegen\xmx_framegen.exe` 仍是 `28CDFA00…2DB5`，mtime 17:06:31 未变）

## 0. TL;DR

1. **不设任何 `XMX_*` 的 v11.5 默认就是最划算的挡位**（本次 4 次重测）：
   **99.6 fps**（单窗 83–110），直接 GPU **4.98 pt**（xmx3D 3.23 + DWM 增量 1.75），
   源 45.3 fps，lat 68.0 ms → **20.0 out-fps / pt**。
   代价：每 18 s 有 2–4 个 1 Hz 采样落在「原生直通」态（`[re9-degrade] 进入原生直通`），
   对应 83–85 fps 的 dip 窗。
2. **要更高/更稳的输出，有一个已验证的一行小改**：自动 depth 1→3 升级时，
   把 `bo_win_steps_ms` 14 → **25 ms**（与已有的 3 个放宽放在一起）。
   depth3 下 `[perf]` 3-pass 合计本来就会到 **14–15 ms**（正常，out 107 fps），
   旧阈值把它当「win GPU 步骤慢」→ 每 ~15 s 被打进 level2 原生直通，出现 83–85 fps dip。
   打补丁的 exe（2 次）：**107.8 fps，最低窗口 104**（默认最低 83），6.06 pt，lat 70.7 ms，源 42.7。
   不想重编的等价 env：`XMX_NPU_DEPTH=3;XMX_LOWFPS_BACKOFF=0` → 4 次 **106.0 fps / 6.40 pt / 71.0 ms**
   （少了退避保护，是「永远 2.6x」档）。
3. **要低延迟**：`XMX_LOWFPS_CAP=2`（不用再设 depth，auto depth3 仍会自己升）→
   **85.7 fps / 5.60 pt / 62.5 ms**（lat −5.5 ms，out −14%）。
   本次 2 次没量到 GPU 净省（与默认差在噪声内，均值甚至更高）；早先 footprint 的 4 次是 −0.62 pt。
   **别为「省 GPU」去改 auto cap=2。**
4. **坑**：单设 `XMX_NPU_DEPTH=3` → **87.1 fps**。4 个放宽阈值只写在「自动 1→3」分支里，
   显式 depth3 拿不到 → pair acquire 18–26 ms > 15 ms 触发退避，cadence 被钉在 2x（`bo_pair=6`）。
   `XMX_NPU_DEPTH=4` → 89.2 fps / lat 81.5（更差）。`XMX_PACE_HEADROOM=0.90/0.94` 无益
   （102.1/103.0 fps，5.83/6.29 pt）。`XMX_LOWFPS_AUTO=0` 在 config mult=2 下 ≡ 固定 2x（86.2）。

## 1. 方法

- 19 例，每例：pre 6 s → 起 xmx → 等 `Ctrl+Alt+Q`（+ 自适应判据：显式 `XMX_NPU_DEPTH` 直接过，
  否则等最后一次 `x (N fps)` 的 N≥85）→ settle 5 s → **on 18 s** → 只 taskkill 自己的 PID → post 5 s。
- 副本：`%LOCALAPPDATA%\xmx-fp`（= footprint 用的那个，exe hash `28CDFA00…2DB5`）；
  打补丁版放 `%LOCALAPPDATA%\xmx-eff`（从 xmx-fp 全量拷贝后替换 exe，hash `8F04FFE8…BFA7`）。
- 起 xmx 走 **pwsh Start-Process**（Medium IL）；脚本全程持 `tmp\gpu-bench.lock`（同 footprint 的目录锁）；
  每次起测前 fg 必须 `re9.exe`。**on 窗里 fg 采样**：18 例 18/18（或 17/17）全是 re9.exe；
  只有 `q2_bo0_2` 的 gpumon 只采到 7 个样本就退了（见 §5）→ 该例只用日志指标，不进 GPU 均值。
- 采样：`gpumon.py` 的 1 Hz PDH `\GPU Engine(*)\Utilization Percentage`，按 pid×engine 聚合。
  每例 `raw\<label>.mon.jsonl` + `raw\<label>.meta.json`（窗口时刻、xmx_pid）。
  日志：**on 窗字节切片** `logs\<label>.on.log`（我给 run_case_ps.ps1 加的：t_on0 / t_on1 时记 log 长度）。
- 量：`out fps`=on 窗内 `[main] 渲染 … 输出 … (N fps)` 的均值（括号里给窗口 min–max）；
  `源 fps` = 同行的 `源窗口 … (N fps)`；`mult` = 同行「平均 x.xx 倍」；`lat` = `[lat] 源帧→present 平均` 均值；
  `xmx3D / DWM3D / re9 3D / neural` = on 窗有效样本均值（%）。
  **直接占用 pts = xmx3D + (DWM3D_on − DWM3D_pre)**（DWM 的 pre 用同例 pre 6 s 的均值；≈0.42–0.54）。
  `active` = 该 1 Hz 样本 xmx3D>1.5%（其余是原生直通 idle 帧）；`idle` = on 窗里的 idle 样本数。
- 分组 = 各 run 的均值再平均（不是混样本）。`runs` 是有效 run 数。
- 全部 19 例、每例 18 样本（个别 17：采样相位差）。`per_case.tsv` 有全字段可复查。

## 2. 矩阵结果（按配置分组）

| 配置（group） | env | runs | out fps 均值 | 单窗 min–max | 源 fps | 倍率 | xmx3D % | DWM Δ | 直接 pts | out/pt | active xmx3D % | re9 3D % | NPU neural % | lat ms |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| **default** | 不设 | 4 | **99.6** | 83–110 | 45.3 | 2.47 | 3.23 | 1.75 | **4.98** | **20.0** | 3.74 | 92.6 | 10.9 | 68.0 |
| **patch_steps25** | （打补丁的 exe，不设 env） | 2 | **107.8** | **104–112** | 42.7 | 2.72 | 4.12 | 1.95 | 6.06 | 17.8 | 4.12 | 91.7 | 13.2 | 70.7 |
| **d3_bo0** | `XMX_NPU_DEPTH=3; XMX_LOWFPS_BACKOFF=0` | 4 | **106.0** | 100–112 | 42.6 | 2.67 | 4.26 | 2.14 | 6.40 | 16.6 | 4.26 | 91.3 | 13.1 | 71.0 |
| d3_bo0_hr90 | 上面 + `XMX_PACE_HEADROOM=0.90` | 1 | 102.1 | 100–104 | 42.7 | 2.50 | 3.89 | 1.95 | 5.83 | 17.5 | 3.89 | 91.8 | 13.9 | 65.4 |
| d3_bo0_hr94 | 上面 + `XMX_PACE_HEADROOM=0.94` | 1 | 103.0 | 100–105 | 40.6 | 2.60 | 4.25 | 2.04 | 6.29 | 16.4 | 4.25 | 91.5 | 13.0 | 70.3 |
| cap2 | `XMX_LOWFPS_CAP=2`（1 例再加 `DEPTH=3`，见 §4） | 2 | 85.7 | 81–89 | 45.5 | 2.00 | 3.34 | 2.26 | 5.60 | 15.3 | 3.34 | 92.2 | 14.4 | **62.5** |
| cap3 | `XMX_LOWFPS_CAP=3` | 1 | 96.9 | 85–106 | 47.1 | 2.38 | 2.72 | 1.50 | 4.22 | 23.0* | 3.63 | 93.4 | 9.9 | 68.1 |
| d3only | `XMX_NPU_DEPTH=3` | 1 | 87.1 | 83–102 | 43.9 | 2.12 | 3.35 | 2.02 | 5.38 | 16.2 | 3.35 | 92.5 | 13.8 | 62.8 |
| d3_hr90 | `XMX_NPU_DEPTH=3; XMX_PACE_HEADROOM=0.90` | 1 | 88.1 | 82–95 | 46.2 | 2.11 | 3.47 | 2.09 | 5.55 | 15.9 | 3.47 | 92.2 | 14.0 | 64.2 |
| depth4 | `XMX_NPU_DEPTH=4` | 1 | 89.2 | 83–96 | 42.5 | 2.11 | 3.41 | 1.99 | 5.39 | 16.6 | 3.41 | 92.5 | 14.1 | 81.5 |
| d3_auto0 | `XMX_NPU_DEPTH=3; XMX_LOWFPS_AUTO=0` | 1 | 86.2 | 83–88 | 43.7 | 2.00 | 3.44 | 2.14 | 5.58 | 15.5 | 3.44 | 92.1 | 14.4 | 62.6 |

- 直接 pts = xmx3D + (DWM_on − DWM_pre)。out/pt = out 均值 / 直接 pts。
- \* cap3 的 23.0 是「5/18 个采样在原生直通」拉低的均值，不是配置本身更省：
  它的 active xmx3D 3.63 ≈ 默认 active 3.74，`bo_win=2 / native=2` 的动力学与默认一样，
  只是 idle 恰好落在窗内更多。**不把 cap3 当推荐挡位。**
- `active xmx3D` 列就是把 native 直通样本去掉后的 xmx3D 均值：默认 3.74，
  patch 4.12，bo0 4.26，cap2 3.34 —— 即「插帧真在跑时」的 GPU 价。
- 每组 out 的「单窗 min–max」把每例 2 s 的 `[main] 渲染` 窗都算进去：
  **default 最低 83**（4 例全有 dip）；**patch 最低 104**（2 例不含任何 dip）。

### 默认 4 次逐例（看 dip）

| label | out 均值 | out 窗（2 s） | 源 fps | xmx3D% | DWMΔ | pts | idle 样本 | bo_win / native |
|---|---:|---|---:|---:|---:|---:|---:|---:|
| r1_default_a | 101.2 | 107 105 104 106 104 102 **87 95** | 45.6 | 3.55 | 1.87 | 5.42 | 2 | 1 / 1 |
| r1_default_e | 100.8 | 104 **84** 97 104 105 103 104 105 | 48.1 | 3.34 | 1.89 | 5.22 | 2 | 2 / 2 |
| q2_default_1 | 98.1 | **85** 98 109 110 **83** 91 105 104 | 43.4 | 3.27 | 1.75 | 5.02 | 2 | 1 / 1 |
| q2_default_2 | 98.3 | **85** 95 108 109 **84** 100 107 | 44.0 | 2.78 | 1.48 | 4.26 | 4 | 2 / 2 |

dip 窗 83–85 fps 都伴随 `[re9-degrade] 进入原生直通：level2 退避 → 隐藏 overlay`。

### 补丁 2 次逐例

| label | out 均值 | out 窗（2 s） | 源 fps | xmx3D% | DWMΔ | pts | lat |
|---|---:|---|---:|---:|---:|---:|---:|
| q2_patch_1 | 105.8 | 107 105 104 108 109 104 105 104 106 | 44.3 | 3.96 | 2.00 | 5.96 | 70.1 |
| q2_patch_2 | 109.9 | 111 112 111 112 108 109 108 110 108 | 41.0 | 4.27 | 1.90 | 6.17 | 71.3 |

两次都 `bo_win=0 / native=0 / soft_reset=0`，没有回落，没有 1 Hz 采样 idle。

## 3. 效率 / 帕累托怎么看

- **整窗均值口径**：`out / 直接 pts` 是本表最直接的「给定 GPU 占用下的 out」：
  默认 **20.0** 最高（cap3 的 23.0 是 5/18 idle 的偶然，见上）；随后 patch 17.8、hr90 17.5、
  bo0 16.6、depth4 16.6、hr94 16.4、auto0 15.5、cap2 15.3。
- **只看 active 段**（把 native 回落去掉）：默认 xmx3D 3.74 + DWM 2.50（pre ~0.49）≈ **5.75 pt**，
  对应活跃窗 ~104–106 fps ≈ 18 fps/pt；patch 4.12 + 2.48（pre 0.53）≈ 6.07 pt → 107.8 fps → 17.8；
  bo0 4.26 + 2.65 ≈ 6.4 → 16.6；**cap2 3.34 + 2.75 ≈ 5.6 → 15.3**。
  → 在「真插帧」的状态下，**默认的分数节拍（2/3/4 帧）比固定 2x 的每 pt 产出更高**；cap2 并不更划算。
- **用 footprint 同日的 1x 锚点（3.38 pt / 54 fps / 源 51.1）做边际账**：
  | 区间 | 增量 out | 增量 pts | 边际 fps/pt |
  |---|---:|---:|---:|
  | 1x → cap2（2x 固定） | +31.7 | +2.22 | 14.3 |
  | 1x → 默认（本次 99.6） | +45.6 | +1.60 | **28.5** |
  | 1x → patch（107.8） | +53.8 | +2.68 | 20.1 |
  | 1x → bo0（106.0） | +52.0 | +3.02 | 17.2 |
  → **拐点在默认**：从默认再往上加插帧（patch / bo0）每多 1 pt 只换 5–10 fps。
  默认之上是「平滑度」换 GPU，不是效率提升。
- **帕累托（均值口径）**：默认 (4.98 pt, 99.6 fps) 与 patch (6.06, 107.8) / bo0 (6.40, 106.0)
  都在前沿上——前者更省、后者更高。hr90/hr94 都落在默认与 patch 的连线下方（成本更高、out 更低），
  cap2 (5.60, 85.7) 被默认支配（更贵且更慢），depth4 / d3only / d3_hr90 / auto0 同样被支配。
- **「给游戏留余量」**：默认的源 45.3 fps、patch 42.7、bo0 42.6、cap2 45.5（都在 40.6–48.1 的 run 间漂移里）。
  本次没有看到 cap2/低倍率显著抬高源 fps；真正抬高源 fps 的是 1x（footprint：54–58）或关 xmx。
  cap2 的实打实收益只有 **lat 62.5 ms（−5.5 ms）和固定 2x 节奏**。

## 4. 发现的两个 v11.5 语义坑（不是本次改的）

1. **显式 `XMX_NPU_DEPTH=3` ≠ 自适应升到 depth3**。
   v11.5 在「depth1 探测失败 → set depth3」的分支里顺手放宽了 4 个阈值
   （`bo_win_drop_frac=2.0`、`bo_pair_acq_ms=1e9`、`bo_win_mild_lag=1e9`，第四个就是本次补的 steps），
   但显式从启动就是 depth3 时这段不执行。实测：`r1_d3` 全程 **`bo_pair=6`，原因全是 `pair acquire`
   （acq 18.8–26.3 ms > 15 ms）→ level1 frames=2**，out 87.1（=2x 水平），和默认 99.6 差 12 fps。
   同理 `XMX_NPU_DEPTH=3;XMX_PACE_HEADROOM=0.90` 88.1 也是被 pair-acquire 退避污染的结果。
   → 要显式 depth3 必须连 `XMX_LOWFPS_BACKOFF=0`；或直接用默认自动升级。
2. **depth3 下 `win GPU 步骤慢` 是假警报**。
   默认/补丁前的 `[lowfps] 压力退避 触发(窗级): win GPU 步骤慢` 里 steps 是 14.2–14.9 ms（阈值 14.0）；
   同一窗 out 107 fps、presblk 0.0。这是 depth3（2 对在途）的正常 pass 时间。
   它把自动升到 depth3 的稳态每 ~15 s 打进 level2 原生直通（2.5 s）→ 再 depth3 探测 → 回到 cadence。
   默认 4/4 例都看到 `bo_win 1–2 次 / native 1–2 次`；这就是 83–85 fps dip 的来源。
   **补这一条（14→25 ms）后 2/2 例 0 次退避**。

## 5. 一行小改（已构建并 live 验证）

文件：`xmx-framegen-eff\src\main.cpp`（副本；仅这一处，`EFF_PATCH.diff`）

```diff
@@ -3369,8 +3369,11 @@
                   gov.cfg.bo_win_drop_frac = 2.0;
                   gov.cfg.bo_pair_acq_ms = 1e9;
                   gov.cfg.bo_win_mild_lag = 1e9;
+                  // [eff-sweep] depth3 下 [perf] 三 pass 合计 ~14–15ms 是 2 对在途的正常值（已实测 out 107fps），
+                  // 旧的 14ms「win GPU 步骤慢」严重判据会把 2.6x 稳态每 ~15s 误打进 level2 原生直通。
+                  gov.cfg.bo_win_steps_ms = 25.0;
                   Logf("[re9-degrade] depth 1→3 再试：hold 到期用 depth3 探测（CB1wait 40ms→1–3ms 实测）");
```

- 只在自动升级 depth3 时生效，`XMX_LOWFPS_BACKOFF=0` 时无影响；没有关掉退避（真 stall 仍有 level2）。
- 构建：`xmx-framegen-eff\build-mingw.ps1`，增量 16.0 s，`构建成功`；exe `8F04FFE8…BFA7`，1,579,611 B（同尺寸）。
  部署副本：`%LOCALAPPDATA%\xmx-eff\`（xmx-fp 全拷 + 新 exe）。
- 结果（2 次）：107.8 fps（105.8 / 109.9），最低窗口 104，0 退避/0 原生，6.06 pt，lat 70.7，源 42.7。
  对比默认（4 次）：99.6 fps，最低窗口 83，4/4 有 native 回落，4.98 pt，lat 68.0。
  → **+8.2 fps 均值、消除了 83–85 的 dip；多花 1.08 pt（xmx 4.12 vs 3.23、DWM Δ 1.95 vs 1.75）和 +2.7 ms lat**。
- 若不想用新 exe：`XMX_NPU_DEPTH=3;XMX_LOWFPS_BACKOFF=0` 是近似（106.0 fps / 6.40 pt）。
- 顺带的次选小改（没做）：若想保留默认的 native 回落、只是让回落别那么频，可把阈值设 18–20 ms 而不是 25；
  本次只验证了 25。

## 6. 怎么设（建议）

| 目标 | 设置 | 依据 |
|---|---|---|
| **最划算（默认推荐）** | **不设 `XMX_*`**，config 保持 `fg=1 mult=2 capture=wgc lag=1 auto=1 present=fifo` | 20.0 out/pt 最高；99.6 fps；平均占 4.98 pt |
| 要稳 105+、不要 83–85 dip | 用打好补丁的 exe（`xmx-framegen-eff` 那 1 行）或临时 `XMX_NPU_DEPTH=3;XMX_LOWFPS_BACKOFF=0` | 107.8 fps，最低窗 104，0 idle；+1.1 pt，lat 70.7 |
| 要最低延迟 / 固定 2x 节拍 | `XMX_LOWFPS_CAP=2`（不要加 `XMX_NPU_DEPTH=3`） | 85.7 fps，lat 62.5 ms，−5.5 ms；GPU 没省多少 |
| 不要用 | `XMX_NPU_DEPTH=3` 单设；`XMX_NPU_DEPTH=4`；`XMX_PACE_HEADROOM=0.90/0.94`；`XMX_LOWFPS_AUTO=0` | 见 §2 / §4 |
| 愿意重新编译的最终态 | 把 §5 那行合入 main（或把显式 depth3 也走同一套阈值放宽） | 见 §5 |

## 7. 局限

- 1 Hz PDH、每例 18 个 on 样本；源 fps 与场景本身在 run 间漂 40.6–48.1（同一 RE9 同一存档，没换场景）；
  单 run 的 ±5% 不能当差异。**能用多 run 的只有** default（4）、patch（2）、bo0（4，其中 3 个有 GPU 数据）、cap2（2）。
  hr90/hr94/cap3/depth4/d3only/d3_hr90/auto0 都只有 1 次 —— 只当方向性证据。
- **`q2_bo0_2` 的 GPU 采样失败**：gpumon_cli 只写了 7 个样本（到 pre 窗末尾）就退出了，on 窗 n=0。
  该例日志指标（out 105.6、src 44.1、lat 72.4）有效，但不进 GPU 均值；`d3_bo0` 的 GPU 均值用 3 个 run。
- **均值口径含 native 回落期**：默认/补丁前的 xmx3D 均值被 idle 样本拉低（表里另给 active xmx3D）。
  这也是为什么「默认 4.98 pt」看起来比 footprint 的 5.90 pt 低：本次默认的 idle 占比 2.5/18 个采样。
- 顺序不是严格 ABBA：q1 顺序跑 8 个，q1b 缺的 default×2 + bo0 + hr，q2 是
  default → patch → bo0 → bo0 → patch → default（只有 q2 是平衡的）。漂移用 4 个 default 的分散（4.98±0.5 pt）提示。
- 没采 GPU 频率 / 带宽 / 功率；没测 PresentMon；没测画质（补丁只改节奏阈值，不改渲染）。
- `XMX_PACE_HEADROOM=0.90/0.94 无益` 只在「depth3+backoff=0」下测了 1 次；没有复测 `XMX_NPU_DEFER_PRESENT` /
  `XMX_PRESENT_WORKER=0`（README 里已有前者加延迟、后者旧路径更差的证据，没再花秒）。
- 没有测「GPU-bound 自动 cap=2」的代码（footprint 建议的那条）：本次 cap2 均值 5.60 vs 默认 4.98，
  不构成「省 0.6 pt」的证据 → 不值得为它加代码。
- pre 基线（无 xmx）各例 re9 3D 92–99%（不一定饱和），DWM pre 0.42–0.54；DWM Δ 有 ±0.2 pt 的误差。

## 8. 文件

| 文件 | 内容 |
|---|---|
| `tmp\xmx-eff-sweep\EFF_SWEEP.md` | 本文件 |
| `tmp\xmx-eff-sweep\per_case.tsv` / `per_case.json` | 19 例逐例（out/源/倍率/xmx3D/DWMΔ/pts/active/idle/退避事件/lat/neural…） |
| `tmp\xmx-eff-sweep\groups.json` / `report_stats.txt` | 分组均值表 |
| `tmp\xmx-eff-sweep\summary.json` | 每例 GPU 窗口（pre/on/post 的 by-cat 均值、fg 计数）+ 日志指标 |
| `tmp\xmx-eff-sweep\analysis_all.txt` | 逐例原始打印（含每次 out 窗列表） |
| `tmp\xmx-eff-sweep\raw\<label>.{meta.json,mon.jsonl}` | 原始：时刻 / 1 Hz PDH by pid×engine |
| `tmp\xmx-eff-sweep\logs\<label>.{log,on.log}` | 全量 log / on 窗 18 s 切片 |
| `tmp\xmx-eff-sweep\queue_sweep.ps1`, `queue_sweep2.ps1`, `plan_q1b.json`, `plan_q2.json` | 队列（q1 走 `powershell -File` 时空 EnvVars 丢参 → 用 q1b/q2 的 in-process 版；q1 的 default 空 env 失败，已用 q1b 的 default 补上） |
| `tmp\xmx-eff-sweep\run_case_ps.ps1` | footprint 脚本副本 + on 窗 log 切片 + `-AppDir`（默认 xmx-fp；patch 用 %LOCALAPPDATA%\xmx-eff） |
| `tmp\xmx-eff-sweep\EFF_PATCH.diff`, `build_eff.log` | 补丁 diff + 构建日志（16 s、构建成功） |
| `xmx-framegen-eff\` | 打过补丁的源副本 + 构建产物（`xmx_framegen.exe` 8F04FFE8…） |
| `%LOCALAPPDATA%\xmx-eff\` | 补丁版运行副本（xmx-fp 全拷 + 新 exe） |

复现单个 case：

```powershell
& tmp\xmx-eff-sweep\run_case_ps.ps1 -Label try1 -EnvVars 'XMX_NPU_DEPTH=3;XMX_LOWFPS_BACKOFF=0' -Pre 6 -Dur 18 -Post 5 -Settle 5
py310\python\python.exe tmp\xmx-eff-sweep\analyze_sweep.py try1
```

（`run_case_ps.ps1` 仍要求 RE9 在前台；若 fg 不是 re9 会直接 SKIP。补丁 exe 加 `-AppDir "$env:LOCALAPPDATA\xmx-eff"`。）
