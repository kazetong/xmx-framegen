# 画质 A 档实现（-optq）：A1 抗振铃 clamp + A2 mask 按 t 重加权 + A3 静态早退（+A5 可选）

> **历史快照（原文 v8，2026-12-16）** — 结论仅代表当时版本；**当前 = v9，见 `README.md` §一**。
> 本文旧默认/旧 exe 已过时：v8 报告（画质 A1–A3，A1/A2/A3 默认开）；原在 `xmx-framegen-optq/`，已补进 main（`OPT_QUALITY.md`）。保留作证据，勿按本文配当前版本。

- 作者：quality-impl（task-30），2026-12-16
- 输入：`tmp/opt-ideas/quality.md`（A 档；探针 `tmp/opt-ideas/t057_shift_probe.py`）
- 基线：xmx-framegen **v7**（main，exe sha256 `09DD7B2B…`，**main 未改**，见 §7 校验）
- 副本：`xmx-framegen-optq/`（`robocopy xmx-framegen xmx-framegen-optq /E`，从 main v7 复制；未碰 `xmx-framegen-opt/`）
- 结果 exe：`xmx-framegen-optq/xmx_framegen.exe`，**sha256 `4D2B3F0C498C4F86E732581D0C0A0C6AD65B661FB44B66364667B17C5658ADC8`**，1,387,819 B，mtime 2026-12-16 23:40:42

## 0. 结论（先看数字）

| 指标（离线 GT 探针，1920×1080 平移 96,48px 真值） | 基线 v7 | **-optq 默认** | Δ |
|---|---|---|---|
| t=0.500 PSNR center_m64 | 29.24 dB | **29.61 dB** | **+0.37** |
| t=0.585 PSNR center_m64（当前 2x 实际 t） | 29.22 dB | **29.75 dB** | **+0.53** |
| t=0.570 PSNR | 29.32 | 29.80 | +0.48 |
| t=0.600 PSNR | 29.26 | 29.88 | +0.62 |
| t=0.280（120Hz 3x/4x 第 1 个合成帧） | 28.68 | 31.14 | **+2.46** |
| t=0.750（4x 3/4 帧） | 28.93 | 31.48 | **+2.55** |
| static 场景（prev==cur）PSNR vs cur | 49.64 dB（=cur+res） | **inf（逐位=cur，max\|Δ\|=0）** | 去掉 res 微闪/发虚 |
| HUD 场景（400×120 静止面板 + 运动背景）面板 PSNR | 14.17 dB | **inf（=cur=GT，MAE 0）** | 面板中心区整体 26.23→29.23 dB (+3.0) |

- 目标「基线 29.24/29.22 → ≥29.6」：**t=.5 29.61、t=.585 29.75，均达标**（默认 = A1+A2+A3）。
- A1 单独：+0.37/+0.37 dB（t=.5/.585）；A2 单独：0/+0.15 dB（t=.5 恒等）；A1+A2：29.61/29.76。
- A3 对平移 GT 几乎零成本（−0.004 dB，见 §3.4）；**主要收益在静止区/HUD**（静止场景逐位=cur；HUD 面板 14.2→inf）。
- A5 默认关（探针上 t≤.6 略负、t 极端才正；需真游戏 AB，见 §3.5）；用 `XMX_IFNET_MASK_SHARP=k` 可开。
- `verify_interp_mean` 恒等测试：**55 PASS / 0 FAIL，硬性判定 PASS**（4.8s）；恒等数字与 main 基线一致（§4）。
- `build-mingw.ps1` 成功；`[quality]` 日志行、A10 四个环境变量端到端验证通过；DDA smoke 正常（§5/§6）。

---

## 1. t 的实际来源与范围（A2 的前提，代码复核）

- `src/main.cpp:1196-1221`：倍率 `frames=clamp(lround(display_hz/source_fps),1,4)`（DDA 无源帧率时固定 2x）；`set_timing(src_ms, 1000/display_hz)`，DDA 下 `src_ms = capture.source_frame_ms()`（当前 ≈29.3 ms）否则 `ema_dt*1000`（≈28.5 ms）。
- `src/vk_renderer.cpp:2026-2031`：`FrameTimeStep(frames) = display_interval_ms/src_interval_ms`（否则 1/frames）；`synth_t_base_ = cfg.synth_t = 0`（`--synth-t` 只加相位基值，默认 0）。
- `src/vk_renderer.cpp:1953-1957`：`p.t = clamp(t_base + (i+1)*t_step, 0.05, 0.95)`；async 路径在 `StartNpuPair` 快照 `t_step/t_base/pc`（`P.pc = pc`，`:2124`）并在 Finish 用它录 present。
- shader：`tt = clamp(pc.t, 0.05, 0.95)`，`fk=(clamp(2tt,0,4), clamp(2(1−tt),0,4))` 未改。

⇒ **2x（60Hz、源 29.3ms）t≈0.569；ema 兜底 28.5ms 时 t≈0.585**（不是 0.5）。
120Hz：`t_step≈8.333/29.3=0.284` → 3x 的 t=[0.284,0.569]，4x 的 t=[0.284,0.569,0.854]；3x 40fps@120 → 1/3,2/3；4x 30fps@120 → .25,.5,.75；4x 17.5fps(RE9) → .146,.292,.437。
所以 A2 在**当前 2x 只 +0.09–0.15 dB**，但 120Hz 的 3x/4x 第一帧 t≈0.28 → 探针 **+1.97 dB**（t=.32 +1.34）；t=.75 +1.94。这符合 quality.md 的预期：保留动态 t 时收益变大。

## 2. 改了什么（3 个源码文件 + 工具）

`OPT_QUALITY.diff` 是 main→-optq 的 unified diff（另含 verify_interp_mean 副本的 diff）。

### 2.1 `shaders/interp.frag`（只改 `pc.pad == 2` 的 IFRNet 分支；块匹配分支逐字未动）

push constant 追加 2 个字段（`shaders/interp.frag:34-35`，与 `src/vk_renderer.h:29-30` 对应，结构 36→44 B，仍 `static_assert(≤128)`）：

```glsl
int qflags;       // bit0=A1, bit1=A2, bit2=A3, bit3=A5
float mask_sharp; // A5 的 k（0=关）
```

- **A3 静态/零流早退**（`interp.frag:65-76`，在 warp 之前 → 静态像素省 2 次 texture）：
  ```glsl
  if ((pc.qflags & 4) != 0) {
    vec3 prevHere = texelFetch(uPrev, clamp(p, ivec2(0), maxp), 0).rgb;
    float diff = length(cur - prevHere);
    float flowPx = max(length(fl.xy * fk.x), length(fl.zw * fk.y));
    if (diff <= 0.003 || flowPx < 0.5) { outColor = vec4(cur, 1.0); return; }
  }
  ```
  - `diff<=0.003`（≈0.76/255 每通道，逐像素「几乎相同」）覆盖 HUD/文字/完全静止；`flowPx<0.5`（两向流都 <0.5 全分辨率像素）覆盖带 TAA 抖动/噪声、diff 略大的静止区。
  - **默认阈值 0.003 是量出来的**（不是拍脑袋）：用块匹配分支的 0.010 会在平移 GT 的平滑区误触发 0.52% 像素 → 29.64 dB（−0.12）；0.003 只 0.018% → 29.75（−0.004），见 §3.4。
  - 注意：**不能改成「diff 小 且 flow 小」**——HUD 场景 bbox 内 flow_px p50=5.2、max=57（模型 flow 跟背景、17px 双线性泄进来），flow 判据 0% 命中；HUD 只能靠 diff=0 触发。实测 `and`/`flow-only` 在 HUD 上收益为 0（§3.3）。
- **A2 mask odds 按 t 重加权**（`interp.frag:87-96`，默认开）：
  ```glsl
  float m = mr.x;
  if ((pc.qflags & 2) != 0 || (pc.qflags & 8) != 0) {
    float mc = clamp(m, 1e-6, 1.0 - 1e-6);
    float lg = log(mc / (1.0 - mc));
    if ((pc.qflags & 2) != 0) lg += log((1.0 - tt) / tt);   // odds 校正；t=.5 恒等
    if ((pc.qflags & 8) != 0) lg *= pc.mask_sharp;           // A5
    m = 1.0 / (1.0 + exp(-lg));
  }
  ```
- **A1 局部抗振铃 clamp**（`interp.frag:100-105`，默认开，δ=0）：
  ```glsl
  vec3 base = m * w0 + (1.0 - m) * w1;
  vec3 imgt = base + mr.yzw;
  if ((pc.qflags & 1) != 0) { vec3 lo=min(w0,w1), hi=max(w0,w1); imgt = clamp(imgt, lo, hi); }
  ```
  然后照旧 `clamp(imgt,0,1)`。
- **A5 mask 对比拉伸**（可选，默认关）：`logit *= k`（复用上面的 A2 分支，`qflags&8` + `mask_sharp`）。
- **qflags=0 & mask_sharp=0 时与 v7 逐式等价**：`m=mr.x`，`imgt = mr.x*w0+(1−mr.x)*w1+mr.yzw`，不 clamp → 旧公式（verify 脚本有断言）。

### 2.2 `src/vk_renderer.h`
`PushConstants` 追加 `int32_t qflags; float mask_sharp;`（`:29-30`）。所有 compute shader 的 push constant 结构未动（偏移 0..32 不变）。

### 2.3 `src/vk_renderer.cpp`（A10 开关 + 传参）
- `:179-220`：`QualityOpts` + `quality_env_on()` + `quality_opts()`（**进程内 static 只读一次环境变量**，零热路径开销）；首次调用打一行日志：
  `[quality] A1 ringclamp=1 A2 mask_reweight=1 A3 static_exit=1 A5 mask_sharp=0.00（默认）`
- `BasePushConstants()`（`:2087-2089`）填 `pc.qflags / pc.mask_sharp`；`RenderPairNpuAsync` 的 `P.pc = pc` 快照会带上（async/sync 两条路径都自动生效）。

| 环境变量 | 默认 | 作用 |
|---|---|---|
| `XMX_IFNET_RINGCLAMP=0|off` | **开** | 关 A1 |
| `XMX_IFNET_MASK_REWEIGHT=0|off` | **开** | 关 A2 |
| `XMX_IFNET_STATIC=0|off` | **开** | 关 A3 |
| `XMX_IFNET_MASK_SHARP=<k>` | **0（关）** | A5：`logit *= k`（k>0 才开；建议 1.5–2.0） |

（`0`/`off`/`false` 算关，其余算开；`MASK_SHARP` 取 float。）

### 2.4 工具（都在 -optq/tools/，不改 main）
- `tools/opt_quality_probe.py`（新）：与 t057 同一 NPU IR + 同一 1080p 仿真器，逐行复刻**新** `pad==2` 逻辑（qflags/mask_sharp）；本报告所有 PSNR 数字的来源。
  场景：shift1080（t=.28..75 × 11 变体）、static、HUD（静止面板叠在平移背景上）；输出 `OPT_QUALITY_probe.json`。
- `tools/a3_analysis.py`（新）：A3 阈值/判据敏感性、误触发画像、static/HUD 的 flow_px 分布；输出 `OPT_QUALITY_a3_analysis.json`。
- `tools/verify_interp_mean.py`（**原 tools 版的 -optq 副本**）：默认 PROJ=本副本（新增 `--proj`；原版硬编码 main）；`WS` 修回 workspace 根；`[6.1]` 断言适配 A 档（A1/A2/A3/A5 门控、qflags=0 等价旧公式、**块匹配分支与 main 逐字相同**）；`[6.2]` 加 qflags/mask_sharp/A10 接线断言；默认报告写到 `OPT_QUALITY_interp_mean_check.txt`。另复制 `tools/verify_ifnet.py`（`load_vf()` 需要）。
- `OPT_QUALITY_artifacts/`：所有 JSON/log/报告原始文件。

## 3. 离线探针结果（NPU IR 实测 out4 + shader 仿真；`pyov\python\python.exe`）

> 口径与 t057 相同：`IFRNet/figures/img0.png` → 2016×1128 canvas；F0/F1 为 (0,0)/(96,48) 裁剪；GT(t) 是 canvas 在 (x+96t,y+48t) 的 bilinear；PSNR 取 center_m64（与 REPORT 口径一致）。基线数字与 t057 完全对上：t=.5 **29.238**、t=.585 **29.221**。

### 3.1 shift1080 主表（PSNR center_m64 dB；默认=A1+A2+A3）

| t | baseline | A1 | A2 | A1+A2 | **默认 A1+A2+A3** | +A5 k=1.3 | +A5 k=1.5 | +A5 k=2.0 | A1+A2+A5(1.5) |
|---|---|---|---|---|---|---|---|---|---|
| 0.280 | 28.68 | 28.99 | 30.65 | 31.15 | **31.14** | 31.39 | 31.45 | 31.42 | 31.46 |
| 0.320 | 28.90 | 29.21 | 30.25 | 30.67 | **30.67** | 30.84 | 30.88 | 30.83 | 30.89 |
| 0.500 | 29.24 | 29.61 | 29.24 | 29.61 | **29.61** | 29.60 | 29.59 | 29.57 | 29.60 |
| 0.540 | 29.27 | 29.65 | 29.28 | 29.66 | **29.66** | 29.64 | 29.62 | 29.57 | 29.63 |
| 0.570 | 29.32 | 29.71 | 29.41 | 29.80 | **29.80** | 29.78 | 29.76 | 29.68 | 29.76 |
| 0.585 | 29.22 | 29.60 | 29.37 | 29.76 | **29.75** | 29.74 | 29.72 | 29.62 | 29.72 |
| 0.600 | 29.26 | 29.64 | 29.48 | 29.88 | **29.88** | 29.87 | 29.84 | 29.73 | 29.85 |
| 0.650 | 29.19 | 29.57 | 29.78 | 30.22 | **30.22** | 30.24 | 30.22 | 30.08 | 30.22 |
| 0.750 | 28.93 | 29.32 | 30.87 | 31.49 | **31.48** | 31.65 | 31.68 | 31.60 | 31.69 |

分解（Δ vs baseline）：A1 全程 +0.31~+0.39；A2 = 0@.5、+0.01@.54、+0.09@.57、+0.15@.585、+0.22@.60、+0.60@.65、+1.94@.75、+1.97@.28；A3 在平移 GT 上 −0.004~−0.006（§3.4）。
**默认值验收：t=.5 29.608（+0.370）、t=.585 29.752（+0.530）**，≥29.6 两档都满足。

### 3.2 static（prev==cur 同一帧）— A3 逐位输出 cur

| 变体 | PSNR vs cur | max\|Δ\| | MAE |
|---|---|---|---|
| baseline | 49.64 dB | 0.1165 | 0.00178 |
| A1+A2 | 50.34 dB | 0.1187 | 0.00155 |
| **默认（A3）** | **inf** | **0.0** | **0.0** |

该帧 out4：res absmean 0.00116 / absmax 0.0238；mask 0.414–0.545；flow 约 ±0.1 网格 px（噪声）。
→ v7 静止区是 `cur + res`（+warp 噪声）→ 低频微闪/发虚；默认 A3 后**逐位等于 cur**（static_frac=1.0）。
static 的 flow_px 分布：p50 0.385 / p90 0.789 / max 2.55；**flow<0.5 只覆盖 69% 像素**，所以 diff=0 判据必须保留（OR）。

### 3.3 HUD（400×120 静止面板 + 运动背景）— A3 的观感 win

bbox = y[60,180) × x[80,480)（48,000 px = 全帧 2.31%），面板在 F0/F1 中完全相同（diff=0）。

| 变体（t=.585） | 面板 PSNR | 面板 MAE | center_m64 PSNR |
|---|---|---|---|
| baseline | 14.17 dB | 0.0973 | 26.23 |
| A1+A2 | 14.16 dB | 0.0907 | 26.44 |
| **默认（A3 OR：diff≤.003 或 flow<.5）** | **inf** | **0.0** | **29.23** |
| A1+A2+A3 **and**（diff 且 flow） | 14.16 dB | 0.0907 | — |
| A1+A2+A3 **flow-only** | 14.16 dB | 0.0907 | — |
| A1+A2+A3 diff-only d=.003 | inf | 0.0 | — |

- 面板内 **flow_px p50 5.17 / p90 36.5 / max 57.1；<0.5 的比例 0%**（模型 flow 跟的是背景运动）→ 只有 diff 判据能救 HUD；flow 若当主判据则 HUD 收益=0。
- baseline 的 HUD 之所以 14 dB：flow 把背景内容 warp 到 HUD 上，mask/res 再混 → 面板被拖花；A3 直接 cur → 面板=GT。
- t=.5 同样：baseline 14.06 → 默认 inf；center 26.17→29.12。
- 注：这是**合成的最坏情况**（面板完全静止、背景大位移），真实游戏 HUD 的 flow 不会都这么大；但机制一致：v7 的 ifnet 分支对静止 UI 没有任何保险。

### 3.4 A3 阈值/判据敏感性（t=.585，A1+A2 固定开）

| a3_diff d | 判据 | PSNR | static_frac |
|---|---|---|---|
| A1+A2（A3 关） | — | **29.756** | 0 |
| 0.001–0.003 | diff-only 或 OR | 29.752 | 0.018% |
| 0.004–0.005 | OR | 29.739 | 0.06% |
| 0.0075 | OR | 29.707 | 0.21% |
| 0.010（块匹配分支阈值） | OR | 29.641 | 0.52% |
| 任意 d | and（diff 且 flow<0.5） | 29.756 | 0 |

- 初版用 0.010：t=.585 29.64、**t=.5 29.49（<29.6，不达标）** → 收紧到 0.003。
- d=0.003 的 367 个误触发像素（0.018%）画像：`diff` **恰好=0**（图里恰好有 prev/cur 同值的重复暗部/周期纹理）、`flow_px≈55–77`（真在动）；它们占整体 MSE 0.006%→0.091% → −0.004 dB。属可接受噪声；再收紧（≤0.003 都一样）只能放弃 diff 判据、会丢 HUD → 保留 0.003。
- 结论：**`diff <= 0.003 || flowPx < 0.5`**（默认）；`diff<=0.010` 仅适合当 flow 判据的辅助。

### 3.5 A5（mask 对比拉伸，可选，默认关）

默认 A1+A2+A3 上叠加 `logit *= k`：k=1.3 在 t=.28/+0.24、.5/−0.01、.585/−0.01、.65/+0.02、.75/+0.17；k=1.5：+.31/−.02/−.04/0/+.20；k=2.0：+.27/−.03/−.13/−.14/+.12。
→ 近 t=.5 略负、极端 t 才正，**无可信统一收益**（且报告要求真游戏 AB）→ 默认关，`XMX_IFNET_MASK_SHARP=1.5` 可开做 A/B。

## 4. `verify_interp_mean.py` 恒等测试（-optq 副本）

```
py310\python\python.exe -X utf8 xmx-framegen-optq\tools\verify_interp_mean.py
→ OPT_QUALITY_interp_mean_check.txt（4.8s，硬性判定 PASS；55 PASS / 0 FAIL）
```
- 恒等/语义数字与 main 基线一致：11 例 f32 `去 mean 新公式 vs 参考` PSNR **147.93–164.47 dB**、max\|Δ\| 1.79e-7（基线 147.89–164.44，f32 舍入级）；offset=0 采样均值 152.38 dB；zero-flow 与参考 warp 逐位一致；GPU f16 语义、embt 惰性、fk=(2t,2(1−t))、3x/4x t 均匀等全部 PASS。
- `[6]` wiring（6.1–6.4）：37 PASS / 0 FAIL —— 包括「qflags=0 等价旧公式」「A1/A2/A3/A5 各自门控」「A3 早退在 warp 前」「**块匹配分支（pad==2 之后）与 main xmx-framegen 逐字相同**」「qflags/mask_sharp/A10 接线」。
- `[6.4]`：mtime 链、`shaders_gen.h` 的 `interp_frag[]` == `build/interp.frag.spv`（6772 B）、SPIR-V 字节序列在 exe 内 → PASS；exe sha256 `4D2B3F0C…`。

## 5. 构建与冒烟

- 构建：`powershell.exe -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-optq\build-mingw.ps1` → 成功（PS 5.1；用 pwsh7 直跑会因 g++ stderr 的 openvino `#pragma message` + `$ErrorActionPreference=Stop` 误报，这是原脚本既有行为）。
- 产物：`xmx_framegen.exe` **1,387,819 B / sha256 `4D2B3F0C…ADC8`**；`interp.frag.spv` 6772 B；`shaders_gen.h` 内嵌一致。
- DDA smoke（`tools/gpu_live.py --project xmx-framegen-optq --no-build --seconds 12 --allow-busy --no-record`，走 gpu-bench.lock）：
  - `[main] 运行中… IFRNet=on(NPU) 刷新率=120Hz`；`[quality] A1 ringclamp=1 A2 mask_reweight=1 A3 static_exit=1 A5 mask_sharp=0.00（默认）`；
  - 渲染 19.8 fps → 输出 2x 40.0 fps（6 样本）；`[ifnet-npu] 推理 avg 3.26 ms (max 4.05)`、CB1 wait 0.00；`[perf] 光流 0.05 | XMX 0.13 | 合成 4.47 | 合计 4.67 ms`；
  - **caveat**：re9 还开着、GPU 91% 占用（DDA + 120Hz 覆盖层会压源帧），19.8 fps 不能当性能数字；这里只证明 **shader 能编译/加载/跑、无 validation 错误、quality 开关生效**。
- A10 env 端到端：`XMX_IFNET_RINGCLAMP=0 XMX_IFNET_MASK_REWEIGHT=0 XMX_IFNET_STATIC=0 XMX_IFNET_MASK_SHARP=1.5` → 日志 `[quality] A1 ringclamp=0 A2 mask_reweight=0 A3 static_exit=0 A5 mask_sharp=1.50`，8s 运行正常（19.9→40.0 fps，infer 3.27 ms）。
- 两次 smoke 后 `config.ini` 已恢复原样（gpu_live finally）。

**测量卫生（供 lead 审计）**：我误在 ab-runner 持锁的 23:34–23:39 期间跑过 2 次离线 NPU 探针（23:34:11 起 ~40s、~23:36:00–23:36:53）和 1 次 a3_analysis（23:38:48–23:39:20）；ab-runner 已剔除被污染 case 并于 23:47 复测完成。**本报告数字全部来自 23:49:52–23:52:30 持 `tmp/gpu-bench.lock`（无 exe 运行）的最终重跑**（`tools/opt_quality_probe.py` 108.8s + `a3_analysis.py` 45.1s），不受污染；smoke 为 23:52:39–23:52:57 与 23:53:07–23:53:20（gpu_live 持锁）。
另：期间 p0-impl 用 xmx-framegen-opt 跑过 DDA/WGC smoke（也用 NPU，23:33:50–23:34:00、23:39:27–23:39:38 等），已告知 ab-runner。

## 6. 风险 / 局限 / 后续

1. **只有离线合成 GT**（shift1080 单一位移 + static + 合成 HUD），没有真游戏 ABX/盲测。PSNR 在平移 GT 上是像素对齐的客观量，但"观感"（HUD 清晰度、边缘鬼影、暗部闪烁）仍需真游戏看；建议 Lead 合并后做一轮 60s 回放 AB。
2. **A3 阈值**：`diff<=0.003` 只抓"几乎逐位相同"的静态；带 TAA jitter 的真实静止区 diff 可能 >0.003，此时靠 `flow<0.5`（static 探针里只覆盖 69% 像素，但 HUD 的 flow 大、靠 diff）。若真游戏静止区仍闪，可调大 0.003 或给 `XMX_IFNET_STATIC` 加阈值 env（目前固定阈值；改一行）。
3. **A1 δ=0** 是硬 clamp：高光/发光体 res 若本来是该加的细节，会被压掉；quality.md 建议 δ≈0.01–0.02 留余量。探针 δ=0 收益 +0.37；加 δ 可能略降收益但保高光，待真游戏 AB。
4. **A2** 只做 odds 平移（mask logit + ln((1−t)/t)），未改 res / 未做全 t 条件化；t 接近 .95 时 logit 偏移很大（clamp 1e-6 防 log(0)），exp 溢出安全（|lg|≤~17）。
5. **A5 默认关**（见 §3.5）。
6. 性能：A1 每像素 +2 min/max；A2 +1 log+exp（只在非 .5 或开 A5 时）；A3 +1 texelFetch prev（省 2 次 texture warp）；均属 <0.05ms 级，未单独测（GPU 91% 占用下测不准，且 `[perf] 合成` 受呈现/等待混入）。
7. 未改 main / 未碰 xmx-framegen-opt；`-optq` 的 tools/ 里有验证脚本副本（verify_ifnet.py 是 `load_vf()` 依赖，未改内容）。

## 7. 复现 / 文件清单

```
# 探针（NPU，~105s；请先确认 tmp/gpu-bench.lock 空 + 无 xmx_framegen 进程）
pyov\python\python.exe -X utf8 xmx-framegen-optq\tools\opt_quality_probe.py
pyov\python\python.exe -X utf8 xmx-framegen-optq\tools\a3_analysis.py
# 恒等测试（CPU，~5s）
py310\python\python.exe -X utf8 xmx-framegen-optq\tools\verify_interp_mean.py
# 构建
powershell.exe -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-optq\build-mingw.ps1
# smoke（持锁，~20s）
py310\python\python.exe -X utf8 tools\gpu_live.py --project xmx-framegen-optq --no-build --seconds 12 --allow-busy --no-record
```

- 源码改动：`shaders/interp.frag`, `src/vk_renderer.h`, `src/vk_renderer.cpp`（= `OPT_QUALITY.diff`）
- 新工具/副本：`tools/opt_quality_probe.py`, `tools/a3_analysis.py`, `tools/verify_interp_mean.py`, `tools/verify_ifnet.py`
- 结果：`OPT_QUALITY.md`（本文）、`OPT_QUALITY.diff`、`OPT_QUALITY_probe.json`、`OPT_QUALITY_a3_analysis.json`、`OPT_QUALITY_interp_mean_check.txt`、`OPT_QUALITY_artifacts/`（全部 log）
- 基线核对：main `xmx-framegen/xmx_framegen.exe` sha256 仍 `09DD7B2B…`（未改）；`xmx-framegen/shaders/interp.frag` mtime 仍 01:08:47；-optq 副本 exe `4D2B3F0C…`。
