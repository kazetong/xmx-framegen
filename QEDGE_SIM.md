# QEDGE_SIM — qedge 数值验收

日期：2026-12-19（工作区时间）  
范围：只写 `xmx-framegen-qedge/tools/qedge_sim.py`、本报告与 `tmp/qedge-sim/`；未改 `xmx-framegen` 主目录，未改 qedge shader。  
复现：`py310\python\python.exe xmx-framegen-qedge\tools\qedge_sim.py`（输出 `tmp/qedge-sim/metrics.json` 与 PNG）。数值来自 `112x64_ref.npz` 的 fp32 网络输出，**不是 GPU 抓帧/真实游戏 AB**。

## 0. 结论先行

1. **默认全开 qedge（EDGE=1, TAU=6, SNAP=1, MASK=1, RES=1, HUD 各默认）在这套 640×480 验收上不是净收益，反而略退。** 3 个有 GT case 的算术平均：整幅 PSNR **30.078 → 29.939 dB（−0.139）**，GT 梯度加权 PSNR **19.787 → 19.605 dB（−0.182）**。分 case：roll42 −0.212 dB、roll85 +0.052 dB、cross53 −0.258 dB（整幅）；边缘加权 −0.232 / +0.021 / −0.335 dB。时间抖动代理也 3/3 变差（平均 −0.143 dB）。
2. **原默认阈值下唯一三 case 都正向的单项是 RES-only**（`EDGE=1, TAU=6, SNAP=0, MASK=0, RES=1, HUD=0`）：整幅 PSNR +0.019 / +0.010 / +0.049 dB，边缘加权 +0.020 / +0.012 / +0.086 dB；平均整幅 30.104（+0.026）、EW 19.826（+0.039）。幅度很小，不足以单独证明观感收益。若把 RES-only 的 TAU 从 6 改到 0.5–0.75，平均整幅可到 30.159–30.161（较基线 +0.081～0.083 dB）、EW 19.918–19.924；但这是在同一批合成 case 上调参，**属于探索档，不能直接当 1080p/真实游戏默认**。
3. **默认阈值不合理，尤其 HUD。** 3 case 的 g 最小值 0.607 / 0.571 / 0.673，`g<0.5` 是 **0 像素** → 默认 `HUD_G=0.5` 的 `g >= HUD_G` 条件恒真，`HUD_FLOW=1.5` 的限流被旁路。roll42/roll85 分别误放行 **476 / 289 个**高梯度像素（占全图 0.155% / 0.094%），其中 **82.1% / 79.9% 的放行像素比关 HUD 更差**，在 roll85 上产生肉眼可见的新增白点/亮斑。roll42 仅 3/476 由 flow 条件放行，其余全靠 g；`HUD_FLOW` 从 0.5→12 扫描完全无变化。
4. **默认 HUD 对 moving crosshair 也不生效**：cross53 99.372% 像素走 A3 早退（背景 cur≈prev），其余 0.628% 的移动准星/方块边缘 `diff>0.01`，HUD 放行 **0 像素**。baseline 的 cross53 已明显错（EW 仅 10.23 dB；图上十字变横线/错位）；qedge 的流上采样/重加权没有修好（EW 9.90）。核对准星中心附近的网格点，flow0≈(−3.48,−1.29) px、flow1≈(+3.14,+1.04) px，方向是对的（约应 −2.5,−1.5 / +2.5,+1.5）；全图均值受大面积纯灰无约束背景影响，**不能**当方向判据。所以这不是 flow 符号 bug，更像 112×64 粗流对 2px 细线的局部估计/遮挡不匹配；cross53 是 flow 失败压力 case，不能全归因 qedge。
5. **算术/接线没有发现 bug；发现的是默认判据的实质性误放行（HUD 回归）。** 未改 shader，因此没有重 build/重跑 selftest 的必要（交接状态是 build + 双 selftest 已 PASS）。`g` 的 medoid/平方距离和、`exp(-sqrt(dev)/TAU)`、四邻权重/CLAMP_TO_EDGE、A2 odds、A1 clamp、HUD 的 2×2 采样相位均与 `interp.frag` 逐项一致；“开关全 0”与 baseline 逐像素差 **0.0**，见 §1.3。
6. **建议默认：保守回滚 `XMX_EDGE=0`。** 如果必须保留 qedge 框架，只保留 RES：`XMX_EDGE=1 XMX_EDGE_TAU=6 XMX_EDGE_SNAP=0 XMX_EDGE_MASK=0 XMX_EDGE_RES=1 XMX_EDGE_HUD=0`（或探索性 `TAU≈0.5–0.75`）。**HUD 应默认关闭**；MASK=1 在 roll42/cross53 明确负收益；SNAP=1 基本中性。HUD 判据不要只修阈值后直接上：当前 `g>=0.5` 在平滑运动场几乎处处成立，任何 `cur≈prev` 的偶然高梯度点都会被透传，需要重新设计“准星/UI 证据”而不是仅放宽 diff。

## 1. 复刻口径与验证

### 1.1 640×480 ↔ 112×64 的真实关系

| 项 | 运行时 / 本次复刻 |
|---|---|
| `cases_eval.npz` 的 `*_f0` | **uPrev**，640×480 float32 0..1 |
| `*_f1` | **uCur**，640×480 float32 0..1 |
| `*_gt` | 仅 roll42 / roll85 / cross53；figures 无 GT |
| `refs/112x64_ref.npz` 的 `img0/img1` | 只是网络在 112×64 的输入（`ifnet_npuin.comp` 用 grid 中心双线性下采样）。把 `cases` 的 f0/f1 用同相位双线性缩到 64×112 后，3 个 case × img0/img1 与 refs 的 **max|Δ|=0.0**（本机 numpy 与 torch 插值结果 bit 相同）。它们不直接参与合成 warp。 |
| `flow0/flow1` (grid 像素) | 运行时 `ifnet_npuout.comp` 写 RGBA16F 前乘 `sx=640/112=5.714285714`、`sy=480/64=7.5`。本仿真先乘同样非等比尺度，再按全分辨率取样。**mask/res 不乘尺度**。 |
| `mask/res` | mask 已 sigmoid，res 原样；都在 112×64 网格，shader 用普通 `texture()` 线性放大。 |
| `uFlowRef/uMaskRes` 纹理 | 实际是 **112×64 RGBA16F**（`vk_renderer.cpp` 的 `ifnet_flow_image_`/`ifnet_mask_image_`），不是 640×480。 |
| 采样相位 | 基线 `texture(flow, uv)`：在像素中心 `p`，`gpos=(p+0.5)*(112/640)-0.5`（y 同理 64/480）。qedge 的四邻 `texelFetch` 是同一个 `gpos`、同 `wf=gpos-floor(gpos)`、四角各自 clamp 到 [0,grid-1]。 |
| warp 坐标 | `f0/f1` 全分辨率双线性 CLAMP_TO_EDGE，位置 `p + flow*fk`（p 为整数像素下标、flow 为全分辨率 px）；即 `uv=(gl_FragCoord+flow*fk)/WH`。 |
| `t` | 主表 t=.5：`fk=(1,1)`；时间代理用 .25/.5/.75，`fk=(2t,2(1-t))`，`tt=clamp(t,.05,.95)`。 |

补充：cross53 的 refs 是 `cross53_f0(300,220) → cross53_f1(305,223)`，GT 在中间 (302.5,221.5)。按 shader 的 `p+flow0` 取样，flow0 应约 (−2.5,−1.5) px、flow1 应约 (+2.5,+1.5) px；准星中心附近网格点 (52,29)/(53,30) 的 flow0≈(−3.48,−1.29)/(−2.79,−1.29) px、flow1≈(+3.14,+1.04)/(+3.97,+0.97) px：**方向是对的**，只是粗/偏（全图 xy 均值 (+0.105,+2.075)/(−0.253,−2.150) px 不能用来判方向：大面积纯灰背景下采样值相同，流本身无约束）。baseline 的十字变横线/错位更符合 112×64 粗流对 2px 细线的局部误差；对 cross53 的 qedge 边缘结论应只作“模型流失败压力测试”，不能全归因于 qedge。

### 1.2 仿真数学

`qedge_sim.py` 的 `simulate()` 按 shader `pad==2` 分支顺序实现：flow/mask/res 双线性 → edge_on 时计算四邻 medoid/dev/g 并 `fl=mix(favg,medoid,snap*(1-g))` → `tt/fk`、`flowPx` → A3 早退（`diff<=.003 || flowPx<.5` → cur）→ A3b HUD 判定（`diff<=hud_diff && |cur−cavg|>=hud_grad && (flowPx<=hud_flow || g>=hud_g)` → cur）→ `mr.x *= 1−mask*(1−g)`、`mr.yzw *= 1−res*(1−g)` → A2 mask odds、warp、A1 [min(w0,w1), max(w0,w1)] clamp、[0,1] clamp。`hud_on` 在 C++ 里已乘 `edge_on`，所以 `edge_on=0` 时 HUD 也不生效。  
HUD 的 `cavg`：shader 是 `uv + 0.5*vec2(invW,invH)`，采样坐标等价于 `p+0.5` 像素中心 → 实际平均 `(i,i+1)×(j,j+1)` 四个像素（不是以 i 为中心的 2×2），边缘用 clamp；本脚本逐像素照此复刻。  
浮点为 np.float32 数学模拟；未模拟 GPU 的亚纹素滤波精度/sRGB 输出/显示；`--fp16-storage` 把写进 RGBA16F 的 flow/mask/res 先量成 fp16（运行时确为 RGBA16F）。

### 1.3 自检

- `qedge_sim.py` 内置 `selftest()`：线性 ramp 的双线性+CLAMP_TO_EDGE 边界、`_grid_fetch4` 的 4-tap 加权平均与 `texture()` 双线性等价、向量化 medoid/dev 与 4 个候选逐一穷举的暴力解一致；本次运行 PASS。
- `edge_on=1` 但 SNAP=MASK=RES=0、HUD=0 时与 baseline 的最大绝对差：3 case 均 **0.0**；baseline 路径（显式四邻 favg）与 `_bilinear` 自检通过。`EDGE=0` 对应旧 `texture()` 路径。
- `--fp16-storage` 复跑 baseline/full/res_only：相对 fp32 主表的整幅 PSNR 最大差 **0.00248 dB**；结论不变（`tmp/qedge-sim/fp16/metrics.json`）。
- 说明：主表每 case 的 EW/PSNR 是确定性数值；行末 mean 是 3 个 case 的算术平均（仅作概览）；没有真人盲测/AB，不声称统计显著性。

### 1.4 指标定义（写清）

- **整幅 PSNR**：`10 log10(1 / MSE)`，MSE 对 H×W×3 RGB（0..1）所有元素平均，峰值 1。
- **EW-PSNR（GT 梯度加权，主边缘指标）**：`Y=0.2126R+0.7152G+0.0722B`；GT luma 的中心差分梯度 `gx=(Y[:,x+1]-Y[:,x-1])/2`、`gy` 同理，边界取前向/后向差；权重 `w=sqrt(gx²+gy²)`（全图自然图边缘 >0，静止平色区 0）。`WMSE=Σ w * [mean_c(pred−gt)²] / Σ w`，`EW=10log10(1/WMSE)`。另在 JSON 存了 `ew_psnr_motion`（权重 `|Ycur−Yprev|`）：baseline→full 为 26.065→25.828（roll42）、25.518→25.613（roll85）、11.556→11.107（cross53），与 GT 梯度结论同向（除 roll85 小幅升）。
- **时间稳定代理 T-Jerk**：对同一参数分别取 t=.25/.5/.75 得 S.25/S.5/S.75，令二阶时间差 `D=S.5−0.5*(S.25+S.75)`；用**同一 GT 梯度权重 w** 算 `SWMSE=Σ w*mean_c(D²)/Σw`，`T-Jerk=10log10(1/SWMSE)`（dB，**越高=相邻时间越平滑/抖动越小**；它没有 .25/.75 GT，只作代理，不能代替 PSNR）。表中 baseline/full 的 jerk 列为该值。
- **warp 一致性代理**（JSON `info.*.warp_disagree_active_mean`）：`||w0−w1||₂` RGB 的平均（仅非早退/HUD 行）；baseline 0.0858/0.1023/0.3670，full 0.0858/0.1024/0.3741，**full 没有改善，cross53 变差 1.9%**（且该值大来自上游粗流的失配）。仅参考。

## 2. 结果（t=0.5，640×480）

### 2.1 baseline vs qedge 全开

- baseline：`EDGE=0`（旧 `texture()` 路径，含原 shader 的 A1/A2/A3）
- full：`EDGE=1, TAU=6, SNAP=1, MASK=1, RES=1, HUD=1` + HUD_DIFF=.01, HUD_FLOW=1.5, HUD_GRAD=.06, HUD_G=.5

| case | 整幅 baseline | 整幅 full | Δ整幅 | EW baseline | EW full | ΔEW | T-Jerk baseline | T-Jerk full | Δ jerk |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| roll42 | 29.240 | 29.029 | **−0.212** | 25.406 | 25.174 | **−0.232** | 27.533 | 27.504 | −0.029 |
| roll85 | 27.404 | 27.455 | +0.052 | 23.724 | 23.745 | +0.021 | 22.717 | 22.659 | −0.058 |
| cross53 | 33.590 | 33.332 | **−0.258** | 10.231 | 9.896 | **−0.335** | 13.032 | 12.689 | −0.343 |
| 算术平均 | 30.078 | 29.939 | **−0.139** | 19.787 | 19.605 | **−0.182** | 21.094 | 20.951 | −0.143 |

结论：只有 roll85 整幅/EW 微升（+0.05/+0.02），roll42 与 cross53 都退；平均为负。EW 对“人物/准星边缘”更敏感，下降更大。T-Jerk 3/3 变差。**默认 full 不应作为“已验收通过”的默认。**

### 2.2 消融（同 t=.5，全部基于同一复刻）

`no_X` = full 把该分量置 0；`X_only` = 只开该分量（其余 SNAP/MASK/RES=0,HUD=0，edge_on=1 以便算 g；HUD-only 也是其余 0）。表中 mean 列为三个 case 的 PSNR 算术平均。

| variant | 整幅 r42 | 整幅 r85 | 整幅 cross | mean整幅 | EW r42 | EW r85 | EW cross | meanEW |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| baseline | 29.240 | 27.404 | 33.590 | 30.078 | 25.406 | 23.724 | 10.231 | 19.787 |
| full | 29.029 | 27.455 | 33.332 | 29.939 | 25.174 | 23.745 | 9.896 | 19.605 |
| no_snap | 29.024 | 27.458 | 33.357 | 29.946 | 25.164 | 23.762 | 9.932 | 19.619 |
| no_mask | 29.248 | 27.394 | 33.620 | 30.087 | 25.433 | 23.711 | 10.288 | 19.811 |
| no_res | 29.013 | 27.446 | 33.291 | 29.916 | 25.157 | 23.734 | 9.822 | 19.571 |
| no_hud | 29.046 | 27.474 | 33.332 | 29.951 | 25.182 | 23.755 | 9.896 | 19.611 |
| snap_only | 29.248 | 27.402 | 33.581 | 30.077 | 25.422 | 23.708 | 10.218 | 19.783 |
| mask_only | 29.026 | 27.467 | 33.312 | 29.935 | 25.155 | 23.761 | 9.854 | 19.590 |
| **res_only** | **29.259** | **27.413** | **33.638** | **30.104** | **25.426** | **23.736** | **10.317** | **19.826** |
| hud_only | 29.222 | 27.385 | 33.590 | 30.066 | 25.397 | 23.714 | 10.231 | 19.781 |

读数：
- **MASK 是主要负项**：no_mask 比 full 整幅平均 +0.148 dB；mask_only 在 roll42/cross53 分别比 baseline −0.215/−0.278 dB；`EDGE_MASK` 从 0→1 在 full 下三 case 单调下降（JSON `sweeps.edge_mask`）。默认 MASK=1 建议关。
- **RES 是唯一一致正项**：res_only 相对 baseline 三 case 整幅 +0.0187/+0.0096/+0.0487 dB，EW +0.0202/+0.0115/+0.0860 dB；T-Jerk 也 3/3 微升（+0.008/+0.004/+0.069 dB）。但幅度仅 ~0.01–0.09 dB，属于“勉强正向”，不是强证据。
- **SNAP 基本中性**：snap_only 相对 baseline −0.001（平均），逐 case ±0.01；full 里 no_snap 相对 full 只 −0.004/+0.003/+0.024（有正有负）。没有看到坏的新鬼影，但没有拿到稳定收益。
- **HUD 单独就有负作用**：hud_only 三个 case 相对 baseline 整幅 −0.018/−0.019/−0.000 dB；full→no_hud 分别 +0.017/+0.019/+0.000 dB。虽然 dB 小（命中像素少），但 roll85 是可见亮点，见 §3.1 图。
- `no_hud` 还略升；但去掉 HUD 仍低于 baseline（29.046<29.240，27.474≈27.404 微升，33.332<33.590），说明 **SNAP+MASK+RES 的组合本身也不通过**，不是仅 HUD 的锅。

### 2.3 阈值扫描

**(a) TAU（核心三件，HUD=0 以排除 HUD；SNAP=MASK=RES=1）—— 整幅 PSNR：**

| TAU | roll42 | roll85 | cross53 | 说明 |
|---:|---:|---:|---:|---|
| 1.5 | 28.219 | 27.285 | 32.652 | 过强 gating，大幅退 |
| 3 | 28.781 | 27.458 | 33.060 | 退 |
| 4 | 28.918 | 27.475 | 33.195 | 退 |
| **6（默认）** | **29.046** | **27.474** | **33.332** | 仍低于 baseline（29.240/27.404/33.590） |
| 8 | 29.104 | 27.466 | 33.405 | 逐步接近 baseline |
| 12 | 29.157 | 27.452 | 33.472 | 仍退 |
| 20 | 29.194 | 27.437 | 33.519 | 仍退 |
| 40 | 29.219 | 27.422 | 33.555 | 仍退 |
| 1000 | 29.240 | 27.405 | 33.588 | 约等于 baseline（g≈1，机制失效） |

全表（含 EW）在 JSON `sweeps.tau_core` / `tau_full`；full+HUD 的 tau 曲线因 HUD 仍开在 tau 大时还停在 HUD-only 值，故这里用 HUD=0 看纯核心。**结论：没有任何正向 TAU；越小越差，默认 6 并非调参最优点，但调大只是退化成 baseline（TAU=1000 几乎全等）。不改 g 公式的前提下，只能说明这组测试不支持该 gating。**

**(b) HUD 阈值单变量（HUD-only；SNAP=MASK=RES=0，其余默认）——整幅 PSNR：**

| 设置 | r42 | r85 | cross | 评注 |
|---|---:|---:|---:|---|
| baseline | 29.2404 | 27.4038 | 33.5898 | 参照 |
| hud_diff=.003 | 29.2404 | 27.4038 | 33.5898 | 等价 baseline（A3 已早退） |
| **hud_diff=.01（默认）** | 29.2223 | 27.3853 | 33.5898 | 退 |
| hud_diff=.02 | 29.1298 | 27.2966 | 33.5898 | 更退 |
| hud_diff=.05 | 28.6814 | 26.8278 | 33.5838 | 很退 |
| hud_grad=.02 / .06 / .15 / .20 | 29.1984 / 29.2223 / 29.2352 / 29.2362 | 27.3704 / 27.3853 / 27.3993 / 27.4004 | 33.5898 | 提高 grad 只少放行；.20 仍略低于 baseline |
| hud_flow=.5 / 1.5 / 3 / 6 / 12 | 29.2223 全同 | 27.3853 全同 | 33.5898 全同 | 在本suite完全无响应（g 分支包办） |
| hud_g=.25 / .5 / .75 / .9 / 1 | 29.2223 / 29.2223 / 29.2230 / 29.2286 / 29.2404 | 27.3853 / 27.3853 / 27.3855 / 27.3906 / 27.4038 | 33.5898 | 只有 ≈1 才等效关闭；默认 .5 恒真 |

**结论：`HUD_DIFF=.01`、`HUD_G=.5` 是主要问题；`HUD_FLOW=1.5` 没起作用。** 把 `HUD_GRAD` 提到 .2 也只是减少误放行，不能变成正收益；`HUD_G=1` 等于关闭 HUD（因为本 suite g<1 全像素），不会“修好” HUD。

**(c) RES-only 的 TAU 探索（`SNAP=0,MASK=0,HUD=0,RES=1`）——整幅 PSNR：**

| TAU | r42 | r85 | cross | mean整幅 |
|---:|---:|---:|---:|---:|
| .25 | 29.302 | 27.401 | 33.754 | 30.152 |
| **.5** | **29.312** | **27.423** | **33.749** | **30.161** |
| **.75** | **29.310** | **27.429** | **33.740** | **30.159** |
| 1 | 29.304 | 27.430 | 33.729 | 30.155 |
| 1.5 | 29.293 | 27.428 | 33.711 | 30.144 |
| 2 | 29.285 | 27.425 | 33.695 | 30.135 |
| 4 | 29.267 | 27.417 | 33.657 | 30.114 |
| **6（RES-only 常规）** | **29.259** | **27.413** | **33.638** | **30.104** |

EW 全表在 `sweeps.res_only_tau`。TAU=.5–.75 是探索性最大点（平均整幅约 +0.08、EW 约 +0.13 dB），TAU=.25 roll85 已微低于 baseline。不把它写成推荐默认，原因是同批数据调参且幅度小。

### 2.4 时间代理 / 其他 t

- T-Jerk 已列主表：full 在 3/3 都比 baseline 差（−.029/−.058/−.343 dB），即二阶时间差更大；roll85 虽然 t=.5 PSNR +0.05，但 jerk 更差，没有看到“更稳”的一致证据。RES-only、SNAP-only 对 T-Jerk 多数微升，幅度 <0.1dB。
- `.4/.6`：本批 GT 只对 t=.5（roll 平移 GT 与 cross 中点），无法对 .4/.6 算有意义的 PSNR；已按同 shader 的 fk 规则实际跑了 .25/.5/.75 供 T-Jerk，未伪造 quarter GT。

## 3. 默认判据与 bug 审计（重点）

### 3.1 HUD 误放行：默认配置下的真实回归

默认 full 的命中统计（占全图 307200 像素）：

| case | A3 early frac | HUD pass count (frac) | g min | g mean | (1−g) mean | g<.5 |
|---|---:|---:|---:|---:|---:|---:|
| roll42 | 0.075% | **476 (0.155%)** | 0.607 | .9222 | .0778 | **0** |
| roll85 | 0.037% | **289 (0.094%)** | 0.571 | .9226 | .0774 | **0** |
| cross53 | 99.372% | **0 (0.000%)** | 0.673 | .9560 | .0440 | **0** |

- 对 roll42/85 的 HUD 候选：`flowPx` 中位 4.65px / 10.45px（远超 HUD_FLOW=1.5），**g 全部 >=.5**。roll85 289/289 全靠 g 分支放行；roll42 476 中 473 靠 g，另 3 个由 flow 放行但本来也满足 g。`HUD_FLOW` 扫 0.5–12 完全无变化，证明在当前 flow 分布下 g 分支把 flow 限流架空了。
- 对比同一 full 参数 `hud_on=False`：被 HUD 放行的像素中，**roll42 82.1%、roll85 79.9% 的像素 MSE 变大**；通过像素的平均逐像素 MSE 从 no-HUD 的 0.000745→0.003898（roll42，5.2×）/ 0.001477→0.009803（roll85，6.6×）。全图 PSNR 因此 −0.017/−0.019 dB；EW/视觉影响大于数字。
- 视觉证据：`tmp/qedge-sim/roll85_hudablate_compare.png`（大幅 4×）中 `qedge full` 有大量新增白点，`qedge no_hud` 中消失（baseline/GT 也有原图自身的少量亮点，需对比去看）；`roll85_crop4x_compare.png` 同样可见 full 的白点。新增白点不是 SNAP/MASK/RES 造成，是 HUD 把运动中的高梯度像素偶发 `diff<=.01` 当静态 UI 透传。
- 反例：cross53（真正的移动准星）HUD 0 命中，因为其 `diff` 通常 >.01；HUD 只对“本来 nearly static”像素有影响，无法保护会动的准星。**所以“A3b 默认保护准星”在这组素材没有兑现。**

### 3.2 g 定义/阈值是否合理

- 计算本身没错：4 邻两两平方距离、每种场取平方距离和最小的 medoid、dev=四邻到 medoid 的最大平方距离，再 `exp(-sqrt(max(devA,devB))/max(tau,1e-3))`，与源码/注释一致；`medoid` 独立选 a/b 是源码刻意写明的（是否该联合选是设计问题，不是算术 bug；本次没有证据表明它是主因）。
- 该 suite 的 `g` 均值 .92–.96，最低 .57–.67；`g<.75` 仅 1.02%/0.81%/0.27% 的像素。也就是默认 TAU=6 下“高分歧区”几乎不出现：`(1−g)` 均值只有 4.4–7.8%，MASK/RES 的乘子 `1−strength*(1−g)` 平均只改 4–8%，而 `g>=.5` 恒真把 HUD 的 g 门变成恒开。
- 机制不是没写，是**尺度和阈值对 640×480/本 suite 不匹配**（且 g 的流差是全分辨率 px，跟分辨率/网格间距有关）。在 1080p 或大运动下可能不同，需另验；不能把 640×480 的负结论外推成“1080p 一定也如此”，但默认上线前必须有更大分辨率/真实游戏验证。当前这一轮无法给默认阈值开绿灯。
- 4 邻显式双线性与旧 `texture()` 的结果在权重/边界上完全等价（selftest）；没有发现漏夹坐标/相位错误。没改 shader。

### 3.3 推荐默认（基于本 suite）

| 目的 | 环境变量 |
|---|---|
| 最保守 | `XMX_EDGE=0`（旧行为；平均整幅 30.078、EW 19.787；仍最好过任何默认全开） |
| 若保留 qedge、只留唯一稳定正项 | `XMX_EDGE=1 XMX_EDGE_TAU=6 XMX_EDGE_SNAP=0 XMX_EDGE_MASK=0 XMX_EDGE_RES=1 XMX_EDGE_HUD=0`（RES-only；+0.026整幅/+0.039EW平均，超出很小） |
| 探索档（需更多验证，不建议盲设默认） | 在上述 RES-only 基础上 `XMX_EDGE_TAU=0.5` 或 `0.75`（平均整幅 30.16，EW 19.92） |

不要直接保留全开默认。若后续迭代 HUD：至少默认 `HUD=0`，并要把 `g>=HUD_G` 从“普遍一致的平滑运动像素”里区分开（当前 `g>=.5` 几乎全图），并对 `cur≈prev` 的高梯度运动边缘做保护（例如要求时间上更严格、梯度孤立性/跨小邻域一致性，或只在真实静态 UI 层）。阈值微调（HUD_GRAD→.2、HUD_FLOW→任意）在本 suite 无法修成正收益。

## 4. 产物与复现

- 脚本：`xmx-framegen-qedge/tools/qedge_sim.py`（默认跑全部：10 variants、T-Jerk、tau/HUD/强度/联合 sweep、自检、PNG；`--quick` 只跑 baseline/full+消融+图；`--fp16-storage` 为 RGBA16F 敏感性；`--no-images`）。
- 数值：`tmp/qedge-sim/metrics.json`；FP16 副表 `tmp/qedge-sim/fp16/metrics.json`。
- 图（`tmp/qedge-sim/`，由数值器保存，无 UI/截图；标签为 ASCII）：
  - 全图：`roll42_full_compare.png`、`roll85_full_compare.png`、`cross53_full_compare.png`（baseline | qedge full | GT），以及每 case 单张 `*_baseline_full.png` / `*_qedge_full.png` / `*_gt_full.png`。
  - 裁剪（4× 最近邻）：`roll42_crop4x_compare.png`（crop x=467..595,y=0..96）、`roll85_crop4x_compare.png`（155..283,291..387）、`cross53_crop4x_compare.png`（238..366,173..269，准星中心在 (302.5,221.5)）。
  - HUD 回归定位：`roll85_hudablate_compare.png`（baseline | full | no_hud | GT，同一 4× crop）。
- 关键环境数字速记：平均整幅/EW baseline 30.078/19.787；full 29.939/19.605；RES-only 30.104/19.826。T-Jerk baseline→full：21.094→20.951 dB。默认 HUD 误放行 476/289 px，g<.5 像素数=0。
