# OPT_LIT — 低开销通用插帧外部文献 / 开源扫描

日期：2026-12-20（Asia/Shanghai）｜只读探测，除本目录外未改任何文件；无新实验。
基线（lead 提供，v11.6）：RE9 out 107.8 / src 42.7 fps；xmx3D 4.12 + DWM 1.95 = 6.06 pt；NPU 13%，XMX 0；固定税 3.4 pt；internal flow+warp 30.2 dB（本地记录 RIFE 4.15-lite flow-only 128×256，NPU f16，3.35–3.6 ms/次）。30.2 dB 是本地 case/probe，**不能**和论文 Vimeo90K 的 34–36 dB 直接横比。

## 先看结论（按投入产出排序）

1. **先做两个零架构改动的质量 A/B**：① 把当前 RIFE **4.15-lite** 换成官方 **4.25-lite**（Vela 已在 320×192 用）；② 如果静态 IR 的尺寸/对齐允许，做 **160×288** 和 **192×320** 的 flow 网格档。两者都是“同样架构、加或不加分辨率”，1–2 天可判；比 port 新论文便宜得多。
2. **有 13% NPU 余量，但先把 16.7 ms/pair 的每请求延迟量出来再升档**：按面积线性粗估，160×288=1.41×、192×320=1.88×，旧的 3.35–3.6 ms 会到约 4.7–6.8 ms（若成比例）；NPU 平均占用约 18–25%（不保证，固定开销/缓存和 NPU 图约束会改变结果）。
3. **flow 上叠加的便宜质量项（若还没做）**：现有 4ch flow 做 forward–backward consistency gating，GPU 多一次采样，估计 <0.1 ms；另可试“用当前帧边缘引导 flow 上采样”（joint bilateral 版本，非 VTinker 全模型），估计 +0.1–0.3 ms。它们的 dB 收益不确定（本地旧经验：oracle mask 有空间，但手写门控经常负收益），只当 14-case A/B，不盲上。
4. **固定税只有换呈现架构才可能真降**：微软 DirectFlip 文档说别的桌面内容盖在上面时，除非 MPO 接住，DWM 要回 composed。当前分层 overlay 很可能因此失去 independent flip。最便宜的翻盘实验是 **把 overlay 改成非 layered、正常顶层、flip-model、不透明覆盖全屏的窗口**，用 PresentMon 看实际路径；成功后理论上最多回收 ~1.95 pt 的 DWM 增量（达不到 3.4 pt，WGC 成本仍在）。若 WGC 本身阻止，则只有 **in-process swapchain takeover** 能去整块 3.4 pt，属大工程。
5. **没有找到“同质量、更便宜的 drop-in 新模型”**：LADDER（2024）是唯一在论文里做到更低 FLOPs 且比 RIFE 更高的架构，但无官方代码、无 NPU/时延数据；ANVIL（2026）是移动 NPU 的好论文，但依赖 H.264 MV、质量低于 RIFE、28.4 ms 端到端也不适合我们 60→120；LSFG 4（12-18 才发）首张生成帧成本反而 +60%；Open-Frame-gen/Nano（2026 开源）快 12× 但 PSNR 比 RIFE −0.87 dB，是降级不是升级。

## 1. 可直接试的低风险项

### P0-1｜RIFE 4.15-lite → 4.25-lite（优先） / 4.26 标准模型（后）
- 现状：main 是 `rife415_lite_flowonly_128x256`（从 `GPU_RIFE_TIER.md`、`README.md` 读到）。RIFE 官方 README 说明 4.25 为目前多数场景默认，**4.25.lite 于 2024-10-20 发布**，权重和代码 MIT。Vela 0.17.0 写：采用 Practical-RIFE `v4.25-lite` 原生重构，**320×192 双向 flow + occlusion mask**，SM8550 上 **~4.95 ms NPU**，比旧 `mlfi_fused_320_w8a8` 7.38 ms **快 1.49×**，官方称实机锐度 **+1.8–2.9 dB**（对旧路径，不是单变量 checkpoint A/B）。
- 适配点：RIFE issue #112 的集成讨论称 **4.25-lite 输入宽高需 128 对齐**（4.26 为 64）；当前的 128×256 正好合规。4.26 标准版被用户报告“比 4.25 好”，但 heavy 坏了；4.26 不是 lite，算力和权重都可能更大，放第二顺位。
- 估算：改权重 + 重导 OpenVINO IR + 14-case 离线复评 + live A/B，约 **1–2 天**；NPU 成本估计为当前 **1.0–1.7×**（相似结构、未量化实测），有机会仍在 13% 的平均余量里，须实测；质量“值得测”，保守估计 **+0.2–0.8 dB**（猜测，未验证）。若 live 观测到 NPU spike/掉帧就回退。
- 链接：[Practical-RIFE](https://github.com/hzwer/Practical-RIFE)｜[RIFE issue #112](https://github.com/hzwer/Practical-RIFE/issues/112)｜[Vela repo](https://github.com/zrprod9-cmyk/vela)

### P0-2｜flow 网格加档：128×256 → 160×288 → 192×320
- Vela 的 Quality 模式已把 flow 做到 **320×192**（见上，0.17.0 记录），且 0.26–0.31 继续以“更高细节运动模型/更宽运动跟踪”为质量卖点；大网格是社区已验证方向。
- 我们 128×256=32,768 cells；160×288=46,080（1.41×）；192×320=61,440（1.88×）。旧模型 3.35–3.6 ms 若按像素线性，约 **4.7–5.1 / 6.3–6.8 ms**；NPU 平均占用 13%→约 18–25%（粗估）。
- 风险：RIFE 4.15-lite 对非训练尺寸是否 OOD；OpenVINO NPU 的 shape 编译/对齐；flow 变大后插值尺度、边界与耗时曲线。可先只做离线 14-case；若 dB 不涨或 NPU 每对延迟超 budget，不进入 live。**0.5–1 天**。
- 质量幅度：本地记录显示 288×160 GPU 旧档曾跑到 32.416 dB，而 128×256 NPU 档是 30.23 dB（不同档/不同模型配置，非严格对照），这说明网格档**可能**比 checkpoint 小改更值钱，但需 own A/B 验证。估计 **+0.3–1.0 dB 空间**（非承诺）。

### P0-3｜现有 flow 后加 forward–backward consistency occlusion gating（若 v11.6 尚无）
- 公开做法：RIFE flow-only 本身输出 4ch（双向）flow + mask。OCAI（CVPR 2024）明确用 **forward–backward consistency 得到 occlusion map**，再用于插值/填洞；[OCAI 论文](https://arxiv.org/abs/2403.18092)。计算公式是常见形式 `e(p)=‖F(p)+B(p+F(p))‖`，按 `|F|` 归一化成置信度。
- 做法：GPU shader 对已有 flow 纹理多一次采样，得 `err`；只用 `err`（和现有 learned mask）对边缘/遮挡的混合权重做限幅，不另跑网络。成本估计 **<0.1 ms/生成帧**，NPU 零增量。
- 注意：不要重演“白 HUD/颜色规则”那类负收益；这项只对真遮挡/流不一致像素生效，阈值须在 14-case sweep。预期收益 **0–0.2 dB（低置信）**，但可验证；**0.5–1 天**。若 v11.6 的 shader 已做，则跳过，不重复造轮子。
- 关联证据：OCAI 还给出 FB consistency 的具体 occlusion-aware weighting；Vela changelog（0.16.4/0.17.0）也专门修“optical-flow-only moderate motion 双影”，并加了 flow-asymmetry one-sided warping 和 temporal prior，说明**单向/不一致门控是当前社区重点**，但后两项要改模型输入，先不做。

### P1｜边缘引导 flow 上采样（只借 VTinker 的 GFU 思想）
- [VTinker（AAAI 2026, arXiv 2511.16124）](https://arxiv.org/abs/2511.16124) 的观察很贴题：大多数 VFI 在低分辨率估 flow，之后双线性上采样，导致 **flow 边缘模糊/锯齿**，高分辨细节运动对不上，产生 ghosting。它的 **Guided Flow Upsampling (GFU)** 用高分辨输入帧特征指导 flow 上采样，把运动边缘修清。官方代码：[Wucy0519/VTinker](https://github.com/Wucy0519/VTinker)。
- **不要 port 全模型**：论文表里 1080p **121 ms、765 GFLOPs**，完全不是实时。可借的只有“用当前帧边缘作为 flow 上采样的 guide”这个模块思路。
- 便宜版：GPU 做 **joint bilateral upsampling**（RGB/边缘相似度加权 flow），不做学习模块。估计 **+0.1–0.3 ms** GPU，无 NPU 增量；公开材料没有给 VFI 的严格 dB 数字，属**探索性 1 天实验**。若想用 VTinker 的 learned GFU，需训练/移植，另计 >3 天且会碰 GPU 预算，不建议现在做。

## 2. 新模型 / 论文：值得盯，但没有免费午餐

### Worth a paper read / P2｜LADDER（2024）
- [LADDER: An Efficient Framework for Video Frame Interpolation](https://arxiv.org/abs/2404.11108)（arXiv 2404.11108，2024-04）。
- 两点：flow estimator 用**大核 depthwise conv** 减参数、扩感受野；refinement 不用 U-Net，改成 **decoder-only**（作者发现 encoder 冗余）；训练用 HD-aware augmentation。结果（Vimeo90K，均为完整 VFI 模型，而非我们的 flow-only）：
  - RIFE：35.61 dB，0.20 TFLOPs，9.8 M；
  - IFRNet-S：35.59 dB，0.12 T，2.8 M；AMT-S：35.97 dB，0.12 T，3.0 M；
  - **LADDER：36.24 dB，0.14 T，3.1 M**（相对 RIFE 行 +0.63 dB、FLOPs −30%）。
- 怎么用：值得读他们的 decoder-only refinement 和大核 DWConv 设计，考虑作为下一代 flow-only 网络的骨架；**不是今天能换的权重**。未找到作者官方代码（截至 2026-12-20 检索）；论文只有 FLOPs/params，没有 latency、没有 NPU 结果；大核 depthwise 在 NPU 上未必快（算子亲和性得实测）。
- 估算：读论文+算子兼容性评估半天；重训/复现 **≥3–5 天**；若 Vimeo 的 +0.6 dB 能迁移到游戏域，才值得；当前不建议抢 P0 的 A/B。

### 只需借诊断、不可直接搬｜ANVIL（2026 mobile NPU）
- [ANVIL: Accelerator-Native Video Interpolation via Codec Motion Vector Priors](https://arxiv.org/abs/2603.26835)（v3 2026-04-01）。代码：[NihilDigit/anvil](https://github.com/NihilDigit/anvil)、[mpv-android-anvil](https://github.com/NihilDigit/mpv-android-anvil)。
- 做法：**复用 H.264 decoder 的运动矢量做预对齐（CPU+GPU），NPU 只跑纯卷积 residual U-Net**，不在 NPU 做 grid_sample / 迭代 flow。ANVIL-S 855K 参数，Snapdragon 8 Gen 3 HTP V75 上 **1080p INT8 12.8 ms**；30→60 端到端 **28.4 ms median/对**（94.9% ≤33.3 ms，30 分钟 54,623 对）；同机 RIFE 360p flow 14.7 ms，ANVIL-S 全 1080p 12.8 ms。
- 关键限制：**只适用于 H.264/AVC 码流**，要求软解 `export_mvs`、`bframes=0`；硬件解码不暴露 MVs，实时游戏 WGC 帧没有这些 MV。质量：RIFE HDv3 34.26 dB Vimeo / 30.04 Xiph，ANVIL-S 33.45 / 29.65，即**低于 RIFE**（但 W8A8 下 RIFE 掉得多，ANVIL 稳；我们的 NPU 是 f16 flow-only，不可直接拿这两个数比）。端到端 28.4 ms 也超过我们 60→120 的 16.7 ms/pair 预算。
- 可借：**“NPU 上少做 sampling / 迭代，尽量纯卷积”** 的诊断（他们量到 RIFE 图里 convolution 仅占 5% 周期，95% 是 memory-bound 操作）；以后要做 NPU 侧低成本 refiner 时，可看其 **129K 参数、8.84 ms/1080p INT8** 的 `D-unet-s-nomv`（Vimeo 31.83 dB，有预对齐前提）作为量级参考。当下不能替换我们的 flow。

### 开源但更便宜≠更准｜Open-Frame-gen / Nano（2026）
- [Open-Frame-gen（JSCCE 2026）](https://ieeexplore.ieee.org/document/11597073)；[GitHub Deadly-pro/Open-Frame-gen](https://github.com/Deadly-pro/Open-Frame-gen)。MIT；~89.9K 参数的 U-Net-style 低分辨 flow+mask（输入 1/2 下采样，一级 1/4–1/16 编解码），全分辨率 warp 在模型内；C++ 管线是 DDA capture → TensorRT FP16 → transparent overlay。
- README 表（**model-only，RTX 3050 Laptop 4GB，Nano FP16，baseline FP32，自家录屏数据，不是 Vimeo**）：
  - RIFE HDv3：5.66 M，8.4 fps，PSNR 29.27；
  - VFIMamba-S：16.8 M，1.1 fps，30.12；
  - **Nano：89.9 K，101.1 fps，28.40 dB**（比 RIFE **−0.87 dB**）。
- 判断：**不是等质量升级**；是“极端省算力/显存”的降级选项。我们 NPU 13% 不缺算力，且 30.2 dB 的线不能丢；仅当以后需要 NPU 大幅降功耗/换更弱硬件时再看。其 pipeline 仍是外部 capture+transparent overlay，对固定税没有新解法。模型/权重都开源，可复现，但 100–200 fps 是 model-only，不含捕获/DWM/overlay。

### 其他（当前不值得投入）
- **LSFG 4（2026-12-18 发布）**：[官方公告](https://losslessscaling.com/lsfg-4/)。质量改进包括更大相机运动、遮挡/去遮挡、UI 检测、重复纹理/几何稳定；但官方明确 **生成“首张”中间帧的 GPU 负载相对 LSFG 3.1 平均 +60%**，后续帧才明显更便宜，**X3/X4 左右才摊平**。我们是 2x（每对只生成一张），且 GPU 已饱和，所以这是**更贵的 2x 路线**，不要为 2x 切；仅看它“遮挡/UI 处理”的设计方向。
- **VTinker 全模型**：见上，1080p 121 ms/765 GFLOPs，不实时；只拿 GFU 思想。
- **SG-RIFE（arXiv 2512.18241，2025-12-20）**：[论文](https://arxiv.org/abs/2512.18241)。冻结 DINOv3-Small（21.6 M）+ IFNet，总推理 34.4 M；L4 GPU 上 **0.05 s/帧（~20 fps）**；SNU-FILM Hard PSNR 比 RIFE 还 −0.339 dB（换感知指标/FID/LPIPS）。太慢且不是 fidelity 升级，**不碰**。
- **LPVFI（ICMR 2025）**：[论文 DOI](https://doi.org/10.1145/3731715.3733419)、[官方代码](https://github.com/RongRongRongRong/LPVFI)。通过像素级 mask 早停 multi-stage flow，报告 RIFE 20.4→12.7 GMACs（−38%）而 PSNR 35.61→35.58（基本持平，单数据集）；实际加速靠改造的 CUTLASS 2D sparse conv（GPU）。NPU 稀疏支持未知，我们也不是算力瓶颈；**不优先**。
- **NeuFlow v2（2024，arXiv 2408.10161）**：[论文](https://arxiv.org/abs/2408.10161)、[code](https://github.com/neufieldrobotics/NeuFlow_v2)。边缘 GPU 的轻量光流（Jetson Orin Nano 512×384 >20 fps，即 ~50 ms；相对慢方法 10–70×），不是 VFI 模型、带 attention/相关体；不满足 16.7 ms 档，**不换**。
- **UPR-Net / EMA-VFI / AMT / M2M / FILM**：已在 LADDER 对照表；UPR-Net 虽 1.7 M 但论文自述比 RIFE/IFRNet 慢；attention/相关体/grid_sample 对 NPU 不友好，GPU 又没余量。除非有某架构的 NPU 实测，否则不投入。**Event-based VFI** 需事件相机原始流，游戏 WGC 帧没有，直接排除。**Diffusion VFI** 数十倍慢，排除。

## 3. Overlay / DWM 固定税：外部方案没有隐藏捷径

- 微软官方 [For best performance, use DXGI flip model](https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/for-best-performance--use-dxgi-flip-model)：DirectFlip / Independent Flip 可绕过 DWM 直接 scanout，前提是应用 flip-model swapchain 的窗口覆盖屏幕；**“If other desktop contents come on top”**，DWM 要么回 composed，要么用 **MPO** 才能保住 independent flip。官方 [Composition swapchain glossary](https://learn.microsoft.com/en-us/windows/win32/comp_swapchain/comp-swapchain-glossary) 也把 independent flip 定义为完全绕过 DWM，composed 则要复制进 DWM buffer。
- **Lossless Scaling 没绕过**：官方 [LSFG 4 公告](https://losslessscaling.com/lsfg-4/) 说从 Win11 24H2 起默认 **WGC + Queue target 0**；[2024-11-16 官方说明](https://losslessscaling.com/resolution-scale-sgsr-v1-and-windows-11-24h2-compatibility/) 直说在无 MPO、有硬件光标且开 VRR 的游戏里 **WGC 会全局禁用 independent flip**，DXGI 在 24H2 也依赖 MPO、没有 MPO 不可靠。Lossless Scaling 本身只支持窗口化/无边框（不支持独占全屏，除副屏输出）。它是“capture 源窗口 → 自己的输出/overlay”，**同样在 DWM 里合成**，只是靠 MPO/驱动/硬件条件；它没有公开的“廉价 DirectFlip overlay”魔法。
- **Magpie / Open-Frame-gen 亦同型**：Magpie（及其 experimental fork）也是 capture（WGC/DWM/DDA）+ 全屏输出；Open-Frame-gen 明确是 DDA → TensorRT → transparent overlay。公开可查的通用外部方案均未提供以第三方 overlay 获得 independent flip 的证据。
- **ForceComposedFlip 的反证**：[fernandoenzo/ForceComposedFlip](https://github.com/fernandoenzo/ForceComposedFlip) 用 **1×1 像素、不可见、点击穿透的 topmost 窗口**，就能把使用 DLSS FG 的游戏从 Independent Flip 逼回 DWM composed。说明“最小覆盖层”也足以让系统退出 independent flip（除非 MPO）；1×1 自己几乎免费，但改变的是**整条呈现路径**。

### 可做的实验（从便宜到贵）
1. **先用 PresentMon 看真实路径**：安装/运行 [PresentMon](https://github.com/GameTechDev/PresentMon)，对当前 overlay 开/关（1x/2x/hidden）记录 `PresentMode`（Independent Flip / Composed: Flip / Composed: Copy 等）以及 DWM 3D%。这是判定 A/B 的唯一可靠入口，比再猜 alpha 值有用。
2. **便宜大杠杆：把 overlay 从 layered 改成非 layered 的不透明顶层 flip-model 窗口**。当前窗口是 `WS_EX_LAYERED`（alpha 255）且是 full-screen opaque；按 Windows 的 layered-window/重定向表面模型，它经 DWM 合成，不能像普通 flip-model swapchain 那样成为独立 scanout 候选。若改用普通 topmost + flip-model swapchain（DXGI `CreateSwapChainForHwnd`，或 Vulkan 的 flip 呈现；覆盖整个 monitor、无边框、无别的窗口在上），**overlay 自己的 swapchain 可能拿到 DirectFlip/Independent Flip**；文档的条件满足的是“应用 swapchain + 窗口覆盖屏幕”。这时 WGC 仍抓游戏窗口（alpha=255 时已证 WGC 不依赖可见性）。收益上界：DWM 增量 1.95→接近基线（~0.5），即 **最多 ~1.5–2 pt**，不是全部 3.4 pt。风险：失去 `WS_EX_LAYERED|TRANSPARENT` 的跨进程点击穿透（普通窗口用 HIT-TEST 可能挡输入）；WGC/VRR/硬件光标也可能本身让 independent flip 不成立（LS 官方说法）。先测量不改默认；**0.5–1 天**。
3. **DirectComposition overlay**：新建 `WS_EX_NOREDIRECTIONBITMAP` 正常窗口 + `CreateSwapChainForComposition` + DComp visual tree（替代 layered redirection surface），GPU 原生合成，可能让 overlay 成为 MPO 候选；[MSDN 2014 high-performance window layering](https://learn.microsoft.com/en-us/archive/msdn-magazine/2014/june/windows-with-c-high-performance-window-layering-using-the-windows-composition-engine) 是背景。**没有公开证据**保证第三方 topmost overlay 能被分到 MPO 或省 GPU 点；只能原型后用 PresentMon/DWM% 判定；估 **1–2 天**、潜在 0–1.5 pt、低置信。
4. **只有结构性方案能去掉全部 3.4 pt：in-process swapchain takeover / hook**。让生成帧和真实帧走游戏自己的 flip-model swapchain（Vela/内置 DLSS-FG 路线），不再有独立 overlay 和 WGC。它同时能去掉 WGC 成本与 overlay 税，但需要注入、DX 版本覆盖、anti-cheat/稳定性风险，**不是本轮短工**；如果 overlay 单改无效，这是唯一值得写立项的点，不要投入很多天优化 alpha/DWM 属性。

**不建议再试**：独占全屏（外部 overlay 不能显示在独占全屏上；LS 也不支持，只可能副屏）；关 MPO（更差，丢了保住 independent flip 的路径）；再微调 alpha 254/255、DEEP/peek 属性（本地历史已量过，方向是小头）。

## 4. 估算总表

| 方案 | 预期收益 | 成本 / 负担 | 置信度 | 决策 |
|---|---|---|---|---|
| RIFE 4.15-lite → 4.25-lite @128×256 | 质量 +0.2–0.8 dB（猜） | 改权重/IR/复评 1–2 天；NPU 约 1.0–1.7× | 中 | **先做** |
| flow 网格 160×288 / 192×320 | 质量 +0.3–1.0 dB（空间） | 0.5–1 天；NPU 约 1.4–1.9×（粗估） | 中 | **先做离线 A/B** |
| FB consistency GPU gating | 边缘/遮挡小改善，0–0.2 dB（低置信） | 0.5–1 天；GPU <0.1 ms，NPU 0 | 低–中 | 若未做，A/B |
| 边缘引导 flow 上采样（JBU，非 VTinker 全模型） | 不明，或改善细边/ghost | 1 天；GPU 约 +0.1–0.3 ms | 低 | 次级实验 |
| overlay 改非 layered 不透明 flip-model 顶层窗口 | 最多约 1.5–2 pt（DWM 增量） | 0.5–1 天；有输入/兼容风险 | 中 | **优先试，配 PresentMon** |
| DirectComposition / WS_EX_NOREDIRECTIONBITMAP overlay | 0–1.5 pt，不确定 | 1–2 天原型 | 低 | 若上项失败再看 |
| in-process swapchain takeover | 最多 3.4 pt（overlay+WGC） | 周级工程 + 注入/兼容风险 | 中 | 战略项，不是 quick win |
| LADDER / 大核 DWConv 架构 | 论文 +0.63 dB vs RIFE，低 30% FLOPs | 研究≥3–5 天，无官方代码/无 NPU 数 | 低 | P2 论文跟踪 |
| ANVIL NPU residual U-Net | 无可直接转化（需 H.264 MV） | 大改且 28.4 ms E2E | — | 不用于当前；借诊断 |
| Open-Frame-gen Nano | 快但 −0.87 dB vs RIFE | 开源可复现；改 TensorRT/NPU | 已知 | 仅作低端降级选项 |
| LSFG 4（2x） | 质量改善，但首帧 GPU +60% | 无源码/NPU；GPU 更贵 | 高 | 不切 |
| VTinker 全模型 / SG-RIFE / LPVFI / NeuFlow v2 | 不匹配或更慢 | 121 ms / 50 ms；均无低开销 NPU 证据 | 高 | 不追 |

## 5. 关键来源

- [ANVIL（arXiv 2603.26835；代码 NihilDigit/anvil）](https://arxiv.org/abs/2603.26835)
- [LADDER（arXiv 2404.11108）](https://arxiv.org/abs/2404.11108)
- [Practical-RIFE](https://github.com/hzwer/Practical-RIFE) · [RIFE v4.26 vs v4.25 issue #112](https://github.com/hzwer/Practical-RIFE/issues/112)
- [Vela](https://github.com/zrprod9-cmyk/vela)（本地快照 `tmp/vela_changelog_main.md`；0.17.0 为 4.25-lite/320×192，0.26–0.32.1 为最新质量档/修复）
- [LSFG 4 官方](https://losslessscaling.com/lsfg-4/) · [LS WGC/MPO 官方说明](https://losslessscaling.com/resolution-scale-sgsr-v1-and-windows-11-24h2-compatibility/) · [Lossless Scaling Steam](https://store.steampowered.com/app/993090/Lossless_Scaling/)
- [微软 DXGI flip model / DirectFlip](https://learn.microsoft.com/en-us/windows/win32/direct3ddxgi/for-best-performance--use-dxgi-flip-model) · [Composition swapchain glossary](https://learn.microsoft.com/en-us/windows/win32/comp_swapchain/comp-swapchain-glossary) · [PresentMon](https://github.com/GameTechDev/PresentMon)
- [ForceComposedFlip](https://github.com/fernandoenzo/ForceComposedFlip) · [DComp window layering (MSDN 2014)](https://learn.microsoft.com/en-us/archive/msdn-magazine/2014/june/windows-with-c-high-performance-window-layering-using-the-windows-composition-engine)
- [Open-Frame-gen (JSCCE 2026)](https://ieeexplore.ieee.org/document/11597073) · [代码/README](https://github.com/Deadly-pro/Open-Frame-gen)
- [VTinker (AAAI 2026)](https://arxiv.org/abs/2511.16124) · [代码](https://github.com/Wucy0519/VTinker)
- [SG-RIFE](https://arxiv.org/abs/2512.18241) · [OCAI (CVPR 2024)](https://arxiv.org/abs/2403.18092) · [LPVFI](https://doi.org/10.1145/3731715.3733419) · [NeuFlow v2](https://arxiv.org/abs/2408.10161)
- 本地旁证（只读）：`xmx-framegen/GPU_RIFE_TIER.md`、`xmx-framegen/RIFE_NPU_EXP.md`、`xmx-framegen/UI_GHOST.md`、`tmp/opt-ideas/quality.md`（RIFE 4.15-lite / 128×256 3.35–3.6 ms / 30.23 dB 的来源）。

## 6. 边界
- 没做 live/离线新实验，以上 dB 和 ms 除明确引用论文/README/本地文件者外均为**一阶估算**，不是承诺。
- 论文 Vimeo/Xiph PSNR、各项目实机锐度 dB 与我们的 14-case 30.2 dB 口径不同；只有同条件 A/B 才算数。
- 下载的论文 HTML/表格、GitHub README 证据副本在 `tmp/opt-lit/sources/`（便于复核）；未改 main/installed。
