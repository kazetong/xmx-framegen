# IFRNet 数值验证报告（verifier）

> **历史快照（原文 GPU/XMX v3 时代，2026-12-16）** — 结论仅代表当时版本；**当前 = v9，见 `README.md` §一**。
> 本文旧默认/旧 exe 已过时：GPU/XMX v3 数值验证；当前默认 v9 为 IFRNet on NPU；`t0`/fk 约定已被 v3.4 取代。保留作证据，勿按本文配当前版本。
> 引用时注意：① 文中「`t0` / `t` 多合成帧近似」的约定已被 v3.4 取代（`fk=(clamp(2t), clamp(2(1−t)))`，
> 见 `docs/IFRNET.md` §3.4 / `tools/verify_interp_mean.py`）；② 文中 `XMX_IFNET_DUMP` / `DumpIfnet()` 在当前主项目已无
> （GPU dump 验证不可复现）；`xmx-framegen-verify*` 副本与 `tmp/ifnet_gpu_dump_*` 已删，命令里的
> `--project xmx-framegen-verify` 已不可用。

工具：`tools/verify_ifnet.py`（workspace 根）。
dumps：`tmp/ifnet_gpu_dump_verify`（verify 修复版）、`tmp/ifnet_gpu_dump_opt`（verify-opt，conv-opt v4 的 `ifnet_conv.comp`）。
原始输出：`tmp/verify_ifnet_final.txt`、`tmp/verify_ifnet_final.json`。

## 0. 一句话结论

- **导出权重/层表 完全忠实**：`ifrnet_f16.bin` ↔ `IFRNet_Vimeo90K.pth` 逐元素 f16 位一致（4,959,864 个 f16，0 mismatch）；
  用 bin+层表按 `RecordIfnet` 重建的 PyTorch 前向（`ExportNet`）与「同 f16 权重的参考模型」误差 **恰好 0**。
- **发现并修复 4 个真问题**（均已在 verify 副本 / 主项目 验证）：
  1. `RecordIfnet` decoder lambda：`ftC=CoutUp-4; p.a1[1]=CoutUp` → 应为 `prevUp-4 / prevUp`（dec3/2/1 的 ft 通道窗口错）。
  2. `ifnet_warp.comp` mode1：`sample4(pc.a1.z + 0*pc.a1.w, …)` / `sample4(pc.a2.x, …)` 少 `+ c` → warp 特征 72 通道全是通道 0..3 重复。
  3. encoder `enc{N}_2` 读写的同一 dst（in-place，跨 workgroup 无同步）→ data race；用 `enc_tmp` 中转。
  4. mean 归一化：参考是 **6 通道全空间单一标量**，我们原来是 **逐通道 8bit 均值** → 改为标量 16bit 定点（×65536）。
- 修完后 GPU 输出与参考一致：合成图 **PSNR 102.96 dB**（合成帧上有内容输入；参考图范围 [0.153,0.847]），flow 误差 mean 0.0008 网格px。
- conv-opt v4（12.45ms） vs 修复版基线（34.60ms）：合成图 **PSNR 107.56 dB**，flow max 0.0234 全分辨率px（=0.00139 网格px），mask max 4.9e-4 → f16 级数值等价。
- `embt` 在该 Vimeo90K checkpoint 里 **权重全 0（惰性）** → 运行时 t0=0.9~0.95 对网络输出无影响；t 只通过 interp 的 t/t0 流缩放起作用。

## 1. 导出一致性（[0] / [1] 节，`verify_ifnet.py --sections 0,1`）

- bin：4,959,864 f16（9.46 MB）；json 36 层 == header 36 层，offsets/Cin/Cout/kind 一致、连续、层序 == `RecordIfnet` 的 layerIdx。
- ckpt 104 个 key 恰好各用 1 次（w/b/prelu 全对）。4 个 ConvT 层 slope 全 1.0（恒等 = 参考「ConvT 后无激活」）；4 个 rb5 的 PReLU == `rb.prelu.weight`。
- 结构对照：**ref(f16 权重, fp32) vs ExportNet(f16 权重, fp32) 全 0**（flow0/flow1/mask/res/pred）。
  覆盖：权重布局、层序、convt 无激活、ResBlock 残差/PReLU 位置、encoder 共享、warp 方向/符号、
  `2*resize2x` 累加、输出头 4 项、embt 通道 (193ch 最后一位) → 全对。
- 精度代价（5 个确定性 case，112×64；PSNR 相对 [0,1]）：

| case | B: f16 权重 (fp32 计算) | C: +f16 张量池 | D: 旧 mean(逐通道q8) | E: 新 mean(标量q16) |
|---|---|---|---|---|
| figures  | 97.92 dB | 94.02 dB | 65.74 dB | **94.00 dB** |
| smooth-shift | 100.20 | 95.04 | 81.40 | 95.55 |
| colorcast | 98.86 | 95.50 | 62.96 | 95.10 |
| noise | 53.43 | 53.85 | 41.49 | 52.14 |
| flat | 120.62 | 116.81 | 99.41 | 116.81 |

## 2. 约定核对

- **mean**：参考 `models/IFRNet.py:164-166` = `cat([img0,img1],2).mean(1).mean(2).mean(3)` → (B,1,1,1) 单标量。
  旧 prep：逐通道 q8 → 偏差（figures：pred max 0.0074 / mean 3.4e-4，flow0 max 0.053px，mask max 0.034；
  colorcast spread 0.47 时 flow0 max 0.41px；noise pred PSNR 48.6dB）。
  已修：mode0 `round(tex*65535)`、mode1 `total=acc[0..5]` 之和 → `m=round(total*65536/(6*npix*65535))` 写 acc[6..8] 同值、
  mode2/interp 读 `float(acc[6])/65536`。修后 figures PSNR 65.74→94.00dB（= f16 地板）。
  GPU 验证（真实输入）：GPU acc[0..5] 与 CPU `Σ round(grid*65535)` 一致到 ~2e-7（GPU UNORM sampler ~8bit 小数精度），
  aux[6..8]=32793 → mean=0.500381 == CPU prep 公式（Δ=0）。
- **convt 后激活**：参考 ConvT 是 convblock 最后一项、无激活；导出写 slope=1.0 的 PReLU，shader 统一套 PReLU 后恒等。✔
- **resize/flow 缩放**：shader 的 `src=(o+0.5)/2-0.5` bilinear == `F.interpolate(scale_factor=2, bilinear, align_corners=False)`（≤1.2e-7）。
  输出头 `flow=out1[0:4]+2*resize2x(upf2)` 与参考一致；网格流 × `(W/NW, H/NH)` == 参考
  `resize(up_flow, 1/scale)*(1/scale)`（scale=NW/W；1280×720 / 1920×1080 公式等价误差 0）。
  非 16:9 源时 x/y 缩放不同是 112×64(1.75:1) 网格重采样的正确逆映射（参考只支持单一 scale_factor）。
- **res**：`out1[:,5:8]` 原样加，mask=sigmoid(out1[:,4])；warp 方向（flow0→img0=uPrev）与参考一致（由 A 对照证明）。
- **embt**：`decoder4.convblock.0.0.weight[:,192]` **全 0（1728/1728）** → embt 0.3/0.7/0.9/0.95 输出 bit 相同。
  运行时 `t0=clamp(0.5+display_interval/src_interval, .05,.95)`：30fps@60Hz → 0.95，24fps→0.90，但**对网络输出无影响**。
  t 只通过 `interp.frag:57-64` 的 `t/t0` 流缩放：frames=2 时 fk=(1,1) = 参考 t=0.5 中间帧；
  frames≥3 的第二个合成帧把 flow0×t/t0、flow1×(1-t)/(1-t0)，mask/res 不缩放（参考里没有的近似，需要画质实验确认）。

## 3. 发现并修复的 bug（证据）

### BUG-1 vk_renderer.cpp `decoder` lambda：ft 通道窗口用错 (CoutUp→prevUp)
- `const int32_t ftC = CoutUp - 4; p.a1[1] = CoutUp;` → `ftC = prevUp - 4; p.a1[1] = prevUp;`
- 正确值 dec3: 72/76（原 48/52），dec2: 48/52（原 32/36），dec1: 32/36（原 4/8）；catC 本来就对（220/148/100）。
- dump 实证：`catflat[idx*196+c] == out4flat[4+idx*52+c] (c<48)` **误差精确 0**；正确公式 mean 0.095。cat 的 per 变 196 → 后面全乱。

### BUG-2 ifnet_warp.comp mode1：warp 特征丢了 `+ c`
- `sample4(pc.a1.z + 0 * pc.a1.w, …)`、`sample4(pc.a2.x, …)` → `+ c`。
- dump 实证：f0w 72 通道 = 通道 0..3 的 4 值精确重复 ×18；>4 的通道全丢。

### BUG-3 encoder in-place race
- `enc{N}_1` 和 `enc{N}_2` 都写 dst，第二层读 3×3 邻域 → 跨 workgroup 无同步。
- 修：`IfrTensors::enc_tmp = alloc(32*56*32)`；enc{N}_1→enc_tmp，enc{N}_2 从 enc_tmp 读→写 dst；下一级 src=dst。
- 修前 f0_1 与 emulator 已经 max 9.5e-4（本次运行恰好没炸），修前 dump 与参考差 flow 69px；修后回到 0.004 网格px 级。

### BUG-4 mean（见 §2）
- 修复前：GPU 输出 vs 参考 pred PSNR 65.7dB（figures）；修后 94.0dB（CPU 模拟）/ 102.96dB（真实输入 GPU dump）。

## 4. GPU dump 对照（verify 修复版，`tmp/ifnet_gpu_dump_verify`）

验证副本新增：`DumpIfnet()`（BenchIfnet 后，环境变量 `XMX_IFNET_DUMP=<dir>` 触发；`gpu_bench.py --project xmx-framegen-verify` 即可）。
落盘：`tensor_pool.f16.bin`（1.93M f16，含 img0/img1 f16 归一化网格输入 + 各层中间量）、`aux.bin`、`flow.rgba16f.bin`、`mask.rgba16f.bin`、
`frame0/1.bgra.bin`（dump 时用 vkCmdCopyBufferToImage 注入的确定性合成帧 1920×1080，frame1=frame0 平移(+6,+3)px；因为 BenchIfnet 抓屏纹理为空）、`meta.txt`。
注：desc_set_[0] 的 uPrev=prev_view_[9]（上一槽的帧），uCur=capture_view_[0] → 网络 img0=frame1、img1=frame0（已按此对参考）。

修完后（全部修复，真实输入）：
- **GPU vs 参考 fp32（同 112×64 网格输入）**：flow0 max 0.0043 / mean 0.0008 网格px；flow1 max 0.0038 / mean 0.0007；mask max 7.5e-4 / mean 2.1e-4；res max 5e-5；
  **合成图 max 5e-5 / mean 1e-5，PSNR 102.96 dB**。
- GPU vs ExportNet(f16 张量池, 同 f16 输入)：flow max 0.0645 全分辨率px (0.0038 网格px) mean 0.0102 (0.0006 网格px)；mask max 4.9e-4 mean 1.9e-4；res max 5e-5。
  (余差 = GPU coopmat f16 累加 + f16 池 + sampler 精度；修前是 flow max 69 全分辨率px / mask 0.52。)
- prep 累加和、mean、img0/img1 f16 值全部与 CPU 公式对齐（Δ 见上）。

## 5. conv-opt v4 数值等价（[4] 节，`--compare-dump tmp/ifnet_gpu_dump_verify tmp/ifnet_gpu_dump_opt`）

verify-opt = verify 副本 + 主项目 `shaders/ifnet_conv.comp`（hash F7F67098…，v4，含 compact convt）。
- 输入 img0/img1 一致（同一合成帧）。
- flow：max 0.02344 全分辨率px（0.00139 网格px），mean 0.00414（0.00024 网格px）。
- mask：max 4.88e-4，mean 1.05e-5；res 同量级。
- 合成图：**max 2.7e-5，mean 3.2e-6，PSNR 107.56 dB** → 数值等价（f16 级）。
- tensor pool：45 个张量中 19 个有差，worst d7_out(decoder1 out) max 1.46e-3；差异集中在 dec1/dec2 的 up/rb5（f16 累加顺序不同）。
- 计时（gpu_bench）：verify 修复版（原 conv shader）34.60ms；verify-opt v4 12.45ms。

## 6. 复现命令

```
py310\python\python.exe tools\verify_ifnet.py --emit-json tmp\verify_ifnet.json
# GPU dump（verify 副本）：
$env:XMX_IFNET_DUMP="<ws>\tmp\ifnet_gpu_dump_verify"; py310\python\python.exe tools\gpu_bench.py --project xmx-framegen-verify --label verify
# verify-opt：copy verify → 换主项目 shaders\ifnet_conv.comp → gpu_bench --project xmx-framegen-verify-opt
py310\python\python.exe tools\verify_ifnet.py --sections 3 --gpu-dump tmp\ifnet_gpu_dump_verify --compare-dump tmp\ifnet_gpu_dump_verify tmp\ifnet_gpu_dump_opt
```

## 5b. split-K 版（当前 xmx-framegen-splitk 5 文件）数值验证

副本 `xmx-framegen-verify-splitk` = verify 副本 + 当前 splitk 的 `ifnet_conv.comp`(v4+split)、`ifnet_splitk_reduce.comp`、
`vk_renderer.cpp/.h`、`build-mingw.ps1`，并重新加上 DumpIfnet + enc_tmp（splitk 当前版已含 enc_tmp / prevUp 修复）。
dump：`tmp/ifnet_gpu_dump_splitk2`（split 默认表 ON）、`tmp/ifnet_gpu_dump_splitk2_off`（同 binary + `XMX_SPLITK=off`）。

- **split ON vs PyTorch 参考（真实输入）**：flow0 max 0.0035 / mean 0.0006 网格px；flow1 max 0.0037 / mean 0.0006；
  mask max 7.4e-4 / mean 2.1e-4；**合成图 PSNR 104.21 dB**（修复后基线 102.96 dB；split 的 f32 partial 反而略准）。
- **split ON vs OFF（同 binary，`XMX_SPLITK=off`）**：flow max 0.0664 全分辨率px（0.00387 网格px），mean 0.00837；
  mask max 4.88e-4 mean 1.28e-5；**合成图 max 3.05e-5 / mean 3.34e-6，PSNR 107.08 dB**；
  tensor pool: 45 中 41 个有差，worst d7_out max 4.40e-3、d7_t5 2.50e-3、d4_t1/d4_t3 1.47e-3。
- **split OFF（同 binary）vs verify 修复基线**：PSNR 107.56 dB、flow max 0.0234，与 verify-opt v4 完全一致 → conv 优化本身等价。
- 结论：split-K **数值等价可接受**（PSNR>106dB vs ON/OFF，略优于基线对参考）；与 splitk-opt 自报 tensor-pool relL2 6.19e-3 同量级。
- ⚠️ 旧快照 `tmp/splitk-v3-merged`（00:38）的 `ifnet_splitk_reduce.comp` 有 bug：`step = 线程数*4` 但 host `rwg=ceil(total/1024)`
  → 只写了 1/4 输出（实测 split ON vs OFF：flow max 5.74 全分辨率px、PSNR 67.63 dB、d4_t1 max 0.5）。
  当前 splitk（00:39 起 `step = 线程数`）已修；**合并时务必确认 reduce shader 是新版（hash A8205CE6…）**。

## 7. 遗留/建议

- mean 已修；建议保留「标量 16bit 定点」写法（比 8bit scalar 误差更小）。
- `t/t0` 多合成帧近似、`frames≥3` 的 mask/res 不缩放：超出参考语义，需要画质评测。
- 采样域：参考 scale_factor<1 时 mean 用全分辨率原图；我们用 112×64 采样网格。figures 放大到 1280×720 对比：
  full-res scalar 0.5474 vs grid scalar 0.5476（Δ2e-4），perchan Δ~1.8e-3 → 可忽略。
- GPU 采样器（UNORM 8bit 双线性）与 F.interpolate 有 ~2e-4 的采样差（acc 和差 ~50/2.4e8）→ 这是硬件行为，不是 bug。
- 建议 splitk / planar 等后续变体：沿用本 dump 流程做 A/B（`--compare-dump`）；splitk-opt 的 dump A/B 如果格式一致可直接比。
