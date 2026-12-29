# QRES_EVAL — IFRNet NPU 流场分辨率档评估

时间：2026-12-18 23:52 → 2026-12-19 00:05（Asia/Shanghai）
范围：只写 `xmx-framegen-qres/`（+ `tmp/` 临时脚本）。没有改 `xmx-framegen/`（main）和 `xmx-framegen-qedge/`；没有 kill 用户游戏。

## 0. 结论（先看这里）

- **四档都全量放 NPU**（OpenVINO `placement={"NPU":1061}`，`EXECUTION_DEVICES=["NPU"]`），无 CPU 节点。
- **NPU 中位耗时全部 ≤ 8 ms**：112×64 = 2.95，168×96 = 4.70，176×96 = 4.76，224×128 = 6.46 ms（n=50）。
- **边缘 PSNR 增益（3 个有 GT 的 case 等权平均，vs 112×64）**：168×96 **+5.02 dB**，
  176×96 **+4.73 dB**，224×128 **+7.27 dB**。整幅分别 +5.31 / +4.24 / +7.45 dB。
- **按事先门槛（中位 ≤8 ms 且边缘加权 PSNR ≥ +1.5 dB）三档升级都过线。**
  - **主推 176×96**：4.76 ms 中位、+4.73 dB 边缘增益，输入/输出同为 176×96，集成最简单；
    但它在 `cross53`（准星/方块）单例只 +1.67 dB，属于压线，shader 变体 +1.56 dB。
  - **224×128 是画质优先档（可行）**：6.46 ms 中位、+7.27 dB 均值，`cross53` +8.18 dB，
    所有 case 都宽裕过线；代价是 buffer×4、最大 8.21 ms（门槛只卡中位），且 `roll85` 反而
    比 176 低（33.44 vs 34.97 dB），平均优势主要来自 `cross53`。
  - **168×96 不建议**：输入 168×96 → 输出 **176×96**（ceil 链）两套网格，集成要区分 in/out
    两套尺寸；`cross53` 边缘增益只有 **+0.90 dB**（<1.5）；与 176×96 同 out grid、同耗时
    （4.70 vs 4.76 ms，噪声内），没有理由多付这个复杂度。
  - 如果不改 main，保持 112×64 即现状；本次**没有做** main 集成。
- **embt/t 条件化：当前不可行，未做重训。** 不是导出或 NPU 不支持：
  `decoder4.convblock[0][0]` 的 embt 输入列权重（`[192,193,3,3]` 第 192 列）**全为 0**
  （max_abs 0、sum_abs 0、nonzero 0）。我实际导出了带 `embt` 输入的 3-input ONNX 并放上
  NPU：全量 NPU、能编译能跑，但 t=0.25 / 0.50 / 0.75 输出**逐位相同（maxdiff=0.0）**。
  要真正条件化必须重新训练/微调得到非零 embt 权重的 checkpoint 再重导。

---

## 1. NPU 耗时（bench）

### 1.1 运行条件与锁

```
pyov\python\python.exe xmx-framegen-qres\tools\npu_res\npu_bench.py --iters 50 --allow-busy --wait-idle 0
```

- 用户游戏 **SB-Win64-Shipping PID 10640** 全程在跑（23:03 启动），测前 `probe_gpu_busy()` = 83.3%，
  测中约 84%，测后 85.5%。`npu_bench` 默认会 `wait_idle` 等 GPU 空闲（2400 s），再用
  `wait_gpu_idle` 四次重试后拒绝；我没有杀游戏，也不可能等到空闲。因此按工具现成开关用了
  **`--allow-busy --wait-idle 0`**，并在整个 4 档测量期间持有 **`tmp/gpu-bench.lock`**
  （`gpu_bench.acquire_lock` / `release_lock`，测前测后 `lock exists=False`，无其他 owner）。
- **这是“游戏负载下”的 NPU 数字**，不是安静桌面数字；若需最终对外口径，应在游戏空闲时用同一
  脚本再跑一遍。两轮（n=30、n=50）互差 ≤0.2 ms（见下表），至少在本机负载下稳定。
- n=50 那轮是 canonical，写入 `build/npu-res/bench.json`；runtime 用
  `req.infer({0: img, 1: img})` 的墙钟（包含 OV 自己把 f32 输入转设备/内部 fp16），**不是 app 的
  C API 异步路径端到端**；compile 4 s 左右只发生一次，不计入中位。
- 小修：`EXECUTION_DEVICES` 在 OpenVINO 返回的是字符串 `"NPU"`，前一班脚本 `list(dev)` 会写成
  `["N","P","U"]`。已改成 `["NPU"]` 后重跑（数值未受影响）。

### 1.2 主表（n=50，`bench.json`；median / mean / min / p90 / max，ms）

| tier（输入 W×H） | 实际 out grid | n | median | mean | min | p90 | max | compile(s) | 设备 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---|
| 112×64（基线） | 112×64 | 50 | **2.954** | 2.991 | 2.191 | 3.603 | **3.953** | 4.46 | NPU |
| 168×96 | **176×96** | 50 | **4.696** | 4.873 | 4.091 | 5.761 | **7.548** | 3.98 | NPU |
| 176×96 | 176×96 | 50 | **4.758** | 4.891 | 4.140 | 5.560 | **6.300** | 4.17 | NPU |
| 224×128 | 224×128 | 50 | **6.464** | 6.523 | 5.641 | 7.342 | **8.214** | 4.09 | NPU |

复现（n=30 那轮，`npu_bench.log`）：median/max = 112: 3.02/4.30，176: 4.77/5.75，
168: 4.85/5.85，224: 6.25/7.83 ms。两轮接近，说明数字在本机此负载下可重复。

说明：168×96 的输入 tensor 是 `[1,3,96,168]`，但输出 4 个 tensor 是 `[1,C,96,176]`
（ceil 链：168→84→42→21→11，×16=176），`ir_meta.json` 的 inputs/outputs 同样如此。
**168 档不能当成 176 档的输入。**

### 1.3 out4 物证

npu_bench 已写 `build/npu-res/out/<tier>/<case>_out4.bin`（16 个，float32，顺序
flow0 2 平面 | flow1 2 | mask 1 | res 3，逐平面 `H×W` 行主序）。与对应 fp32 ref 比：
最大绝对差 112: 0.0119，168: 0.0254，176: 0.0219，224: 0.0432；无 NaN
（都是 fp16 IR 正常量化误差）。**正式 PSNR 表按要求用 fp32 refs**；另用 NPU 实际 fp16
out4 重算，结论不变（§2.4，`psnr_npu.json`）。

---

## 2. PSNR 评估

### 2.1 口径（与 main 真实 shader 对齐）

- **输入缩放**：640×480 RGB(float, [0,1]) → tier 输入网格，bilinear、`align_corners=False`、
  antialias=False（与 `export_tiers.resize_pair` 的 `F.interpolate` 完全一致）。GT 不缩放。
- **mean**：不手动减。`wrap_tier.py` 的 wrapper 在 graph 内对 6 通道（img0+img1）求标量 mean
  再减（`wrap_tier.py:57-59`），refs 的 img0 是 raw RGB；合成本身也不额外加 mean —— 对
  raw 图像 warp 时 `mask+(1-mask)=1`，等价于 `mask*warp(img0-mean) + (1-mask)*warp(img1-mean)
  + mean + res`（`interp.frag:80-83` 的注释同义）。
- **flow 单位**：模型输出是 **out-grid 像素**。全分辨率 flow = flow × `(640/NW, 480/NH)`，
  `NW,NH` 用**实际 out grid**（168×96 档因此是 640/176、480/96）。
- **放大**：flow/mask/res 用 bilinear 从 out grid 插到 640×480（半像素中心对齐，
  `align_corners=False` 规则），与 `interp.frag:53-55` 的 `texture(uFlowRef, uv)`、
  `uv=gl_FragCoord.xy/size` 的 GL 双线性语义一致。
- **warp**：`x_src = x_pixel + flow_full`，双线性 + clamp-to-edge；等价于
  `texture(uPrev, (gl_FragCoord.xy + flow)/size)` + LINEAR + CLAMP_TO_EDGE。
  我用 torch `F.grid_sample(align_corners=False, padding_mode='border')` 做了独立交叉验证：
  112/176 两档与 numpy 实现的 max |diff| = 7.2e-6 / 6.9e-6。
- **t=0.5**：flow 时间权重均为 1；mask odds 重加权 `log((1-t)/t)=0`，恒等。
- **两种合成结果**（都算，主表用 `ref`）：
  - `ref`：`clamp(mask*warp(img0) + (1-mask)*warp(img1) + res, 0, 1)`（纯参考公式）。
  - `shader`：再加 `interp.frag` 的 A1 局部 clamp（逐通道 clamp 到 `[min(w0,w1),max(w0,w1)]`）
    和 A3 静态早退（`|f1-f0|<=0.003` 或 `max(|flow0|,|flow1|)<0.5px` → 直接输出当前帧）。
    没模拟 RGBA16F 纹理量化。
- **PSNR**：`10*log10(1/MSE)`，RGB ∈[0,1] 全通道。
  - **整幅**：640×480 全部像素。
  - **边缘加权**（主边缘口径）：权重 = GT 亮度 Rec.601 的 Sobel 梯度模长（归一化到单位阶跃=1），
    `MSE_w = Σ w·err² / (3·Σw)`；GT 定义、四档共用同一权重。
  - **edge-band**（稳健性）：GT Sobel > 0.10 的像素再膨胀 1 px，在该 mask 内算普通 PSNR。
  - 表中 PSNR 是 3 个 case（roll42 / roll85 / cross53）的**等权平均**；每个 case 640×480。
- 3 个 case：`cases_eval.npz`；roll42=(4,2)px roll、roll85=(8,5)px roll（GT=原图），
  cross53 是解析 AA 准星(2px 线)+44×88 方块(2px 白边) 平移 (5,3)px、GT 为中间位置
  (2.5,1.5)px。**合成场景，不是游戏实帧**；PSNR 只用于相对排序。

### 2.2 主表（fp32 refs，3-case 等权平均；Δ 为 vs 112×64）

| tier | NPU median (ms) | 整幅 PSNR (dB) | 边缘加权 PSNR (dB) | Δ整幅 | Δ边缘 |
|---|---:|---:|---:|---:|---:|
| 112×64 基线 | 2.954 | 31.246 | 21.628 | — | — |
| 168×96 (out 176×96) | 4.696 | 36.557 | 26.646 | +5.311 | **+5.018** |
| 176×96 | 4.758 | 35.481 | 26.354 | +4.235 | **+4.726** |
| 224×128 | 6.464 | 38.697 | 28.898 | +7.451 | **+7.270** |

### 2.3 分 case 边缘加权 PSNR（括号内为 vs 112×64 的 dB 增益；fp32 refs）

| case | 112×64 | 168×96 | 176×96 | 224×128 |
|---|---:|---:|---:|---:|
| roll42 | 27.109 | 30.364 (+3.255) | 29.375 (+2.266) | 32.024 (+4.915) |
| roll85 | 24.728 | 35.630 (+10.902) | 34.972 (+10.244) | 33.440 (+8.712) |
| **cross53**（准星/人物边） | **13.046** | 13.945 (**+0.899**) | 14.715 (**+1.669**) | 21.230 (**+8.184**) |

读法：
- 三档升级的**均值**都满足 ≥+1.5 dB；但按**最贴近用户投诉的 cross53 单例**，168 只有 +0.90
  （不达标），176 是 +1.67（压线），224 是 +8.18（宽裕）。
- 224 的均值最高但不是每例最高：`roll85` 224 (33.44) < 168 (35.63) / 176 (34.97)。
  224 的平均优势几乎全来自 cross53 的 +8.18。
- 168 与 176 有同一个 176×96 的 out grid；168 在 roll42/roll85 的边缘值略高 (+0.99/+0.66)，
  但 cross53 低 0.77；差别不大，不值得承担 in/out 网格不一致的集成复杂度。
- 112×64 在 cross53 边缘只有 13.05 dB：高反差 1–2 px 的准星线/人物轮廓被 5.7× 双线性放大后
  必然发糊 + 亚像素错位 —— 与“准星/边缘闪动”的用户描述吻合（但本次未做时域闪烁指标）。

### 2.4 稳健性检查（结论一致）

- **含 A1/A3 的 shader 变体**（3-case 均值）：
  - 整幅：112 31.227；168 36.408；176 35.437；224 37.772；
    Δ = +5.181 / +4.210 / +6.545 dB。
  - 边缘加权：112 21.550；168 26.551；176 26.227；224 28.328；
    Δ = **+5.001 / +4.677 / +6.778 dB**。
  - cross53 边缘加权：112 12.706；168 13.452 (+0.746)；176 14.265 (**+1.559**)；224 19.103 (+6.397)。
  - 与 ref 排序、门槛结论相同；224 的 A1/A3 反而吃掉约 0.5 dB（A3 早退）。
- **edge-band（GT Sobel>0.10 膨胀 1px，占像素 28.6%/28.6%/0.6%）**：
  均值 112 21.127 → 168 27.028 (+5.901) / 176 26.029 (+4.902) / 224 28.802 (+7.675)；
  cross53：13.348 → 15.836 (**+2.488**) / 14.439 (**+1.091**) / 22.019 (**+8.671**)。
  **注意**：换成二值 edge-band 时，176 的 cross53 从 +1.67 变成 +1.09（不过 1.5），168 反而
  +2.49；所以“176 在准星单例压线”这一判断依赖边缘口径，不能吹成稳过。
- **用 NPU 实际 fp16 out4 重算（`psnr_npu.json`，`ref` 口径）**：
  边缘加权均值 112 21.636 → 168 26.608 (+4.972) / 176 26.378 (+4.742) / 224 28.923 (+7.288)；
  整幅 31.250 → 36.532 / 35.503 / 38.712。**与 fp32 refs 的数字差 <0.05 dB，结论不变。**

---

## 3. 档位判定

| tier | median ≤8 ms | 3-case 均值边缘 ≥+1.5 dB | cross53 单例边缘 | in/out 网格 | 判定 |
|---|---|---|---|---|---|
| 112×64 | ✓ 2.954 | 基线 | 13.05 | 112×64 / 112×64 | 现状，保留 |
| 168×96 | ✓ 4.696 | ✓ +5.018 | ✗ +0.899 | ✗ 168×96 → **176×96** | **不建议**（单例不达标 + 网格不一致） |
| 176×96 | ✓ 4.758 | ✓ +4.726 | ✓ +1.669（压线） | ✓ 一致 | **主推**（性价比） |
| 224×128 | ✓ 6.464 | ✓ +7.270 | ✓ +8.184 | ✓ 一致 | **可行，画质优先**（max 8.21，buffer×4） |

**最终建议**：若只上/只验一档 → **176×96**；若用户主诉是准星/人物边缘、且能接受 6.46 ms 中位
（max 8.21 ms）→ **224×128**；**168×96 不上**。三档都过了“中位 ≤8 ms + 均值边缘 ≥+1.5 dB”的
字面门槛，所以不能回“都不行”。

---

## 4. 集成评估（**未做**，只读 main 源码列清单）

以 176×96 为例（224 同理，把数字换掉）。核心难点：`kIfrNW/kIfrNH=112/64` 在 main 里同时是
**GPU/XMX ifnet 的网络网格**和**NPU 流图/掩码图的纹理尺寸**。直接把这两个全改成 176×96 会把
GPU ifnet 回退路径（`ifnet_f16.bin` 是 112×64 权重）弄坏；必须解耦。

| # | 位置（main 只读确认） | 要改什么 | 估工量 |
|---|---|---|---:|
| 1 | `src/ifnet_npu.h:15-19` | `kIfnetNpuW/H=112/64` → 176/96（或做成 Init 传入的 runtime 字段）；`Plane/InFloats/OutFloats` 都是派生值。`ifnet_npu.cpp:486-507` 的输入/输出 shape、`:309` 输出偏移都引用这些常量并乘 plane，会自动跟着变；`:309` 注释里的 7168 要顺手改。 | 0.25 h（固定单档） |
| 2 | `src/vk_renderer.cpp:19-20` `kIfrNW/H` | **解耦**：新增 NPU/flow 网格 runtime 变量（`flow_nw_/flow_nh_`，NPU 成功时 =176/96；GPU 回退仍是 112×64）。保留 `:44-72,1607,1707,1835` 等 GPU/XMX ifnet 的 kIfrNW/H 用法不动。 | 0.75–1.5 h |
| 3 | `src/vk_renderer.cpp:901, 967` | `ifnet_flow_image_/ifnet_mask_image_` 的 `ii.extent` 和 log 用 flow 网格（NPU 176×96，或回退 112×64）。 | 0.25 h |
| 4 | `src/vk_renderer.cpp:1858-1863`（npuin）与 `:1884-1895`（npuout） | 目前 push constant 的 NW/NH、`a0[3]=kIfnetNpuInFloats`、`plane=kIfrNW*kIfrNH`、dispatch `(NW*NH+31)/32` 全部取自 `kIfrNW/H`。改成 NPU flow 网格 / `kIfnetNpuPlane`。**两个 shader 本身已经是动态 NW/NH，无需改**（`ifnet_npuin.comp:17-27`、`ifnet_npuout.comp:18-38`）。 | 0.25–0.5 h |
| 5 | `src/vk_renderer.cpp:864-867, 891, 2073-74, 2337, 2921-28` | NPU 输入/输出 host-visible buffer 大小都来自 `kIfnetNpuInFloats/OutFloats`，改常量后自动变；若做 runtime 档位，要按运行期 W/H 重算 buffer 字节（10 槽：112 档 in 172,032 B + out 229,376 B/槽 → 176 档约 405,504 + 540,672 B/槽；224 档约 688,128 + 917,504 B/槽）。 | 0.25–0.5 h |
| 6 | `src/vk_renderer.cpp:788` | 模型路径目前写死 `weights\npu\ifrnet_nowarp_out4.xml`。加 `XMX_NPU_MODEL`（建议 `GetEnvironmentVariableW`；值可为相对 exe 的 `weights\npu\ifrnet_out4_176x96.xml` 或绝对路径；不存在/不合法 → 打印并沿用原 112 默认/回退）。档位到 W/H 的映射表要和 Init 的 shape 一致；选 168 档还要额外区分 in=168×96/out=176×96（又一个不建议的理由）。env 没设时保持旧路径以兼容。 | 0.5–1 h（可选，但推荐） |
| 7 | 权重部署 | 把 `xmx-framegen-qres/weights/npu/ifrnet_out4_176x96.xml/.bin` 复制到 main 的 `weights/npu/`（各 ~10.3 MB，合计 ~20.6 MB）。原 `ifrnet_nowarp_out4.*` 保留，别覆盖。 | 0.1 h |
| 8 | `shaders/interp.frag` / `flow_div` | **不用改**。IFRNet(pad==2) 分支的 flow/mask 采样是归一化 `uv = gl_FragCoord.xy/vec2(pc.width,pc.height)`（`:53-55`），没有 112/64 像素常量；`flow_div` 只在块匹配分支（`:115-133`）用，是另一条路径的 `kFlowDiv=2`，别动。仅注释里的“112x64”可更新。 | 0 |
| 9 | 构建 + 验证 | 用现有 `build-mingw.ps1` 重编；启动看 `[ifnet-npu] NPU 就绪 ... 176x96` / `流图/掩码图 ... 176x96`；确认 `npuin/out` dispatch 数变 528（176×96/32）或 896（224×128/32）；用 `DumpNpuPairOnce` 的 out4 对 fp16 refs 再算一遍；`--no-npu` 验证 GPU ifnet 回退仍 112×64 正常；真机看负载/闪烁 A/B。 | 1–2 h |

**合计**：固定单档（176×96，不加 env）约 **2–4 人时**；带 `XMX_NPU_MODEL` 可切档约 **4–6 人时**。
以上是源码阅读估算，**未改任何 main 文件、未集成、未测 app 端到端**。
额外提醒：NPU bench 的 4.76 ms **不含** app 的 npuin/npuout GPU dispatch、CPU memcpy、同步、
present 等开销；224 档 in-buffer 每对 688 KB（原 172 KB）、out 918 KB（原 229 KB），
这些要集成后实测，不能拿 §1 的 NPU-only 数字直接当帧时间。

---

## 5. embt / t 条件化（只做了 probe；**未做**重训）

- `wrap_tier.py` **本来就支持真实 embt 输入**：`IFRNetOut4(model, embt_const=None).forward(img0,img1,embt)`；
  `embt_const=0.5` 时是折成常量。`export_tiers.py:131,152-154` 用的是 `embt_const=0.5`、两输入导出，
  **没有**用 t 条件输入；改导出脚本本身很容易。
- 但源码里 embt 只进入 `decoder4.convblock[0][0]`（`IFRNet/models/IFRNet.py:81-94`，`torch.cat([f0,f1,embt],1)`，
  193 输入通道），`embt_weights.json` 显示第 192 列**全 0**（shape [192,193,3,3]，
  col_max_abs=0，col_sum_abs=0，col_nonzero=0）。所以 **t 对输出没有任何影响**，这不是 NPU 或
  ONNX 的限制。
- **已做的 probe（不动已导出的 4 档）**：用 `embt_const=None` 重新导出了
  `build/npu-res/models/embt_probe_112x64.onnx`（3 输入 img0/img1/embt=[1,1,1,1]），
  `pyov` 转 IR（`weights/npu/embt_probe_112x64.xml/.bin`）并 NPU 编译：`placement={"NPU":1061}`、
  `EXECUTION_DEVICES=["NPU"]`、compile 4.46 s。结果：
  - PyTorch fp32：t=0.25 vs 0.50 maxdiff **0.0**，t=0.75 vs 0.50 maxdiff **0.0**；
  - NPU fp16：t=0.25 vs 0.50 maxdiff **0.0**，t=0.75 vs 0.50 maxdiff **0.0**；
  - t=0.50 3 输入 NPU 输出 vs 原 2 输入 fp32 refs maxdiff 0.0096（普通 fp16 量化）。
  - 所以“带 t 的 ONNX 能否 NPU 跑”=**能**（全 NPU 1061 节点）；“embt 是否条件化”=**否（权重全 0）**。
- **结论/下一步**：要 t 条件化必须重训/微调 IFRNet 使 embt 权重非零，然后用 `embt_const=None`
  重导 3-input ONNX → `convert_ir.py` 同流程转 IR → NPU（probe 证明 NPU 能吃这个输入）。本次
  **未做重训、未做 t 扫描质量评估**；现有可用的只是 `interp.frag:57-60,84-92` 的 flow/mask 后处理
  t 缩放，不是网络条件化。
- probe 产物：`build/npu-res/embt_probe.json`、`embt_probe_npu.json`、`embt_probe_npu.log`。

---

## 6. 复现 / 产物 / 限制

**新增脚本**（都在 `xmx-framegen-qres/tools/npu_res/`）：
- `eval_psnr.py` — PSNR 评估（numpy，无需 NPU）；`py310\python\python.exe xmx-framegen-qres\tools\npu_res\eval_psnr.py`
- `embt_probe.py` — 3-input embt ONNX 导出 + PyTorch t 对照（py310）
- `embt_probe_npu.py` — embt probe 的 NPU 编译/推理对照（pyov，持 GPU 锁）
- `npu_bench.py` — 仅修了 `EXECUTION_DEVICES` 字符串归一化（值变了 `["NPU"]`），其余是前一班的。
- 临时验证脚本：`tmp/qres_eval_validate.py`（numpy vs torch grid_sample 交叉验证 + Sobel 分位）、
  `tmp/qres_psnr_npu.py`（用 NPU fp16 out4 重算）。

**产物**：
- `build/npu-res/bench.json`（n=50 canonical；另有 `npu_bench.log` n=30、`npu_bench_run2.log` n=50 原始 log）
- `build/npu-res/psnr.json`（fp32 refs，含每 case、ref/shader、三种指标、增益）、`eval_psnr.log`
- `build/npu-res/psnr_npu.json`（NPU fp16 out4 重算）
- `build/npu-res/out/<tier>/<case>_out4.bin`（16 个）
- `build/npu-res/embt_probe*.json/.log`、`build/npu-res/models/embt_probe_112x64.onnx`、
  `weights/npu/embt_probe_112x64.xml/.bin`（新文件，**未覆盖** 4 档 IR）
- 原 4 档 `weights/npu/ifrnet_out4_*`、`models/ifrnet_out4_*` 时间戳未变（23:38）。

**限制 / 未做**：
1. NPU bench 是在用户游戏占用 GPU ~84% 时用 `--allow-busy` 测的（锁已串行，两轮一致）；没有游戏空闲
   时的“干净”数字，也没有连续 30 s+ 的热稳定/功耗测试。
2. 只有 3 个 640×480 合成 case（roll42/roll85/cross53），没有真实游戏帧、没有时域闪烁/抖动指标；
   PSNR 仅用于相对排序，不能直接外推观感。
3. PSNR 主表用 fp32 refs；`shader` 变体没模拟 RGBA16F 纹理量化。NPU fp16 重算已确认结论一致。
4. 未改 main → 未集成、未测 app 端到端帧时间（含 npuin/npuout、memcpy、同步）；工量是源码估算。
5. 未做 embt/t 重训；只做了 3-input ONNX 导出 + NPU 全量放置/无效果 probe。
6. 没有动 `xmx-framegen-qedge`、没有 kill SB-Win64-Shipping、没有删除/改写 `tmp/gpu-bench.lock`
   （测完正常释放，最后确认 lock=False）。
