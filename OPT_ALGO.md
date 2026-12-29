# OPT_ALGO — 算法/节拍/画质-成本 优化探测（opt-algo）

2026-12-20 21:43–21:58 · 只读 main/installed；写入仅 `tmp\opt-algo\`、`xmx-framegen-algo\`（副本）、
`%LOCALAPPDATA%\xmx-algo*`（运行副本）。main 与 installed exe 复核仍 `8F04FFE8…BFA7`（未动）。
live 5 例全部走 `tmp\gpu-bench.lock` + RE9(13004) 前台，未 kill RE9。

## 0. TL;DR

1. **没有找到值得改默认的算法/节拍新方向。** v11.6 的默认（0.98 headroom / 分数节拍 2–4 帧 /
   auto depth3 / backoff 默认）已经站在实测曲线的拐点上；往「更高目标」「更低目标」「跳对插帧」「换
   t / flow 分辨率」四个方向推，都没有更好的 pt→out 或画质收益。
2. **唯一没被扫过的方向是「把目标抬到 117.6 以上」**：`XMX_PACE_HEADROOM` 在源码里被
   `std::clamp(ph, 0.5, 1.0)` 封顶，0.98 已是上限附近，所以之前从未测过 >1.0。本轮在副本里把上限
   1.0→1.2（**只改这一行**），用 v11.6 做 5 例 live（control×2、1.00、1.04、1.08）。
   **结果：抬目标只把 avg frames 从 2.56 抬到 2.74，但 pairs/2s 81.5→78.1、drain drop
   11.0→17.6、lat 69.7→74.8ms，归一化 out 反而 4.86→4.66（−4%）。不划算，别改。**
3. 目标往**下**（90–100 / cap2）已被 EFF_SWEEP 数据否定（cap2 85.7fps/5.60pt/out/pt 15.3；
   hr90 102.1/5.83/17.5；v11.6 107.8/6.06/17.8），且 `[pace]` 空洞显著变差（p90 33.5ms、>20ms
   21.3% vs 基线 15.7ms / 4.4%）：**少插帧换来的源 fps 回升太小（+6.5%），不够补输出的损失。**
4. 「只插部分帧（skip 每 N 对）」最多省 ~0.2 pt 的 npuin（flow 推理），但会造 30–50ms 的输出空洞 /
   burst，画质与时序双输；保持平均输出不变时 synth 总数不降 → **不值得**。
5. flow 128×256：NPU 只占 13.2–13.9%，infer ~4ms 在异步 depth3 下不是关键路径（CB1wait 0.4–1.2、
   epoch 12–14ms）；没有更小的 RIFE 模型，做小也只能省 ~1–2ms 延迟、0 out/pt → **不值得**。
6. t 分布 / `XMX_T_MODE`：`lowfps-quality` 既有数据已证 display-slot 对齐的 t 比固定 t=.5 **好
   1.1–1.2 dB**，分数节拍 42fps 槽均 31.16dB vs 2x 31.07；t 路径上 `XMX_T_MODE` 被
   `set_t_mode(0)` 覆盖 → **没有可挖的**。

## 1. 先复算「目标→成本→out」的账（既有数据）

`tmp\xmx-eff-sweep\per_case.tsv`（19 例，v11.5/11.6）按 group 取均值：

| group | out | cost pt | out/pt | 源 fps | lat |
|---|---:|---:|---:|---:|---:|
| cap2（固定 2x） | 85.7 | 5.60 | 15.3 | 45.5 | 62.5 |
| hr90（d3_bo0 + headroom .90） | 102.1 | 5.83 | 17.5 | 42.7 | 65.4 |
| hr94（d3_bo0 + headroom .94） | 103.0 | 6.29 | 16.4 | 40.6 | 70.3 |
| **v11.6 patch（默认 .98）** | **107.8** | **6.06** | **17.8** | 42.7 | 70.7 |
| d3_bo0（env 近似） | 106.1 | 6.40 | 16.6 | 42.1 | 70.6 |
| default v11.5 | 99.6 | 4.98 | 20.0 | 45.3 | 68.0 |

`out/pt` 从 cap2 → hr90 → v11.6 是单调上升；hr94 → 更高点反而回落。**0.98 的 107.8 就是当前曲线顶点**
（default 20.0 是含 idle 的低成本点，不可比）。另从 `tmp\gpu-footprint\GPU_FOOTPRINT.md`：
overlay+WGC 固定税 ~3.4pt、DWM ~2pt 不随 cadence 变；1x→2x +1.9pt、2x→2.6x +0.7pt。
→ 调 cadence 只能动「插帧增量」里的一小块；降低目标省不了固定税，抬高目标则边际成本越来越贵。

### 1.1 「降目标能否让源 fps 回升」— 没有

- EFF_SWEEP：cap2 源 45.5 vs v11.6 42.7（**+6.5%**）但 out 85.7（**−22.1**）；hr90 源 42.7（**没升**）。
- 基线 v11.6 日志逐窗（q2_patch_1/2）：avg frames 2.57–2.85 之间，源 EMA 37.7–50.5 自由漂移，
  corr(avg, srcEMA) ≈ −0.03 / +0.19（5–6 窗）。源 fps 是场景/随机漂移，不是「少插帧就回来」。
- `[pace]`（present 间隔）：v11.6 patch p90 15.65ms、>20ms 4.4%；hr90 18.21 / 8.6%；hr94 17.47 / 6.2%；
  cap2 33.52 / 21.3%；default v11.5 21.77 / 9.8%。**目标越低，空洞越多**（120Hz 下填不满槽）。
- 画质（`tmp\lowfps-quality\LOWFPS_QUALITY.md` 的 120Hz 槽均 PSNR）：42fps 分数节拍 31.16 vs 2x
  31.07（+0.09dB），45fps 31.43 vs 31.07。**回退 2x 没有画质收益。**

→ 结论：「目标 90/100」「GPU-bound 自动 cap2」都**不值得**：省 ~0.2–0.5pt 却丢 6–22fps，且更不顺。
估：若照 hr90 外推 target 100 → ~102fps/5.83pt（17.5 out/pt，比默认低）± 0.3pt 噪声。

## 2. 新实验：把 headroom 抬过 1.0（v11.6 副本 + 5 例 live）

### 2.1 为什么做

默认 `XMX_PACE_HEADROOM=0.98` → 目标 117.6fps。源码里 `main.cpp:1936` 是
`std::clamp(ph, 0.5, 1.0)`，所以 **>1.0 从未被谁测过**。而 v11.6 实测 pairs/s ~40 vs 源 ~44–49：
~10–20% 的源帧被 drain 丢掉了，因此值得一问「每对多插一点，把丢的帧补回来」是否能把 out 推到 117–120。

### 2.2 改了什么（只 1 行）

`xmx-framegen-algo\src\main.cpp`（从 v11.6 xmx-framegen 全量拷贝）：

```diff
-      gov.cfg.cadence_headroom = std::clamp(ph, 0.5, 1.0);
+      // [opt-algo] allow >1.0 for the "target above 117.6 fps" experiment (was clamp 0.5..1.0).
+      gov.cfg.cadence_headroom = std::clamp(ph, 0.5, 1.2);
```

- 构建 `xmx-framegen-algo\build-mingw.ps1`（16.3s，`构建成功`），exe 1,579,611B
  sha256 `E89053EAD462F010FCEFB2FC1BE035279391177805E0C9A8646520853139E242`。
- `--cadence-selftest` / `--lowfps-selftest`：**PASS (fails=0)**（`xmx-framegen-algo\*_selftest.txt`）。
- 运行副本：`%LOCALAPPDATA%\xmx-algo`（v11.6 原 exe `8F04…`：control / h=1.00）、
  `%LOCALAPPDATA%\xmx-algo2`（新 exe：h=1.04 / 1.08）。内存/硬盘上均未动 main/installed。
- 方法同 EFF_SWEEP：`tmp\opt-algo\queue_oa.ps1` + `run_case_ps.ps1`，pre6/settle5/on18/post5，
  `tmp\gpu-bench.lock`，RE9 前台，`analyze_sweep.py` + 自写 `oa_summary.py`/`win_norm.py`。
  5 例 18/18 采样 fg=re9，0 次退避/原生/探测失败（`bo_win=0 bo_pair=0 native=0`）。

### 2.3 结果（18 s on 窗）

| tag | HEADROOM | out | mult | 源 fps | 均 dt ms | pairs/2s | xmx3D | DWMΔ | cost | out/pt | lat | pace p90 | >20ms | drop/2s |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| oa_control1 | .98 | 103.1 | 2.556 | 49.1 | 21.73 | 81.3 | 4.047 | 2.50 | 6.55 | 15.7 | 69.7 | 17.3 | 6.0% | 12.1 |
| oa_control2 | .98 | 105.4 | 2.593 | 45.4 | 22.06 | 81.7 | 4.538 | 2.46 | 7.00 | 15.1 | 70.0 | 17.1 | 5.8% | 9.9 |
| oa_hr100 | 1.00 | 104.6 | 2.578 | 47.5 | 21.50 | 81.7 | 4.454 | 2.77 | 7.22 | 14.5 | 70.4 | 16.5 | 4.5% | 12.2 |
| oa_hr104a | 1.04 | 106.1 | 2.643 | 48.4 | 21.20 | 80.7 | 4.132 | 2.65 | 6.78 | 15.7 | 71.2 | 16.1 | 4.2% | 14.9 |
| oa_hr108 | 1.08 | 106.6 | 2.744 | 45.8 | 21.17 | 78.1 | 4.441 | 2.41 | 6.85 | 15.5 | 74.8 | 15.7 | 3.3% | 17.6 |

（cost 口径 = xmx3D + (dwm3d_on − dwm3d_pre)，与 EFF_SWEEP 相同；本时段 pre 的 DWM3D 本身在 0.44–0.55 间漂。xmx3D
同配置 control 两次 4.047 vs 4.538，**1Hz PDH 的 run 间噪声 ±0.3–0.5pt**，所以不要拿单例 cost 差 0.1–0.2pt 说事。）

**归一化后看结论**（`out/(均dt·headroom)`，消掉源漂移；越接近越说明没白涨）：

| h | .98 (2 例) | 1.00 | 1.04 | 1.08 |
|---|---:|---:|---:|---:|
| out/(dt·h) | 4.84 / 4.88 | 4.86 | 4.81 | 4.66 |
| pairs/2s | 81.5 | 81.7 | 80.7 | 78.1 |
| drop/2s | 11.0 | 12.2 | 14.9 | 17.6 |
| lat ms | 69.9 | 70.4 | 71.2 | 74.8 |

- h 从 .98→1.04：avg frames 2.56→2.64（+3.4%），但 pairs 81.5→80.7、drop 11.0→14.9，**归一化 out
  4.86→4.81（−1%）**；h=1.08 再多 0.4pt 只把 pairs 压到 78.1、drop 17.6、lat 74.8，**归一化 −4%**。
- **归一化 out 完全没升**（反而微降）；额外 synth 都被 drain 丢帧/更慢的 pair 吃掉了。
- cost 由 6.55–7.00（control）→ 6.78（1.04）→ 6.85（1.08），落在噪声中；没有 out/pt 改善的证据。
- 本时段源场景比 EFF_SWEEP 时快（均 dt 21.2–22.1ms vs 23ms），所以绝对 out 只有 103–106（不是 107.8）；
  **跨时段不能比绝对 out**，必须看 `out/(dt·h)` / out/pt。

**结论：不值得。** `headroom=0.98` 保留；`XMX_PACE_HEADROOM=1.0` 也无害但没收益。这个实验还说明：
「多插一点把 drain 掉的源帧补回来」是空想——GPU 已经饱和，多出来的 synth 只会换来更多 drop。

## 3. 其它方向 — 逐条判断（附估数）

### 3.1 跳对 / 只插部分帧（skip 每 N 对）

- 固定成本拆账（GPU_FOOTPRINT）：直接合计 1x 3.38pt、2x 5.28、2.6x 5.90；1x→2x +1.9pt、2x→2.6x +0.62pt。
  NPU flow 每次推理 ~0.14ms/对≈0.6pt，**只在每对做一次**；`interp` 0.30ms/合成帧 ≈1.9pt。
- 两种理解都不划算：
  a) **不补偿**（skip 的对只出真帧）＝本质就是降目标，§1 已否（源只回 6.5%）。
  b) **补偿**（例：3 对 = 1x + 4x + 3x ≈ 8 帧，维持 avg 2.7）：synth 总数几乎不变（5 vs 5.2），
     只省掉被 skip 那一对的 npuin（1/3×~0.6≈**0.2pt**）；代价是那个 1x 对形成 ~46ms 连续空档
     （5–6 个 display 槽），且 4x 对 burst 更重 → pace 空洞和画质双输。**不建议**。
- 如果要「更省 GPU」，得砍 `interp` 的单帧成本或固定税（DWM / overlay / WGC），不是改调度。

### 3.2 flow 分辨率（128×256 是不是最优）

- 现 RIFE-NPU 只有 `rife415_lite_flowonly_128x256`；`XMX_NPU_TIER` 对 rife 被忽略（RIFE_NPU_EXP）。
- 实测 NPU neural **13.2–13.9%**、infer 4.0–4.2ms 异步（CB1wait 0.4–1.2ms、epoch 12–14ms），
  不在关键路径上；把 128×256 降一半（~96×160）顶多省 1–2ms infer，**out/pt 不变**，但 flow 质量降、
  还得重新导出/评测。**不值得；保持 128×256。**（RIFE 128×256 的 32.8k 网格已比 IFRNet 224×128 大。）

### 3.3 t 分布 / `XMX_T_MODE`

- `LOWFPS_QUALITY`（14 case 解析 GT，当前 main 口径）：t=1/3 **29.15dB**、2/3 **29.26dB** vs t=.5 **28.06dB**
  （+1.1/+1.2dB）；120Hz 槽均 42fps 31.16、45 31.43、50 31.64 vs 2x 31.07。**当前 `t_i=i·D/dt` 的
  显示槽对齐方案最好，不要固定 .5。**
- 分数节拍路径 `main.cpp:3247` 强制 `set_t_mode(0)` 并 `set_timing(dt,D)`；`XMX_T_MODE` 只在非 drive
  /旧路径生效 → 对 v11.6 默认没有影响。**不用试。**

### 3.4 其它 cadence 旋钮（复算/推演）

- `XMX_LOWFPS_CAP=3`：42.7fps 时 `dt*0.98/D≈2.75<3`，cap 基本不生效（只削掉 dt 尖峰偶发的 n=4，
  ~0.5–1% 帧），不是真正的「目标」旋钮；`cap2` 才是固定 2x（已否）。
- `XMX_LOWFPS_SRC_GATE=0`、`XMX_FPS_GUARD`：RE9 源 42–50 ≥30、>12 阈值，默认值下均不生效。
- v11.6 默认的 backoff/guard：本轮 5 例 + EFF_SWEEP patch 2 例都 **0 退避/0 原生** → 不需要再动。
- 源漂移很大（同 exe 同设置 out 103–110）：**跨时段比较请改看 `out/(dt·h)`、out/pt，或同轮 control**。

## 4. 结论 & 建议

- **算法/节拍/画质-成本这条路在 v11.6 默认上已基本挖尽**：默认 `headroom=.98`/分数节拍是观测到的
  拐点；往上抬是零和（drop/掉 pair 吃回），往下是负收益（out/pt 更低 + pace 更差 + 画质无益）；
  skip、flow 分辨率、t 都无收益。
- 若还要压成本，应转向**固定税**（DWM ~2pt / overlay+WGC ~3.4pt）或 **interp 单帧 shader 成本**，
  不属于本路探测范围。
- 局限：1Hz PDH 的 run 间噪声 ±0.3–0.5pt → 单例 cost 差不可信；headroom 每个值只 1 例；
  control 2 例、1.04 1 例，没做 ABAB。但归一化 out 是日志直算，趋势清楚（4.86→4.81→4.66）。
  若一定要再试，最多补 1.04 的 2–3 次重复确认 ≤1% 的 out 差，性价比很低。

## 5. 产物 / 复现

| 文件 | 内容 |
|---|---|
| `tmp\opt-algo\OPT_ALGO.md` | 本文件 |
| `xmx-framegen-algo\src\main.cpp` | 只改 headroom clamp 1.0→1.2 一行；`xmx-framegen-algo\xmx_framegen.exe` = E890…E242 |
| `tmp\opt-algo\build_algo.log` / `*_selftest.txt` | 构建 + selftest PASS |
| `tmp\opt-algo\plan_oa.json` `queue_oa.ps1` `queue_oa_status.txt` | 5 例计划/队列/状态（21:50:31–21:55:10） |
| `tmp\opt-algo\raw\oa_*.meta.json` `.mon.jsonl`、`logs\oa_*.log/.on.log` | 5 例原始 GPU 采样 + on 窗日志 |
| `tmp\opt-algo\oa_summary.py` `win_norm.py` `pace_agg.py` `marginal.py` | 本轮汇总/归一化/pace/边际复算脚本 |
| `tmp\opt-algo\summary.json` | analyze_sweep 输出（最后一个 case） |

复现（需 RE9 前台 + `tmp\gpu-bench.lock`；runner 自取自放）：

```powershell
& tmp\opt-algo\queue_oa.ps1 -Queue oa     # 5 例，约 4 min + 等锁
py310\python\python.exe tmp\opt-algo\analyze_sweep.py oa_control1 oa_control2 oa_hr100 oa_hr104a oa_hr108
py310\python\python.exe tmp\opt-algo\oa_summary.py oa_control1 oa_control2 oa_hr100 oa_hr104a oa_hr108
py310\python\python.exe tmp\opt-algo\win_norm.py
```
