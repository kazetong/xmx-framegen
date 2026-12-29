# OPT_AUDIT — v11.6 GPU 管线逐 pass 时间戳审计 + 2 个纯等价 shader 省钱

2026-12-20 21:43–22:10 · opt-audit · 只改副本 `xmx-framegen-audit/`（main / installed 未动：main 与
`%LOCALAPPDATA%\xmx-framegen\xmx_framegen.exe` 仍 `8F04FFE87911…BFA7`）。live 用 `%LOCALAPPDATA%\xmx-audit\`
（`xmx-fp` 全量拷贝 + 我的 exe），config 逐字节恢复，`tmp\gpu-bench.lock` 串行，没 kill re9。

## 0. TL;DR

1. **`[perf]` 里缺失的两块终于量出来了**（插桩 GPU timestamp；18 s live，RE9 前台，PDH 1 Hz 取 xmx 的 `3d` 引擎%）：
   每对（2.6–2.7x，out≈104.5 fps，pair≈39.0/s）：
   **npuin 0.160 ms | npuout 0.031 ms | synth interp 0.435 ms ×1.68 帧 | real 帧 0.172 ms | 整个 present CB 0.901 ms**。
   合计 1.092 ms/对 = 4.26 pt，和实测 `xmx3D 4.56%` 对上（残差 0.30 pt = 提交/信号量/时间戳本身）。
   → **最大头是 interp 全屏绘制，占 xmx 3D 的 ~63%**；npuin+npuout 只占 0.74 pt。
2. **最大可动项 = UI guard（v11.1 默认开）**：`XMX_RIFE_UI_GUARD=0` → synth **0.435→0.298 ms/帧**、
   present CB 0.901→0.639 ms/对、**xmx3D 4.56/4.25 → 3.50 / 3.50**（≈ **−0.9 pt，−21%**），out 不变。
   但它是画质功能（UI_GHOST.md：fullhud 25.63→27.70 dB），**不建议默认关**；只在 GPU 紧时可当旋钮。
3. **可合 main 的纯等价省钱（同一 exe 实测，2 次复测）**：
   - **interp.frag 的 A2 mask odds 重加权不要 log/exp**：`m' = m(1−t)/(m(1−t)+(1−m)t)`（代数恒等；
     随机 20 万点 max|Δ| = 2.2e-16；顺带把原来 1e-6 clamp 在 m=0/1 的 2e-6 偏差变回精确 0/1）。
     synth **0.435 → 0.360 ms/帧**（两次 0.360 / 0.361）；**xmx3D 4.40±0.15 → 3.90±0.04（−0.50 pt，−11%）**；
     out 104.5→105.0、lat 不变。**值得**。
   - **UI guard 的 4 邻域 texelFetch 挪到 wd 门之后**（`(hf≥thr) && (wd≥thr)` 换序，判定完全等价）：
     在 odds 版上 synth **0.361 → 0.333**，xmx3D 3.90→3.74（−0.16 pt，1 次）。**值得，免费**。
   - 两个一起：synth **0.435→0.333（−23%）**，xmx3D **4.40→3.74（−0.66 pt，−15%）**，out 104~105 不变。
     patch：`tmp\opt-audit\OPT_SHADER.patch`（只动 `shaders/interp.frag`）。
4. **不值得/别碰**：npuout 0.031 ms（0.12 pt）、npuin 0.160 ms（0.62 pt，含 1 次 dispatch+host 屏障）已接近底；
   prevcopy 已经 0（prev 直采）；present worker 阻塞 avg 8–9 ms / 主线程 0 是 FIFO 等 vblank；
   epoch 的 `other 8.3 ms` 几乎全是 `等图`（6–11 ms）等 swapchain，是 120 Hz FIFO pacing，不是 GPU 浪费；
   无每帧 descriptor 重建、无多余 copy/clear（loadOp=DONT_CARE）、无 staging。
5. **已试、无收益：real 帧换 `vkCmdCopyImage`**（`XMX_AUDIT_REALCOPY=1`：swapchain 加 `TRANSFER_DST` usage +
   该帧 acquire sem 的 wait stage 改 TRANSFER + 手写 UNDEFINED→TRANSFER_DST→PRESENT_SRC + 不走 render pass）：
   real 段 **0.147 ms**（draw 对照 0.147）、xmx3D **3.696 vs 3.738**（噪声内）→ **不值得**。copy 命令同在
   graphics 队列/3D 引擎上执行（xmx copy 引擎采样 0.0%），16.6 MB / 0.147 ms ≈ 113 GB/s 已撞带宽底。
   Vulkan swapchain 只能 present 自己 image → 没有"直接把 WGC 纹理给 swapchain"这条路。

## 1. 数据（全部 live RE9，同机同前台；`[audit-gpu]` 2 s 窗的均值）

| label | 改了什么 | out fps 均(min窗) | pair/s | xmx3D % | DWM on %（pre） | synth ms | real ms | presentCB ms/对 | npuin ms | npuout ms |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| audit_d1 | v11.6 原样 + 插桩 verbose | 105.3 (103) | 39.58 | 4.248 | 2.624 (0.490) | —* | —* | —* | 0.164 | 0.034 |
| audit_d2 | v11.6 原样 + 插桩 verbose | 104.5 (101) | 39.04 | 4.557 | 3.080 (0.471) | **0.435** | **0.172** | **0.901** | 0.160 | 0.031 |
| audit_ug0 | `XMX_RIFE_UI_GUARD=0` | 104.8 (103) | 39.75 | 3.500 | 2.653 (0.532) | **0.298** | 0.151 | 0.639 | 0.144 | 0.031 |
| audit_odds | odds 去 log/exp，guard 开 | 105.0 (102) | 39.86 | 3.933 | 2.599 (0.449) | **0.360** | 0.149 | 0.737 | 0.158 | 0.031 |
| audit_odds2 | 同上，复测 | 104.5 (102) | 40.44 | 3.859 | 2.669 (pre 污染)** | **0.361** | 0.142 | 0.715 | 0.155 | 0.025 |
| audit_ugreorder | odds + guard 换序 | 103.8 (101) | 40.76 | 3.738 | 2.741 (0.445) | **0.333** | 0.147 | 0.663 | 0.149 | 0.037 |
| audit_realcopy | 上者 + `XMX_AUDIT_REALCOPY=1` | 103.4 (102) | 39.26 | 3.696 | 2.652 (0.422) | 0.330 | 0.147 | 0.686 | 0.146 | 0.036 |

\* audit_d1 是修 query 读回数量之前的 run：npuin/npuout/epoch 有效，present 段没有（count 读多了 → NOT_READY）。
\*\* odds2 的 pre 窗被上一例 DWM 残尾污染（dwm pre 2.897），所以 DWM Δ 那一列不可用；别的列有效。
其余各例 fg 18/18 = re9.exe；`xmxneural` 12.97–13.55%（NPU，未变）、`re9 3D` 90.5–92.1%。
DWM Δ = on−pre：d1 2.13 / d2 2.61 / ug0 2.12 / odds 2.15 / ugreorder 2.30 / realcopy 2.23 pt（均值 ~2.26，和 v11.6 的 1.95 同量级，run 间噪声大）。
`[pace]`：worker present 阻塞 avg 1.6–9 ms（FIFO 等），主线程阻塞 0，等锁 0，**等图 avg 6.1–11.2 ms/对**（epoch 的 other 就是这个）。

### 每对账单（audit_d2，39.04 对/s，1 ms/对 × 对/s ÷10 = pt）

| pass | ms/对（或 ms/帧×帧数） | pt（占 xmx3D 4.56） |
|---|---:|---:|
| CB1 npuin（含 host→compute 屏障） | 0.160 | 0.62 |
| CB2 npuout（含 host write→compute + compute→fragment 屏障） | 0.031 | 0.12 |
| interp synth 帧：0.435 × 1.68 帧/对 | 0.731 | 2.85 |
| interp real 帧：0.172 × 1 | 0.172 | 0.67 |
| **present CB 时间戳 span 合计** | **0.901** | **3.52** |
| 实测 xmx3D 4.557% − 上列 4.26 | 0.10 | 0.30 |
| 合计 | 1.09（对账后） | **4.56** |

- 校验：span 0.901 ≈ synth 1.68×0.435 (0.731) + real 0.172 (0.903)；mean synth 帧数 = 131.75/2 s ÷ 39.04 对/s = 1.687。
- `prev_copy` ts2−ts1 = 0.00（prev_direct 生效，`RecordPrevCopy` 短路）；`[perf] prevcopy 0.00`。
- 每对 = **2 个 compute dispatch + 2–4 个 render pass**（synth 1–3 + real 1）；每帧 1 个 render pass，
  loadOp=DONT_CARE / storeOp=STORE，无 clear、无 staging、无 descriptor 重建。
- CPU 侧（verbose）：epoch **13.25 ms/对** = CB1wait 0.655 + copy 0.103 + start 0.074 + inferwait 4.054 +
  outcopy 0.104 + **other 8.262**。other 里约 6–11 ms 是 `等图`（swapchain acquire 轮询）→ **不是 GPU 成本**；
  infer 4.12 ms 是 NPU；presblk 0.00。present worker 开着所以主线程不被 FIFO 阻塞。
- 口径提醒（不是 bug）：NPU 模式 `pass_times` 把 `acc_render_`（ts3−ts2 = npuout GPU）丢掉、用 epoch 冒充"合成"，
  所以 `[perf] 合计` 不是 GPU 时间；`[main] 呈现` = `last_present_ms_` = 整个 Finish 的墙钟（含 infer）。读数时别当 GPU。

## 2. 插桩（只在我的 audit 副本，不要合 main）

- `src/vk_renderer.h/.cpp`，diff 见 `tmp\opt-audit\AUDIT_INSTRUMENT.diff`。
  - CB1 已有 ts0..2（0 开始→1 npuin→2 prevcopy）。CB2 开头（`RecordIfnetNpuOut` 前，TOP_OF_PIPE）加 **ts15**，
    已有 ts3（BOTTOM_OF_PIPE）→ **npuout 纯 GPU = ts3−ts15**（`RetireComputeFence` 里读 15 与 0..3）。
  - `RecordPresentCommands`：draw 前 COLOR_ATTACHMENT_OUTPUT 写 **ts16**，每个 draw 的 EndRenderPass 之后写
    **ts17+i**（≤8 帧）。因为所有 acquire semaphore 的 wait stage 是 COLOR_ATTACHMENT_OUTPUT，ts16 是等图之后；
    ts17+i 在对应 draw 之后 → 逐帧 = 前一个时间戳差；最后一帧是 real（use_flow=0），其余是 synth。
  - `TryRetirePresent`（present fence 已 signal、worker done 后）读 16..16+frames，累加；`pass_times` 打
    `[audit-gpu] npuout … | interp synth … | real … | presentCB … | epoch … | npuin …`，然后清零。
  - 12..95 是原 kQueryCount=96 的空闲区，不动已有查询。`audit_*` 字段加在 Renderer 里 → **必须 -Clean 重编**
    （第一次只重编 vk_renderer.cpp，main.o 的 .d 还指 main 目录的旧头 → 类 layout 不一致，启动即崩；-Clean 后正常。
    这也提醒：**任何改 vk_renderer.h 的副本必须 -Clean**）。
  - 插桩只增 ~4 条 timestamp/帧 + 1 次 9×u64 query 读回（TryRetirePresent 一次/对），开销在噪声内；
    和同版未插桩 v11.6 的 xmx3D（4.12）比 4.25–4.56 属 run 间噪声。

## 3. A/B 细节

### 3.1 odds 去 log/exp（值得，−0.50 pt）

`interp.frag` rife 分支（默认走）原来每像素：

```
float mc = clamp(m, 1e-6, 1.0 - 1e-6);
float lg = log(mc / (1.0 - mc));
lg += log((1.0 - tt) / tt);
m = 1.0 / (1.0 + exp(-lg));
```

这是 A2 odds 重加权。代数化简：`odds' = (m/(1−m))·((1−t)/t)` ⇒
`m' = m(1−t) / (m(1−t) + (1−m)t)`（t∈[0.05,0.95] → 分母 ≥0.05，无 0 除）。IFRNet 的 pad==2 分支同样改。
- 数值：20 万随机点 max abs diff **2.2e-16**；m=0 或 1 时新式给精确 0/1（旧式出 2.3e-6/1−4.3e-7）。
- 实测：synth 0.435→0.360/0.361（两次）；span 0.901→0.715–0.737；**xmx3D 4.40→3.90**；
  out 104.5→104.5–105.0，lat 71.8→70.7（噪声内），neural 不变。省的时间（0.075 ms × 65.5 synth/s = 4.9 ms/s
  = **−0.49 pt**）和 xmx3D 的差（−0.50）一致。
- 说明：0.075 ms 比 SFU 理论值大 → 很可能是编译器把 `log/exp` 展开成了一段精度序列/影响了寄存器分配；
  不管怎样实测就是这么多。风险：无（同一公式）。

### 3.2 UI guard 换序（值得，−0.16 pt）

rife 分支 guard 原来是 `d3<=thr` → 4 次 `texelFetch(uCur, ±邻域)` 算 hf → 才算寄存器就能得的
`wd = max|w0−w1|` → `if (hf>=ui_hf && wd>=ui_wd) cmix=cur`。把 wd 提到 4 次 fetch 之前、wd 过门才取邻域。
`A && B` 换序 → **判定逐像素完全一样**（浮点无副作用；wd 用已有的 w0/w1）。
- 实测（在 odds 版上）：synth 0.360/0.361 → 0.333；span 0.715/0.737→0.663；xmx3D 3.90→3.74（1 次，±0.1 噪声）。
  省 0.028 ms × 63.5 synth/s = 1.8 ms/s = **−0.18 pt**。
- UI_GHOST.md 的分布：UI 像素里 `d3≤0.012` 的占 89.6%，但其中 `wd≥0.015` 只占 31.6% → 换序后 ~2/3 的
  4 邻域 fetch 被跳过；剩下的大部分（1 次 `uPrev` texelFetch/像素 + d3）还是付。
- 质量：逐像素决策不变（不是近似）。

### 3.3 UI guard 关掉（不建议默认，−0.90 pt）

`XMX_RIFE_UI_GUARD=0`：synth 0.435→0.298（−0.137 ms/帧）、real 0.172→0.151（※real 也变？应是 run 噪声，
shader 在 `use_flow==0` 早就 return，guard 不该影响；odds 后 real 也 0.142–0.149），span 0.901→0.639，
**xmx3D 4.557→3.500 / 4.248→3.500（≈−0.9 pt，−21%）**，out 104.8（不变）、lat 70.8。
→ 这是 UI 拖影画质换来的：**不建议默认关**；GPU 紧时的旋钮（用户若接受拖影可省 ~0.9 pt）。
叠加在 odds+reorder 上估还能再省 ~0.8–0.9 pt（synth 0.333→~0.20，未测）。

### 3.4 real 帧 vkCmdCopyImage（已试，无收益）与其它已排查项

- real 帧 0.172 ms/对 = 0.67 pt，**全是 1 次 texelFetch(uCur) + 8.3 MB UNORM 写的带宽**（16.6 MB / 0.15 ms ≈
  110 GB/s，接近 LPDDR 底）。**试了** `XMX_AUDIT_REALCOPY=1`：swapchain `ci.imageUsage` 加 `TRANSFER_DST`，
  最后一张 acquire sem 的 wait stage 改 `TRANSFER`，跳过该帧 render pass，手写
  UNDEFINED→TRANSFER_DST_OPTIMAL→`vkCmdCopyImage`(capture_image_[slot_tex_[slot]] → swap_image)→PRESENT_SRC。
  结果：real 段 **0.147 ms**（audit_ugreorder draw 对照 0.147）、synth 0.330、xmx3D **3.696 vs 3.738**（噪声内）、
  xmx 的 copy 引擎采样 0.0%（命令在 graphics queue 上跑，仍记 3D）。**不值得**：带宽底已到，且没有 foreign
  image present 这种"直接把 WGC 纹理给 swapchain"的 API（Vulkan swapchain 只能 present 自己的 image）。
  该开关默认关，只在 audit 副本里。
- npuin 0.160 ms/对 = 0.62 pt：1 个 dispatch（32768 线程 × 2 个 bilinear sample），已很小；可能省 ≤0.1 pt，不做。
- npuout 0.031 / 0.025 ms = 0.12 pt（128×256，两次 imageStore）。即便把 rife 不用的 res 3 平面不写也不值。
- present / acquire：主线程 0 阻塞（独立 present 队列 + worker）；worker 阻塞 avg 8–9 ms = FIFO 等 vblank；
  `等图 avg 6–11 ms` 是 120 Hz swapchain 8 张 + FIFO 的排队，属 pacing，不是可省的 GPU 工作。
  8 张 swapchain（README 旧测 4/5/6/8 无差别）、MAILBOX 不支持（只 IMMEDIATE/FIFO），本审计没有可动的省法。
- `[pace]` present 间隔 p50 8.4 ms @120 Hz → 现在 out 104–105 fps（2.55–2.68x），没超卖；没有"做了却丢"的帧。
- DWM 额外 2.1–2.6 pt：OPT_PRESENT 旧结论 alpha=255 已跳过全屏 blend（hidden 1.8–1.9% 是底），
  这 2 pt 是额外 layered window 的合成底噪，属 platform 调；本审计不再动。
- 启动/重建/toggle 的重复建造成本：稳态 18 s 里没有 rebuild/softreset/退避（[lowfps] bo_win=0、native 0），
  不在热路径。

## 4. 复现 / 文件

- 报告：`tmp\opt-audit\OPT_AUDIT.md`（本文）
- 可合 main 的 patch：`tmp\opt-audit\OPT_SHADER.patch`（`shaders/interp.frag`，2 个 hunk：odds、guard 换序）
  → 在 workspace 根 `git apply` 风格 a/xmx-framegen/... b/xmx-framegen/...；**改完要重编 shader+exe**。
- 插桩（只参考，别合）：`tmp\opt-audit\AUDIT_INSTRUMENT.diff`（含 GPU 时间戳 + `XMX_AUDIT_REALCOPY` 实验开关，默认关）
- 副本工程：`xmx-framegen-audit\`（已含插桩 + 两个 shader 改动 + realcopy 实验开关，exe `2507F694…BD69`）；
  跑 live 的 app 副本 `%LOCALAPPDATA%\xmx-audit\`（= xmx-fp 拷贝 + 我的 exe；log 在它的 `xmx-framegen.log`）。
- 逐例日志/采样：`tmp\opt-audit\logs\<label>.{on.}log`、`tmp\opt-audit\raw\<label>.{mon.jsonl,meta.json}`。
- 复现命令（需 RE9 前台；runner 自抢 `tmp\gpu-bench.lock`，不杀 re9，跑完还原 config）：
  `tmp\opt-audit\run_case_ps.ps1 -Label <x> -EnvVars 'XMX_LOG_VERBOSE=1' -AppDir "$env:LOCALAPPDATA\xmx-audit" -Pre 6 -Dur 18 -Post 4 -Settle 6`
  分析：`py310\python\python.exe tmp\opt-audit\analyze_audit.py <label...>`
- 七例耗时：pre6 + settle6 + on18 + post4（每例含启动 ~40–90 s，含等锁）；各例均 18/18 个 on 样本 fg=re9.exe。
