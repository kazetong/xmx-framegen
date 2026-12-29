# IFRNet 学习型插帧集成说明（v3 GPU 历史 → 当前 v10 NPU；§7.2 为当前路径）

> **当前状态（2026-12-17，v10 = v9 简化版）：** 默认 `ifnet=1, npu=1, lag=2, present=fifo`，exe sha256 `87EE4E23…`（main=release）；
> 默认 `XMX_OVERLAY_ALPHA=255`、`XMX_T_MODE=3`、`XMX_NPU_DEFER_PRESENT` auto（FIFO=1 / 非 FIFO=0）、早 Finish off。
> **v10 = v9 + 代码简化**（净 −311 行、env 27→11、默认日志 5 行/2s、修 `size_changed_` 残留；行为不变；`SIMPLIFY_CODE.md`）。
> v4–v6 的 NPU 路径见 **§7.1（历史）**（v4 同步 MVP → v5 异步 depth=3 → v6 lag=2 + 早 Finish + present-all + `[lat]`）；
> **v7–v9 见 §7.2（当前摘要）**：v7 窗口 resize 自动跟随（`RESIZE_FIX.md`）+ 代码清理（`CLEANUP.md`）；v8 WGC drain / 打点 / 真实 t / 低帧保护 / 画质 A 档 / 早 Finish 默认关（`OPT_P0.md`、`OPT_PACING.md`、`OPT_QUALITY.md`）；
> v9 NPU 异步 + t-mode3 + alpha255 默认（`MERGE_V9.md`、`OPT_NPU_ASYNC.md`、`OPT_PRESENT.md`、`VIEW_MOTION.md`）。
> **§1–§6 是 GPU/XMX IFRNet v3 的集成、数值验证与优化历史**——`--no-npu` 仍可走这条回退路径，但它不是当前默认。
> 独立报告：v4=`NPU_MVP.md`、v5=`NPU_ASYNC.md`、v6=`LATENCY.md`、v7=`RESIZE_FIX.md`/`CLEANUP.md`、v8=`OPT_P0.md`/`OPT_PACING.md`/`OPT_QUALITY.md`、v9=`MERGE_V9.md`/`OPT_NPU_ASYNC.md`/`OPT_PRESENT.md`/`VIEW_MOTION.md`；当前总览见 `README.md` §一。

本文件记录 `xmx-framegen` 中 IFRNet（Vimeo90K 预训练，36 层）的集成与优化全史。相关文件：

- `weights/ifrnet_f16.bin`、`weights/ifrnet_layers.json`、`src/ifrnet_layers.h`
- `shaders/ifnet_prep.comp`、`ifnet_conv.comp`、`ifnet_warp.comp`、`ifnet_out.comp`、`ifnet_splitk_reduce.comp`
- `src/vk_renderer.cpp` 里的 `Renderer::RecordIfnet`、`IfrTensors` 与资源/描述符初始化
- `shaders/interp.frag` 的 `pad == 2` 分支
- `export_ifrnet_xmx.py`（工作区根目录，把 `IFRNet_Vimeo90K.pth` 导出为 f16 权重）
- 工作区 `tools/`：`verify_ifnet.py`（数值验证）、`bench_history.tsv` / `RESULTS.md`（基准记录）

---

## 1. 状态

> 下表是 **v3（GPU/XMX，`--no-npu` 回退）** 的验收状态（v3 GPU/XMX 历史）；当前默认 NPU 路径（v9）的数字见 §7.2。

| 项 | 状态 |
|---|---|
| 编译 | ✅ MinGW g++ + glslc 正常构建（`build-mingw.ps1`，12 个 shader、5 个 .cpp） |
| 权重加载 | ✅ 9,687KB / 36 层（与 ckpt 逐元素位一致；36 层表/偏移/激活经 PyTorch 对照验证） |
| 管线 | ✅ prep / conv / warp / out / splitk-reduce 5 条 compute 管线 |
| 性能（Arc 140V，GPU 空闲） | ✅ **约 9 ms / 帧对**（基线 33.4ms → 约 3.7×）；`--ifnet` live：**60fps → 2x 120fps 实时**；v4 起默认走 NPU，本行是 `--no-npu` 回退 |
| 正确性（数值） | ✅ 修复后 GPU vs PyTorch 参考：合成图 PSNR **102.96 dB**（flow 最大差 0.0043 网格px） |
| 默认开关 | **默认 `ifnet=1`（IFRNet）**；`ifnet=0` / `--no-ifnet` 切回块匹配；见 §6；`npu=1` 时走 §7 |
| 失败回退 | ✅ 权重缺失/无 f16 累加器形状/显存分配失败 → 自动回退块匹配 |

---

## 2. 结构与张量布局

网络（对齐 `IFRNet/models/IFRNet.py`）：

```
输入 112×64（two frame − pair 全局标量均值）
enc1(convs2 3→32) → enc1_2(32→32) → 56×32     (f0_1/f1_1)
enc2(convs2 32→48) → enc2_2(48→48) → 28×16    (f0_2/f1_2)
enc3(convs2 48→72) → enc3_2(72→72) → 14×8     (f0_3/f1_3)
enc4(convs2 72→96) → enc4_2(96→96) → 7×4      (f0_4/f1_4)     ← encoder 两图共享权重
decoder4: convrelu(193→192) + ResBlock(192,32) + ConvT(192→76) @14×8 (out4)
decoder3: [ft_3(72), warp(f0_3,f1_3,flow4)(72+72), flow(4)] → 220→216 + ConvT→52 @28×16
decoder2: ... 148→144 + ConvT→36 @56×32
decoder1: ... 100→96  + ConvT→8  @112×64   (flow0 xy, flow1 xy, mask, res×3)
输出头: flow = out1[:4] + 2*resize2x(upf2)  → RGBA16F 图 F
        mask = sigmoid(out1[4])，res = out1[5:8] → RGBA16F 图 M
interp.frag: imgt = mask*warp(prev, flow0) + (1−mask)*warp(cur, flow1) + res
             （warp 的是全彩原图，mean 已抵消，不再加；采样点 = 像素中心 + flow）
```

每槽 f16 张量池（`IfrTensors`，含 `enc_tmp`，`T.total` 元素 × 2B × 10 槽 ≈ 36MB），
布局 `(y*W+x)*per + ch`。权重按层打包：`[f16 w][f16 b][f16 prelu]`，`ifrnet_layers.h` 给出每层
`(w_off,b_off,p_off,Cin,Cout,kind)`；`kind` 0=conv(3×3 s1)、1=convs2(3×3 s2)、2=convt(4×4 s2 p1)。
conv 权重 `(Cout,Cin,3,3)`，convt 权重 `(Cin,Cout,4,4)`。

均值：`prep mode0` 对 112×64 网格上 2 图 × 3 通道的 6 个值求和（×65535 定点 uint 累加）→
`mode1` 得到**全 6 通道单一标量均值**（×65536 定点存 `aux.acc[6..8]`，与参考
`cat([img0,img1],2).mean(1).mean(2).mean(3)` 一致）→ `mode2` 写 `特征 = 像素 − mean`。
`interp.frag` 的 ifnet 合成 warp 全彩原图后**不再**加 mean（参考的 +mean 与 −mean 正好抵消，
见 §3.4）。

---

## 3. 正确性修复清单

### 3.1 编译错误（GLM 会话中断时遗留，v1 修复）

1. `ifr_tensors()` 定义在 `IfrTensors` 结构体之前 → 移到结构体定义之后。
2. `CreateWorkingImages()` 内引用 `cfg.enable_ifnet` 但函数无 `cfg` 参数 → 签名改为 `CreateWorkingImages(const RendererConfig&)`。
3. `RecordIfnet` 头文件声明 `(cmd, ds, t)` 与实现 `(cmd, ds, slot, t)` 不一致 → 统一为 4 参。

### 3.2 逻辑 / 资源 bug（v1 修复）

1. **encoder 层索引错位**：`layer = img*8 + lvl*2` → 改成 `lvl*2`（编码器两图共享 0..7 层）。
2. **编码器特征偏移写错**：`fbase + off` 累加 → 改 `feat_off[img][lvl]` 查表。
3. **convs2 输入边界 off-by-one**：`Win = 2W-1` → `2W`。
4. **`ifnet_warp.comp` mode1 字段错位**：`a3.y/a3.z` → `a3.x/a3.y`。
5. **convt 被误套 PReLU**：导出脚本给无激活层写 slope=0 → 改 1.0 并重导权重；shader 也跳过 convt 的 PReLU。
6. **push constant range 太小**：32B → 128B。
7. **`ifnet_aux_buf_` 缺 TRANSFER_DST**；8) **非 ifnet 模式绑定空 buffer**；9) **工作图 transition 漏槽**；
   10) **`T.d[-1]` 越界**；11) **3x/4x 共享推理重复帧** → interp 按 `t / net_t` 缩放双向流。

### 3.3 数值验证发现的深层 bug（v2 修复 —— 这些让 GPU 输出真正对上 PyTorch 参考）

用 GPU dump（张量池 + flow/mask 图）与 PyTorch 参考逐层对照才发现：

1. **decoder 的 ft 通道窗口错用本级 CoutUp**（`vk_renderer.cpp` decoder lambda）：
   `ftC = CoutUp - 4` / `p.a1[1] = CoutUp` 应为 `prevUp - 4` / `prevUp`。
   原值 dec3 用 48/52（应 72/76）、dec2 用 32/36（应 48/52）、dec1 用 4/8（应 32/36）→
   每像素只写对 196/148/100 之分之一的 cat，ft 从 out4 按错误 stride 乱读。
2. **`ifnet_warp.comp` mode1 的 warp 采样漏了 `+ c`**：
   `sample4(pc.a1.z + 0 * pc.a1.w, …)` → 应为 `pc.a1.z + c`（f0_warp/f1_warp 的 72 个通道
   全成了通道 0..3 的重复；`pc.a2.x` 同理要 `+ c`）。
3. **mean 归一化约定**：参考 `inference()` 的 mean 是 `cat([img0,img1],2).mean(1).mean(2).mean(3)`
   → **全 6 通道单一标量**；我们原来是逐通道 3 个均值（且 ×255 量化）。
   改为标量均值 + ×65536 定点。量化影响（CPU 模拟）：figures PSNR 65.74→94.00 dB、colorcast 62.96→95.10 dB。
4. **encoder in-place data race**（`vk_renderer.cpp`）：`conv1(layer, dst, src); conv1(layer+1, dst, now=dst)`——
   两层都写同一张量，3×3 邻域跨 workgroup 无全局同步，调度敏感、偶发错值。
   修复：`IfrTensors.enc_tmp = alloc(32*56*32)`；`enc{N}_1 → enc_tmp`，`enc{N}_2 → dst`。

**验证结果（`tools/verify_ifnet.py`，修复后）**：
- GPU vs PyTorch fp32 参考（同 112×64 输入）：flow0 max 0.0043 / mean 0.0008 网格px；
  flow1 max 0.0038 / mean 0.0007；mask max 7.5e-4；**合成图 PSNR 102.96 dB**。
- 导出：ckpt → `ifrnet_f16.bin` 逐元素位一致（0 mismatch）；36 层表/层序/偏移/激活与参考一致；
  convt 无激活 ✓、`2*resize2x` ✓、warp 方向 ✓、res/mask ✓、embt 位于 cat 第 193 列 ✓。
- 另发现：ckpt 的 embt 输入列权重**恰好全 0** → embt 惰性；t 只通过 interp 的 `t/net_t` 流缩放起作用。

### 3.4 用户实测发现的 2 个合成/倍率 bug（v3.1 修复）

1. **颜色偏白：interp.frag 把 mean 加了两次**。
   参考是 `mask*warp(img0−mean) + (1−mask)*warp(img1−mean) + mean + res`；
   我们 `interp.frag` 的 ifnet 分支 warp 的是**全彩原图** uPrev/uCur，却又 `+ mean + res`。
   warp 是线性的、`mask+(1−mask)=1` → 参考等价于 `mask*warp(img0) + (1−mask)*warp(img1) + res`，
   **mean 应抵消**。多加了 mean（约 0.3~0.5）→ 整体发白。
   修复：去掉 `+ mean`（`imgt = mr.x*w0 + (1−mr.x)*w1 + mr.yzw`）。
   （verifier 之前的 PSNR 102.96dB 是用 dump 的 flow/mask/res 按参考公式在 Python 里重算的，
   没有覆盖 interp.frag 自身的公式 → 这一处漏验。）
2. **帧数不对：DDA 采集下自适应倍率恒为 2x**。
   `main.cpp` 自适应用 `capture.source_fps()`，但 DDA 路径该值恒为 0 → `frames` 停在默认 2。
   源帧 60fps 时碰巧对（60×2=120），开 RE9 后源帧掉到 ~17.5fps 时仍 2x → 只输出 35fps
   （应为 120/17.5≈7 → clamp 4x → ~70fps）。
   修复：`source_fps()<=1` 时用抓帧间隔 EMA（`ema_dt`）兜底算有效源帧率（与 `set_timing` 的
   DDA 兜底一致）。

> 实机现象（RE9，Arc 140V）：桌面阶段 60→120fps 正常，[perf] 光流 7~8ms；
> 进游戏后源帧 ~17.5fps、GPU 被游戏占 ~89%，[loop] 等栅栏 ~24ms。修完倍率后 17.5fps 源 → 4x ≈ 70fps。

3. **半像素采样偏移（画面发虚）**：`interp.frag` 的 warp 用了 `vec2(p) + flow`（`p` 是像素索引），
   而纹理坐标的 texel 中心是 `(i+0.5)/W` → 等于采样在 `p+flow−0.5`，整幅偏半像素。
   后果：静止画面也被双线性平均糊掉（零光流 figures 模拟 PSNR 仅 27.3 dB；高频 24 dB）。
   修复：ifnet warp 用 `gl_FragCoord.xy + flow`（gl_FragCoord 即 p+0.5）；
   非 ifnet 的 prev 采样改为 `(prev_pos + 0.5) * inv`（`prev_pos` 仍按索引坐标查光流图）。
   修复后模拟 PSNR 回到 ~152 dB。
4. **合成帧时间 t 默认基值错（0.5→应 0）**：`synth_t_base_` 默认 0.5 → `t = 0.5 + (i+1)·display/src`：
   2x 时 t=0.95（ifnet 因 embt 惰性+`fk=(1,1)` 碰巧=中帧；但块匹配分支几乎不插值）、
   4x 时 t=[0.75,0.95,0.95] → 第 3 个合成帧重复、第 1 个其实是伪中点。
   修复：默认基值改 0 → 2x: t=0.5；3x: 1/3, 2/3；4x: 0.25, 0.5, 0.75。
   `--synth-t` 现在只作相位偏移。
5. **3x/4x 的流缩放基准不对**：embt 通道权重全 0（惰性）→ 网络输出永远等价于 t=0.5 的中帧；
   目标时间 t 的流应从 t=0.5 流场按 `flow0(t)=flow0(.5)·2t`、`flow1(t)=flow1(.5)·2(1−t)` 缩放。
   之前用 `net_t`（首个合成帧时刻，如 4x 的 0.25）当基准 → fk 整体偏大（4x: (1,1),(2,.667),(3,.333)）：
   第 1 个合成帧实际显示的是中点、时序错乱。
   修复：`fk = (clamp(2t), clamp(2(1−t)))` → 4x: (.5,1.5),(1,1),(1.5,.5)；3x: (2/3,4/3),(4/3,2/3)；
   2x 仍是 (1,1)（不变）。

### 3.5 “帧率不对”的真相：WGC 窗口采集 vs DDA 全屏（v3.2）

- 日志里的 `[capture] 新帧` 是**被消费（渲染）的帧数**（`grabbed_` 只在 `WaitCopy()` 里 ++），
  **不是源帧率**。`[capture] 源帧累积`（AccumulatedFrames）才是独立参考：慢态 6~7×19.5/s ≈ 110~130 次桌面更新/s
  → 桌面/游戏大概率仍在 40+fps 更新，只有我们的 pipeline 是 ~19 对/s。
- 对比历史日志：**旧配置 `capture=wgc`（抓 RESIDENT EVIL 窗口 1282×759）+ `mult=2` + 无 ifnet**
  → 源 ~54fps → 2x **~107~112fps**；后来 config 被改成 `capture=dda`（全屏 1920×1080）+ ifnet + 自适应倍率
  → 每对 GPU 成本约 ×5~6（像素 2.13×、ifnet +7ms、慢时自适应还升到 4x 又放大 present 阻塞）→ 只剩 17.5~19.5 对/s。
  ⇒ **RE9 场景用 WGC 窗口采集**：`capture=wgc` + `window=RESIDENT EVIL` + `mult=2`。
- 审计发现的修复（v3.2）：
  1. **WGC 零拷贝释放竞态**：present CB 的 `interp.frag` 也采样 `uCur`（采集池纹理），
     原来只等 compute fence 就 `ReleaseTexture`/改描述符 → 可能撕裂/错帧。新增 `TryRetirePresent()`
     （等 present fence 完成）后再释放 / `SetSlotTexture`。
  2. **自适应倍率在 DDA 下自指**：DDA 无源帧时间戳（`source_fps()=0`）→ 以前用抓帧间隔 EMA 反推，
     慢→EMA 大→4x→present 更多→更慢 的正反馈。现在：没有可信源帧率时**固定 2x**；WGC 用真实 source_fps。
  3. `alpha 255→254`（与注释一致：让 DWM 继续合成被盖住的游戏）；`hide=1` 现在真生效；
     `present=immediate` 日志不再误报 FIFO。
     （**v9 已推翻**：WGC CreateForWindow 下 alpha255 不影响采集，默认改回 255；见 §7.2 / `OPT_PRESENT.md`）
  4. 新增诊断：`[ddastat] DDA 新画面 N 次/2s（被消费 M 次）/ 累计平均 AccumulatedFrames`、
     `[fence] 抓前(等槽c)/渲前(等槽r)` 拆分。
- 4x 的每对 present 开销（`单帧` 14~23ms）显著高于 2x（0.3~0.5ms）→ 用户主场景固定 `mult=2`。

---

## 4. 性能优化（Arc 140V，GPU 空闲；--repeat 3~5 中位）

**基线**（GLM 原版卷积内核 + 全部正确性修复）：**33.2~33.4 ms/推理**
（prep 0.19 | enc 3.3 | dec4 4.0~5.3 | dec3 6.2 | dec2 7.2 | dec1 9.0~10.1 | out 0.01）
总 MAC ≈ 1.64 GMAC（3.3 GFLOP）→ 平均 ~55 GMAC/s；最好层 ~100 GMAC/s；nofill 诊断下界 5.71ms。

| 版本 | 改动 | 总耗时 | 分阶段（enc / dec4 / dec3 / dec2 / dec1） |
|---|---|---|---|
| baseline | GLM T=1 内核（每 wg 1 tile，运行时整型除法，权重读不合并，C 每段回 shared） | 33.4 | 3.3 / 4.8 / 6.2 / 7.2 / 9.5 |
| conv-v1 | mode 外提 + 常量除法；B 合并读 + column-major sB；C 常驻寄存器；sA/sB 双缓冲 1 barrier/段；逐 lane 预计算；手写展开 | 13.58 | 1.52 / 1.79 / 2.61 / 2.32 / 4.61 |
| conv-v2 | 紧凑 convt（按输出像素奇偶类重排，K 16Cin→4Cin，跳过乘零，数学等价） | 12.33 | 1.41 / 1.92 / 1.58 / 1.83 / 4.10 |
| conv-v3 | conv 单源专用循环（off/per 常量、像素基址循环外预计算；32/36 层走此路径） | 12.01 | 1.52 / 1.82 / 1.94 / 2.14 / 3.73 |
| conv-v4 | `&&` 短路→整型 mask；f16 直接 load/store（去 FConvert）；B 地址增量 | 11.28 | 1.21 / 1.85 / 1.84 / 1.87 / 3.52 |
| **最终（v4 + split-K）** | 延迟受限层按 S 拆 K 并行 + f32 部分和 reduce；`kSplitKDefault` 表 | **9.0~9.2** | 0.63 / 0.39 / 1.82 / 1.76 / 3.45 |

**split-K**（`shaders/ifnet_conv.comp` + `shaders/ifnet_splitk_reduce.comp`）：
- K 的 segment 按 S 均分 → dispatch z 维 = S（`gl_WorkGroupID.z` = split 序号），A/B 填充不需要变；
- 每个 split 把 f16 部分和写 f32 缓冲区 `[split][pixel][Cout]`（`binding=10`，每槽 2.75MB）；
- 独立 reduce dispatch：Σ f32 部分和 → +bias → +residual → PReLU → f16 写 dst（确定性，无 atomic）；
- S 表（kIfrLayers 0..35）：`0 0 2 2 2 4 4 4 | 8 8 2 8 2 8 8 | 8 8 2 8 2 8 6 | 0 0 0 0 0 0 0 | 4 4 0 4 0 4 3`；
  约束 `S>=2 && segs>=S*8 && S*npix*Cout<=688128`，不满足自动回退 S=1；
  环境变量 `XMX_SPLITK=off|0|all=N|s0,s1,…` 可做 A/B（默认表不需要 env）。
- 收益：dec4 1.80→0.53、enc 1.28→0.86、dec3 1.85→1.69、dec1 3.66→3.38（`XMX_SPLITK=off` 11.25 → on 9.19）。
- 数值：split on/off 张量池 relL2 6.19e-3 / maxAbs 5.13e-3 / cos≥0.99985 / 无 NaN
  （只是 f16 累加顺序差异，f32 求和更准）。

**没走通的尝试（记录在案）**：T=2 tile 复用 B / NN=2 n 组复用 A（16.8~16.9ms，慢 45%——kernel 是
occupancy/latency 受限，更多累加器/共享内存降低驻留 wg 数，反而全内核变慢）；双缓冲/展开等已在
v1 里吸收。

**并行原型**：planar（通道优先布局 + halo 零填充 + 向量化 A/B 加载 + ColumnMajor coopMat）
最终 v8 = **8.61ms/推理**（`--repeat 3` 中位 8.61/8.47/8.88，单次最好 7.83），**已决定不合并**，split-K 版 9.0ms 留在主项目；
详见 `docs/PLANAR_PROTOTYPE.md`。（旧版本写的 9.6ms 是较早原型值。）

**live 验收**（`--ifnet`）：渲染 **60.0fps → 输出 2x 120.0fps**；`[perf] 光流 ~10ms`（推理）+ 合成 0.24ms。
`ifnet=0` 块匹配路径不受影响：60.0→120.0fps，光流 3.8 + XMX 0.85 + 合成 0.37 ≈ 5.0ms。

**测量注意**：GPU 被游戏/桌面占用时数据会失真（同一代码可 30ms↔230ms）；用
`tools/gpu_bench.py`（带共享锁、GPU 空闲检查、`--repeat N` 取中位）测；<5% 波动属噪声
（GUI 常占 ~9% GPU）。

---

## 5. 剩余瓶颈 / 后续方向

- 现在 dec1 段 3.4ms 最重（dec1_in 0.78、rb1 0.63、rb3 0.56、rb5 0.55），dec3/dec2 各 ~1.8ms。
  全内核已偏 latency/occupancy 受限（nofill 下界 5.71ms 占了 ~一半）。
- ~~planar/halo 向量化~~：原型最终 v8=8.61ms，**已决定不合并**（见 `docs/PLANAR_PROTOTYPE.md`）；
  剩余方向：进一步减小指令数、降低寄存器/共享内存占用以提 occupancy；或把 `dec1` 的 4 层再拆分/融合。
- 已试过明确负收益：T=2/NN=2 复用（见 §4）。

---

## 6. 复现与开关

> 本节是 **v3 GPU/XMX 路径** 的命令；当前默认 `npu=1` 的复现见 §7.2 / `README.md` §一（`--no-npu` 才会走 9ms 的 GPU ifnet）。

```powershell
# v3 GPU/XMX ifnet（--no-npu 回退）：约 9ms/帧对 → 60fps 输入 → 2x 120fps 输出
.\xmx_framegen.exe --monitor 0 --no-npu

# 切回 XMX 块匹配路径（~5ms/帧对）
.\xmx_framegen.exe --monitor 0 --no-ifnet
# 或 config.ini 设 ifnet=0

# 离线基准（启动后同步跑 5 次推理，打印分阶段/逐层耗时后退出）
# config.ini: bench=1
# 用 tools：py310\python\python.exe tools\gpu_bench.py --project xmx-framegen --repeat 3 --label mytest
```

日志：`[ifnet] 权重加载成功…` / `[ifnet] 5 条管线创建完成` / `[main] …IFRNet=on` 表示已走学习型插帧；
`[ifnet-perf]` 运行期分阶段（10 槽异步流水线会跨帧交错，仅看量级）；`[ifnet-bench]`（bench 模式）为干净数据。
`XMX_SPLITK=off` 可关 split-K 做对照；`XMX_DUMP_TENSOR=<path>`（bench 结束导出 tensor pool，调试用）。

---

## 7. Intel NPU 路径（v4 → v9；v4–v6 为历史 §7.1，当前见 §7.2）

> 本节是 NPU 路径的完整记录：**v4 同步 MVP** → **v5 异步 depth=3**（`NPU_ASYNC.md`）→ **v6 延迟优化**
> （`LATENCY.md`，§7.1）→ **v7 窗口 resize 自动跟随 + 清理**（`RESIZE_FIX.md`、`CLEANUP.md`）→ **v8 延迟/丝滑优化**
> （`OPT_P0.md`、`OPT_PACING.md`、`OPT_QUALITY.md`）→ **v9 NPU 异步 + t-mode3 + alpha255（§7.2）**。
> 默认组合：`ifnet=1, npu=1, lag=2, present=fifo`（main/release 同一 exe `87EE4E23…`；v10 = v9 简化版）。

**为什么**：GPU 版 IFRNet 在游戏负载下 12.1ms/对 × ~35 对/s ≈ **42% GPU 时间** → 游戏从 ~54fps 掉到
~34.5fps（WGC+ifnet 实测，v3.2 日志）。XMX 只是同一块 GPU 的矩阵单元，省不掉；于是把整张 IFRNet
挪到 **Intel AI Boost NPU**（Core Ultra 7 258V）。

- **模型**：`weights/npu/ifrnet_nowarp_out4.xml/.bin`（112×64 全图，613 节点全 NPU 分配，含 GridSample×8）。
  输入 `img0/img1 [1,3,64,112]` f32 [0,1] raw RGB；输出 out4：`flow0/flow1 [1,2,64,112]`、
  `mask [1,1,64,112]`（**已 sigmoid**）、`res [1,3,64,112]`；flow 单位=网格像素 → ×(W/112, H/64)；
  mask/res 直用。**不要**再加 mean/sigmoid（npu-verify 反事实：多 sigmoid → 40.8dB，多 mean → 7.2dB）。
- **数据桥**：`ifnet_npuin.comp`（uPrev/uCur，与 `ifnet_prep` 同 uv 采样 → 2×3×64×112 f32，host-visible
  CACHED 常驻）→ `IfnetNpu::infer`（OpenVINO C API，host-ptr tensor 零拷贝）→ `ifnet_npuout.comp`
  （out4 → 现有 `ifnet_flow_image_`/`ifnet_mask_image_` RGBA16F 112×64）。之后 `interp.frag` 原样不动。
- **开关**：`config.ini npu=1` 默认；`--npu` / `--no-npu`；`npu=0` → 原 GPU/XMX ifnet；
  `ifnet=0`/`--no-ifnet` → 块匹配；模型/OpenVINO 缺失 → 打日志并回退 GPU ifnet。
- **数字**：纯 NPU 推理 2.4–2.5ms；**完整 NPU 桥 bench 4.00ms**（npuin 0.33 | NPU 3.33 | out 0.33）；
  GPU ifnet bench 9.3–11.1ms → **2.3–2.7×**；
  live（DDA 桌面 mult=2）：`IFRNet=on(NPU)`，渲染 60fps → 2x **120fps**，`[ifnet-npu] 推理 avg 3.1ms`；
  启动 `compile_model("NPU")` 一次性 1.5–1.8s；`[npu-bench]` 独立自测 2.01ms（n=100）。
- **验证**：C++ NPU out4 vs pyov Python 同 IR **逐位一致**（max abs diff=0）；out4 语义/缩放/符号独立验证
  （`tmp/npu-verify/REPORT.md`：恒等式口径 123dB；1080p 合成 68–69dB vs fp32 参考；flow 平移真值 29.24dB）；
  `--no-npu`、`--no-ifnet`、bench、缺失回退各模式矩阵验过。
- **v5：异步流水线（`NPU_ASYNC.md`）**：同步桥在**真游戏 GPU 重载**下塌了 —— 开局 60→120 正常，之后
  `npuin 提交→fence` 1.4→11→20–44ms → 20–30 对/s（`diag=1` 只采不渲染源 56–62fps，游戏本身 60）。
  改成 `RenderPair` 拆 Start/Finish 的 depth=3 pending FIFO：Start 录并提交 CB1（npuin+prev copy）**不等**；
  Finish 取 2 次调用前的 pending 对（等 fence 通常 0ms）→ infer → CB2 → acquire → present。
  `XMX_NPU_DEPTH=1..4`（默认 3）、`XMX_NPU_SYNC=1` 回同步做 A/B。**DDA 桌面**：CB1 wait 4.5–5.5→**0.00ms**，
  60→120fps；**RE9 真游戏**（WGC 1282×759, mult=2）：**60→120fps**（48s/24 窗口平均 ~56 对/s→111fps，
  峰值 62→124；偶有 45–55 的窗口）；对比同步 20–30→40–60、GPU-ifnet 34.5→69。
  depth=4 更差（age 43→77ms，40 对/s）→ 用 3。
- **GPU 占用（真游戏，async）**：**3d 2.9% + neural(NPU) 16.9%**（"GPU Engine" 计数器把 NPU 算 neural 引擎；
  之前误读的 16–20% "GPU" 其实是 NPU）。游戏 `FrameRate=Max60`（锁 60，`FrameGeneration=Off`）且单独 94% GPU；
  在更重的场景（GPU 更满）会掉到 43–49 对/s。
  无 OV compile cache；**v7 起** NPU 成功时不预建 GPU ifnet 回退资源（按需创建，= −76MB；见 `CLEANUP.md`）；v5 的 depth=3 延迟 +2 对（~33ms）——
  v6 早 Finish 生效后快时 +1 对（≈16.7ms），忙时仍 depth=3（见 §7.1 / `LATENCY.md`）。
- 资产：`openvino/`（10 DLL，121.2MB，NPU-only 子集）；exe 启动时 `LoadLibraryExW` 动态加载
  `openvino_c.dll`（不静态链接；缺 DLL 自动回退）。

### 7.1 延迟优化（v6，`LATENCY.md`）

v5 的异步流水线把吞吐修好后，延迟链是：**config `lag=3` ⇒ 滞后 2 源帧 ≈33.3ms** + async depth=3
（Start→Finish 隔 2 对 → ~33ms）+ infer 3.3ms + 末帧留给下次 present（+16.7ms）→ ~85–100ms。
（口径：`main.cpp` 里新帧编号=pipeK−1、被渲染帧 `r=pipeK−lag` ⇒ 滞后 **`lag−1` 源帧**；v5 的 config 是 `lag=3`。
v6 才把 config 改成 `lag=2` ⇒ 滞后 1 源帧≈16.7ms；`lag=1` 会 c==r 槽冲突卡死，未修。）
v6 做了 4 件事（`xmx-framegen-lat` → 主项目，exe `8010CB43…`）：

1. **config `lag` 3→2**：滞后 2 源帧→**1 源帧**（33.3→16.7ms，**−16.7ms**；WGC 零拷贝不需要 lag 藏拷贝；实测稳）；
2. **动态早 Finish**：Start 后（+ Finish 后再补查一次）若最老 pending 的 CB1 fence 已 signaled →
   立刻 `FinishOneNpuPair`（快时有效 depth=2，省 ~16.7ms；忙时仍 `q_n>depth-1` 兜底 depth=3 不掉吞吐）；
   A/B：`XMX_NPU_NO_EARLY=1`；
3. **一对帧一次 present 完**（异步路径删掉 `pending_present_` 末帧延后，再省 ~16.7ms）；
4. **`[lat]` 打点**：WGC 帧 `SystemRelativeTime` → 本次真正 Finish 的那一对 → RenderPair 返回（present
   已发出），每 2s 打 avg/max。

**（v6 历史；v9 当前好窗 49–54ms / 慢窗 72–80ms）** 实测：**1920×1080 全屏**（游戏切了全屏，2.25× 像素）：`提交→wait` 从全 33–42 → **多数 17–25**（early 生效），
渲染 44.9–60 对/s → 90–120fps（重载窗口掉）；`[lat]` 平均 **54–142ms** / 最大 89–249ms。
`[lat]` 比按帧数推算多 ~70ms → 判断为 **WGC 源帧→Grab 的捕获延迟**（1282×759 窗口时反推 0–10ms，1080p 全屏
更大），所以绝对值随模式变，**同模式 A/B 才可比**（`XMX_NPU_NO_EARLY=1`/`lag=3` 各应 +~16.7ms）。
（**v9 已推翻该猜测**：好窗 gap −4.8ms、慢窗 +5.2ms → 不是 WGC 捕获延迟；见 §7.2）
在 1282×759 窗口下仍是 60→120（无 early 时 60.6→121 / 59.5→119）。
相对 v5（lag=3 + depth3 + 末帧延后）的预期收益：−33~−50ms（lag −16.7 + early Finish −16.7 + 末帧 −16.7）。
未做：`lag=1` 卡死未修（c==r 槽冲突）；WGC 全屏交付延迟未量准。

### 7.2 v7 → v9 摘要（当前默认路径；证据见各报告）

- **v7**：窗口 resize/无边框切换自动跟随（`RESIZE_FIX.md`；20:28 真 WGC 实测 1682×1089→1920×1080，重建 4.39s，之后好窗 57–60fps）+ 代码清理（`CLEANUP.md`；NPU 成功不预建 GPU ifnet 回退）。
- **v8**：WGC 有界 drain（`OPT_P0.md`）+ `[grab] gap`/`[pace]`/`[lat]` 口径修 + 真实源时间戳 t + 低帧保护 15/18.5（`OPT_PACING.md`）+ 画质 A1/A2/A3（`OPT_QUALITY.md`，A5 默认关）+ **早 Finish 默认关**。
- **v9**：NPU 异步（staging out4 + `ov_infer_request_start_async`，epoch 7.9→1.9–3.2ms；`XMX_NPU_DEFER_PRESENT` 默认 auto：FIFO=1 / 非 FIFO=0，FIFO 下多 +1 对 ≈17–21ms 显示延迟、`[lat]` 不含）；`XMX_T_MODE=3`（2x：`t=1−D/T̄`，修正 opt8 的 `SynthTBase` 代数 bug）；`XMX_OVERLAY_ALPHA=255` 默认（DWM GPU 7.1–7.7%→1.7–1.9%）；`present` 默认仍 FIFO，immediate 可选（重载场景可试，撕裂风险）。默认组合 `ifnet=1, npu=1, lag=2, present=fifo`，exe `FF6F56B7…`。
- **v9 当前实测（1080p WGC）**：好窗 source 57–60 → 57–60 对/s（输出 115–120），`[lat]` 49–54；慢窗 46–51 对/s（输出 92–103），`[lat]` 72–80，drain 丢 14–23/2s（源率仍 56–59；FIFO present ↔ WGC backlog 正反馈）。`[lat]` 口径：源帧时间戳 → RenderPair 返回，不含 defer 1 对与 scanout；真显示好窗 ≈66–75ms。`present=immediate` 好窗 fps 持平、`[lat]` ~51–53，慢窗未完全消失。
- 当前默认表/证据：`README.md` §一、`MERGE_V9.md` §2.5/§4、`V9_BUDGET.md`（workspace `tmp/xmx-offload/`，后续可归档进 docs/history）。
