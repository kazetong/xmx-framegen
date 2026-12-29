# UI_GHOST — RIFE 路径的 UI 拖影：诊断、候选、离线数字

时间：2026-12-20 14:23–15:30（Asia/Shanghai）。只写副本 `xmx-framegen-ui/`（从 main 14:18 的 v11.0 复制）+
`tmp/ui-ghost/`（特征缓存 / CPU flow 控制组）。**没有动 main、installed、用户的 ZZZ / xmx（pid 22992 一直在跑）。**

## 0. 一句话结论

- **来源**：v11.0 默认的 rife 分支是纯 mask blend，**没有任何静态早退**；128×256 flow 网格一个 cell 覆盖
  2.5×3.75 全分辨率像素（双线性放大），UI 文字/描边这种 1–2px 细节的 flow 被背景流污染 → `w0/w1` 采到错位
  的背景色，中间帧里静态 HUD 被抹掉/拖影。
- **不能只用「静态像素 → cur」**：在 14 个无 UI case 上 63.5% 的像素 `max|cur−prev|≤0.003`（旋转 `rot_dial`、
  缩放 `zoom_gate`、`turn_fast` 的中心/混叠区），直接 `cur` **−0.695 dB**（复现了之前 A3 的 −0.96 dB）。
  「静态」≠「UI」，需要再加可判别的门。
- **有效的一招（XMX_RIFE_UI_GUARD=1，默认关）**：rife 分支里同时满足
  **① `max|cur(p)−prev(p)| ≤ 0.012`（同位帧差小）② cur 的 4 邻域 max-abs 梯度 ≥ 0.30（有文字/描边级高频）
  ③ `max|w0−w1| ≥ 0.015`（两向 warp 颜色互相打架 = 该处 flow 不可信）** → 输出 `cur(p)`。
  14 case 无 UI：**30.2307 → 30.2076 dB（−0.023，噪声级），Canny band MAE 6.8822 → 6.8261（−0.056，变好）**；
  14 case 贴静态 HUD（最坏情形：flow 仍用原图算出来的、看不见 UI 的流）：whole **25.628 → 27.701 (+2.07)**，
  **UI 区 PSNR 21.10 → 26.39 (+5.29)**，UI 区 MAE 12.36 → 5.24；轻量文字 HUD：whole **28.243 → 29.151 (+0.91)**，
  UI 区 **18.12 → 23.30 (+5.17)**。
- **代价**：14-case 均值 −0.023 dB / Canny −0.056（变好），但逐 case 残差集中在 `turn_fast` **−0.56 dB**
  （快速旋转的高频重复纹）与 `zoom_gate` −0.10 / `rot_dial` −0.05；开/关都是同一个 shader 分支，
  开时每像素多 1 次 `uPrev` texelFetch +（只有帧差过的像素才做）4 次 `uCur` 邻域 fetch；无额外 pass/状态。
- **建议**：数据足以支持「可开」，但本轮**没有 live 数据**（单实例 mutex 被用户的 xmx 占着，没打扰），
  所以副本里**默认关**（`XMX_RIFE_UI_GUARD=1` 开），等 lead 有窗口时做一次 A/B live 再决定转不转默认。
  只在 rife 分支生效（rife_gpu 288×160 与 rife_npu 128×256 都走它；IFRNet 路径不受影响）。

## 1. 诊断：拖影来自哪

`shaders/interp.frag` rife 分支（`if (pc.rife != 0)`，main line 70–82）在 t=.5 时：

```
m  = mr.x (odds 重加权在 t=.5 恒等)
w0 = texture(uPrev, (p + fl.xy * 2t) / W)      // 128×256 RGBA16F flow，LINEAR 放大
w1 = texture(uCur,  (p + fl.zw * 2(1−t)) / W)
out = clamp(m*w0 + (1−m)*w1)
```

- **没有 A3**：与 IFRNet 的 `pad==2` 主分支不同，rife 的 `return` 在 A3 之前。理由（`RIFE_FLOW_EXP.md`）：
  288×160 时把 A3（diff≤0.003→cur、flow<0.5px→temporal mean）套上去 32.416→31.167 dB（−1.25）。
  我这边在 128×256 NPU f16 的 flow 上重算：`old_a3` = **29.274 dB / Canny 7.564**（−0.957 dB）
  —— 与那次结论一致（grid 不同所以幅度略小）。
- **flow 尺度**：NPU 档 NW×NH = 128×256；一个 flow cell = **2.5 px（x）× 3.75 px（y）**，全分辨率 warp 用它
  双线性放大；一条 1–2px 的 HUD 笔画完全在 1 cell 之内，cell 的 flow 被周围背景的运动支配。
- 合成 HUD（16.1% 屏占比的 `fullhud`）上量到：UI 像素 **89.6% 满足 dabs≤0.012**（静态），但同一批像素
  **`flowPx>0.5` 的占 50.8%、中位 flowPx 0.53px、均值 1.46px**（背景流污染的直接证据）；
  `max|w0−w1|≥0.015` 的占 31.6%、`hf≥0.30` 的占 31.9%。→ 静态 + 高频 + warp 不一致 三条可以把它挑出来。
- **A3 为什么伤动态**：14 case 里 `dabs≤0.003` 的像素占 63.5%（`≤0.012` 占 69.4%）——旋转/缩放场景中心
  与高频重复纹（`rot_dial` 1.2°/f、`zoom_gate` 3%/f、`turn_fast` 2.7°/f+平移）里有大量「两帧同位偶然一样、
  解析 GT 中点却不一样」的混叠像素；对它们 `cur` 比 mask blend 差得多（`turn_fast` 单 case −4.14 dB）。
  所以守卫必须只打「真 UI 样」的像素，而不是所有近静态像素。

### 1.1 Vela 的 HUD 时域 mask（怎么做的；证据在 `tmp/vela_v028_warp_mlfi.comp`）

- 状态：**半分辨率 RG8（R8G8）ping-pong** `uPrevHudMask/uOutHudMask`，每个 2×2 全分辨率 quad 一个 texel
  （L143 `hgid = pgid >> 1`、L319–324 quad-leader fetch + broadcast），R=h HUD 置信，G=prevStatCnt 静态累积；
  0.28 日志 1080p 时 `hud=1(960x540)`。`hudOn = SPEC_HUD_ON`。
- 静态快路（L171–192）：quad 内 `flow²<5.5e-8 且 staticDiff<0.0085` → `out = mix(i0,i1,t)`（t=.5 即均值），
  HUD mask 只做 ×0.998/×0.996 的 hold（不动置信）。
- 空间门（L390–446，quad-swap 零额外 fetch）：`dualEdgeGate = smoothstep(.018,.055, dg)`（两帧都有强同向边）、
  `spGradMax`（边强）、`sdQuad`（帧差平滑度）、`apertureGate`（边与 flow 变化的孔径对齐）。
- **背景流探针**（L530–562）：在 `±24px(x)`、`±20px(y)` 四个点取 flow，`bgMvPx = 四个幅值里第二大`
  ——「像素自己不动、四周背景在动」的静态叠加层signature；只有 `bgMvPx>2.2` 才允许 staticLockEv。
- **时域置信更新**（L565–650，`updHud && !resetHud`）：
  - `staticDiff>0.09` → h 直接 ×0.88 / ×0.10（视 prevHud/梯度）。
  - 否则：`moving = smoothstep(0.7,2.4,mvPx)`；`isOpaque = 1−smoothstep(0.009,0.028,staticDiff)`；
    `staticLockEv = isOpaque × smoothstep(2.2,5.2,bgMvPx) × (1−smoothstep(.8,2.4,mvPx)) ×
      max(dualEdgeGate×smoothstep(.035,.10,spGradMax)×bgApertureGate,
          (1−smoothstep(.012,.026,sdQuad))×smoothstep(.55,.78,nbMax)) × seedGate`
    —— **seedGate**：`prevHud≥.44 || prevStatCnt≥.48 || nbMax≥.52`（nb=8 邻域 max，L505–524）或
    `sdQuad<.018 && gradDiffQ<.026`。
  - 静止像素：`staticLockEv>.16` → `h += staticLockEv×0.38`（已 seed）/ `×0.22`，否则 hold `×0.996~0.998`；
  - 运动像素：`warpDis = max(max|ml0−i1|, max|ml1−i0|)` 驱动的 opaqueEv / semiEv / intFillEv
    → 步长 0.32–0.48（seeded）或 0.20–0.23；否则衰减 ×0.94 / ×0.965–0.993 / ×0.20。
  - 结果 quad-max 写回 R；G 同步增减。**hysteresis = 多帧累积 0.2–0.48 / hold ≈1 / 衰减 0.2–0.55**。
- **消费**（L1013–1077）：`warpErr = min(max3h|outRgb−i0|, max3h|outRgb−i1|)`、`hudMismatch = max(warpDiff, warpErr)`；
  `instGuard`（gradGate×instConfirm×mvGate×warpErr 门）、`tempGuard`（smoothstep(.46,.74,hHere)×…）、
  `edgeGuard`；`hudTarget = mix(i1, iMix, smoothstep(.008,.025,staticDiff))`
  （**纯静态 → cur；有轻微变化 → 时间均值**），`outRgb = mix(outRgb, hudTarget, max(...))`（L1046–1047）。
  另有 `hudFade`、h3G（静态 quad + warpBad → iMix）。
- **本副本没搬整套**：它要一张跨帧持久 mask（半分辨率 ping-pong + 每帧 imageStore/状态），xmx 的 renderer
  没有这个辅目标（只有只读 Aux mean 常量）；40–60 分钟时间盒内先做了**单帧版**的三门分类器。
  Vela 的 `dualEdgeGate / warpErr / bgMv 探针 / 梯度` 都用上；没有做多帧 hysteresis。下一步若要再稳，
  按 Vela 的 h→grow/hold/decay 做一张 R8G8 半分辨率 mask 是自然的升级。

## 2. 实现（副本内）

| 文件 | 改动 |
|---|---|
| `shaders/interp.frag` | PC 末尾 +4 字段（`ui_guard, ui_thr, ui_hf, ui_wd`）；rife 分支 blend 后（且 `pc.ui_guard!=0`）做三门守卫：`prevHere` 1 fetch → `d3<=ui_thr` 才算 4 邻域 `hf`，`wd=max|w0−w1|`；`hf>=ui_hf && wd>=ui_wd` → `out=cur`；否则原 `cmix`。**off 时只有一次 `if` 判断，0 额外 fetch**。 |
| `src/vk_renderer.h` | `PushConstants` 末尾 +4 字段（40→56 B，仍 <128）。 |
| `src/vk_renderer.cpp` | `BasePushConstants()`：`XMX_RIFE_UI_GUARD`（默认 **false/0**）、`XMX_RIFE_UI_THR`(0.012)、`XMX_RIFE_UI_HF`(0.30)、`XMX_RIFE_UI_WD`(0.015)；`static` 读 env；两条渲染路径都经它，所以 rife_gpu/rife_npu 同样生效。 |

- `UI_GHOST.diff` = main → 本副本（3 个源文件，+44/−1 行）。
- 新增工具/数据（只在副本）：`tools/ui_ghost_eval.py`（14-case + 合成 HUD，全变体表）、
  `tools/ui_ghost_shortlist.py`（短表 + Canny + 逐 case）、`tools/ui_ghost_cpu_flow.py`（CPU f32 对贴了 UI 的帧
  重算 flow 的控制组）、`UI_GHOST_data/ui_ghost_eval.json`、`ui_ghost_shortlist.json`、
  `ui_ghost_shortlist_cpuflow.json`。
- 复现：`py310\python\python.exe xmx-framegen-ui\tools\ui_ghost_eval.py`（~220 s，读
  `tmp/frayxel-eval/cases.npz`、`tmp/instant-fix/flow_128x256_NPU_f16.npz`，全部只读）；
  shortlist 读 `tmp/ui-ghost/ctx_cache.pkl`（由 eval 同流程生成的特征缓存，缓存生成脚本见本文件 §5 摘要）。
  CPU flow 控制：`pyov\python\python.exe rife-exp\run_with_ov251.py xmx-framegen-ui\tools\ui_ghost_cpu_flow.py --tag fullhud textlight`
  → `tmp/ui-ghost/flow_cpu_ui_<tag>.npz`，再 `ui_ghost_shortlist.py tmp\ui-ghost\ctx_cache_cpuflow.pkl ...`。

### 2.1 env

| env | 默认 | 含义 |
|---|---:|---|
| `XMX_RIFE_UI_GUARD` | **0（关）** | 1 开 rife 分支静态高频 UI 守卫（只影响 `pc.rife!=0`） |
| `XMX_RIFE_UI_THR` | 0.012 | `max_c|cur−prev|` 上限（0..1；0.012 ≈ 3.1/255） |
| `XMX_RIFE_UI_HF` | 0.30 | cur 的 4 邻域 max-abs 梯度下限（≈76/255；文字/描边边） |
| `XMX_RIFE_UI_WD` | 0.015 | `max_c|w0−w1|` 下限（两向 warp 颜色不一致才守） |

`XMX_RIFE_UI_HF=0 XMX_RIFE_UI_WD=0 XMX_RIFE_UI_THR=0.003` ≈ 朴素静态守卫（见 §4 消融）；
`XMX_RIFE_UI_HF=0` ≈ 仅 wd 门；`XMX_RIFE_UI_WD=0` ≈ 仅 hf 门。

## 3. 离线评测口径

- **基线复刻**：`pure`（t=.5）用保存的 NPU f16 128×256 flow/mask 重算 → **30.2307 dB / Canny 6.8822**，
  与 `tmp/instant-fix/flow_eval_recheck.json` 的 `t0p5_native_pure`（30.2306737 / 6.8822104）逐位一致。
  warp = bilinear align_corners=True border（== shader 的 LINEAR + clamp 到边界，仅边行差异）。
  14 case = `tmp/frayxel-eval/cases.npz`；Canny band = `canny_masks.npz`；指标同 flow_eval：
  whole PSNR（0..1 float）、Canny band 内 RGB MAE（×255）。
- **合成 UI（本代理造，`ui_ghost_eval.py:build_overlay`）**：对每个 case 的 f0/f1/gt 叠同一张静态 HUD（alpha 直合成
  `frame*(1−a)+rgb*a`，两帧+GT 用同一层 → GT 中点上的 UI 就该是 UI 本身）：
  - `fullhud`：16.12% 屏占比——半透明深色面板 + 血条/能量条 + 中英文字（13–19px，1–2px 笔画）+ 右上小地图
    图标 + 底部任务字 + 技能色块 + 中心准星（带黑描边）。
  - `textlight`：1.78% 屏占比——只有 5 行文字（14–18px）+ 准星。
  - 指标：whole PSNR / Canny band MAE / **UI 区 PSNR**（alpha>0 像素限制）/ UI 区 MAE(0–255) / non-UI PSNR / 触发像素占比。
  - **主表是「flow 冻结」最坏情形**：flow/mask 仍用原图保存的 NPU 输出（网络没看见 UI，背景流污染 UI）——
    这是 v11.0 默认路径在「UI 很小、低分辨率网格看不见」时的近似最坏值。
  - **控制组（§4.3）**：用 OpenVINO 2026.5.1 CPU f32、同一 RIFE 128×256 权重对**贴了 UI 的帧**重算 flow —— 网络
    其实看得见大面板时，基线自己就好很多，守卫的净增益会缩小（仍为正）。
- 未做：多帧序列（只有 f0/f1）、HDR/10bit、动画/半透明渐隐 HUD；这些见 §5。

## 4. 数字

### 4.1 主结果（14 case 均值；flow = 保存的 NPU f16 128×256；t=.5）

| 方案 | 无 UI whole PSNR / Canny | fullhud whole / Canny | fullhud **UI PSNR** / UI MAE | textlight whole / Canny | textlight **UI PSNR** / UI MAE |
|---|---|---|---|---|---|
| `pure`（v11.0 默认，rife 分支现状） | 30.2307 / 6.8822 | 25.6277 / 10.3233 | 21.0956 / 12.362 | 28.2431 / 8.1236 | 18.1242 / 26.255 |
| 朴素静态：dabs≤.003→cur（= 旧 A3 的一半） | 29.5356 / 7.3977 **(−0.695 / +0.516)** | 28.2730 / 6.8539 | 27.9481 / 3.102 | 29.0808 / 7.2596 | 25.4454 / 6.752 |
| 旧 A3（diff→cur + flow<.5→mean） | 29.274 / 7.564 **(−0.957 / +0.681)** | 28.070 / 6.950 | 28.231 / 4.656 | 28.836 / 7.390 | 25.842 / 6.430 |
| **守卫（推荐配置：thr .012 / hf .30 / wd .015）** | **30.2076 / 6.8261 (−0.023 / −0.056)** | **27.7011 / 7.3053 (+2.073 / −3.018)** | **26.3893 / 5.239 (+5.294)** | **29.1507 / 7.1117 (+0.908 / −1.012)** | **23.2979 / 10.324 (+5.174)** |
| 守卫 D（thr .012 / hf .40 / wd .015） | 30.2360 / 6.8421 (+0.005 / −0.040) | 27.6100 / 7.4793 | 26.1436 / 5.601 | 29.0294 / 7.2796 | 22.2770 / 12.656 |
| 守卫 A（thr .006 / hf .30 / wd .015） | 30.2224 / 6.8241 (−0.008 / −0.058) | 27.6129 / 7.4071 | 26.0021 / 5.483 | 29.1178 / 7.1590 | 22.9577 / 11.003 |

（D/A 行绝对数来自 `UI_GHOST_data/ui_ghost_shortlist.json`。触发率：推荐配置 无 UI 0.66% 像素、fullhud UI 区 19.5%、
textlight UI 区 49.9%。）

**消融**（14 case；每个门单独/组合；均为「命中→cur」）：

| 门 | dPSNR base | dCanny base | fullhud dWhole | fullhud dUI | textlight dWhole | textlight dUI |
|---|---:|---:|---:|---:|---:|---:|
| 仅 diff≤.003 | −0.695 | +0.516 | +2.645 | +6.852 | +0.838 | +7.321 |
| diff≤.012 + wd≥.04（无 hf） | −0.544 | +0.448 | +2.326 | +5.816 | +0.712 | +5.025 |
| diff≤.012 + hf≥.15（无 wd） | −0.165 | −0.045 | +2.439 | +6.255 | +1.138 | +8.097 |
| **diff≤.012 + hf≥.30 + wd≥.015** | **−0.023** | **−0.056** | **+2.073** | **+5.294** | **+0.908** | **+5.174** |

（消融结论：**hf 门是把 base 从 −0.54 拉回 ≈0 的主因，wd 门是 UI 收益的主要来源**；`static_wd_only` = thr .012 +
wd .04 + hf=0，`static_hf_only` = thr .012 + hf .15 + wd=0。其它 wd-only 阈值（wd≥.02/−0.55 dB、.08/−0.42、
.15/−0.33 @thr .003）见 `ui_ghost_eval.json` 的 `guard_wd_*` 行。）

逐 case（推荐配置，无 UI，ΔPSNR）：fg_speeds −0.02, occl_pillar +0.01, pan_city +0.00, particles +0.01,
rot_dial −0.05, text_fixed +0.13, text_small +0.05, thin_rods +0.04, thin_wires +0.00, **turn_fast −0.56**,
xhair_red −0.00, xhair_white_fixed +0.18, xhair_white_shift +0.00, zoom_gate −0.10。
fullhud 下 14/14 case whole PSNR 都涨（+0.66 … +3.42 dB）；textlight 下 14/14 都涨（+0.13 … +1.91 dB）。

### 4.2 阈值扫描（base ≥ −0.03 dB 里挑 UI 增益最大的）

| thr | hf | wd | dBase | dHUD whole | dHUD UI | dTXT whole | dTXT UI |
|---:|---:|---:|---:|---:|---:|---:|---:|
| .012 | .30 | .015 | −0.023 | +2.073 | +5.294 | +0.908 | +5.174 |
| .006 | .30 | .015 | −0.008 | +1.985 | +4.906 | +0.875 | +4.833 |
| .012 | .40 | .015 | +0.005 | +1.982 | +5.048 | +0.786 | +4.153 |
| .012 | .30 | .030 | −0.017 | +1.986 | +4.964 | +0.855 | +4.726 |
| .012 | .25 | .020 | −0.042 | +2.076 | +5.249 | +0.924 | +5.350 |
| .012 | .10 | .040 | −0.109 | +2.000 | +4.908 | +0.878 | +4.950 |

（不加 hf 门的所有 wd 阈值都伤 base：wd≥.02/−0.55、.04/−0.49、.08/−0.42、.15/−0.33 @thr .003；
「flow 幅值门」「邻居 flow 探针」「仅邻域高频」「纯 wd」的扫描都保存在 `ui_ghost_eval.json`，没有一条
能同时把 base 拉回 0 又保留 UI 收益，直到三门组合。）

### 4.3 控制组：对贴了 UI 的帧重算 flow（OV 2026.5.1 CPU f32，同 RIFE 128×256 权重）

| 数据集 / 方案 | whole PSNR | Canny | UI PSNR | UI MAE | non-UI PSNR |
|---|---:|---:|---:|---:|---:|
| fullhud `pure`（网络看见 UI） | 28.727 | 7.023 | 30.987 | 2.89 | 28.617 |
| fullhud 守卫 | **29.112 (+0.385)** | 6.467 | **34.282 (+3.295)** | 1.64 | 28.652 |
| textlight `pure`（网络看见 UI） | 29.186 | 7.345 | 26.172 | 10.92 | 29.502 |
| textlight 守卫 | **29.383 (+0.197)** | 7.028 | **29.439 (+3.268)** | 5.81 | 29.510 |

→ 网络能看见 UI 时基线自己就好很多（fullhud 基线的 UI PSNR 30.99 vs 冻结流时 21.10），守卫的**净增益仍有**
（UI +3.3 dB，whole +0.2–0.4 dB，Canny 也降）。所以主表的 +2.07 dB 是「UI 小到网格看不见」的上界，
不是所有场景都这么赚；但也不会因为网络改看 UI 而变负。

## 5. 风险、限制、下一步

- **只覆盖静态/近静态 UI**（两帧同位差 ≤0.012）：HUD 数字跳动、血条动画、淡入淡出、移动的伤害数字不在内。
  若 UI 在运动（`dabs` 大），三门直接不命中，行为 = v11.0 现状。Vela 的「轻微变化 → 时间均值」也没搬
  （t=.5 时 `(prev+cur)/2`），因为它在我们的合成 `fullhud`（alpha 205/255 的板）上会改进不过帧差门的部分；
  可作为下一步。
- **逐 case 风险**：`turn_fast` −0.56 dB（快速旋转 + 重复窗格）、`zoom_gate` −0.10、`rot_dial` −0.05。
  14-case 均值 −0.023 dB 属噪声级（<5% 门槛），Canny 是变好；但若用户在玩高速转动的场景，这 ~0.5 dB 是真实代价。
  `XMX_RIFE_UI_HF` 调到 0.40 可把 base 拉回 +0.005 但 UI 收益降 ~0.3–0.7 dB（见 §4.1）。
- **成本**：off=零（只多一个 uniform 分支）；on=1 次 `uPrev` texelFetch / 像素，dabs 过门才 4 次 `uCur` 邻域 fetch；
  没有新 pass/纹理/状态。**GPU 时间未测**（游戏在跑；live 未做）。
- **没有 live 验证**：`xmx-framegen` 单实例（`Local\xmx-framegen-single` mutex + overlay 窗口类），用户 ZZZ 的
  xmx（pid 22992）一直在跑；我没有 kill/挂起它，也没跑第二个实例。因此「out/lat 不崩」只有构建 + 离线；
  lead 若安排到窗口（或用户退出后），建议用假窗 + `XMX_RIFE_UI_GUARD=1` 跑 10–20 s 看 `[lat]`/out 计数是否与
  `=0` 同档，并截一帧对比 UI 区。**这也是我建议副本默认关的原因**。
- **下一步（若要再稳）**：按 Vela 加半分辨率 R8G8 时域 mask（seed→grow 0.2–0.38 / hold ×0.996–0.998 /
  decay ×0.2–0.55）+ `hudTarget = mix(cur, (prev+cur)/2, smoothstep(.008,.025,dabs))`，把单帧三门换成
  时域置信；需要新增可写辅目标（renderer 现在没有）。
- **未动**：main、installed（LOCALAPPDATA）、用户 ZZZ/xmx 进程。副本的 exe 见文首/§6。

## 6. 构建 / hash

- 构建命令：`powershell -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-ui\build-mingw.ps1 -Clean`
  （工具链 `xmx-framegen-cs\vendor` 由 lead 恢复；`TMP/TEMP` 由脚本设到 `tmp\gcc-tmp`）。
- 新 exe：`xmx-framegen-ui\xmx_framegen.exe`，**1,564,325 B，SHA256
  `530C63C510C3F0C203D5AB76D9931042178556C4733C70004CEEC9F4BC81C5C4`**（15:11 `-Clean`，
  12 shader + 6 cpp 全量重编 25 s，仅 openvino 既有 pragma 提示；exe 内嵌 `XMX_RIFE_UI_GUARD/THR/HF/WD`
  四个字符串已验证）。main 的 `949B5E6A79907C75156D9564D07EDC3175B181583EF4F466CEFB15CFA615B0C2`（1,560,163 B）
  未动，hash 复查仍一致。明细 `UI_GHOST_build.txt`。
- 自检：`build-npu-selftest.ps1` / 离线 eval 的 `pure` 复现基线（见 §3）。
