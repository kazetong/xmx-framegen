# FRAYXEL_MEANCAND — Frayxel「均值候选」回退：numpy 验收与落地

副本：`xmx-framegen-fraymean`（从 main `xmx-framegen` 复制；只改本副本）。
脚本：`tools/meancand_sim.py`　结果：`build/meancand-sim/metrics.json`、`sweeps_176x96.json`、`maps/`、`build/meancand-sim-224/metrics.json`
差异：`FRAYXEL_MEANCAND.diff`（3 个源文件，65 行）

## 0. 结论（TL;DR）

1. **把「原图同位置均值」当第三个候选，在 A3-active 像素上按 8 个可靠性特征手工门控 → 全负，不采纳。**
   176x96 的 17 个 case：`wdiff / fb / reproj / oob / maskconf / resmag / union / 8特征手写linear score / global alpha`
   的 Δ整幅 PSNR 为 **−4.39 … −0.05 dB**，正收益 case 数 **0–4 / 17**。即便逐 case 单独挑每个特征的
   最优阈值（作弊上界）也大多为负（§3.3）。逐像素 oracle 上界很大（整幅 **+3.21 dB**，17/17 正）→
   特征里有信号，但手工阈值拿不到；那需要 Frayxel 那样训练出来的 8→12→1 scorer（本任务不训练）。
2. **唯一赢的均值候选用法 = A3 小位移早退。** baseline 的
   `early = (diff<=0.003) | (flowPx<0.5)` 里，`flowPx<0.5` 但 `diff>0.003` 的像素原来直接输出 `cur`
   （t=1 那一帧）——在 t=.5 等于把中间帧偷换成后帧。把这些像素改成同位置时间均值
   `mix(prev(p), cur(p), t)`（t=.5 即 **(A+B)/2**）：
   - **176x96（17 cases 等权）：Δ整幅 +1.951 dB，Δ边缘加权 +2.334 dB，ΔCanny 边缘 MAE −1.356（0–255）；14/17 正、3 个不变（gate 命中 0px）、0 个变差。**
   - **224x128（17 cases）：+1.714 dB / +2.000 dB / −0.989；13/17 正、4 个不变、0 个变差。**
   - legacy 3 例（roll42/roll85/cross53）**逐像素完全不变**（它们没有 `flowPx<0.5 & diff>0.003` 的像素）。
   - 已实现到 `shaders/interp.frag` pad==2：push constant `mean_cand` + env `XMX_MEANCAND`（默认开）。
     `-Clean` 构建成功、双 selftest PASS；exe SHA256 `8EB40B13…D76547`（§5）。
3. 附带发现：`xmx-framegen-qedge/tools/qedge_sim.py` 的 warp 坐标有 **+0.5 px 偏移**（§1.3），
   其 baseline 与 `xmx-framegen-qres/build/npu-res/psnr.json` 不符；frayxel-eval 的 baseline 已按
   正确口径重写（`tmp/frayxel-eval/baseline.json` 新主表 mean 25.693，与本文一致）。

---

## 1. Baseline 复刻（pad==2, t=0.5）

### 1.1 口径（逐项镜像 `interp.frag`，float32）

- 模型 refs：`flow0/flow1` 为 out grid 像素 → 全分辨率 `flow*(W/gw, H/gh)`；`mask` 已 sigmoid；`res` 原样。
- flow/mask/res 按 GL `texture()` 相位双线性放大到 640×480：`gx=(p+0.5)*gw/W−0.5`，clamp-to-edge。
- warp：`w0=prev(p+flow0*2t)`、`w1=cur(p+flow1*2(1−t))`，双线性 clamp；**采样坐标 = 像素下标 + flow**
  （gl_FragCoord=p+0.5，uv=(p+0.5+flow)/W → texel index = p+flow；与 `eval_psnr.py` 的 `xs=arange(W)` 一致）。
- `m = sigmoid(logit(mask)+ln((1−t)/t))`（t=.5 恒等）；`base=m*w0+(1−m)*w1`；`+res`；A1 clamp 到
  `[min(w0,w1),max(w0,w1)]` 再 `[0,1]`；A3 `early=(diff<=.003)|(flowPx<.5)` 的像素直接输出 `cur`（t=.5 即 f1）。
- `220x128` 同理，只需把 grid 换成对应 refs。

### 1.2 对 `psnr.json` 的逐位复现（176x96，legacy 3）

| case | 发布 whole | 本 sim whole | 发布 edge_weighted | 本 sim edge_weighted | 一致 |
|---|---:|---:|---:|---:|:---:|
| roll42 | 32.847 | 32.8467 | 29.478 | 29.4777 | ✓ |
| roll85 | 38.164 | 38.1635 | 34.939 | 34.9393 | ✓ |
| cross53 | 35.301 | 35.3011 | 14.265 | 14.2655 | ✓ |

（`--validate` 会打印并比对；差值 <0.002 判 match。）Canny band 与 frayxel-eval 的
`canny_masks.npz` 14 case 逐像素相同（cv2.Canny 60/140 + 5×5 dilate；本机 cv2 从
`tmp/frayxel-eval/_vendor` 导入，无 cv2 时用 numpy fallback）。

### 1.3 坑：`qedge_sim.py` 的 +0.5 px warp 偏移（别拿它的 baseline 数）

`qedge_sim.py` 里 `px=arange(w)+0.5`，随后 `_bilinear(c.f0, px+flow)`；而 `_bilinear` 是
「整数下标=像素中心」语义（`floor(x)` 取整下标）→ 实际采样在 index 坐标 **p+flow+0.5**。
GLSL 是 `gl_FragCoord=p+0.5` → `uv=(p+0.5+flow)/W` → texel index = **p+flow**。
所以 qedge_sim 的 baseline 112x64 是 29.240/27.404/33.590，而权威 `psnr.json`（= `eval_psnr.py`，
`xs=arange(W)+flow`）是 **30.555/28.242/34.885**。qedge_sim 的 176x96 baseline 也因此是
30.428/30.978/35.609 而不是 32.847/38.164/35.301（本 sim 与 psnr.json 三位小数全同）。
→ qedge 旧结论（edge 启发式 −0.18 dB）与 `frayxel-eval` 第一版 baseline.json 都受此影响；
已告知 frayxel-eval，它已按 `eval_psnr` 口径重写（新主表 mean 25.693 = 本文）。

### 1.4 数据（17 cases）

- legacy 3：`xmx-framegen-qres/build/npu-res/{eval/cases_eval.npz, refs/176x96_ref.npz}` → roll42, roll85, cross53
  （`figures` 无 GT 跳过）。
- 新 14：`tmp/frayxel-eval/cases.npz` + `refs_176x96.npz`（frayxel-eval 生成，640×480 float32，GT=解析
  t=.5 渲染）：`pan_city rot_dial zoom_gate turn_fast fg_speeds thin_rods thin_wires text_fixed text_small
  xhair_white_fixed xhair_white_shift xhair_red occl_pillar particles`。
- baseline 均值：legacy 35.437 whole / 26.228 ew / 11.134 CannyMAE；新 14 25.693 / 18.185 / 10.329；
  17 合 27.413 / 19.604 / 10.471。
- 新集 baseline 低（IFRNet 在程序化场景上 flow 不可靠；early 占 49–96%）。三个 legacy 是纯平移
  （roll42/85）和准星小目标（cross53），baseline 32.8–38.2 dB，均值候选在那里天然差。

---

## 2. 特征与手工规则（不训练；同一套阈值对所有 case）

均值候选：`mean(p)=(1−t)*prev(p)+t*cur(p)`；t=.5 → `(f0+f1)/2`。融合：`cand = base + w*(mean−base)`。
除 `early_mean` 外，**w 在 A3-early 像素强制 0**（不碰 early），只在 active 像素上比。

| 特征 | 定义 |
|---|---|
| `wdiff` | `rms_c(w0−w1)`（两个 warp 候选的 RGB RMS 分歧） |
| `fb` | `max(｜flow0(p)+flow1(p+flow0(p))｜, ｜flow1(p)+flow0(p+flow1(p))｜)`，全分辨率 px（双向一致性，双线性） |
| `reproj` | `｜cur(p+flow1(p))−prev(p)｜`（RGB L2，题述形式） |
| `flowmag` | `max(｜flow0·2t｜,｜flow1·2(1−t)｜)`，px（= shader 的 `flowPx`） |
| `oob` | 两个 warp 越界距离的 max（px，clamp 前） |
| `conf` | `｜m−0.5｜`（mask 置信度，0=50/50） |
| `resmag` | `max_c｜res｜` |
| `fdiff` | `｜cur(p)−prev(p)｜`（同位置帧差，RGB L2） |

| 规则 | w（两个手工阈值/系数） |
|---|---|
| `early_mean` **（赢，已落地）** | `w=1` 当 `early & diff>0.003`（≡ `flowPx<0.5 & diff>0.003`）；其余 0 |
| `wdiff` | `smoothstep(0.10, 0.30, wdiff)` |
| `fb` | `smoothstep(1.0, 4.0, fb)` |
| `reproj` | `smoothstep(0.15, 0.50, reproj)` |
| `oob` | `smoothstep(0, 2, oob)` |
| `maskconf` | `smoothstep(0.45, 0.15, conf)`（低置信→均值） |
| `resmag` | `smoothstep(0.02, 0.06, resmag)` |
| `union` | `max(wdiff, fb, reproj, oob, maskconf)` |
| `score8` | `sigmoid(1.2z(wdiff)+0.8z(fb)+0.4z(oob)−0.4z(reproj)+0.3z(conf)+0.4z(resmag)−0.3z(flowmag)−0.2z(fdiff)−2.2)`（手写 8→1，z=固定均值/方差） |
| `global_aNNN` | 常量 w=0.005/0.010/0.020（仅 active） |
| `oracle_pick` | 逐像素取 base/mean 中误差更小者（上界，不可实现） |
| `oracle_alpha` | 逐像素最优 α∈[0,1] 混合（上界，不可实现） |

---

## 3. 结果（176x96，17 cases，等权平均；Δ vs baseline）

### 3.1 全部规则（sorted by mean Δwhole）

| rule | Δwhole dB | Δedge dB | ΔCanny MAE | 正收益 cases | 改善像素% | 变差像素% |
|---|---:|---:|---:|---:|---:|---:|
| **early_mean** | **+1.9510** | **+2.3336** | **−1.3560** | **14/17** | 5.7% | 3.6% |
| wdiff | −0.9300 | −1.2692 | +2.1424 | 0/17 | 1.6% | 4.3% |
| fb | −0.0532 | −0.0170 | +0.4195 | 4/17 | 1.0% | 2.0% |
| reproj | −3.2819 | −2.7743 | +7.0408 | 0/17 | 2.3% | 10.1% |
| oob | −0.6016 | −0.4855 | +0.1756 | 4/17 | 0.2% | 0.6% |
| maskconf | −4.3400 | −3.5373 | +12.2826 | 0/17 | 7.3% | 25.9% |
| resmag | −1.1353 | −0.6656 | +2.3548 | 0/17 | 1.4% | 5.6% |
| union | −4.3864 | −3.5832 | +12.4551 | 0/17 | 7.3% | 26.0% |
| score8 | −1.5943 | −1.6827 | +3.8907 | 0/17 | 11.8% | 21.4% |
| global_a005 | −0.0078 | −0.0065 | +0.0406 | 1/17 | 13.7% | 19.6% |
| global_a010 | −0.0168 | −0.0137 | +0.0827 | 1/17 | 13.5% | 19.8% |
| global_a020 | −0.0382 | −0.0305 | +0.1701 | 1/17 | 13.2% | 20.1% |
| oracle_pick | +3.2057 | +3.6696 | −2.8933 | 17/17 | 35.6% | 0.1% |
| oracle_alpha | +3.4196 | +3.9625 | −3.4979 | 17/17 | 42.2% | 0.8% |

分集：legacy 3 上所有门控规则 Δwhole = −0.128（fb）… −11.30（union），oracle_pick +0.651；
新 14 上 wdiff −0.716、fb −0.037、reproj −2.176、union −2.905、score8 −1.074、global_a020 −0.021，
oracle_pick +3.753。**没有任何手工规则在 legacy 三例上为正**；新集上 fb/oob 有 4/14 个极小的正
（+0.0004…+0.002 dB），伴随 4/17 的负 → 不算收益。

像素计数（17 cases 总 5,222,400 px，early_mean）：改善 **296,326（5.7%）**、变差 **187,847（3.6%）**、
相同 4,738,227；map 见 `build/meancand-sim/maps/<case>__early_mean__delta.png`（绿=改善、红=变差，
4× 增益；文件名为 `<case>__<rule>__delta.png`，共 5 规则 × 17 = 85 张）。

### 3.2 每 case：baseline 指标 + early_mean（赢家）

| case | baseline whole | ew | CannyMAE | early% | gate% | Δwhole | Δedge | ΔCanny | 改善% | 变差% |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| roll42 | 32.847 | 29.478 | 4.53 | 0.1% | 0.0% | 0.000 | 0.000 | 0.00 | 0.0% | 0.0% |
| roll85 | 38.164 | 34.939 | 2.35 | 0.0% | 0.0% | 0.000 | 0.000 | 0.00 | 0.0% | 0.0% |
| cross53 | 35.301 | 14.265 | 26.53 | 99.4% | 0.0% | 0.000 | 0.000 | 0.00 | 0.0% | 0.0% |
| fg_speeds | 26.815 | 21.668 | 7.61 | 68.1% | 54.6% | +2.255 | +3.302 | −1.89 | 32.6% | 22.1% |
| occl_pillar | 25.554 | 17.540 | 9.78 | 85.6% | 8.2% | +2.639 | +3.079 | −1.83 | 4.9% | 3.4% |
| pan_city | 26.959 | 19.320 | 8.04 | 80.7% | 4.6% | +2.648 | +3.310 | −1.09 | 2.7% | 1.8% |
| particles | 24.686 | 17.174 | 9.61 | 82.4% | 11.4% | +3.265 | +4.325 | −2.20 | 6.5% | 4.9% |
| rot_dial | 23.441 | 16.021 | 13.64 | 79.1% | 2.7% | +0.146 | +0.182 | −0.31 | 1.6% | 1.1% |
| text_fixed | 24.038 | 17.639 | 11.02 | 86.6% | 16.4% | +3.713 | +4.637 | −3.04 | 11.7% | 4.7% |
| text_small | 25.511 | 17.348 | 9.55 | 89.2% | 15.1% | +4.508 | +5.054 | −3.16 | 10.1% | 4.9% |
| thin_rods | 26.614 | 20.571 | 10.52 | 53.3% | 2.4% | +0.991 | +1.321 | −0.43 | 1.5% | 0.9% |
| thin_wires | 31.355 | 17.234 | 9.41 | 96.3% | 3.7% | +2.273 | +2.417 | −1.12 | 1.9% | 1.8% |
| turn_fast | 25.893 | 19.067 | 10.47 | 16.3% | 0.3% | +0.000 | +0.000 | 0.00 | 0.3% | 0.0% |
| xhair_red | 25.579 | 17.635 | 10.18 | 85.0% | 12.9% | +4.218 | +4.626 | −2.97 | 7.4% | 5.5% |
| xhair_white_fixed | 26.222 | 18.655 | 9.42 | 81.6% | 9.8% | +3.273 | +3.951 | −2.05 | 6.1% | 3.7% |
| xhair_white_shift | 25.551 | 17.566 | 10.18 | 81.8% | 12.3% | +2.941 | +3.009 | −2.43 | 7.2% | 5.0% |
| zoom_gate | 21.482 | 17.150 | 15.18 | 48.7% | 3.2% | +0.297 | +0.458 | −0.52 | 2.0% | 1.2% |

（`gate%` = `early & diff>0.003` 的像素占比；turn_fast 只有 0.3% 命中，提升≈0。）
Canny 边缘 MAE 定义：GT uint8 → RGB2GRAY(BT.601) → `cv2.Canny(60,140)` → `cv2.dilate(ones(5,5))`
→ 覆盖区上 `mean(|pred−gt|)*255`（RGB 三通道一起平均），越小越好。

224x128 复核（同 17 cases）：baseline mean 29.765 whole / 21.827 ew / 7.377 Canny；
early_mean +1.714 / +2.000 / −0.989，13/17 正、4 个不变（3 legacy + pan_city，gate=0）、0 负。
逐 case：fg_speeds +2.764、occl_pillar +2.526、particles +3.491、rot_dial +0.165、text_fixed +1.588、
text_small +4.613、thin_rods +0.280、thin_wires +3.834、xhair_red +4.840、xhair_white_fixed +2.686、
xhair_white_shift +2.076、zoom_gate +0.278。

### 3.3 阈值扫描（even per-case best threshold 仍大多为负）

`--sweep`：每个特征在 9 个分位（0.50…0.999）上取 `smoothstep(q−.1,q)` 软门控 + 3 个硬门控
（top 5%/1%/0.1%），每 case 取最好阈值的包络（**已经是按 case 调阈值的作弊上界**）：

| 特征 | 软门控 正 case /17 | 软门控 平均 Δwhole | 最差 case Δwhole | 硬门控 正 case |
|---|---:|---:|---:|---:|
| wdiff | 1 | −0.311 | −2.671 | 2 |
| fb | 5 | −0.240 | −2.487 | 6 |
| reproj | 0 | −1.248 | −9.216 | 0 |
| oob | 4 | −0.345 | −4.277 | 5 |
| conf | 2 | −0.595 | −7.387 | 4 |
| resmag | 0 | −0.487 | −4.235 | 1 |
| flowmag | 4 | −0.349 | −3.422 | 5 |
| fdiff | 0 | −1.135 | −6.782 | 1 |

→ 单特征（哪怕逐 case 挑阈值）没有普遍正收益；多特征 `score8`/`union` 也负（§3.1）。

### 3.4 为什么 active 像素上的均值门控不 work

- **均值单独在 active 像素上全面更差**：把 active 像素全换成 mean（不做门控）→ 新 14 例 Δwhole
  −0.71 … −9.19 dB（全负）；逐像素最优全局 α（只 active）13/14 为负。
- legacy 上 full-image 全局最优 α：−0.037 / −0.012 / −0.058（按定义就是负）。
- 单特征对「mean 是否逐像素更好」的 AUC：wdiff 在 legacy 0.60–0.64、新集 0.33–0.76（**符号翻**），
  fb 0.42–0.71，reproj 0.22–0.48，flowmag 0.19–0.60，conf 0.27–0.71，fdiff 0.04–0.47 → 没有跨场景
  同向的可靠特征；把 8 个特征按直觉给权重（score8）是 −1.59 dB。
- 逐像素 oracle 上界 +3.21 dB（17/17 正）说明信号存在但需要学出来的 scorer（Frayxel 8→12→1 是
  端到端训练的）＋更丰富的特征；**手工阈值给不了 「高误差区才回退」 的精度**（top 10% 的 wdiff 里
  mean 更好的只 7–26%）。
- 所以按任务规则「多数 case 正且无明显副作用才改 shader」：**active 像素的均值候选门控不改**。

---

## 4. 赢家：A3 小位移早退 → 同位置时间均值候选

`interp.frag` pad==2 原 A3：

```glsl
if (diff <= 0.003 || flowPx < 0.5) { outColor = vec4(cur, 1.0); return; }
```

`flowPx = max(length(flow0*2t), length(flow1*2(1−t)))`，`diff=length(cur−prev(p))`。
新集上 early 占 49–96%，其中 `flowPx<0.5 & diff>0.003` 的 gate 占 2.4–54.6%（§3.2 表）。
这些像素两帧确有差异、只是光流说位移「不到半像素」；t=.5 时正确值近似线性中间帧，但 A3 给了
t=1 的 cur → 系统性地把合成帧推向 cur。改成：

```glsl
if (diff <= 0.003) { outColor = vec4(cur, 1.0); return; }       // 真静止（TAA 抖动）→ cur 不变
if (flowPx < 0.5) {
  if (pc.mean_cand != 0) { outColor = vec4(mix(prevHere, cur, tt), 1.0); return; }  // 均值候选
  outColor = vec4(cur, 1.0); return;                             // XMX_MEANCAND=0 旧行为
}
```

`tt = clamp(pc.t, .05, .95)`：t=.5 → `(prev(p)+cur(p))/2` = Frayxel 均值候选；t≠.5 → 同位置时间
线性混合 `(1−t)prev+t·cur`（匀速线性运动下就是中间帧）。没有增加采样（`prevHere` 原已取）。
`diff<=0.003` 分支不变 → HUD/静态/TAA 抖动保护不变；legacy 3 例输出逐像素不变。
earlier gate 的 0/1 权重即 §3.2 的 early_mean：**+1.951 dB、14/17 正、0 负**（224x128：+1.714、13/17 正、0 负）。

---

## 5. 落地、构建、selftest、hash

改动文件（`FRAYXEL_MEANCAND.diff`）：

| 文件 | 改动 |
|---|---|
| `shaders/interp.frag` | push constant 末尾 +`int mean_cand`；A3 early 分支拆成两段，`flowPx<0.5` 且 `mean_cand!=0` 时输出 `mix(prevHere,cur,tt)`；顶部注释 |
| `src/vk_renderer.h` | `PushConstants` +`int32_t mean_cand`（第 9 字段，offset 32；sizeof 36 ≤ 128） |
| `src/vk_renderer.cpp` | `BasePushConstants()`：`static const bool mean_cand_on = EnvFlag("XMX_MEANCAND", true); pc.mean_cand = mean_cand_on ? 1 : 0;` |

- env 开关：**`XMX_MEANCAND` 默认开**；`0/off/false` 回旧行为（无需重编）。`pad!=2` 的块匹配路径不受影响。
- 构建：`powershell.exe -NoProfile -ExecutionPolicy Bypass -File build-mingw.ps1 -Clean` → **exit 0**
  （12 shaders + 5 cpp，14.2 s，"构建成功"，1,460.6 KB）。注意：pwsh 7 下脚本会在 `ifnet_npu.cpp` 的
  OpenVINO `#pragma message`（写 stderr）处被 `$ErrorActionPreference=Stop` 当错停住（pre-existing，与
  本改动无关）；同 flags 手工编译 exit 0，且用 Windows PowerShell 5.1 整个 `-Clean` 一次过。
- 双 selftest：`xmx_framegen.exe --cadence-selftest` → **PASS (fails=0)，exit 0**；
  `--lowfps-selftest` → **PASS (fails=0)，exit 0**。
- hashes (SHA256)：
  - exe `8EB40B13E4EE898C6410A287E9FAB7BB944838B8222585485DA2ADEAC3D76547`
  - `shaders/interp.frag` `8162BA402B4272FAC519BCE47DDB7173DC0442997035FAC50FD01F09C34F2E4B`
  - `src/vk_renderer.h` `FBDB2C11FEB2CAE86924392FDB34C8B4F3AD3A2D5E6703F8960AA068123EBCD3`
  - `src/vk_renderer.cpp` `79A50309DF13B54113AF1E90DDFDB4E8902E5D3085D9A24B6EAF5F53536751B0`
  - `tools/meancand_sim.py` `EE563000A4D16B6FEAC457AD9C3D4C63445647AB62558C4C14778F2CCDB69A6A`
  （meancand_sim.py 之后若再改文档/注释 hash 会变；以当前文件为准）
- **未做**：GPU 实拍 / 真游戏 A/B（离线 numpy 仿真 + 构建 + 离线 selftest 已过）。

## 6. 复现

```powershell
# 17 cases, 176x96（含 sweep，重新生成 metrics.json / sweeps_176x96.json / maps/）
py310\python\python.exe xmx-framegen-fraymean\tools\meancand_sim.py --tier 176x96 `
  --sets legacy,frayxel --out xmx-framegen-fraymean\build\meancand-sim --sweep --validate
# 224x128 复核
py310\python\python.exe xmx-framegen-fraymean\tools\meancand_sim.py --tier 224x128 `
  --sets legacy,frayxel --out xmx-framegen-fraymean\build\meancand-sim-224 --no-maps
```

脚本读：`xmx-framegen-qres/build/npu-res/{eval/cases_eval.npz,refs/<tier>_ref.npz}` 与
`tmp/frayxel-eval/{cases.npz,refs_<tier>.npz}`；新集缺失时自动跳过。Canny 用 cv2（若可导入）否则 numpy
fallback；本次 cv2=4.10.0 在 `tmp/frayxel-eval/_vendor`，14 case band 与 frayxel-eval 的逐像素相同。

## 7. 注意 / 没主张的

- 所有指标只在 **t=0.5** 有 GT。t≠.5 用 `mix(prev,cur,tt)` 是按匀速线性运动的推广（tt≤.75 时线性模型
  下不劣于 cur），**没有 GT 验证**。
- 新 14 例是程序化合成（frayxel-eval），baseline 绝对值低于 legacy；结论是相对排序，不是游戏观感。
- 本次赢的是「A3 小位移早退的均值候选」，**不是**在 active 像素上做通用的均值回退（那部分全负）。
  若 lead 认为这算 A3 改动而非「均值候选」，可单独 review：`FRAYXEL_MEANCAND.diff` 只有这一处行为变化，
  `XMX_MEANCAND=0` 可整段回滚。
- Frayxel 的 3 候选 learned softmax（8→12→1）没有复刻训练；其 oracle 上界 +3.21 dB 说明值得以后
  在有训练数据时再做，但不在本次「不训练/手工阈值」范围。

## 8. 自检补记（reviewer 可复验）

- baseline 与 psnr.json match：build/meancand-sim/validation_baseline_176x96.json（3/3 match）。
- 复算：metrics.json['aggregate']['early_mean'] = {mean_d_whole: 1.9510, mean_d_edge: 2.3336, mean_d_canny_mae: -1.3560, cases_whole_positive: 14, n_cases: 17}。
- legacy 3 例 early_mean 逐像素 identical：d_whole=0/d_edge=0/d_canny=0 且 improved=worsened=0。
- XMX_MEANCAND 关闭路径：mean_cand=0 时 shader 分支退化为原 cur 早退（与 main 语义一致）。

