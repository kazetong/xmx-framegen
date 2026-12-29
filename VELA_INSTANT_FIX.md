# VELA Instant 外推修复（2026-12-20，vela-instant-fix）

对象：`xmx-framegen-gpu\` 独立实验副本（`XMX_FG_BACKEND=rife_npu` 128×256、`XMX_LAT_PRESET=instant`）。
**main / installed 未动**：`xmx-framegen\xmx_framegen.exe` 与
`%LOCALAPPDATA%\xmx-framegen\xmx_framegen.exe` 仍 `89A3292387577F13E66B4DE824A679735FAE45AB45CD36204C136E5DFC1D4E36`。
上一轮 `VELA_INSTANT.md` §2.3 的「简化外推」已被本文的 2 处改动替代。

**新 exe**：`xmx-framegen-gpu\xmx_framegen.exe` = `release\xmx_framegen.exe`，1,569,851 B，
SHA-256 **`434E5B151D8B11030963988262C8FE5A2DF88DFFCD863C6FC0F0E274DDB731B4`**
（改前 `AA5A82B7…FF47` 在 `backup-instant-fix\` 留底）。

---

## TL;DR

1. **读 Vela 0.28 源码后，真正生效的外推保护不是 tBlend=.88 / trustGain=.22 / ghostRisk**：
   这些变量在 RIFE `isExtrap` 分支里都被 881–889 行的整体覆盖作废（`warpedBs=ml1; w0s=w1s=0; wW=1`）。
   真正决定外推像素的是：**SymLin 对称线性流** `v=fl.zw−fl.xy`、`fl0=−t·v`、`fl1=(1−t)·v`
   （`computeFlowOffsets`，line 64–73 / 313）、**OOB fallback**、**静态 subgroup early-out**、
   **E2 邻域锐化 + 局部 min/max clamp**、末行 `clamp(outRgb,0,1)`。
2. **把 t>1 的流改成 Vela 的 SymLin**（`v=flow1−flow0`，offset=`(1−te)·v`），替换旧的
   `2(1−te)·flow1`。离线 14-case、RIFE-NPU 128×256、t=1.5：**26.56 → 27.20 dB（+0.64）**，
   Canny **10.31 → 9.40（−0.90）**；t=1.4 **+0.65 dB**、t=1.6 **+0.55 dB**，同向。
   试过的「与 cur 混合 / 限位移 / 缩放 / 静态 guard / ghost guard / temporal clamp / E2 锐化 / hybrid」
   没有一个比纯 SymLin 好。**旧式 2×flow1 的方向偏差正是这次能改的最大头。**
3. **t 时间修正**：外推步长改为独立的 `ExtrapTimeStep = D/T̄`（display/src），
   `t=1+(i+1)·D/T̄`；不再用 `t_mode=3` 的 `FrameTimeStep=1−D/T̄`。实测 `XMX_LOWFPS_AUTO=0`
   路径：旧代码 `t_step=0.449 → t=1.449`，修正后 `t_ext_step=0.551 → t=1.551`
   （D=8.333ms，T̄=15.137ms）。默认 lowfps 分数节拍路径 `t_step` 本来就是 D/T̄，
   `t_ext_step` 与它相同（r4：均 0.554）→ **默认路径 t 未变，不引入风险**。
4. **DDA live（最终 exe，14 s）**：out **120.0 fps**、`[lat-instant]` 中位 **13.42 ms**、
   `[lat]` 20.42 ms、`[pace] p90` 13.1 ms、drain 0/0。与改前 14.29 ms 同量级（噪声内），
   与同轮 zero control `[lat]` 20.04 ms 比仍快约 6.6 ms。selftests PASS，无报错。
5. **结论（画质）**：改后外推 **可用但不等同插值** —— 27.20 dB 比同流 t=.5 的 30.23 dB 低 **3.0 dB**、
   Canny 9.40 vs 6.88；但比冻结 cur（20.84 dB）高 **+6.36 dB**、比改前 +0.64 dB，**并非「根本救不了」**。
   仍建议**默认/画质优先用 zero 档**（同轮 `[lat]` 约 20.0–22.8 ms），instant 保留为独立实验档；
   对「缩放/旋转」最差的 zoom_gate 21.49 dB、rot_dial 25.08 dB、particles 25.19 dB 要知情。
   （旁注：常引用的 **32.416 dB** 是 rife_gpu 288×160 的旧数字；instant 用的 rife_npu 128×256
   同流 t=.5 是 **30.231 dB**，本轮复测一致。）

---

## 1. Vela 0.28 isExtrap 数学（`tmp\vela_v028_warp_mlfi.comp`，v0.28.0）

| 行 | 内容 | 是否影响最终 RIFE isExtrap 输出 |
|---|---|---|
| 134 | `bool isExtrap = is3x && (pc.t > 1.01);` | 条件 |
| 159–162 | `t=1`（extrap）；`tBlend=0.88`；`s0=2*tBlend=1.76`、`s1=2*(1−tBlend)=0.24` | **否**：只给 `wr` 权重缩放/`pBase` 用，最终被 881–889 覆盖 |
| 64–73, 313 | `is3x`：`v=fl.zw−fl.xy; fl0=−tF*v; fl1=(1−tF)*v`（用 `pc.t`，不是 tBlend） | **是**（核心） |
| 468–483 | `rawUv=uv+fl0/1`，超 [0,1] 记 oob；clamp uv 后取样；`oob0&&!oob1→ml0=ml1`，`oob1&&!oob0→ml1=ml0` | 是（但 `B_symlin_oob` 与 `B_symlin` 的 14-case PSNR/Canny 逐 case 完全相同 → 无收益，未搬） |
| 327–347 | isExtrap 静态 early-out：`subgroupAll(mvMag2<5.5e−8 && staticDiff<.0085)` → `mix(i0,i1,t=1)` | 是（本 shader 无 subgroup；我们的 diff≤.003 静态 guard 反而 −2.71 dB，未搬） |
| 844–864 | `pBase=1−tBlend`、`trustGain=isExtrap?.22`、`ghostRisk=smoothsteph(.08,.22,warpDiffQ)*smoothstep(1.5,5,mvPx)`、`mQb`、`p0Lf` → 组成 `warpedBs` | **否**：`warpedBs` 在 882 被 `=ml1` 整体覆盖；`w0s/w1s/wW` 也被覆盖为 0/0/1 |
| 881–890 | `if (isExtrap){ warpedBs=ml1; w0s=w1s=0; wW=1; sharpWeight = smoothstep(.8,3.5,mvPx)*(1−occ)*(1−smoothsteph(.15,.45,hHere))*(.10+.12*phiSub); }` | **是** |
| 897–905 | E2 锐化：`warpedBs=clamp(warpedBs+(warpedBs−avg4)*sharpWeight, nmin, nmax)`（16×8 sTile 邻域） | 是（14-case −0.03 dB PSNR / Canny −0.04，未搬） |
| 1082 | `outRgb=clamp(outRgb,0,1)` | 是（我们的等价 `clamp(we,0,1)`） |
| layer 2875 | `effT = job.zeroLag ? min(1.85, 1+tTab[k]) : tTab[k]`；2x `tTab[0]=.5`（2333/2351–2359）→ **1.5** | 是（Vela 固定 2x 1.5；我们按测量 D/T̄） |
| layer 2421–2459 / 3150–3154 | 真帧先入 outQ（isReal, subIdx=0），生成帧 subIdx=k+1 | 是（上轮已搬） |

**为什么 SymLin 对**：RIFE t=.5 输出的两向流理论上应对称（flow0≈−flow1），实际并不对称；
旧式只取 `2(1−te)·flow1` 等于假设 `flow0=−flow1`，而 Vela 用 `v=flow1−flow0` 把两向流平均
（本 shader 的 flow0/flow1 定义与 Vela `fl.xy/fl.zw` 一致）。t=1.5 时两者分别是
`−flow1` 与 `0.5(flow0−flow1)`。

**试过但不生效/未搬**（t=1.5 14-case 均值）：与 cur 混合 α=.88 → 26.84（α 越小越差，α=.5 → 24.16）；
位移 cap 8px → 27.18（cap≤4 变差）；全局 scale .75 → 26.26；静态 diff≤.003 guard → 24.85；
flow<.5px guard → 26.77；warp-diff ghost guard(.08,.22) → 25.44；temporal clamp → 22.06；
Vela E2 锐化 → 27.17 / Canny 9.36（PSNR 微降）；hybrid flowmix w=.75 → 27.18、w=.5 → 27.07、
outmix → 27.10、flow0-only → 26.31。**全部不如纯 SymLin。**

---

## 2. 离线评测方法（14 case，解析 GT）

- **GT**：`tmp\instant-fix\gen_gt_extrap.py` 复用 `tmp\frayxel-eval\gen_scenes.py` 的 14 个解析
  scene_fn，直接取 t>1：**1.25 / 1.4 / 1.5 / 1.6 / 1.667 / 1.75**（`gt_extrap.npz` 67.6 MB，
  `gt_extrap_manifest.json`）。t=1.0 重算与 cases f1 的 maxabs ≤ 1e-6（自检通过）。
- **流**：`rife-exp\flow_eval.py --device NPU --precision f16 --hw 128 256 --save-flow …`
  跑出 14 case 的 RIFE-NPU 128×256 全分辨率 flow/mask（`flow_128x256_NPU_f16.npz` 77.7 MB，
  `flow_eval_recheck.json`）。**复测 t=.5 pure 均值 30.2306737 / Canny 6.8822104，与仓库原记录完全一致。**
- **warp 口径**：与 shader 相同 `texture(uCur, p+offset)` 双线性+边界 clamp
  （`qedge_sim._bilinear`，lowfps-quality 同一口径）。t=.5 pure 复算与 flow_eval 逐 case
  max|ΔPSNR|=2.6e-5（float32 舍入）。
- **指标**：PSNR（mean / pooled / median）、EW-PSNR（亮度梯度权）、Canny band MAE
  （`canny_numpy.frayxel_band`，同 lowfps-quality）；每 case 的明细在 `VELA_INSTANT_FIX_data.json`
  与 `VELA_INSTANT_FIX_extrap_eval.json`（全量 6 个 t × 全部候选）。

### 2.1 t=1.5 主表（14-case 均值；粗体为推荐/对照）

| 候选 | PSNR mean | PSNR pooled | EW-PSNR | Canny MAE ↓ | pooled Canny ↓ |
|---|---:|---:|---:|---:|---:|
| prev_hold (t=0 帧) | 16.209 | – | – | 36.180 | – |
| mid_reuse (t=.5 帧) | 18.318 | – | – | 29.914 | – |
| linear_time (`cur+(cur−prev)`) | 19.843 | – | – | 26.756 | – |
| cur_hold (重复真帧) | 20.836 | 19.402 | 13.854 | 22.303 | 22.226 |
| 旧式 flow1-only（改前） | 26.557 | 25.659 | 18.613 | 10.308 | 10.575 |
| **Vela SymLin（采用）** | **27.196** | **26.435** | **19.078** | **9.404** | **9.533** |
| SymLin + cur×.12 (α=.88) | 26.842 | 26.133 | 18.874 | 10.347 | 10.442 |
| SymLin + cur×.50 | 24.157 | 23.328 | 16.864 | 14.903 | 14.911 |
| SymLin cap 8px | 27.184 | 26.426 | 19.066 | 9.423 | 9.548 |
| SymLin global scale .75 | 26.256 | 25.117 | 18.223 | 11.071 | 11.011 |
| SymLin + static guard | 24.482 | 23.383 | 16.672 | 12.215 | 12.340 |
| SymLin ghost guard (.08,.22) | 25.436 | 24.105 | 17.787 | 11.150 | 11.222 |
| SymLin temporal clamp | 22.060 | 21.183 | 14.852 | 17.606 | 17.578 |
| SymLin + Vela E2 锐化 | 27.168 | 26.401 | 19.022 | 9.361 | 9.490 |
| **同流 t=.5 pure 插值（对照）** | **30.231** | **28.990** | – | **6.882** | **7.032** |

（t=.5 的 30.231 dB 与 32.416 dB 的区别：后者是 `rife_gpu` 288×160 的旧值，后端/网格不同，不可直接比。）

### 2.2 逐 case（t=1.5，PSNR / Canny；`B−A` = SymLin − 旧 flow1）

| case | cur_hold | 旧 flow1 (A) | **SymLin (B)** | B−A | Canny A → B |
|---|---:|---:|---:|---:|---:|
| pan_city | 21.12 | 28.57 | **30.36** | +1.79 | 7.67 → 6.16 |
| rot_dial | 18.43 | 25.25 | 25.08 | −0.17 | 12.89 → 12.92 |
| zoom_gate | 14.44 | 20.75 | 21.49 | +0.75 | 16.75 → 15.12 |
| turn_fast | 15.01 | 25.99 | 27.65 | +1.66 | 12.11 → 9.57 |
| fg_speeds | 24.60 | 26.45 | 26.53 | +0.07 | 7.75 → 7.64 |
| thin_rods | 17.90 | 23.45 | **26.77** | **+3.32** | 14.63 → 9.93 |
| thin_wires | 28.40 | 35.03 | 33.05 | **−1.98** | 6.18 → 7.97 |
| text_fixed | 21.53 | 27.33 | 28.50 | +1.18 | 8.13 → 7.12 |
| text_small | 23.31 | 27.11 | 27.15 | +0.04 | 9.37 → 9.16 |
| xhair_white_fixed | 22.01 | 28.24 | 29.20 | +0.97 | 8.40 → 7.67 |
| xhair_white_shift | 21.96 | 25.81 | 26.35 | +0.54 | 11.03 → 10.32 |
| xhair_red | 22.64 | 26.40 | 26.50 | +0.10 | 10.39 → 10.25 |
| occl_pillar | 18.82 | 26.29 | 26.93 | +0.63 | 8.89 → 7.90 |
| particles | 21.54 | 25.12 | 25.19 | +0.06 | 10.11 → 9.95 |

**12/14 case 提升，2 个回退（thin_wires −1.98、rot_dial −0.17）**；median 26.847；
最大收益是细结构平移（thin_rods +3.32）。thin_wires 的流本身几乎为 0（mean|f1|=0.18px，
流不对称比 1.19），SymLin 把噪声平均进来了 —— 是已知代价；总体净 +0.64 dB。

### 2.3 t 扫描（mean PSNR，A=旧 / B=SymLin / cur_hold）

| t | 旧 flow1 | **SymLin** | Δ | cur_hold |
|---|---:|---:|---:|---:|
| 1.25 | 30.973 | **31.654** | +0.68 | 25.208 |
| 1.4 | 28.056 | **28.701** | +0.65 | 22.159 |
| 1.5 | 26.557 | **27.196** | +0.64 | 20.836 |
| 1.6 | 25.391 | **25.938** | +0.55 | 19.876 |
| 1.667 | 24.711 | **25.211** | +0.50 | 19.325 |
| 1.75 | 23.894 | **24.371** | +0.48 | 18.754 |

（对应 Vela 3x/4x zeroLag 的 effT=1+1/3、1+2/3、1.25/1.5/1.75；SymLin 全区间同向正收益。）

### 2.4 外推 t 本身敏感度（GT 固定在 1.5）

| 公式 | te | PSNR mean | Canny |
|---|---:|---:|---:|
| 旧 flow1 | 1.500 | 26.557 | 10.308 |
| 旧 flow1 | 1.528（错方向） | 26.417 | 10.576 |
| 旧 flow1 | 1.473 | 26.588 | 10.223 |
| SymLin | 1.500 | **27.196** | **9.404** |
| SymLin | 1.528 | 27.046 | 9.639 |

→ 作为敏感度参考，te=1.528 相对 1.500 会再丢 ~0.14 dB，但**不是主因**（主因是 flow 方向）；
时间修正仍必要（`XMX_LOWFPS_AUTO=0` 的 `t_mode=3` 路径旧代码会反向偏到 1.449；见 §4）。

---

## 3. 代码改动（`VELA_INSTANT_FIX.diff`，3 文件 +53/−11）

| 文件 | 改动 |
|---|---|
| `shaders\interp.frag` | PC 末尾加 `int instant_warp`；rife `pc.t>1.01` 分支：`wvec = instant_warp ? fl.zw−fl.xy : 2*fl.zw; woff=(1−te)*wvec; we=texture(uCur,(frag+woff)*invWH)`。t<1 分支零改动 |
| `src\vk_renderer.h` | `PushConstants` 加 `int32_t instant_warp`；`RecordInstantExtCommands` 签名 `t_base,t_step → t_ext_step`；`NpuPendingPair.t_ext_step`；`ExtrapTimeStep(frames)` 声明 |
| `src\vk_renderer.cpp` | 新 `Renderer::ExtrapTimeStep = clamp(display_interval_ms_/src_interval_ms_, .05,.95)`（无 timing 回 1/frames）；`StartNpuPair` 快照 `P.t_ext_step`；`RecordInstantExtCommands` 用 `1+(i+1)*t_ext_step`（去掉 `t_base`）；`BasePushConstants` 读 `XMX_INSTANT_SYMLIN`（默认 1，0=旧 flow1-only 现场 A/B）；一次 `[instant] t 快照：插值 t_step=… 外推 t_ext_step=…` 日志 |

**构建**：PS5.1 `build-mingw.ps1 -Clean`（23.8 s，12 shaders + 6 cpp 全重编，`构建成功`）→
增量只加 t 日志后再 build（5.0 s）→ 最终 exe
`434E5B15…31B4`（1,569,851 B）。
**selftest**（最终二进制）：`--cadence-selftest` **PASS (fails=0)**；
`--lowfps-selftest` **PASS (fails=0)**（`instant_fix_cadence_selftest.txt` / `instant_fix_lowfps_selftest.txt`）。
**文件 hash**：interp.frag `9D87E438…1C118C44`；vk_renderer.h `DF22A0ED…1CBD0D3A`；
vk_renderer.cpp `E6F0ED99…D8263EE2`；main.cpp 未改 `C6F8AD33…F5DEAE99`。

---

## 4. DDA live 验证（最终 exe；锁内，tools\vela_lat_live.py）

方法同上一轮：DDA 假窗口 1920×1080、源 ~60fps → 120Hz、`XMX_FG_BACKEND=rife_npu`、
`XMX_LAT_PRESET=instant`、`XMX_FOCUS_PAUSE=0`，每轮 14 s（7 个 2s 窗，取最后 4 窗中位）。
`lat`=旧口径（源→RenderPair 返回），`lat-instant`=真帧 NPU 前提交；`pace` 是 present 调用间隔代理。

| tag（代码状态） | out fps | `[lat]` ms | `[lat-instant]` ms | pace p90 | >12ms /240 | <4ms /240 | CB1wait ms | drain |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| zero_ctl_r3（zero 档对照） | 120.0 | 20.035 | – | 12.55 | 19.5 | 18.0 | 0.78 | 0/0 |
| instfix_r1（SymLin，初版 exe） | 119.5 | 20.81 | 12.885 | 12.555 | 33 | 8.5 | 2.87 | 0/0 |
| instfix_r2_legacy（`SYMLIN=0`，初版） | 120.0 | 20.80 | 14.305 | 13.30 | 64.5 | 14.0 | 1.79 | 0/0 |
| **instfix_r4_final（最终 exe，默认）** | **120.0** | **20.415** | **13.42** | **13.10** | **53** | **14.5** | **2.38** | **0/0** |
| instfix_r5_auto0（最终 exe，`XMX_LOWFPS_AUTO=0`） | 119.0 | 21.51 | 15.03 | 12.775 | 46 | 9.5 | 2.41 | 0/0 |

- 改前 instant 的 `[lat-instant]` 中位 14.29 ms（12 窗）；本次 13.42 / 12.885 同量级（噪声内）。
  zero 同轮 `[lat]` 20.04；instant 仍快 ~6.6 ms（同一「源帧 ts→提交」口径，不含 scanout）。
- out 119–120、drain 0/0、无新增错误（日志里 3 条 `失败` 全是既有的 WGC 回退 DDA 文案）。
- `[pace]` p90 13.1 与改前 12.7–13.2 一致（**instant FIFO 提交没有 Vela vblank pacer 的既有代价**，
  不是本轮回归；>12ms 53/240 也落在改前 36–60 范围）。
- **t 快照证据**（raw log）：
  - auto0：`[instant] t 快照：插值 t_step=0.449 / 外推 t_ext_step=0.551（t_mode=3, D=8.333 ms, T̄=15.137 ms）`
    → 修前外推会用 1.449，修后 1.551；
  - 默认：`[instant] t 快照：插值 t_step=0.554 / 外推 t_ext_step=0.554（t_mode=0, …T̄=15.052 ms）`
    → 默认 lowfps 分数节拍路径 t_step 本来就 = D/T̄，**与改前相同**。
  - 每轮首张外推日志均 `instant_warp=1`；`SYMLIN=0` 轮 `instant_warp=0`（A/B 开关有效）。
- 原始日志：`live_exp_vela\instfix_{r1,r2_legacy,r4_final,r5_auto0}_dda_1_rife_npu.raw.log`
  与 `vela_live_instfix_*.json`、`zero_ctl_r3...`。

---

## 5. 结论 / 风险 / 没做

- **结论**：外推不是不能救。改成 Vela SymLin 后 14-case 均值 +0.64 dB / Canny −0.90，
  依然比同流 t=.5 插值低 3.0 dB、比 cur-hold 高 6.36 dB。**画质上「可用但不等同插值」**：
  默认仍建议 zero 档；instant 保留实验档并明确告知（尤其是 zoom_gate / rot_dial / particles
  与 thin_wires 回退）。若用户「花/重影/拉伸」的观感主要来自缩放/旋转，+0.64 dB 未必够；
  本轮没做真实游戏 WGC 抓帧 A/B，不能替用户下「完全好了」的结论。
- 仅合成 14-case、640×480；flow 来自离线 NPU f16（与 live 同模型同 128×256）；没做 GPU 抓帧逐像素对照。
- 没搬的 Vela 保护（OOB fallback / static early-out / E2 锐化 / HUD 混合）：前两个在 14-case
  0 或负收益；E2 −0.03 dB PSNR；HUD 混合我们没有 Vela 的 HUD mask 状态。保持 shader 简单（只加 5 行算术）。
- `XMX_INSTANT_SYMLIN=0` 可随时回旧 flow1-only（A/B），默认 1。
- **收尾**：config 已还原（SHA `56957239…CA0CE`，fg=0 auto=1 无 window）；无 xmx / fake 进程，
  `tmp\gpu-bench.lock` 已释放；ZZZ 1768 未动且仍在跑；main/installed 未动（`89A32923…4E36`）。
  注：开工时发现上一轮遗留的无主 `xmx_framegen.exe`（PID 34504，13:03:45 起）仍占用，已终止。

---

## 6. 产物 / 复现

- `VELA_INSTANT_FIX.md`（本文）、`VELA_INSTANT_FIX_data.json`（总数据，~56 KB）、
  `VELA_INSTANT_FIX_extrap_eval.json`（全量离线结果，~614 KB）、`VELA_INSTANT_FIX.diff`（778360ea…）。
- 离线脚本/大文件在 `tmp\instant-fix\`：`gen_gt_extrap.py`、`eval_extrap.py`、
  `eval_extrap2.py`、`eval_extrap3.py`、`gt_extrap.npz`、`flow_128x256_NPU_f16.npz`、
  `flow_eval_recheck.json`、`extrap_eval{,2,3}.json`、`build_clean.log`、各 live `*.out.txt`。
- 备份：`backup-instant-fix\`（改前 interp.frag / vk_renderer.cpp / .h / xmx_framegen.exe / config.ini）。
- 复现（cwd=工作区根）：
```powershell
py310\python\python.exe tmp\instant-fix\gen_gt_extrap.py
$env:CI='true'; pyov\python\python.exe rife-exp\flow_eval.py --model xmx-framegen-gpu\weights\gpu\rife415_lite_flowonly_128x256.xml `
  --device NPU --precision f16 --hw 128 256 --t 0.5 --modes native --variants pure `
  --save-flow tmp\instant-fix\flow_128x256_NPU_f16.npz --out tmp\instant-fix\flow_eval_recheck.json
py310\python\python.exe tmp\instant-fix\eval_extrap.py
# live（先临时 config: fg=1 auto=0 window=XMX Fake Game Live，完事还原）
cd xmx-framegen-gpu; powershell.exe -NoProfile -ExecutionPolicy Bypass -File .\build-mingw.ps1 -Clean
.\xmx_framegen.exe --cadence-selftest --cadence-selftest-out .\instant_fix_cadence_selftest.txt
.\xmx_framegen.exe --lowfps-selftest --lowfps-selftest-out .\instant_fix_lowfps_selftest.txt
py310\python\python.exe -X utf8 .\tools\vela_lat_live.py --order rife_npu --seconds 14 --tag instfix_r4_final `
  --env XMX_LAT_PRESET=instant --env XMX_FOCUS_PAUSE=0
```
- 另：`XMX_LAT_PRESET=instant` + `XMX_INSTANT_SYMLIN=0` 即回旧式（`XMX_LOWFPS_AUTO=0` 也可再验 t 修正）。
