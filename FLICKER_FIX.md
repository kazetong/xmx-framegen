# FLICKER_FIX — 3x 分数节拍「闪动」+ 延迟调查（离线时域评测 + v11.9 live 日志）

2026-12-21 00:0x–00:2x · lowfps3x-fix · 只写 `xmx-framegen-flicker\`（main v11.9 全量拷贝）。
产物：本文件 + `FLICKER_FIX.diff`（`src/main.cpp` 一处 env-gated 候选，**默认关**）+ `tools\*.py` + `flicker_results\*`。
exe：**`BA2A95B03C5ECF1233FF366CA918148747062882EB501C275A3AD0BACA857A7C`**（1,593,326 B；T_PAIR 默认开 +
3X_CEIL=90 默认 + 快响应 τ=0.5s/hold 0.5/1.0s + srcpause grace 下 watchdog 静默，见 §6b/§6d/§6e）。
main/installed 仍是
`FF7D1706ABBBDAFF1281D67A4DF8E111804D1E83869F01E16D5C87672B922CC3`（未动）。
**shader 零改动；源码改法 = §6b 的 T_PAIR（现默认开）+ §6d 的 XMX_LOWFPS_3X_CEIL=90。**

## 0. TL;DR（给 lead）

1. **v11.8 常数 mask 0.58 不是时域回归。** 14 case、160×288 dump、`gt_t` 上复现 v11.8 shader：
   3x 周期 [0→1/3→2/3→1] 的误差变化能量 **flux 32.251→32.783 dB（+0.53）**、纯交替分量
   **swing 37.96→38.26 dB**、bias 34.61→35.34 dB；PSNR 1/3 32.36→33.39、2/3 33.07→33.25、.5 32.41→33.06。
   逐 case 12/14 flux 改善（变差：thin_rods −0.19、pan_city −0.25 dB）；大运动 rot_dial：flux +0.88、swing +0.56 dB。
   e1/e2 误差相关 0.320→0.283、flip 像素 2.80%→2.92%（+0.12pp）—— 没有「交替」放大。**不要把 v11.8 当根因，不建议回退 mask。**
2. **3x 的时域与 2x 几乎同档**（同一 14 case，pooled）：3x flux 31.42 dB（learn）/31.89（const），
   2x（t=.5 单帧误差）31.49 / 32.13 → 差 0.07 / 0.24 dB。算上真实帧槽的 slot 平均 PSNR 3x 33.69/34.32 vs
   2x 34.50/35.15（3x 低 ~0.8 dB，是质量不是「交替」）。**离线测不出「3x 比 2x 更闪」。**
3. **按实际 fps 的 Bresenham 2/3 混合节拍离线复算**（40/42/45/50/55/60 fps，240 对稳态）：slot 平均 PSNR
   33.73/33.86/34.12/34.45/34.63/34.50（learn），flux 31.42/31.41/31.48/31.58/31.64/31.49 —— 随 fps 平滑，
   **42fps 的 2×48+3×192 混合没有异常低点**，t 序列本身不是离线可测的闪动源。
4. **live v11.9 541 个 2s 窗（RE9 前台日志）**：out **105.47**（p10 102/p90 109）< 目标 117.6。两个可测异常：
   - **pacing 空洞**：[pace] present 间隔 p50 8.376ms / **p90 17.72ms**，>12ms 者 **37.3/216（17.3%）**
     → 120Hz 每 ~6 槽漏 1 槽 → 105.5fps 的「台阶」就是它。
   - **t 漂移**：`[lowfps-frac]` 推 t_step=D/dt_ema：mean 0.367，**p10 0.327 / p90 0.405**，t2 mean 0.734（.654–.810）。
   - 根因是**对数上不去**：render 39.33 对/s vs 真源 44.04 fps（drain 丢 9.2 帧/窗≈10.4%），avg 2.68 帧/对 →
     105.5。`cadence_headroom` 0.98→1.04/1.08 已被 OPT_ALGO 实测证明是零和（drops↑、out 不升）；cap2 → out 85.7。
5. **延迟预算（均值 72.08ms）**：**async 队列 age 2×25.42=50.85ms（70.5%）** + Finish epoch 14.49ms（20.1%：
   等图 acquire 6.90、infer 5.63、CB1wait 1.24、其余 0.71）+ grab gap 3.10（4.3%）+ 余 ~3.65。
   **depth 3 是 RE9 重载能跑 100+ 的代价**（depth2 实测 out 74–93 / CB1wait 9–10ms，RE9_DEGRADE §10.2）；没有既保
   out≈120 又砍 queue age 的现成旋钮。可试的只有 `XMX_NPU_EARLY=1`（未在 v11.9 验证）与「把对数提上去」。
6. **`XMX_LOWFPS_T_PAIR=1`（00:44 起默认开；用户 A/B：「闪动确实变少了」）**：t 改用「对周期 EMA」ema_pair_ms（25.42ms）→ t 从 0.367 变 0.328，
   对齐实际显示槽相位（§6b）。只改 t 不动 frames/背压；离线 flux 不损。**未 live，需 A/B**。默认关 = v11.9 行为。
   用户 A/B 步骤见 §7。
   **→ 00:44 用户反馈「闪动确实变少了」：已把 `XMX_LOWFPS_T_PAIR` 默认改 ON（selftest 断言）。**
7. **新默认 `XMX_LOWFPS_3X_CEIL=90`（§6d）**：2×src_EMA ≥ 90（src EMA≥45）→ 固定 2x，不再自动补 ×3；
   < 90 才走现有分数节拍。判据是 2×src_EMA（预测输出）不是切换后的 out；+0.5fps 滞回 + 0.8s/2s hold 防抖。
   旧 541 窗回放预测：44.4% 的窗（srcEMA≥45，均 47.5）会从当前 out 105.3 降到 2×src=94.9；其余不变 →
   overall out 预测 105.5→100.9（用户要的「90 以上不切 ×3」）。selftest PASS；live 待验。

## 1. 口径与校验（anchor 逐位一致）

- 数据：`tmp/frayxel-eval/cases.npz`（f0/f1/gt 640×480）、`tmp/lowfps-quality/gt_t.npz`（22 t × 14 case）、
  `rife-exp/results/flow_160x288.npz`（GPU f16 160×288 RIFE flow 已双线性放大到 640×480 全分辨率 px；mask）。
- 镜像 = `interp.frag` 的 `pc.rife != 0` 分支（v11.8）：`tt=clamp(t,.05,.95)`；`fk=(2tt,2(1−tt))`；
  `m0=0.58`（const）或 mask（learn）；odds `m=m0(1−t)/(m0(1−t)+(1−m0)t)`；
  `w0=bilinear(prev,p+flow.xy·fk0)`、`w1=bilinear(cur,p+flow.zw·fk1)`；`out=clip(m·w0+(1−m)·w1)`。
  无 A1/A3/res/UI guard。bilinear 用 shader 等价（p 整数中心坐标、clamp-to-edge）。
- **anchor（14 case mean PSNR，与 QPATCH_EXP §4 差 0.00000）**：

  | | t=1/3 | t=.5 | t=2/3 |
  |---|---:|---:|---:|
  | learn | 32.35956 | 32.40761 | 33.06578 |
  | const | 33.39150 | 33.05617 | 33.25067 |

- 指标（单对 f0→f1，e_t=pred−gt）：
  `mse_t=mean|e_t|²`；**flux = 相邻显示槽误差变化的能量**：
  3x 周期 (0→1/3→2/3→1) = `(mse1 + mean|e2−e1|² + mse2)/3`（对应槽：0→e1、e1→e2、e2→0）；
  **bias**=`mean|(e1+e2)/2|²`（同向残差/静态鬼影），**swing**=`mean|(e2−e1)/2|²`（纯交替分量），
  `flux=(2/3)bias+2·swing`；`err_corr`=luma e1/e2 的 Pearson r；`flip%`=luma e1·e2<0 且两者 |e|≥.01 的像素占比。

## 2. 常数 mask（v11.8） vs 学习 mask（v11.7） —— 时域无回归

14 case 均值（dB，越高越好）：

| variant | PSNR 1/3 | PSNR 2/3 | PSNR .5 | **flux3** | bias | **swing** | err_corr | flip% |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| learn (v11.7) | 32.360 | 33.066 | 32.408 | **32.251** | 34.611 | 37.962 | 0.320 | 2.800 |
| const (v11.8) | 33.392 | 33.251 | 33.056 | **32.783** | 35.344 | 38.260 | 0.283 | 2.915 |
| Δ | +1.032 | +0.185 | +0.649 | **+0.532** | +0.733 | +0.298 | −0.037 | +0.115pp |

- 逐 case flux Δ(const−learn)：12/14 正；**turn_fast +0.396、zoom_gate +0.344、particles +0.417、occl_pillar +0.555、
  rot_dial +0.882**（大运动全改善）；负的只有 thin_rods −0.191、pan_city −0.254 dB。完整 14 行见
  `flicker_results\tables.md`（`flicker_eval.py` 自动打印）。
- 唯一「变差」的方向是 err_corr 略降 / flip% +0.12pp（像素级很小的符号翻转变多），但 swing、flux、PSNR 三项都变好 →
  不构成交替回归。**结论：不因时域回退 v11.8。**

## 3. 3x vs 2x（pooled MSE 口径） + 实际 cadence t 序列

pooled（先把 14 case 的 MSE 取平均再转 dB；比「逐 case dB 平均」低 ~0.8dB，和 anchor 的 mean-PSNR 不能直接相加）：

| | 3x flux（3 段平均） | 2x flux（=mse(.5)；t=.5 单帧） | 3x slot 平均 PSNR | 2x slot 平均 PSNR |
|---|---:|---:|---:|---:|
| learn | 31.42 | 31.49 | 33.69 | 34.50 |
| const | 31.89 | 32.13 | 34.32 | 35.15 |

（3x slot 平均 = (mse1+mse2)/3，真实帧槽记 0；2x slot 平均 = mse(.5)/2。）

按 `LowfpsCadence::Step`（ratio_eff=dt·0.98/D，cap4）+ EMA 的 t 序列，240 对稳态复算（GT 用 manifest 的
cadence 对应 t；pooled dB）：

| src fps | n 分布 (2×/3×) | avg frames | learn slot / flux | const slot / flux |
|---:|---|---:|---|---|
| 40 | 15 / 225 | 2.938 | 33.73 / 31.42 | 34.37 / 31.92 |
| **42** | **48 / 192** | **2.800** | **33.86 / 31.41** | **34.49 / 31.93** |
| 45 | 93 / 147 | 2.612 | 34.12 / 31.48 | 34.74 / 32.05 |
| 50 | 156 / 84 | 2.350 | 34.45 / 31.58 | 35.10 / 32.20 |
| 55 | 207 / 33 | 2.138 | 34.63 / 31.64 | 35.31 / 32.31 |
| 60 (2x) | 0 / 240 | 2.000 | 34.50 / 31.49 | 35.15 / 32.13 |

- 随 fps 平滑、没有哪个 fps（尤其 42 的 2/3 混合）有 flux 掉点；2x 的 flux 与 3x 最好/最差只差 0.1–0.2 dB。
- **α(t) 检查**（`blend_sweep.py`，二次型一次算完）：const prior 0.58 的 odds 在 t≠.5 仍是近最优 ——
  α 扫 .30–.80（mean-of-case dB，两个 t 合并）：最佳 flux α=0.55（32.8004）vs 现 0.58（32.7833）仅 +0.017；
  最佳 PSNR α=0.56（33.308）vs .58（33.299）仅 +0.009；直接 m 的最优 t=1/3 0.770、t=2/3 0.340
  （现 0.734/0.408）也只 +0.03–0.11 dB。→ **都是噪声，不值得改**。

## 4. live v11.9：541 个 2s 窗（`xmx-framegen-menu\analysis\menu_fix_live_r2_201790-207262.log`，RE9 前台）

统计（`parse_live_log.py` → `flicker_results\live_v119_stats.json`）：

| 量 | mean | p10 | p90 | 备注 |
|---|---:|---:|---:|---|
| out fps | **105.47** | 102 | 109 | 目标 117.6 |
| 源 fps（窗口） | 44.04 | 39.2 | 48.6 | 真源到达 EMA |
| render 对/s | **39.34** | 38.3 | 40.5 | 对周期 25.42ms |
| avg mult | 2.682 | 2.59 | 2.77 | |
| `[lat]` | **72.08** | 68.94 | 74.79 | max 窗均 104.8 |
| epoch | 14.49 | 12.72 | 15.16 | |
| NPU infer | 5.63 | 5.52 | 5.74 | |
| CB1wait | 1.24 | 0.25 | 1.02 | |
| 等图 acquire | 6.90 | 5.58 | 8.37 | = 等交换链锁 6.88（被 present worker 的 FIFO 挡）|
| grab gap | 3.10 | 1.28 | 4.47 | 源 ts→Grab |
| pace p50 / p90 | 8.376 / **17.72** | | | >12ms **37.3/216 = 17.3%** |
| mean dt (EMA) | 22.875 | | | vs 真源 span 均 **25.41** |

- **帧数分布**（窗内总）：2×14,488 / 3×27,543 / 4×828（33.8% / 64.3% / 1.9%）；**末对 frames** 窗计数 2:183 / 3:348 / 4:10。
- **t 漂移**：`t_step = D/dt_ema = 0.98/ratio_eff`（ratio_eff 由 `[lowfps-frac]`）mean **0.367**、p10 **0.327**、
  p90 **0.405**（min .262 / max .450）；t2 mean .734（.654–.810）。即合成帧相位随 src EMA 在 ±10% 漂。
- **对不上账的 3 个点**：EMA dt 22.875ms 说该 43.7 对/s，但实际只 39.34 对/s（真源 span 25.41ms / 丢 9.2 帧每窗）；
  cadence 用 EMA 的 22.875 算 n（avg 2.68），于是 out=39.34×2.68=105.5 → 达不到 117.6；若按真 span 25.41 算应 avg n≈2.99
  → out≈117.6，但 OPT_ALGO 已证「多要帧 → drop/pair 更慢吃回」（headroom 1.04/1.08 归一化 out 反降）→ 不是可落地解。
- **为什么不能靠 headroom 到 120**：OPT_ALGO §2（v11.6 5 例 live）：h .98→1.00→1.04→1.08 归一化 out 4.86→4.86→4.81→4.66；
  pairs 81.5→78.1，drop 11→17.6，lat 69.9→74.8。→ 默认 .98 保留。

## 5. 延迟预算（`[lat]` 均值 72.08ms）与可省项

| 组成 | ms | 占比 | 说明 |
|---|---:|---:|---|
| **async 队列 age = 2 个 pending 对 × 对周期 25.42** | **50.85** | **70.5%** | depth3：Start 当前对后 q=3 才 Finish 最老→每对等 2 个对间隔；CB1wait 只有 1.24（这就是 depth3 的回报）|
| Finish epoch | 14.49 | 20.1% | ├ 等图 acquire 6.90（等交换链锁 6.88；present worker 阻塞在 FIFO）<br>├ NPU infer 5.63<br>├ CB1wait 1.24<br>└ 其余（copy/start/inferwait/outcopy/CB2/present 录/提交）0.71 |
| grab gap（源 ts→Grab） | 3.10 | 4.3% | |
| 余（主循环、present 杂项、统计） | 3.65 | 5.1% | |

**能省吗（按「不牺牲 out」过滤）**：

| 候选 | 省 lat | 代价/证据 | 结论 |
|---|---:|---|---|
| `XMX_NPU_DEPTH=2` / 降 depth | **−25.4**（queue age 69.2→43.8… 即 50.85→25.42）| RE9 重载实测 out **74–93**、CB1wait 9–10ms（RE9_DEGRADE §10.2，v11.4）| ❌ 破坏 out≈120 |
| cap2（固定 2x） | −9.6（实测 62.5ms）| out **85.7**、5.60pt（EFF_SWEEP）| ❌ out 不达 120（**但是最好的 2x 闪动对照**）|
| `XMX_NPU_EARLY=1`（动态早 Finish）| 0～−25.4（命中时）| v12-17 旧版 A/B 更差（drain 32.1 vs 41.0fps，present 阻塞）；v11.9 未测 | ⚠ 可试，需 live A/B |
| `XMX_PACE_HEADROOM=1.0/1.04/1.08` | +0.5/+1.2/+4.8 | out 不升（归一化 −1%/−4%）、drop↑ | ❌ |
| 提对数：39.34→44 对/s | queue age 50.85→45.4（**−5.4**）+ out→117.6 | 需把每对 25.42ms 压到 22.7ms：RenderPair 墙钟 ~15.5ms（epoch 14.5），另有 ~9.9ms 在循环外（此日志无 `[loop2]` 归因）| 唯一正向杠杆，需 verbose 日志归因 |
| 等图 6.90 / infer 5.63 | 已含在 epoch | acquire 主要是 FIFO/交换链锁（=120Hz 节拍使然），infer 是 160×288 的 1.37× 代价（回 128×256 −1.1ms 但 −2.18dB）| 无免费午餐 |

- 结论：**在「out 保持 105–117」下，[lat] 现实下限 ~66–72ms**。任何要 −25ms 的 depth 改动会先掉 out。
  depth3 的 queue age + epoch 就是 v11.9 的稳态成本；`XMX_NPU_EARLY=1` 是唯一未验证的「可能零成本」项。
- 另：present worker 阻塞 avg 8.83ms（max 44.5）——它不在主线程 epoch 内（被 defer 的 present 与 infer overlap），
  但会通过 `swapchain_mu_` 把 6.9ms 的 acquire 等图带进 epoch。
- **若要「牺牲画质换 out→120」的量化**（`flow128_compare.py`，同一 14 case）：回 128×256 网格（v11.7）+
  const mask 时 1/3 31.39、2/3 31.55、.5 30.95（anchor 30.948）；3x flux **31.06**（vs 160×288 const 32.78，
  −1.73 dB）、swing 36.86（vs 38.26）。infer 现 5.63ms → 128 grid 历史 bench ~4.55 / live ~4.0–4.3ms（省 ~1.1–1.6ms/对）。
  是否能把 out 从 105.5 推到 120 **未 live 验证**（按 OPT_ALGO 的零和结论，省下的也会被 drop 吃回一部分）。

## 6. 闪动候选与建议（给 lead）

按离线证据排序：
1. **pacing 空洞 / 输出 105.5 而不是 120**：17.3% 的 present 间隔 >12ms（≈16.7ms 台阶）。这是**可测的节奏不匀**，
   与「滑视角闪动」的观感最接近（judder）。离线 cadence 指标说明 t 序列没错，但 live 的 underfill 使显示槽不被填满。
2. **t 随 EMA 漂 ±10%**（t_step .327–.405）：t 不是固定 1/3·2/3；实际源帧间隔 25.41（span）与 EMA 22.875 的差
   → 合成帧相位误差 ~1–1.8ms。离线无法直接验证观感，需 live trace（`XMX_LOWFPS_TRACE=1`）对比。
3. **v11.8 常数 mask / 学习 mask**：已排除（§2）。
4. **flow 160×288 的逐对独立性 / 转视角大位移**：本轮无「跨对」数据（14 case 只有一对），离线测不了。
   转视角时 flow 误差大是旧已知（VIEW_MOTION），也是旧版就闪的候选；需真机帧。

## 6b. 候选（默认关）：`XMX_LOWFPS_T_PAIR=1` —— t 用「对周期 EMA」而不是源到达 EMA

- **依据**：live v11.9 的 EMA 源间隔 22.875ms → `t_step=D/dt=0.364`（t1 均值 0.367；t2 0.734），但真实
  RenderPair 周期是 **25.42ms**（39.34 对/s；drain 丢 ~10.4%）。按显示槽 i 的实际相位，应为
  `i·D/25.42 = 0.328·i`（t1 .328 / t2 .656）。当前 t 系统性偏大 ~11%：前两跳各快 ~11%、最后一跳到真实帧慢 ~17%
  ——与 VIEW_MOTION 的 t 相位问题同型（「慢性」）。这是「分数节拍 t 序列」这一环上唯一能量化且不改 out 的错位。
  数值：t_step .367 → 每显示槽的内容速度 `t_step·25.42/8.333` = **1.12x、1.12x、0.81x**（1−2·.367=.266）；
  换 t_step .328 后 = 1.00x ×3。
- **实现**（`src/main.cpp`，3 hunk）：`PacingOpts` 加 `bool lowfps_t_pair`（env `XMX_LOWFPS_T_PAIR` 默认 false）；
  `lowfps_drive` 的 `set_timing` 和 `lowfps_trace` 的 `lowfps_t_dt` 在开关开且 `ema_pair_ms>4` 时用
  `ema_pair_ms`（RenderPair 调用间隔 EMA，已有变量，同一轮更早处已更新），否则原 `lowfps_dt_ms`。
  **只改 t（dt），不动 `n`/cap/headroom/退避**；`capped` 分支仍用 i/n。默认 0 与 v11.9 行为一致。
- **离线不损**：`cadence_eval` 里 t=[1/3,2/3] 的 const flux 31.92 dB vs t=[.35,.70] 31.93 dB（同 14 case，pooled）；
  mean PSNR 1/3 33.39 / 2/3 33.25 对 .35 33.14 / .70 33.50（net ~0）→ 换到 .328/.656 不会掉画质。
- **没做 live；有风险**：t 变小 → warp 幅度变小（flow×2t 更短），观感需用户确认；对 out/lat 应几乎无影响
  （不改 frames 数、不增 GPU 工作）。`[pace]` 空洞是否改善要测。
- **A/B**（副本 exe）：同场景 15s：A=不设（=v11.9），B=`XMX_LOWFPS_T_PAIR=1`；建议同时开 `XMX_LOWFPS_TRACE=1`
  看 t 是否从 0.36/0.73 变 0.33/0.66。**无改善就丢弃**（默认仍是 v11.9）。
- 构建/selftest：`build-mingw.ps1` 增量 12.1s（1 cpp 重编）→ 成功；`--cadence-selftest` rc=0（PASS fails=0）、
  `--lowfps-selftest` rc=0（PASS fails=0）。exe sha256 见文首；diff 见 `FLICKER_FIX.diff`。

## 6c. live A/B/C/D（2026-12-21 00:34–00:37，RE9 前台）

用 `%LOCALAPPDATA%\xmx-flicker`（installed 的副本；exe_ctl/v11.9 `FF7D…`，exe_cand `4109…`）。每档：
等 `depth 1→3 再试`（~10s）+ settle 4s → 取 12s 日志切片（4–5 个 2s 窗）；**第 1 窗是 depth 适配后的过渡
2x 窗（退避=1），已剔除，只算稳态窗**。四档 fg=game/re9 5/5、0 退避触发、0 srcpause。跑完恢复 installed 默认实例。
原始：`flicker_results\live_ab\{A_ctl_default,B_ctl_cap2,C_cand_tpair,D_ctl_early}.log` + `live_ab_parsed.json`。

| 档 | 稳态 out fps（逐窗）| out均 | src EMA | render 对/s | mult | [lat]均 | pace p90 | >12ms | epoch | infer | CB1wait |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| A ctl 默认 | 97/109/108/107 | **105.2** | 37.7 | 38.8 | 2.71 | **70.63** | 21.38 | 19.7% | 13.10 | 5.84 | 1.01 |
| B ctl `XMX_LOWFPS_CAP=2` | 84/86/84/84 | **84.5** | 42.5 | 42.3 | 2.00 | **62.20** | 34.06 | 34.5% | 9.35 | 5.60 | 2.58 |
| C cand `XMX_LOWFPS_T_PAIR=1`（+TRACE）| 94/106/106/108 | **103.5** | 42.4 | 39.8 | 2.61 | **68.44** | 22.02 | 22.0% | 12.37 | 5.80 | 1.30 |
| D ctl `XMX_NPU_EARLY=1` | 79/94/95/92 | **90.0** | 44.3 | 35.5 | 2.54 | **56.25** | 33.50 | 23.8% | 12.73 | 5.74 | 2.52 |

- A 帧分布 2×96/3×214/4×3；B 全 2×340（cap2 生效，2x 对照）。
- **C 的 TRACE（n=348）**：t1 mean **0.3327**（med .3323，.220–.423）、t2 mean **.6522**（.496–.794）→ 隐含
  ema_pair≈25.05ms → D/25.05=.3327（按设计生效）；同窗 `0.98/ratio_eff` 推的旧 t_step 均值 .353 → T_PAIR 把 t 降 ~6%。
  C 的 out 103.5 / lat 68.44 与 A（105.2/70.63）同档。
- **D（EARLY）**：lat 56.25（−14.4ms）但 out 90（−15%）、drop 18.75 帧/窗（A 6.25）→ 不满足 out≈120，不推荐。
- **B（cap2）**：out 84.5、lat 62.2；其 pacing 更差（>12ms 34.5%）——2x 对照用，非目标档。
- ⚠ 源 fps 四档间漂移大（A 的 4 稳态窗 src 42→34，C 42→47）→ 绝对 out 跨档不可细比；C 在源更高时 out 103.5 ≈ A 105.2。
  观感需用户反馈（C 是否比 A 闪动轻）。

## 6d. 新默认规则：`XMX_LOWFPS_3X_CEIL=90`（2×src_EMA ≥ 90 → 固定 2x；< 90 → 分数节拍）

用户原话「高于90帧不用自动切换×3，低于90再切」。实现：`LowfpsApply3xCeil(cfg, ceil_fps)`（`lowfps_governor.h`）——
ceil>1 时把 frac 的进入/退出门槛收紧为 `min(现有, ceil/2)` = 45.0 / `min(现有, ceil/2+0.5)` = 45.5 fps。
判据是 **2×src_EMA（预测 2x 输出）**，不是切换后的实际 out → 不会因 out 抖动来回切；再加 +0.5fps 滞回与
τ=0.5s 慢平滑 src EMA、enter hold 0.5s / exit hold 1.0s（用户要快响应后从 1.0s/0.8s/2.0s 调下来）。
main：`XMX_LOWFPS_3X_CEIL` 默认 90（0=关→回旧 59.5 门槛；可调）。
`XMX_LOWFPS_T_PAIR` 默认 true（用户 live 反馈）。

- **selftest**（`--lowfps-selftest` PASS fails=0，新增 [I] 块）：
  `[I2x]` src EMA 59/55/50/48/46/45.5/45 → 240 对全部 frames=2、frac_on=0（2x 预测 118…90）；
  `[I3x]` 44fps → frac_on at **0.52s**（快响应后）、avg=**2.672**（expect 2.673）、3x pairs=121；
  `[Ihyst]` 44.9/45.2 交替 ×600 → **frac toggles=1，frac_on=1**（最多进一次，不来回振荡）；
  `[Islow]` 44fps 先进 frac，再喂 43/50 抖动 ×800 → **toggles=1、frac_on=0**（τ=0.5s 慢平滑能退出）；
  `[Ioff]` ceil=0 → enter 59.5/exit 60，50fps frac_on=1（旧行为）；`[I]` T_PAIR default ON / 3X_CEIL default 90。
- **旧 live log（541 窗）回放预测**：srcEMA≥45 的窗 **240 个（44.4%，均 47.5）** → 新规则固定 2x，out=2×src 均 **94.9**
  （现在 105.3）；其余 301 窗（均 41.3）保持分数节拍 out 105.6 → 总体 105.5→**100.9**。src EMA 直方：
  30–35:8 / 35–40:62 / 40–45:231 / 45–50:221 / 50+:19 → 门槛正好在峰值 44–48 附近 → 滞回+hold 很关键。
- **build（最终 BA2A）**：`build-mingw.ps1` 增量 → 成功；exe
  **`BA2A95B03C5ECF1233FF366CA918148747062882EB501C275A3AD0BACA857A7C`**（1,593,326 B）；
  `--cadence-selftest` rc=0、`--lowfps-selftest` rc=0（PASS）。
- **响应加速（用户要求，最终版）**：τ 1.0→**0.5s**、enter hold 0.8→**0.5s**、exit hold 2.0→**1.0s**
  （仅 ceil 模式设置；旧 59.5 路径不变）。selftest：`[I3x]` 44fps → frac_on **0.52s**（原 0.82）、avg 2.672；
  `[Ihyst]` 44.9/45.2 交替×600 → toggles=1、frac_on=1（只进一次不振荡）；`[Islow]` 43/50 抖动 → 能退出。
- **live 迭代**：
  - 00:49 第一版 297F（raw EMA 无平滑）：T_PAIR 默认生效（trace t1 .3321）；但 3X_CEIL 没退出 frac
    （src EMA 47→50.8→52.7 仍 frac_on=1，out 105.1）→ 根因 raw src EMA 0.8/0.2 逐帧抖、2s exit hold 攒不满。
  - 00:53 第二版 1FD1（τ=1.0/exit 2s）+ 高负载：**默认启动卡 depth1 70s 没升 depth3**（见 §6e）→ 改用
    `XMX_NPU_DEPTH=3 XMX_LOWFPS_BACKOFF=0` 跑 25s/12 窗：out 均 102.92、lat 69.34、pace p90 19.46、t1 .337；
    **一窗 src 47.2 → frac_on=0 → out 91（2×45.5）**（前一窗 src 50.3 仍 frac：平滑+hold 滞后）；其余源 37–44 → frac。
  - **00:58 最终版 BA2A（τ=.5/enter .5/exit 1s + grace 修）默认启动：adapted in 9.9s**（此前 70s 卡）；
    25s/10 窗：out 均 **108.6**（102–111）、lat 70.8、pace p90 17.69、>12ms 15.4%、epoch 13.12、CB1wait .85、
    t1 .3262、frames 2×188/3×582/4×17；src EMA 均值 41.3（窗端在 38–46 抖）→ 没有持续 ≥45.5，slow EMA 平均
    <45 → 仍分数节拍（out 102–111 同旧；源确实 <45 的预期行为）。0 退避触发、0 srcpause。

## 6e. 修：srcpause grace 把「depth1→3」升级路径挡死（v11.9 live 00:49 / 00:53 复现）

- **现场**：高负载下默认 depth1 → CB1wait ~42ms → 1s 窗渲染 19.8fps<20 → `present-stall` 软复位（停 Grab
  500ms）→ 下一张源帧 srcgap 300–440ms → `srcpause_recover`（清窗口/EMA/gov，grace=6s）→ 1s 窗 watchdog
  只静默 2.5s（`stall_srcgap_until`）→ 2.5s 后仍 <20 → 再软复位 → 再 srcgap → 再 grace……每 4–5s 一轮，
  **grace 永远续期** → 窗级 `ObserveWindow` 永远被 `now >= srcpause_grace_until` 跳过 → 从没 level2 →
  从没短探测 → 从没 depth3。（00:52 段：srcpause 14 次/70s、present-stall 69、软复位 32、rebuild 24；
  render 20fps、源 ~50fps、CB1wait 42ms。）
- **修**（3 处 + 1 纯逻辑 helper）：watchdog 在 srcpause grace 内也静默 —
  `LowfpsStallWatchdogSuppressed(now, stall_srcgap_until, srcpause_grace_until)`
  = `now<stall_srcgap_until || now<srcpause_grace_until`（`lowfps_governor.h`）；逐对 watchdog
  （1s 窗<20 / 逐对呈现>blockEff）用它；worker 阻塞、2s 窗<20 两个判据加 `now >= srcpause_grace_until`。
  → 不再自己暂停 → 不再 srcgap → grace 到期后窗级 `out 40 < 0.55×expected(48×2=96→52.8)` 照常 severe →
  level2 → 2.5s → depth1 短探测失败 → depth3。
- **selftest 新增 [J]**：`LowfpsStallWatchdogSuppressed(3, 2.5, 6)=true`；6.1 时 false（重新生效）；
  live-like 窗 (out 40 / src 48 / avg frames 2.0) → `ObserveWindow` = kBoWinOut → level2。PASS fails=0。
- **live 00:58 最终版默认启动 = 9.9s 升到 depth3**（启动段 1 次 srcpause → watchdog 被抑制（日志
  「低帧抑制: 2s 窗渲染 19.8 fps < 20 但源EMA 48.0 fps」）→ 未软复位 → 压力退避 → level2 → 短探测失败 →
  depth3；`[pacing] 3x ceiling=90 ... slowτ=0.5s hold=0.5/1.0s`）。随后 25s：out 108.6、lat 70.8、CB1wait .85、
  0 srcpause。→ 修前 70s 卡 20fps，修后 9.9s（与 00:34 轻载启动同档）。

## 7. 建议用户怎么测（A/B，每段 ≥10–15 s，RE9 前台）

1. **现状（3x 分数节拍）**：`XMX_LOWFPS_TRACE=1` 跑 15s，看闪动并留 log → 得到逐对 `[lowfps-trace] dt→frames→t=[]`
   （本轮的日志没开 trace，只能由 ratio_eff 反推）。
2. **`XMX_LOWFPS_CAP=2`（2x 对照）**：out≈86、lat≈62.5、t=.5。**若闪动消失 ⇒ 是 3x 分数节拍特有**；
   若同样闪 ⇒ 与分数节拍无关（flow/显示链/旧问题）。
3. （可选）**`XMX_NPU_EARLY=1`** 不设别的：看 `[lat]`/out 与 `[pace] >12ms` 是否改善；不行就回 default。
4. （可选，诊断）`XMX_NPU_DEPTH=2`：只看观感是否变好（预计 out 掉到 ~75–90）。
5. 对照时看这些字段：`[main] 输出 平均 x.xx (N fps)`、`[lat] 源帧→present 平均`、`[pace] …>12ms K/N`、
   `[lowfps] … 2×a 3×b 4×c`、`[lowfps-frac] 末对 ratio_eff … frames=`。
6. （候选）**副本 exe** 上 `XMX_LOWFPS_T_PAIR=1` + `XMX_LOWFPS_TRACE=1` 对 不设 env：看闪动是否减轻；
   t 应从 ~0.36/0.73 变 ~0.33/0.66。out/lat 预计不变；无改善就回默认。

## 8. 复现

```powershell
# cwd = 工作区根
py310\python\python.exe xmx-framegen-flicker\tools\flicker_eval.py     # ~200s；anchor + 22t PSNR + 3x 时域指标
py310\python\python.exe xmx-framegen-flicker\tools\cadence_eval.py     # ~163s；40–60fps Bresenham 节拍（读 flicker_eval 模块）
py310\python\python.exe xmx-framegen-flicker\tools\blend_sweep.py      # ~11s；α(t)/m(t) 扫描
py310\python\python.exe xmx-framegen-flicker\tools\parse_live_log.py   # ~1s；live 541 窗统计 + 延迟预算
py310\python\python.exe xmx-framegen-flicker\tools\flow128_compare.py  # ~60s；128×256 网格对照
powershell.exe -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-flicker\build-mingw.ps1  # 12.1s 增量
# selftest 用 python subprocess（Start-Process -Wait 对本 exe 会挂）:
#   subprocess.run([r'xmx-framegen-flicker\xmx_framegen.exe','--cadence-selftest'], cwd=...)
#   subprocess.run([... ,'--lowfps-selftest'], cwd=...)
```

| 文件 | 内容 |
|---|---|
| `flicker_results\flicker_results.json` | 14 case × 22 t 的 mse/psnr + 1/3↔2/3 的 flux/bias/swing/corr/flip（含 delta）|
| `flicker_results\tables.md`, `tables_quick.md` | flicker_eval 打印的表（anchor/逐 case/汇总）|
| `flicker_results\cadence_eval.json` | fps→n 分布、slot/flux（learn/const）|
| `flicker_results\blend_sweep.json` | m(t)/α(t) 扫描 |
| `flicker_results\live_v119_stats.json` | live 窗统计、t_step、延迟预算 |
| `flicker_results\flow128_compare.json` | 128×256 网格 const/learn 的对照（回流格式的代价）|
| `tools\*.py` | 上述脚本（只依赖 numpy + 既有数据，没改 main/installed）|
| `FLICKER_FIX.diff` | 仅 `src/main.cpp`（`lowfps_t_pair` 默认关开关，3 hunk）|

## 9. 局限 / 没做

- 模型集是合成 14 case（解析 GT），不是真游戏帧；每 case 只有一对 f0/f1 → **测不到跨对流畅性**（flow 逐对抖动、
  实际显示 vsync 对齐），也无法代表 RE9 转视角的真实 motion。
- 时域指标是「全参考误差变化」，不是人眼闪烁感知模型；没有 HUD/文字/细线专属的闪烁指标。
- live 数字来自其他 agent 的 541 窗默认 v11.9 log（没开 `XMX_LOWFPS_TRACE`），**我没跑 live、没动 RE9、没动 main/installed**。
- 没有实测 `XMX_NPU_EARLY=1` / `XMX_NPU_DEPTH=2` 在 v11.9 的行为；没有做「按真 span 算 cadence n」的代码实验。
- 没改 shader；只加了默认关的 `XMX_LOWFPS_T_PAIR` 开关（§6b）并重编副本 exe；main/installed 未动。
