# FRAYXEL_HUD — Frayxel「白色准星/文字保护」规则：仿真验证 + 可选实现

时间：2026-12-19 12:04–12:25（Asia/Shanghai）
范围：只写副本 `xmx-framegen-frayhud/`（从 main 复制）+ `tmp/frayxel-hud/`（自造探针/风险数据）与
`tmp/frayxel-eval/`（另一代理的合成评测集，只读）。**没有动 main / 其它副本 / installed / 游戏**；
本轮全是离线 numpy/torch 仿真 + `build-mingw.ps1 -Clean` + 双 selftest，没有在 GPU/真机上跑新路径。

## 0. 结论（先看这里）

- **规则已落进 shader（`pad==2`，A3 之前），但主开关默认关**：`XMX_HUD_WHITE=1` 才启用，阈值/半径
  都有 env 可调。默认关时行为与 main 逐字段一致（只多一行启动日志）。
- **独立合成评测集 `frayxel-eval`（14 case）上零收益**：只有 `xhair_white_fixed` 触发 196 个白芯像素，
  而 baseline 的 **A3 静态早退已经把这 196 px 的误差做到 0.000**（白准星 MAE 0→0）；`xhair_white_shift`
  （白准星每帧 +4/+2 px）规则 **0 触发、0 变化**；`text_fixed / text_small` 在 Frayxel 原阈值
  （白 0.90 / 邻白 0.95）下也 **0 触发**（文字最亮处三通道最小值只有 0.94 / 0.88）；其余 10 case 0 触发。
- **我自己补的「纯白 HUD」探针（固定 / 抖动 1px 准星 + 纯白文字）上有小幅正收益**：
  白文字静态 MAE 2.677→0.580、1px 抖动 29.279→23.264（通道绝对误差 0–255），整幅 +0.113 / +0.186 dB，
  边缘加权 +0.294 / +0.229 dB；固定白准星只有 1.371→1.281（另一个 0→0，A3 已做掉大部分）；
  1px 抖动准星 1.797→1.675 / 1.727→1.614。probe 8 case 均值 **+0.037 dB 整幅 / +0.066 dB 边缘**。
- **风险是真的**：把自然图拉亮成雪地纹理后规则误触发 9.0–10.9% 像素，整幅 PSNR **−0.256 / −0.114 dB**
  （`snow_roll42` / `snow_slow21`），白像素 MAE 也变差。纯白大块/棋盘/高光/世界文字数值上几乎无损
  （纯白大块虽有 7.25% 触发但均值=白，Δ=0）。彩色/半透明 HUD 不在规则覆盖内（`xhair_red` 0 触发）。
- **建议：不要默认开。** 这轮仿真的收益面很窄（只对「纯白 + 抗锯齿边缘/1px 抖动」的静态 HUD 文字有用，
  主正例「固定白准星」已被 A3 解决），而雪地纹理有明确回退。若 lead 想收一个可选实验开关，本副本的
  shader + env 接线可以原样挑（默认 `XMX_HUD_WHITE=0`，不改任何默认行为）；**没有「必须合」的理由**。

## 1. 规则（Frayxel README 原意 → 本实现的判定）

Frayxel-Frame-Generation README（转述）：若两帧相同位置均接近白色且颜色变化小，并且上下左右至少有一个
相同位置邻点在两帧均达到 95% 白色亮度（三通道分别判断），就屏蔽运动补偿，保留两帧原位置的均值。

本实现/仿真的逐像素判定（`p` 为当前像素，`cur=f1`，`prev=f0`）：

1. `min(cur(p)) >= WHITE` 且 `min(prev(p)) >= WHITE`（三通道分别判断，`min` 即三通道都满足）；
2. `max_c |cur_c(p) − prev_c(p)| <= DIFF`（逐通道绝对变化取最大）；
3. 存在 `d ∈ {1..RADIUS}`、方向 `∈ {+x,−x,+y,−y}` 的邻点 `q = clamp(p + d·dir)`，满足
   `min(cur(q)) >= NBR` 且 `min(prev(q)) >= NBR`（两帧、三通道分别判断）；
4. 命中 → `out = 0.5·(cur(p) + prev(p))`（不 warp、不加 res、不做 A1 clamp、不走 A3）；
   未命中 → 原 baseline 完全不变。

- RADIUS=1 就是字面上的「上下左右四邻点」；RADIUS=2 是再检查四方向距离 2 的点（不是整圈方形邻域）。
- 落点在 `pad==2` 分支的 **A3 之前**（`prevHere` 上提共用，A3 不再重复 texelFetch）；对 A3 已早退的像素
  输出均值与 cur 的差 ≤ 0.0015/通道，数值上等价（`xhair_white_fixed` 196 px：规则触发但 Δ 恒 0）。
- baseline（`pad==2 @ t=0.5`）：A3 静态/零流早退 → `m·warp(prev)+(1−m)·warp(cur)+res` → A1 逐通道
  clamp 到 `[min(w0,w1), max(w0,w1)]` → clamp[0,1]。仿真逐项照 `eval_psnr.py` 的 `shader` 口径。

## 2. 实现（副本内改动）

| 文件 | 改动 |
|---|---|
| `shaders/interp.frag` | PC 末尾 +5 字段（hudw_on/white/diff/nbr/radius）；`whiteBoth()` helper；pad==2 在 A3 前插入白规则早退；`prevHere` 上提共用 |
| `src/vk_renderer.h` | `PushConstants` 末尾 +5 字段（struct 32B→52B，`static_assert<=128` 仍过） |
| `src/vk_renderer.cpp` | `BasePushConstants()`：env 各读一次（static）、`Logf("[frayxel-hud] ...")` 一行、填 5 字段；两条路径（NPU 异步 Start / GPU ifnet）都经它 |
| `tools/frayxel_hud_sim.py` | numpy 仿真：baseline 复刻 + 白规则 + 阈值 sweep + 指标 + 聚合 |
| `tools/frayxel_hud_make_probe.py` | 自造白准星固定/抖动 1px + 纯白文字探针（解析 AA、4px 棋盘/纹理背景 roll 4,2）+ IFRNet 176×96 refs |
| `tools/frayxel_hud_make_risk.py` | 自造误触发风险集（雪地纹理/高光/白棋盘/世界文字/纯白块）+ IFRNet 176×96 refs |

`FRAYXEL_HUD.diff` = main → 本副本 3 个源文件的 unified diff（供 lead cherry-pick 用，120 行）。

env（默认值 = 若开 `XMX_HUD_WHITE=1` 时生效的「推荐阈值」）：

| env | 默认 | 含义 |
|---|---:|---|
| `XMX_HUD_WHITE` | **0（关）** | 主开关；`1` 开。默认关是本次建议（见 §6） |
| `XMX_HUD_WHITE_THR` | 0.90 | 白阈：两帧同位置三通道都 ≥ |
| `XMX_HUD_WHITE_DIFF` | 0.03 | 逐通道 `|cur−prev|` 上限（≈7.65/255） |
| `XMX_HUD_WHITE_NBR` | 0.95 | 邻点白阈：两帧三通道都 ≥ |
| `XMX_HUD_WHITE_RADIUS` | 1 | 四方向邻点距离 1..r（clamp 到 1..4） |

成本：开关关时只多一次分支判断；开时每个像素多一次 `cur` 白判定用的 texelFetch（`prevHere` 原本 A3
就要取，已合并），候选像素才走 4×2 次邻点 fetch（r=1）。**没有做 GPU 性能测量**。

## 3. 仿真口径

- 全分辨率 640×480，t=0.5，IFRNet 176×96 fp32 refs；flow 单位 = 网格像素，全分辨率乘 (640/176, 480/96)；
  flow/mask/res 用 `align_corners=False` 双线性放大；warp 双线性 + clamp-to-edge，`x_src = x + flow`；
  `comp = m·w0 + (1−m)·w1 + res`；mask odds 在 t=.5 恒等；A1 clamp；A3：`len(cur−prev)<=0.003` 或
  `max(|flow0|,|flow1|)<0.5px` → 输出 cur。
- **baseline 复刻校验**：用 qres 的 `cases_eval.npz` + `refs/176x96_ref.npz` 跑本仿真，得到
  roll42 32.847 / 29.478 / 28.921、roll85 38.163 / 34.939 / 34.810、cross53 35.301 / 14.265 / 14.217
  （整幅 / 边缘加权 / 边缘带 PSNR），与 `xmx-framegen-qres/build/npu-res/psnr.json` 的 `shader` 行一致
  （roll85 ±0.001 舍入）。即 baseline 没有重造轮子。
- **与 `tmp/frayxel-eval/baseline.json` 的口径差异（已修正）**：早先那份 baseline 来自
  `xmx-framegen-qedge/tools/qedge_sim.py` 的 `BASELINE`，它的 warp 把 `c.px + flow`（`px=p+0.5`）直接喂
  `_bilinear`（内部用 `floor(x)` 当像素索引）→ 等价于采样坐标比 shader 多 **+0.5 px**。实测：把本仿真
  `xs=arange+flow` 改成 `+0.5` 就逐位复现它旧的 roll42 30.4282 / roll85 30.9779 / cross53 35.6094；
  shift0 为 32.8467 / 38.1635 / 35.3011，与 `psnr.json` 的 shader 行一致（main 的 shader 是
  `texture(uPrev,(gl_FragCoord.xy+flow)*inv)`，GL 线性取样的 index 坐标正是 `p+flow`）。已告知 frayxel-eval：
  对方确认并已把 baseline 改成 shader-correct（`cd.px=arange(W)`），新 `baseline.json` 与本仿真一致
  （14 case mean whole 25.693；xhair_white_fixed 26.222 / xhair_white_shift 25.551 / xhair_red 25.579；
  对方报 maxabs vs eval_psnr shader_pred 1.5e-5）。**本报告一律用 eval_psnr 口径**。注意对方 `ew_psnr_gt`
  用 qedge_sim.gt_grad_weight（中心差分+BT.709），与本报告 `edge_weighted`（Sobel+Rec.601，同 psnr.json）
  不同权重，别跨表比。
- 指标：`whole` = 全图 RGB PSNR；`edge_weighted` = GT 亮度 Sobel 梯度模长做权重的加权 PSNR（同
  eval_psnr.py）；`white MAE` = 通道绝对误差均值 ×255（0–255），mask = **GT 三通道最小值 ≥ 0.95**
  （白芯；抗锯齿边缘不计入，因此不是整个准星覆盖面积）；`trig` = 白规则命中像素数/占比。
  另存 edge_band、全图 MAE、触发在/不在白 mask 的像素数（见 evidence json）。
- 数据（全部 640×480 float32 0..1，key `<name>_f0/_f1/_gt`）：
  - `xmx-framegen-qres/build/npu-res/eval/cases_eval.npz` + `refs/176x96_ref.npz`：roll42、roll85、cross53
    （figures 无 GT 跳过）。
  - `tmp/frayxel-eval/`：另一代理造的 14 个合成场景（pan_city/rot_dial/zoom_gate/turn_fast/fg_speeds/
    thin_rods/thin_wires/text_fixed/text_small/xhair_white_fixed/xhair_white_shift/xhair_red/occl_pillar/
    particles）+ `refs_176x96.npz`。
  - `tmp/frayxel-hud/probe/`（我造，8 个）：fixed_tex / fixed_checker、jit1x_tex / jit1x_checker / jit1y_tex
    （白十字解析 AA 2px 线、固定或 1px 抖动，背景 roll 4,2 纹理或 4px 棋盘）、hudtext_static / hudtext_jit1
    （纯白 (1,1,1) 文字）、world_tex（白十字随场景 4,2 → 误触发对照）。
  - `tmp/frayxel-hud/risk/`（我造，6 个）：snow_roll42、snow_slow21（`clip((fig−0.5)·1.6+0.80)` 的「雪地」纹理
    roll (4,2)/(2,1)）、highlight_move（28 个 sigma 3–7px 高光斑随场景）、flatwhite_rect（120×200 纯白块）、
    white_checker_slow（4px 白/暗棋盘 roll (2,1)）、worldtext_move（白字随场景 roll (4,2)）。
  - `--frayxel-eval` 数据集无 `refs` 以外依赖；`--qres` 只读。

## 4. 结果（默认阈值 w0.90 / d0.03 / n0.95 / r1，除非另注）

### 4.1 现成 qres eval（176×96 refs）

| case | trig px | whole base→rule | Δwhole | edge base→rule | Δedge |
|---|---:|---|---:|---|---:|
| roll42 | 0 (0%) | 32.847 → 32.847 | 0.000 | 29.478 → 29.478 | 0.000 |
| roll85 | 0 (0%) | 38.163 → 38.163 | 0.000 | 34.939 → 34.939 | 0.000 |
| cross53 | 8 (0.0026%) | 35.301 → 35.301 | 0.000 | 14.265 → 14.265 | 0.000 |

红准星（`[1.0,0.15,0.15]`）三通道不白 → 不触发；8 px 触发无任何数值变化（0.000 dB）。

### 4.2 frayxel-eval 14 case（白准星/文字关键行；其余 10 case 全 0 触发、Δ=0）

| case | trig px | whole base→rule | Δwhole | edge base→rule | Δedge | white-mask MAE base→rule (n) |
|---|---:|---|---:|---|---:|---|
| xhair_white_fixed | 196 (0.064%) | 26.222 → 26.222 | 0.000 | 18.655 → 18.655 | 0.000 | 0.000 → 0.000 (196) |
| xhair_white_shift | 0 | 25.551 → 25.551 | 0.000 | 17.566 → 17.566 | 0.000 | 129.639 → 129.639 (180) |
| text_fixed | 0 | 24.038 → 24.038 | 0.000 | 17.639 → 17.639 | 0.000 | —（GT 无 ≥0.95 白芯） |
| text_small | 0 | 25.511 → 25.511 | 0.000 | 17.348 → 17.348 | 0.000 | — |
| xhair_red | 0 | 25.579 → 25.579 | 0.000 | 17.635 → 17.635 | 0.000 | — |

- `xhair_white_fixed`：**196 个白芯全部触发，但 baseline 这 196 px 误差已经是 0**（固定白准星 A3 静态早退
  直接输出 cur；白准星=白色且两帧同位相同）。→ 规则对「固定白准星」是冗余，不是收益。
- `xhair_white_shift`：白十字 (300,238)→(304,240)，同位置两帧不同时为白 → 规则 **0 触发**，帮不上，MAE 仍
  129.639。说明规则只对「屏幕空间（近）静止」的白 HUD 有效。
- `text_fixed` 文字色 (0.97,0.97,0.94) → 三通道 min 最大 0.94 < 邻白阈 0.95 → 0 触发；`text_small`
  (0.93,0.93,0.88) → 0 触发。**放宽敏感度**（仅记录，不设为默认）：把 `NBR` 改 0.90（w.90 d.03）→
  text_fixed 触发 3487 px，白 mask（GT min≥0.90，n=3535）MAE 0.366→0.059，整幅仅 +0.0042 dB；
  `w=0.85 / n=0.85` 时 text_small 才 237 px 触发（MAE 0.045→0.020）。原 0.95 阈下文字完全不在覆盖内。
- 全 14 case 聚合：Δwhole 0.000、Δedge 0.000、触发合计 196 px（0.005%）。**这个评测集上规则没有收益**。

### 4.3 自造 probe（纯白 HUD，固定 / 1px 抖动；8 case）

| case | trig px (占比) | whole base→rule | Δwhole | edge base→rule | Δedge | white MAE base→rule (n) |
|---|---:|---|---:|---|---:|---|
| fixed_tex | 142 (0.046%) | 32.407 → 32.407 | 0.000 | 29.072 → 29.072 | 0.000 | 1.371 → 1.281 (194) |
| fixed_checker | 140 (0.046%) | 7.721 → 7.721 | 0.000 | 7.330 → 7.330 | 0.000 | 0.000 → 0.000 (140) |
| jit1x_tex | 102 (0.033%) | 32.297 → 32.297 | 0.000 | 28.483 → 28.484 | +0.001 | 1.797 → 1.675 (154) |
| jit1y_tex | 102 (0.033%) | 32.378 → 32.378 | 0.000 | 29.050 → 29.051 | +0.001 | 1.727 → 1.614 (154) |
| jit1x_checker | 100 (0.033%) | 7.754 → 7.754 | 0.000 | 7.338 → 7.338 | 0.000 | 0.000 → 0.000 (100) |
| hudtext_static | 1635 (0.532%) | 30.963 → 31.076 | **+0.113** | 26.566 → 26.860 | **+0.294** | **2.677 → 0.580** (1565) |
| hudtext_jit1 | 922 (0.300%) | 29.570 → 29.757 | **+0.186** | 24.672 → 24.901 | **+0.229** | **29.279 → 23.264** (1612) |
| world_tex | 2 (0.001%) | 32.216 → 32.217 | 0.000 | 28.175 → 28.176 | 0.000 | 39.899 → 39.805 (194) |

- 8 case 均值：**Δwhole +0.037 dB，Δedge +0.066 dB**，平均触发 0.128%；去掉 world_tex 的 7 个纯白 HUD
  case：+0.043 / +0.075 dB，白 mask MAE 均值 5.264 → 4.059。
- 正收益集中在这两类：(a) 纯白 HUD 文字的抗锯齿边缘（静态也受益 —— A3 的 diff 阈 0.003 抓不到
  半透明边缘，A3 只早退完全不变的白芯）；(b) 1px 抖动的白 HUD（cur≠prev，A3 不早退，规则给同位置均值）。
  固定白准星（准星白芯 cur=prev）基本被 A3 做掉。

### 4.4 误触发风险（risk，6 case）

| case | trig px (占比) | whole base→rule | Δwhole | edge base→rule | Δedge | white MAE base→rule (n) |
|---|---:|---|---:|---|---:|---|
| snow_roll42 | 27531 (8.962%) | 30.338 → 30.081 | **−0.256** | 25.805 → 25.609 | −0.196 | 1.308 → 1.379 (51469) |
| snow_slow21 | 33566 (10.926%) | 33.051 → 32.937 | **−0.114** | 28.000 → 27.943 | −0.057 | 0.942 → 1.017 (51469) |
| highlight_move | 21 (0.007%) | 32.873 → 32.873 | 0.000 | 29.686 → 29.686 | 0.000 | 2.606 → 2.631 (545) |
| flatwhite_rect | 22272 (7.250%) | 34.135 → 34.135 | 0.000 | 12.845 → 12.845 | 0.000 | 2.430 → 2.430 (24000) |
| white_checker_slow | 76800 (25.000%) | 4.449 → 4.449 | 0.000 | 4.400 → 4.400 | 0.000 | 118.082 → 118.082 (153600) |
| worldtext_move | 69 (0.022%) | 30.300 → 30.306 | +0.006 | 23.622 → 23.625 | +0.003 | 72.700 → 72.242 (886) |

- **雪地纹理是主要回退**：snow_roll42 触发 8.96%（GT 白芯 51469 px 中 24709 命中，另有 2822 个非白触发），
  −0.256 dB；慢移的 snow_slow21 触发 10.93% → −0.114 dB。这是 Frayxel README 自述的局限（雪地/高光误判）。
- **纯白大面积**：flatwhite_rect 触发 7.25%（22272 px 全在白块内），但两帧同位置都是纯白、均值还是纯白，
  Δ=0；white_checker_slow 触发 25%（76800 px，其中 38400 在 GT 非白处）也 Δ=0（这个 case baseline 本身
  就只有 4.4 dB，均值/早退都救不了）。→ 纯白块浪费判定但不掉 PSNR；真正掉分的是「有纹理的近白亮区」。
- `highlight_move` 21 px、`worldtext_move` 69 px 的误触发代价很小（+0.006 dB 甚至微正）；`white_checker`
  在 GT 非白处的 38400 个触发说明「两帧同位都白」≠「GT 中点是白」，高对比高频白图案可误判，但此例数值不变。
- 彩色/半透明 HUD 完全不在覆盖内（`xhair_red` 0 触发；透明粒子 `particles` 0 触发；text_small 颜色
  0.88 < 阈 0.95 也不触发）。

### 4.5 阈值表（不要过拟合；只列聚合均值）

`w`=WHITE_THR，`d`=DIFF，`n`=NBR，`r`=RADIUS。probe/risk 都按各自 8/6 case 等权平均（与 §4.3/4.4 同口径）。

| 阈值 | probe Δwhole | probe Δedge | risk Δwhole | risk Δedge | probe trig | risk trig |
|---|---:|---:|---:|---:|---:|---:|
| w0.90 d0.02 n0.95 r1 | +0.027 | +0.050 | −0.032 | −0.022 | 0.125% | 8.431% |
| **w0.90 d0.03 n0.95 r1（默认）** | **+0.037** | **+0.066** | **−0.061** | **−0.042** | 0.128% | 8.695% |
| w0.90 d0.05 n0.95 r1 | +0.045 | +0.077 | −0.099 | −0.065 | 0.133% | 9.082% |
| w0.90 d0.10 n0.95 r1 | +0.068 | +0.112 | −0.156 | −0.102 | 0.141% | 9.589% |
| w0.95 d0.02 n0.95 r1 | +0.020 | +0.031 | −0.029 | −0.020 | 0.119% | 8.394% |
| w0.95 d0.03 n0.95 r1 | +0.030 | +0.045 | −0.058 | −0.040 | 0.121% | 8.642% |
| w0.95 d0.05 n0.95 r1 | +0.037 | +0.055 | −0.093 | −0.061 | 0.125% | 8.969% |
| w0.95 d0.10 n0.95 r1 | +0.037 | +0.055 | −0.093 | −0.061 | 0.125% | 8.969% |
| w0.95 d0.03 n0.95 r2 | +0.030 | +0.045 | −0.058 | −0.040 | 0.121% | 8.643% |
| w0.90 d0.03 n0.95 r2 | +0.037 | +0.066 | −0.062 | −0.042 | 0.128% | 8.722% |
| w0.90 d0.05 n0.90 r1 | +0.046 | +0.077 | −0.124 | −0.076 | 0.136% | 9.341% |

关键 case 白像素 MAE（0–255，w0.90 / n0.95 / r1）随 diff 阈：

| d | hudtext_static (base 2.677) | hudtext_jit1 (base 29.279) | snow_roll42 (base 1.308) | snow_roll42 Δwhole |
|---:|---:|---:|---:|---:|
| 0.02 | 0.617 | 25.520 | 1.345 | −0.134 |
| 0.03 | 0.580 | 23.264 | 1.379 | −0.256 |
| 0.05 | 0.526 | 21.204 | 1.463 | −0.411 |
| 0.10 | 0.447 | 16.005 | 1.709 | −0.634 |

- 降 diff 阈能把雪地回退减半（d .02 → −0.134），白字收益也掉一半（静态仍 2.677→0.617）；d=.03 是折中，
  不是按 probe 最优挑的。白阈 0.90→0.95 对这两类结果几乎没有区别（text 用 0.90 才覆盖）；
  同一 d=.05 下邻白 0.90 的 risk −0.124 比邻白 0.95 的 −0.099 更差；半径 2 无可测差别但多 fetch。
  **没有一组阈值能同时保住白字收益、消掉雪地回退。**

## 5. 风险与局限（合计）

1. **雪地/高光误判**（Frayxel 自述）：有纹理的近白亮区两帧同位都白且变化小、邻点也白 → 命中；本仿真里
   整幅 −0.256 / −0.114 dB。真实雪地/白墙/白色车辆/高光/亮天空可能类似。
2. **只保白色**：红/彩/半透明 HUD 不触发（`xhair_red` 0）；text_small 的 (0.93,0.93,0.88) 也因邻白 0.95 不触发；
   抗锯齿边缘低于阈值的像素不在白 mask 内，也不受规则保护。
3. **固定白准星已被 A3 覆盖**：Frayxel 实测的「准星 MAE 48.96→0」在 XMX 现有 A3 静态早退下本来就是 0；
   规则只在「非静止的白 HUD」（抗锯齿边缘 / 1px 抖动 / 非透明叠加）上新增收益。
4. **移动白准星无解**：`xhair_white_shift` 0 触发、MAE 仍 129.6 —— 规则对会动的白准星无效（也不该生效）。
5. 合成场景 + 176×96 fp32 refs，不是游戏实帧；GPU 上还有 RGBA16F 纹理量化、texture 线性采样、真实 t（flow
   按 2t 缩放）等未测；**没有 GPU 耗时/带宽测量**；`(w,d,n,r)` 只在本轮 4 组数据上扫过，有过拟合风险。

## 6. 建议（是否合 / 默认？）

- **不建议默认开启**（`XMX_HUD_WHITE` 默认 0）：frayxel-eval 14 case 零收益；固定准星已被 A3 保护；
  雪地纹理有 −0.11…−0.26 dB 的确定回退；收益只在自造纯白文字/1px 抖动探针上出现（+0.04 dB 级）。
- **可合**：若 lead 想保留这个借鉴点作为可选实验开关，副本里 `interp.frag` + `vk_renderer.h/.cpp` 的
  默认关闭接线（+5 push constant 字段，52B，range 仍 128；开关关时行为=main）可直接挑；打开后默认阈值
  0.90/0.03/0.95/1，可用 env 再调。若想「无副作用」优先，**不合 shader、只留本报告**也完全合理。
- 下一步（若有人要在真机试）：`XMX_HUD_WHITE=1` 跑白字 HUD 多的游戏看文字边缘 + 看一张雪地/高亮场景日志里
  `[frayxel-hud] ... on=1` 后是否肉眼可见糊；再决定是否把它做成默认。

## 7. 构建 / 自测 / hash

- `build-mingw.ps1 -Clean`：改前 baseline 副本 `16.2s` 成功（1459.9 KB），改后 `15.8s` 成功（1464.6 KB，
  1,499,796 B）；`build\interp.frag.spv` 5796 → 8988 B（12 shader 全重编）。
- 双 selftest（新 exe，Python `subprocess.run` 取退出码）：`--cadence-selftest` rc=0（`[selftest] PASS (fails=0)`），
  `--lowfps-selftest` rc=0（`[lowfps-fix selftest] PASS (fails=0)`）；输出落在副本根
  `cadence_selftest.txt` / `lowfps_selftest.txt` 并复制到 `frayxel-hud-evidence/selftest_*.txt`。
- exe SHA256：改前（main 同源 clean build）`8DB410D6762AECC8D96331CDFB4036688A2C80D31DDF91A977586249FA8DE303`
  → 改后 `7A32724CFA0DEC03C314BF8C740DB8AD73C473644250FD3B7C6D16005A461A47`
  （`xmx-framegen-frayhud/xmx_framegen.exe`）。
- 构建日志：`frayxel-hud-evidence/build_clean_before.log` / `build_after.log`；shader 中间件 `build/interp.frag.spv`。

## 8. 复现

```powershell
cd C:\Users\xiaozheng\Documents\deepseek-harness\default-workspace
# baseline 复刻校验 + 现成 qres（3 case）
py310\python\python.exe xmx-framegen-frayhud\tools\frayxel_hud_sim.py --qres --out tmp\frayxel-hud\sim_qres.json
# 自造探针 / 风险集（需要 IFRNet + torch CPU，各 ~1s/case）
py310\python\python.exe xmx-framegen-frayhud\tools\frayxel_hud_make_probe.py
py310\python\python.exe xmx-framegen-frayhud\tools\frayxel_hud_make_risk.py
# 全量（qres + frayxel-eval 14 + probe 8 + risk 6；默认阈 + 11 组阈值 sweep）
py310\python\python.exe xmx-framegen-frayhud\tools\frayxel_hud_sim.py --qres --frayxel-eval tmp\frayxel-eval `
    --probe tmp\frayxel-hud\probe --risk tmp\frayxel-hud\risk --out tmp\frayxel-hud\sim_all.json
# 构建 + 双 selftest（PS5.1 跑 build-mingw.ps1；selftest 用 Start-Process/python 才能拿到 exit code）
powershell.exe -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-frayhud\build-mingw.ps1 -Clean
xmx-framegen-frayhud\xmx_framegen.exe --cadence-selftest --cadence-selftest-out xmx-framegen-frayhud\cadence_selftest.txt
xmx-framegen-frayhud\xmx_framegen.exe --lowfps-selftest --lowfps-selftest-out xmx-framegen-frayhud\lowfps_selftest.txt
# 打开规则跑游戏（默认关；本副本未跑真机）
$env:XMX_HUD_WHITE=1
```

> 注：`xmx_framegen.exe` 是 GUI 子系统程序，PowerShell 直接 `& exe ...` 不等待、`$LASTEXITCODE` 为空；
> 本轮用 `py310\python\python.exe -c "subprocess.run([...])"` 拿 rc（或 `Start-Process -PassThru -Wait`
> 在本机会卡住，勿用）。selftest 文件已由新 exe 重新生成（mtime 12:11:14）。

## 9. 证据文件

- `frayxel-hud-evidence/sim_all.json` — 全量逐 case 数字 + 11 组 sweep + 聚合（protocol 字段有口径）。
- `frayxel-hud-evidence/sim_all.log` — 同一份的文本输出（每 case 的 trig/whole/edge/white MAE）。
- `frayxel-hud-evidence/tables.md` — 默认阈值逐 case 表（中文列名在 GBK 控制台里显示乱码，内容 UTF-8 正常）。
- `frayxel-hud-evidence/build_clean_before.log` / `build_after.log` — 两次 clean build 日志。
- `frayxel-hud-evidence/selftest_cadence.txt` / `selftest_lowfps.txt` — 新 exe 的 selftest 输出。
- `tmp/frayxel-hud/probe/`、`tmp/frayxel-hud/risk/` — 自造数据（`cases.npz` + `refs_176x96.npz`，可复算）；
  `tmp/frayxel-eval/` — 另一代理的 14 case 评测集（只读）。
- 代码：`shaders/interp.frag`、`src/vk_renderer.h`、`src/vk_renderer.cpp`、`tools/frayxel_hud_*.py`。
