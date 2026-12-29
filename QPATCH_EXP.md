# QPATCH_EXP — 便宜画质补丁：F/B consistency gating、边缘引导 flow 上采样（JBU）+ 一个意外发现

2026-12-20 22:11–22:50 · qpatch-exp · 只写 `xmx-framegen-qpatch/`（从 v11.7 main 的 22:11 拷贝）+ `tmp/qpatch-sim/`。
main / installed 未动。**没有**改 config、没有跑 live、没 kill re9。

## 0. 结论（先看）

1. **推荐合（仅作为候选，先去 live A/B）：RIFE 分支不用学习 mask，改成常数先验 `m0=0.58`。**
   14-case t=.5：**30.23067 → 30.94821 dB（+0.71755）**，Canny **6.88222 → 6.41760（−0.46462）**。
   零新增 GPU 采样（还少一次 `uMaskRes` `texture()`）。已写进副本 shader、已 build、双 selftest rc=0。
   exe sha256 `B2B46CA1…38886A`（见 §5）。**风险**：只在 14-case 合成集上验证；RIFE mask 是实拍视频学出来的，
   这里与“哪个 warp 更准”的逐像素相关性 ≈ 0。建议 Lead 先做 live RE9 A/B 再决定是否进 main 默认。
2. **F/B consistency gating：不推荐（负/无净收益）。** 166 个变体。最好的降 decisiveness 变体 +0.541 dB，
   但**同方向的纯 flatten mask（m→0.5）= 30.78870（+0.558）就已经比它高**；等价/更简单的 global flatten
   a=0.9 → 30.77059（+0.540）也和它打平。即：**F/B 门控的收益全部来自“把 mask 压平”，不是来自 FB 信息**。
   有原则的 per-direction occlusion confidence 门控是负的（−0.417 dB）。
3. **边缘引导 flow 上采样（joint bilateral，2×2 邻居）：不推荐。** 24 个变体全部 ≤ control；最好的
   prev-guided σ=.20 flow-only = 30.19249（**−0.01254 dB**，Canny −0.01231）——噪声级，不是改善。
   cur 引导更差（−0.38 ~ −1.05 dB）。flow-value bilateral（不用图像）最好 −0.098 dB；snap −1.03 dB。
4. 其它便宜尝试：mask 全局 flatten（正，已含在上面）、flip mask（只 30.517）、sharp 反向（负）、
   在常数先验上再叠残差 mask（β=.10 → 30.95194，只比纯先验 +0.004，噪声）、先验+FB（+0.011，噪声）→ 都不值得。

## 1. 口径与复现（先验证 baseline）

- 14-case t=.5：`tmp/frayxel-eval/cases.npz`（f0=prev, f1=cur, gt）+ `canny_masks.npz` 的 band；
  `psnr` = 全图 RGB MSE→dB（0..1 float），`Canny` = `canny_numpy.masked_rgb_mae_255(out, gt, band)` 的均值。
- v11.7 rife 分支（`pc.rife != 0`）模拟：`tt=clamp(t,.05,.95)`；`m=odds_reweight(mask, tt)`；
  `w0=bilinear(prev, p+flow.xy·2t)`、`w1=bilinear(cur, p+flow.zw·2(1−t))`；`out=clip(m·w0+(1−m)·w1)`。
  t=.5 时 m 就是 mask 本身。无 A1、无 A3、UI guard 关。bilinear 用 shader 等价（像素中心坐标、clamp-to-edge）。
- **NPU f16 128×256 flow dump**：`tmp/instant-fix/flow_128x256_NPU_f16.npz`（已双线性放大 480×640、全分辨率 px）。
  `qpatch_sim.py verify` → **30.23067 / 6.88222**，与已发表 30.23067 / 6.88221 **逐位一致**（Canny 末位舍入）。
- **CPU f32 128×256 低分辨率 dump**（本轮为 JBU 新生成，`qpatch_exp.py` / `qpatch_sim.py` 用）：
  `xmx-framegen-qpatch/tools/lowres_cpu_f32_128x256.npz`，模型
  `xmx-framegen-qpatch/weights/gpu/rife415_lite_flowonly_128x256.xml`，OpenVINO CPU（pyov），t=.5。
  双线性放大后 **30.20503 / 6.90498**，与已发表 CPU f32 30.20503 / 6.90497 一致。
- 旧 GPU f16 288×160 dump（交叉检查）：`rife-exp/results/flow_160x288.npz`，基线 32.40761（发表 32.4162，
  差 0.009 dB 的 dump 舍入），用于 t=1/3、2/3 的泛化检查（`gt_t.npz`）。
- 复现命令（cwd=workspace）：
  ```
  py310\python\python.exe xmx-framegen-qpatch\tools\qpatch_sim.py verify
  py310\python\python.exe xmx-framegen-qpatch\tools\qpatch_exp.py fb
  py310\python\python.exe xmx-framegen-qpatch\tools\qpatch_exp.py jbu
  py310\python\python.exe xmx-framegen-qpatch\tools\qpatch_final_checks.py
  pyov\python\python.exe xmx-framegen-qpatch\tools\gen_lowres_flow.py      # 重新生成 CPU f32 低分辨率 dump
  ```
  全量结果：`xmx-framegen-qpatch/qpatch_results/{fb_sweep,jbu_sweep,final_checks}.json` + 对应 `.log`。

## 2. F/B consistency gating（①）—— 166 变体，结论：不推荐

门控用 `e_f(p)=||F(p)+B(p+F(p))||`（px，p 处取 flow0，在 p+flow0 处 bilinear 取 flow1）、
`e_b(p)=||B(p)+F(p+B(p))||`；也用 `emax/eavg` 与相对量 `e/(0.5(|F|+|B|)+0.5)`。t=.5 的 flow 形如
`fl=<flow0.xy, flow1.zw>`；全部是 14-case NPU f16 dump 上的数字（control **30.23067 / 6.88222**）。

| 变体（说明） | PSNR | ΔPSNR | Canny | ΔCanny |
|---|---:|---:|---:|---:|
| **control** | **30.23067** | – | **6.88222** | – |
| conf_rel τ=.20 a=1（全局最好；`m'=0.5+(m−0.5)(1−g)`，g=rel gate） | 30.77169 | **+0.54103** | 6.58389 | −0.29833 |
| conf_emax τ=.5 a=1 | 30.72007 | +0.48941 | 6.61738 | −0.26484 |
| conf_ef τ=.5 a=1 | 30.70101 | +0.47034 | 6.63040 | −0.25182 |
| soft: `mix(base, mean(w0,w1), g_emax)` τ=1 a=1 | 30.62317 | +0.39250 | 6.68290 | −0.19932 |
| 参照：flat_global a=.5（与 FB 无关，纯压平） | 30.61074 | +0.38007 | 6.67826 | −0.20396 |
| **参照：flat_global a=.9（纯压平，与 best 门控几乎同量）** | 30.77059 | +0.53992 | 6.58754 | −0.29468 |
| **参照：flat_global a=1（m≡0.5，即 (w0+w1)/2）** | **30.78870** | **+0.55803** | 6.57492 | −0.30730 |
| perdir（c0=1−g(ef), c1=1−g(eb)，按方向置信度重归一）linear τ=1 | 29.81367 | −0.41700 | 7.11215 | +0.22993 |
| hard: emax>2px → w1（回 cur） | 30.16631 | −0.06435 | 6.91435 | +0.03213 |
| hard: emax>2px → mean(w0,w1) | 30.22968 | −0.00099 | 6.90476 | +0.02255 |
| **新先验（§4）常数 m0=.58** | **30.94821** | **+0.71755** | **6.41760** | **−0.46462** |
| 先验 .58 + perdir smooth τ=4 a=1 | 30.95969 | +0.72903 | 6.40568 | −0.47654 |
| 先验 .58 + soft→0.5 smooth τ=4 | 30.94756 | +0.71689 | 6.42138 | −0.46084 |

（全部 166 行在 `qpatch_results/fb_sweep.log`。测试集合：conf_{ef,emax,eavg}×τ{0.5,1,2,4}×{linear,smooth}×a{1,.5,.25}
 + rel、hard 回退到 w1/meanw/coloc、soft 回退、perdir、global flatten/sharp。）

**判定**：`conf_rel τ=.2 a=1` 的 gate 对大多数像素已饱和（e_rel>0.2 即全压到 0.5），所以它 ≈ 全局 flatten；
真正的 global flatten a=.9 就已有 +0.540。**FB 信息在 flatten 之上没有增量**：先验 .58 已经是 30.948；
在它上面再加 perdir/soft 只有 ±0.01 的噪声。每方向置信度门控本身是负的。
⇒ **不推荐合**。如果 Lead 想要“简单 flatten”的方向，那还不如直接采用 §4 的常数先验（更强、更省）。

**成本估算**（未在 exe 里实现，故未实测）：`e_f` 需 1 次额外 `texture(uFlowRef, uv + fl.xy*inv_size)`
（双向还要第 2 次）+ ~10 ALU。参考 opt-audit live 实测：v11.6 interp synth 整场 ~0.360 ms/帧（odds 版，
含约 5 个全屏采样 + 写回）→ **1 次采样 ≈ 0.02–0.05 ms/帧量级**，合计 <0.1 ms 的估计成立。

## 3. 边缘引导 flow 上采样（joint bilateral）（②）—— 24 变体，结论：不推荐

同一个 CPU f32 128×256 低分辨率 dump（control = 双线性放大 **30.20503 / 6.90498**）。
2×2 邻居 joint-bilateral：`w_k = bilinear_w_k · exp(−|L(node_k)−L(p)|/σ)`，`L` 用 cur / prev / (cur+prev)/2
的 Rec.709 luma；节点处 L 用 bilinear 取（shader 里是 `texture(uCur, uv_node)`）。flow 4 通道一起加权平均；
另测了同时用同权重上采样 mask。以及 flow-value bilateral（权重用 |flow_node−bilinear_flow|）与硬 snap。

| 变体 | PSNR | ΔPSNR | Canny | ΔCanny |
|---|---:|---:|---:|---:|
| **control（bilinear）** | **30.20503** | – | **6.90498** | – |
| jbu_prev σ=.20 flow | 30.19249 | −0.01254 | 6.89267 | −0.01231 |
| jbu_prev σ=.20 flow+mask | 30.18791 | −0.01712 | 6.89473 | −0.01025 |
| jbu_prev σ=.10 flow | 30.14602 | −0.05900 | 6.92212 | +0.01714 |
| jbu_mix σ=.20 flow | 30.04536 | −0.15966 | 6.96501 | +0.06003 |
| jbu_cur σ=.20 flow | 29.82197 | −0.38306 | 7.08423 | +0.17926 |
| jbu_cur σ=.10 flow | 29.60819 | −0.59683 | 7.20890 | +0.30392 |
| jbu_cur σ=.02 flow | 29.15047 | −1.05456 | 7.51933 | +0.61436 |
| flow-value bilateral σ_f=1.0 | 30.10741 | −0.09762 | 6.95817 | +0.05319 |
| snap_cur（2×2 取最大 guide 权重的节点） | 29.17695 | −1.02807 | 7.59039 | +0.68542 |

（全部 24 行在 `qpatch_results/jbu_sweep.log`：cur/prev/mix × σ{0.02,.05,.1,.2} flow-only、cur/prev 加 mask、flow-value bilateral ×4、snap。）

**判定**：**没有一个正向**。最好的 prev-guided σ=.20 仅是 −0.013 dB（比噪声还小，不能算改善）。
cur 引导明显负（flow 的边与 cur 的边不是同一件事）。这个 128×256 网格的 RIFE flow 已经很平滑，
再按亮度导引只会把 flow 拉向错误边界 ⇒ **不推荐合**。
**成本估算**（未实现）：2×2 JBU 要多 4 次 `texelFetch(uFlowRef)` + 4 次 `texture(uCur)` guide（+4 次 exp）
→ 约 **+0.1–0.3 ms/帧**（以 1 采样≈0.02–0.05 ms 的量级推）；既然画质全负，不值得测实机。

## 4. 意外发现：学习 mask 在这套 14-case 上没有信息量 → 常数先验 alpha=0.58

- 观察：per-pixel 相关性 `corr(mask, err(w0)−err(w1))` ≈ 0（4 个 case 抽样：+0.011 / +0.012 / −0.023 / −0.0004）；
  mask mean 0.35–0.47；flip mask `1−m` 只有 30.51677（比 control 好，但比常数差）。
- oracle 条件误差（按 e_f 分箱）里，`mean(w0,w1)` 的 per-bin MSE 在几乎所有箱都 **低于** mask blend：
  例 e_f∈[1,2) px：base 0.00283 / meanWarp 0.00242；[2,4)：0.00655 / 0.00593。
- 固定 α blend `out=clip(α·w0+(1−α)·w1)`：α=.50 → 30.78870；.52→30.85549；.55→30.92266；
  **.58→30.94821**；.60→30.94149；.65→30.84175；.70→30.62996（最优点宽，非尖峰）。
- **leave-one-out**（在另 13 个 case 上选 α，预测被留出的 case）：held-out 均值 **30.94044（+0.70977）**
  → 不是挑出来的过拟合点。
- **逐 case**（control→α=.58）：13/14 提升，唯一退步 **rot_dial −0.222 dB（27.377→27.155，Canny +0.521）**；
  最大提升 xhair_white_shift +1.286（29.125→30.411）、zoom_gate +1.072、text_small +1.032、xhair_red +1.014、
  thin_wires +1.015、occl_pillar +0.877。fg_speeds 的 canny 也退 0.113（PSNR +0.123）。完整表 `final_checks.log`。
- **交叉复现**：CPU f32 128×256：30.20503→**30.91721**（α=.58；mean 30.75846）；旧 GPU f16 288×160：
  32.40761→**33.05617**；flip 两边都只到 30.488/32.434。→ 是 RIFE flowonly 模型 mask 的性质，不是 NPU f16 特例。
- **t 泛化**（160×288 dump + `gt_t.npz`，按现 odds 规则把常数先验换算到 t；即 `odds(α,t)`）：
  | t | baseline odds(mask) | odds(α=.58) | odds(α=.55) |
  |---|---:|---:|---:|
  | 1/3 | 32.35956 / 5.15904 | **33.39150** (+1.032) / 4.61494 | 33.32705 / 4.65932 |
  | 2/3 | 33.06578 / 4.79066 | **33.25067** (+0.185) / 4.74298 | 33.32797 / 4.69475 |
  | .5 | (32.40761) | 33.05617 | (30.92266 on NPU dump) |
  α=.62 在 1/3 最好（33.42520），α=.50 在 2/3 最好（33.35909）→ 常数 α 不随 t 调也 OK（odds 已自动给 t 依赖），
  α=.55 更均衡；本补丁按 t=.5 主基准取 **0.58**。（t 的数字来自 160×288 dump，绝对值和 128×256 不能互比。）
- 先验上再叠残差 mask：`m0=0.58+β(mask−.5)`：β=+.10 → 30.95194（+0.004，噪声）；β=−.15 → 30.926；
  β=+.4 → 30.908。叠 perdir/FB 最多 +0.011。→ 就取最简的常数。

**已落的实现**（`xmx-framegen-qpatch/shaders/interp.frag`，见 `QPATCH.diff` 3 个 hunk）：
1) 删掉 IFRNet/RIFE 共用处的 `vec4 mr = texture(uMaskRes, uv);`；
2) rife 分支 `float m = mr.x;` → `float m = 0.58;`（保留原 A2 odds 重加权）；
3) 在 `if (pc.rife != 0) { … return; }` 之后给 IFRNet 分支补回 `vec4 mr = texture(uMaskRes, uv);`。
→ rife 路径不再采样 mask 图（还少 1 次 texture()），**不新增任何采样**；IFRNet 路径完全不变。

## 5. 构建 / selftest / hash

- `powershell.exe -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-qpatch\build-mingw.ps1 -Clean`
  → 12 shader + 6 cpp 重编、链接成功（45.8s）；再跑一次增量 rc=0（0.5s）。日志 `qpatch_results/build.log`。
- 双 selftest（`py310\python\python.exe` `subprocess.run`，qpatch 副本 exe）：
  `--cadence-selftest` rc=0（`[selftest] PASS (fails=0)`），`--lowfps-selftest` rc=0
  （`[lowfps-fix selftest] PASS (fails=0)`），副本里的 `cadence_selftest.txt` / `lowfps_selftest.txt` 已刷新（22:44:35）。
  （注：`Start-Process -Wait` 调这种 GUI 子系统 exe 在本机会卡住且不留进程；用 Python subprocess.run 就 0.2s rc=0。）
- exe sha256：**qpatch 新 exe `B2B46CA157E09CF17AF04AF1C2AA9309D4181F3C8380DE208477C8D44B38886A`**
  （1,579,611 B）；main 基线 `A63E031058E01E8D23CD018BCFEFF307D1196E21E39D89A0C15CE6D1FA68E5E1`（未动）。
  `shaders/interp.frag` sha256 `55DED49A542C4596C33F6346CBD9460873F689330B1683B71A2652E54D2355DE`。
- **没做**：没有 live/GPU bench（时间盒内没排上；GPU 成本为 audit 口径的估算，见 §2/§3）。
  没有把新 exe 复制到 installed 或 main。没有重新生成 CPU 数值以外的 flow dump 来验证 shader 输出。

## 6. 给 Lead 的合并建议

- **可考虑 cherry-pick**：`shaders/interp.frag` 的 3 个 hunk（常数先验 mask，+0.718 dB / Canny −0.465，
  0 新增加速成本，selftest 已过）。**但请先 live A/B**（尤其看真实游戏里 mask 是否像合成集一样没用；
  若有退化，改回 `float m = mr.x;` 并把 `mr` 的采样挪回顶部即可，diff 可整段 revert）。
- **不要合**：F/B consistency gating、joint-bilateral flow 上采样（数字见 §2/§3，均无独立正收益）。
- 若 Lead 只想要“最保守的一行”：把 `float m = mr.x;` 换成 `float m = 0.5;` 是 +0.558 dB；
  0.58 是 +0.718 dB；两者同属“忽略 mask”，都要 live 验证。
