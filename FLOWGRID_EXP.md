# RIFE flow 网格放大：128×256 → 160×288 / 192×320（附 96×160）

2026-12-20 · 子任务 `flowgrid-exp` · 只写 `tmp\flowgrid-exp\` 与副本 `xmx-framegen-flowgrid\`；**main / installed 未动**
（main `xmx_framegen.exe` = `A63E0310…E5E1`，mtime 22:08:41，在本轮开始之前）。

## 0. 结论（TL;DR）

| 网格 H×W | PSNR ↑ | Canny ↓ | ΔPSNR vs 128 | 对 128 胜场 | NPU 耗时（同窗交错，中位） | 相对 128 | 估算 NPU 占比 |
|---|---:|---:|---:|---:|---:|---:|---:|
| 96×160 | 26.583 | 11.777 | **−3.647** | 0/14 · 0/14 | 2.99 ms | 0.665× | ~9% |
| **128×256（控制/现默认）** | **30.231** | **6.882** | — | — | **4.55 ms** | 1.000× | 13–14%（PDH 实测历史） |
| **160×288** | **32.413** | **5.182** | **+2.182** | **14/14 · 14/14** | **6.74 ms** | **1.371×** | **~19%** |
| **192×320** | **34.172** | **4.205** | **+3.942** | **14/14 · 14/14** | **8.02 ms** | **1.858×** | **~26%** |

1. **画质**：同一 `flow_eval.py` 协议（14 case，t=.5，640×480 全分辨率 warp，pure mask blend）下
   160×288 **+2.18 dB / Canny −1.70**，192×320 **+3.94 dB / Canny −2.68**，逐 case PSNR 与 Canny 都是
   **14/14 全胜** 128×256；160 的最差 case 仍 +0.46 dB，192 最差 +1.07 dB。**96×160 反向（−3.65 dB），否掉。**
2. **速度**：NPU 5.1 f16 + `NPU_TURBO` + `optimization-level=2 performance-hint-override=latency`
   （与 xmx v11.7 `rife_npu` 完全相同 config）。同进程四档交错 40 轮：128 控制 4.55 ms（本窗）；
   160×288 6.74 ms（**1.371×**）；192×320 8.02 ms（**1.858×**）；96×160 2.99 ms（0.665×）。
   **耗时几乎严格按像素面积（1.406× / 1.875×）线性**（实测比面积比低 2.5% / 0.9%）。
3. **绝对 ms**：本窗 RE9 前台 + 其他 agent live 把机器压得比历史重，128 控制从历史 3.35 慢到 4.07/4.46/4.55
   三次。用同窗比值换算：以 live v11.7 infer **3.5–4.3 ms** 为锚 → **160 ≈ 4.8–5.9 ms，192 ≈ 6.5–8.0 ms**；
   以历史 bench 3.35 ms 为锚 → 4.6 / 6.2 ms。与 `OPT_LIT` 预估 4.7–5.1 / 6.3–6.8 同量级，160 略快。
4. **NPU 占用**：用 `OPT_PLATFORM` 的 PDH `neural` 基线 13.88%（当时 live infer 3.52 ms）乘同窗比值
   → **160 ≈ 19.0%，192 ≈ 25.8%**（用 13% 基数 → 17.8% / 24.2%）；96 ≈ 9.2%。**live xmx 同窗 infer 中位**
   4.30 / 5.75 / 7.83 / 2.78 ms（128/160/192/96，§4.2），比值 1.34× / 1.82× / 0.65×，与 bench 一致 →
   按 live infer 比：**160 ≈ 18.6%，192 ≈ 25.3%**。本轮 live 因 DDA 窗口匹配只拿到 19.5 fps 降频窗，
   **没有 120 fps 的 PDH 绝对值**（§4.2），所以这是估算不是实测。160 仍 < 1/4 NPU；192 到 ~1/4 但仍有余量。
   **v11.7 的 16.7 ms/pair 预算里**：128 27%、160 40%、192 48%、96 18%（bench 中位 / 16.67）。
5. **建议**：**值得把默认换成 160×288**（+2.18 dB、Canny −1.70 换 +2.19 ms 同窗 / 1.37× 成本，14/14 全胜，
   仍远低于 16.7 ms budget）。**192×320 作 quality+ 档/候选**（画质再 +1.76 dB，但 1.86×、~8 ms、p90 9.4 ms，
   冷编译 13.2 s，需 live 确认无掉帧/延迟回退）；**96×160 拒绝**（只适合要更省电/更低延迟时）。
   live 的 out/lat/NPU% 见 §4。

## 1. 做了什么

- 源模型：`rife-exp\models\rife415_lite_flowonly.onnx`（dynamic `[?,7,?,?]`，输出 `/Add_5_output_0` flow[4] +
  `/Sigmoid_output_0` mask[1]；RIFE 4.15 lite）。
- `convert_flowgrid.py`（OV 5.1，经 `rife-exp\run_with_ov251.py`）：`read_model` → `reshape([1,7,H,W])` →
  `ov.save_model(..., compress_to_fp16=False)`，产出 4 个静态 IR：`models\rife415_lite_flowonly_{96x160,128x256,160x288,192x320}.xml/.bin`。
  四档 H、W 都是 32 的倍数（RIFE 的 reflect-pad 32 倍数）→ **无 pad 裁切问题**。
- **数值验证**：静态 IR（CPU f32）vs dynamic ONNX reshape 到同一尺寸（CPU f32），随机输入 + 一个真实 case：
  flow/mask 两输出 **maxabs = 0.0 / 0.0**（四档都是）。`.bin` sha256 `0a67857972672b55…` 四档相同（权重与形状无关）。
  128×256 新建 IR 的 bin 与 xmx 现有 128×256 IR 同 hash（xml 字节差在 shape/metadata）。

| grid | xml bytes | bin bytes | xml sha256 | 静态 vs dynamic maxabs |
|---|---:|---:|---|---|
| 96×160 | 519,108 | 10,466,464 | `7f71fbe7834504fb…` | 0.0 / 0.0 |
| 128×256 | 520,131 | 10,466,464 | `3f53713e582c0047…` | 0.0 / 0.0 |
| 160×288 | 520,245 | 10,466,464 | `be422573cfcf94f7…` | 0.0 / 0.0 |
| 192×320 | 520,348 | 10,466,464 | `bb4c2409d36662bd…` | 0.0 / 0.0 |

## 2. 质量（14-case，t=.5，NPU f16，OV 5.1，pure mask blend，640×480 warp）

协议与 v11.7 baseline 相同：`flow_eval.py --device NPU --precision f16 --t 0.5 --modes native --variants pure --hw H W`。
同窗重测 128×256 控制 = **30.231 / 6.882**，与既有 baseline **逐位一致**（说明可比）。160×288 的 NPU f16 =
32.413/5.182，与上轮同网格 **GPU f16** 32.416/5.180 相差 0.003 dB / 0.002（f16 NPU 不损画质）。

| grid | PSNR mean | PSNR median | PSNR pooled | Canny mean | Canny pooled | ΔPSNR | ΔCanny | 胜场 PSNR / Canny |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 96×160 | 26.583 | 27.576 | 24.715 | 11.777 | 11.925 | −3.647 | +4.895 | 0/14 · 0/14 |
| 128×256（控制） | 30.231 | 30.569 | 28.990 | 6.882 | 7.032 | — | — | — |
| 160×288 | 32.413 | 32.144 | 31.498 | 5.182 | 5.262 | **+2.182** | **−1.700** | **14/14 · 14/14** |
| 192×320 | 34.172 | 33.660 | 33.029 | 4.205 | 4.272 | **+3.942** | **−2.677** | **14/14 · 14/14** |

- 160×288：PSNR 范围 +0.46 … +5.75；最差 zoom_gate 22.55→27.73（+5.18）、xhair_white_shift 29.13→29.58（+0.46）。
- 192×320：PSNR 范围 +1.07 … +8.05；最差 fg_speeds 29.28→30.35（+1.07）。
- 96×160：所有 14 case PSNR 与 Canny 退步（PSNR −1.45 … −7.28）。
- 等价的 MSE 降幅：160 **−39.5%**，192 **−59.6%**（相对 128）。

<details><summary>逐 case 表（PSNR / Canny MAE；全部 NPU f16）</summary>

| case | 96×160 | 128×256 | 160×288 | 192×320 | Δ160 | Δ192 |
|---|---:|---:|---:|---:|---:|---:|
| fg_speeds | 27.66 / 6.36 | 29.28 / 5.64 | 29.91 / 5.21 | 30.35 / 4.85 | +0.63 | +1.07 |
| occl_pillar | 28.48 / 8.75 | 30.56 / 5.85 | 33.46 / 4.11 | 33.58 / 3.88 | +2.90 | +3.02 |
| pan_city | 27.49 / 9.69 | 32.90 / 4.73 | 38.65 / 2.52 | 40.95 / 1.86 | +5.75 | +8.05 |
| particles | 27.04 / 9.28 | 28.50 / 6.97 | 29.48 / 5.77 | 30.83 / 4.32 | +0.98 | +2.33 |
| rot_dial | 20.10 / 23.78 | 27.38 / 10.11 | 30.04 / 7.31 | 32.14 / 5.95 | +2.66 | +4.77 |
| text_fixed | 28.50 / 8.00 | 30.58 / 5.58 | 33.80 / 3.84 | 34.58 / 3.21 | +3.22 | +4.00 |
| text_small | 29.04 / 7.99 | 31.64 / 5.60 | 32.33 / 4.86 | 34.61 / 3.55 | +0.69 | +2.97 |
| thin_rods | 24.52 / 13.78 | 31.18 / 6.09 | 34.02 / 4.29 | 38.43 / 2.61 | +2.84 | +7.25 |
| thin_wires | 33.48 / 7.76 | 37.34 / 5.31 | 38.54 / 4.49 | 40.37 / 3.82 | +1.20 | +3.03 |
| turn_fast | 25.19 / 14.32 | 29.87 / 7.99 | 31.74 / 6.07 | 32.81 / 5.50 | +1.87 | +2.93 |
| xhair_red | 28.00 / 9.55 | 30.86 / 6.49 | 31.96 / 5.64 | 33.74 / 4.49 | +1.10 | +2.88 |
| xhair_white_fixed | 28.05 / 9.46 | 31.47 / 5.66 | 32.54 / 4.73 | 34.82 / 3.92 | +1.07 | +3.35 |
| xhair_white_shift | 26.56 / 10.43 | 29.13 / 7.10 | 29.58 / 6.24 | 32.37 / 4.49 | +0.46 | +3.24 |
| zoom_gate | 18.08 / 25.73 | 22.55 / 13.23 | 27.73 / 7.47 | 28.84 / 6.42 | +5.18 | +6.29 |

</details>

## 3. 速度（NPU 5.1 f16 + NPU_TURBO + ol2 latency）

config 与 xmx v11.7 `rife_npu` 完全一致：`INFERENCE_PRECISION_HINT=f16`、`NPU_TURBO=True`、
`NPU_COMPILATION_MODE_PARAMS="optimization-level=2 performance-hint-override=latency"`。计时是 Python
`cm([x])` 同步 wall-clock，warmup 5，repeat 50（与 `npu_cfg_bench.py` / rife 报告同口径）。

### 3.1 交错法（主口径，`interleaved_bench.py`）

一个进程编译全部 4 个 IR → 每轮按轮转顺序各推 1 次 × 40 轮（n=40/档），机器状态漂移对各档公平；
同时给出对 128 的**逐轮配对比值**（比单看绝对中位更抗漂移）。

| grid | median ms | mean | p10–p90 | min | 配对比值 median (p10–p90) | 面积比 | compile s | first ms |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| 96×160 | 2.99 | 3.30 | 2.61–4.32 | 2.50 | 0.665× (0.49–0.99) | 0.469× | 5.16 | 12.3 |
| 128×256 | 4.55 | 4.76 | 3.92–5.83 | 3.88 | 1.000× | 1.000× | 5.39 | 14.2 |
| 160×288 | **6.74** | 6.59 | 5.45–7.83 | 5.33 | **1.371×** (1.05–1.83) | 1.406× | 6.24 | 10.8 |
| 192×320 | **8.02** | 8.19 | 7.34–9.41 | 7.15 | **1.858×** (1.26–2.26) | 1.875× | 13.21 | 17.3 |

- `compile_s` 含 read_model+compile（无 cache；本窗）。192 冷编译 ~2.1× 128；xmx 的 `ov-cache-npu` 可缓存编译产物，
  但 cache 未建时启动要等更久（160 6.2 s，192 13.2 s）。
- 本窗绝对 ms 偏慢：128 控制在三次 fresh-process 里是 **4.07 / 4.46 / 4.55 ms**，历史（安静机时）是 3.35 ms。
  当时 GPU 持续 93–100%（RE9 前台），其他 agent 的 live 也在跑。**相对比值**才是本轮可信的数。
- 换算锚（live v11.7 的 infer 3.5–4.3 ms）：160 ≈ **4.8–5.9 ms**；192 ≈ **6.5–8.0 ms**；96 ≈ 2.3–2.9 ms。
  换算锚（历史 bench 3.35 ms）：160 ≈ 4.59 ms；192 ≈ 6.22 ms。与 `OPT_LIT` 外推 4.7–5.1 / 6.3–6.8 一致。

### 3.2 单档 fresh-process（次要口径，噪声大）

`npu_cfg_bench.py --only default,turbo_latency --repeat 50`，每档独立进程；另做了一轮倒序复测（仅 turbo）。

| grid | default（run1） | turbo_latency run1 | turbo_latency run2 | 交错法（主） |
|---|---:|---:|---:|---:|
| 96×160 | 3.70 | 2.32 | — | 2.99 |
| 128×256 | 5.43 | 4.07 | 4.46 | 4.55 |
| 160×288 | 8.93 | 5.88 | 6.28 | 6.74 |
| 192×320 | 9.96 | 10.60 | 8.64 | 8.02 |

- 192 的隔离测量离散极大（8.02–10.60 ms，run1 的 p90 17.06）——系统负载 + 长编译后状态；以交错法 8.02 为准。
- default 与 turbo 比：128/96/160 的 turbo 仍明显更快（−23%…−37%）；192 的 run1 倒挂是噪声。
- 预算：16.67 ms/pair 下中位占 **128 27%、160 40%、192 48%、96 18%**。

### 3.3 NPU 占用估算

`OPT_PLATFORM` 用 PDH `\GPU Engine(*)\Utilization Percentage` 的 neural 引擎实测 v11.6/v11.7 平均 **13.88%**
（infer 3.52 ms）。假设占用随推理时间线性：**160 ≈ 19.0%，192 ≈ 25.8%，96 ≈ 9.2%**
（用 lead 的 13% 基数 → 17.8% / 24.2% / 8.6%）。**这是外推，不是本轮 PDH 实测**；见 §4。

## 4. xmx 副本参数化 + live

- 新副本 `xmx-framegen-flowgrid\`（从 `xmx-framegen` 复制，不含 release/docs/V11_VERIFY_data，含已构建 build\obj）。
  唯一源码改动在 `src\vk_renderer.cpp`（`flowgrid_live.diff`，+19/−5 行）：
  - 新增 env `XMX_RIFE_GRID=HxW`（如 `160x288`；**H×W**，同 `flow_eval --hw`）。
    设置后 `rw=W, rh=H`，模型 = `weights\gpu\rife415_lite_flowonly_<H>x<W>.xml`（沿用 NPU 档 H×W 命名）；
    随后原有 `flow_nw_=rw / flow_nh_=rh / npu_flow_w_/h = rw/rh` 全部生效。
  - 未设置/非法 → 原样回落 128×256（日志会提示）；只影响 `rife_npu`（`rife_gpu` 原 288×160 不变）。
  - **shader 无需改**：`ifnet_npuin.comp` 的 uv=(p+.5)/(NW,NH) 下采样、`ifnet_npuout.comp` 的 sx=src_w/NW、sy=src_h/NH、
    `interp.frag` rife 分支按全屏 uv 双线性采样 flow/mask 图——全部由 `flow_nw_/flow_nh_` 驱动，无硬编码网格常数（已复核）。
  - 副本 `weights\gpu\` 已放 `rife415_lite_flowonly_{96x160,160x288,192x320}.{xml,bin}`。
- 构建：`powershell -File xmx-framegen-flowgrid\build-mingw.ps1` → **构建成功**（增量：只重编 vk_renderer.cpp，15.5 s）；
  新 exe 1,580,300 B，sha256 `67890A4490F6C8A04408BA50F91CCD423E86F8BD1CCB82D274FAD1E4EE096E97`。
  main exe 仍 `A63E0310…E5E1`（未动）。
- live 结果见下（若本段为空 = 未测到；以离线数字为准）。

### 4.1 接线验证 + live infer（DDA，RE9 前台，直接 Popen）

- 本机 `Start-Process` 每次都会弹「打开文件 - 安全警告」并卡住（`live_flowgrid.py` 的 128/160 两次 180 s 超时就是这个）；
  改用 `subprocess.Popen` 直接 CreateProcess 启动副本 exe（配置 `capture=dda`，不依赖 WGC），`live_popen.py` / `live_focusoff.py`。
- env 生效证据（160×288，日志原文）：
  `[rife-npu] XMX_RIFE_GRID=160x288 → 网格 W=288 H=160，模型 …\rife415_lite_flowonly_160x288.xml`；
  `[rife-npu] 就绪: device=NPU in [1,7,160,288] f32 … compile 6.46 s`；
  `[ifnet-npu] 流图/掩码图就绪: 10 槽 RGBA16F 288x160`；`[rife-npu] pair#0 … infer=6.57ms (grid 288x160)`。
  四档（96/128/160/192）都成功进了 `[rife-npu] pair#…` 输出行 → **xmx 全桥（npuin→RifeGpu→npuout→interp）在新网格上工作**。
- **live xmx `infer`（`[rife-npu] pair#0–2 infer=`，启动后的前 3 对）**：

| grid | pair#0 / #1 / #2 infer ms | median |
|---|---:|---:|
| 96×160 | 3.27 / 2.41 / 2.54 | 2.54 |
| 128×256 | 4.21 / 3.82 / 3.87 | 3.87 |
| 160×288 | 6.57 / 5.68 / 5.41 | 5.68 |
| 192×320 | 8.18 / 8.08 / 8.18 | 8.18 |

### 4.2 稳定窗只拿到 19.5 fps 的降频窗 → out/lat/NPU% 不可比

- **默认 focus-pause**：每档启动 ~1 s 后 `[focus] 失焦 ≥500ms → 暂停 Grab/RenderPair/present（fg=re9.exe hwnd_match=0 …）`，
  紧接 `[fg] fg=other/re9.exe hwnd_match=0 … visible=0 paused=1`。DDA 下 xmx 的 target 窗口匹配不上
  `GetForegroundWindow()`（5968322 "RESIDENT EVIL requiem"）——这是本机 DDA 的已知现象（见 `OPT_PLATFORM.md`），与网格无关。
  所以 `live_popen_results.json` 里 4 档都在 1 s 内暂停，只有前 3 对 infer（上表）可用。
- **加 `XMX_FOCUS_PAUSE=0`** 后得到 10 s 稳定窗（`live_focusoff_results.json`）：游戏窗口没被当成"前台目标"，
  **RE9 自身掉到 render ~19.5 fps**（代码注释里的 DDA 失焦降频），所以 out 39–41 只是 2×19.5，
  **不能跟 v11.7 的 107.8–120 out 比**。

| grid | out fps（render ~19.5） | xmx infer 中位 ms | xmx NPU PDH neural % | xmx 3D % |
|---|---:|---:|---:|---:|
| 96×160 | 39.0 | 2.78 | 1.90 | 1.36 |
| 128×256（控制） | 41.0 | 4.30 | 2.40 | 1.04 |
| 160×288 | 39.0 | 5.75 | 4.08 | 1.51 |
| 192×320 | 39.0 | 7.83 | 5.97 | 1.46 |

- 同窗 infer 比值：160/128 **1.337×**、192/128 **1.821×**、96/128 0.647× —— 与离线 bench 的 1.371× / 1.858× / 0.665× 一致。
  这再次佐证 §0 的估算：13.88% × 1.337 = **18.6%**（160），× 1.821 = **25.3%**（192）。
- 该降频窗 PDH neural 绝对值只有 2.4–6.0%（pair rate 19.5/s，不是 60/s；1 s 采样噪声大），**不可当 120 fps 下的 NPU%**。
- **live 结论**：XMX_RIFE_GRID 参数化 + 新模型在 xmx 全桥里工作正常（四档），live infer 与 bench 同比值；
  **但没拿到有效的"RE9 满速前台" out/lat/PDH A/B**（DDA hwnd 匹配问题），out/lat 的最终验收要留给能在 WGC/hwnd_match=1
  条件下复测的人。可以复用 `live_focusoff.py`（跑法见下）+ 把 focus 修好的 harness。

## 5. 风险 / 限制

1. **只测 14 个合成 case、t=.5、离线 640×480 warp**。t≠.5 没重测（上一轮 flow 288×160 的 t 结论是
   “t=.5 flow + 2t 缩放 + A2 odds”，网格变大不应改变该规则，但未验证）。真实游戏复杂画面/动态 UI 可能不同。
2. 绝对 ms 受本窗机器负载影响（128 控制 4.07–4.55 vs 历史 3.35）；最终以 live `[perf] NPU infer` 为准。
3. NPU% 是用历史 PDH 13.88% × 耗时比外推的，不是本轮 PDH 实测（见 §4）。
4. 192×320 的冷编译 13.2 s（128 5.4 s），首次启动变慢；缓存命中后会回落。
5. 网格放大只改了分辨率，不动任何模型权重/结构；`XMX_RIFE_GRID` 默认不设置 → 现有行为不变，可随时回退。
6. `XMX_RIFE_GRID` 只对 `rife_npu` 生效，且加载的模型 xml 必须与 `<H>x<W>` 同名（否则 Init 失败回退 IFRNet 路径）。

## 6. 复现

```powershell
# 0) 转换 4 个静态 IR + CPU f32 数值对照（不需要锁）
pyov\python\python.exe rife-exp\run_with_ov251.py tmp\flowgrid-exp\convert_flowgrid.py

# 1) 质量评测（NPU f16，14 case，t=.5）——全部 4 档
pyov\python\python.exe rife-exp\run_locked.py pyov\python\python.exe tmp\flowgrid-exp\run_eval.py
#   单档示例：
pyov\python\python.exe rife-exp\run_locked.py pyov\python\python.exe rife-exp\run_with_ov251.py rife-exp\flow_eval.py `
  --model tmp\flowgrid-exp\models\rife415_lite_flowonly_160x288.xml --device NPU --precision f16 `
  --hw 160 288 --t 0.5 --modes native --variants pure --out tmp\flowgrid-exp\flow_eval_NPU_f16_160x288.json

# 2) 速度：单档 fresh-process（default + turbo_latency）
pyov\python\python.exe rife-exp\run_locked.py pyov\python\python.exe tmp\flowgrid-exp\run_speed.py
#   交错法（主口径，n=40/档）
pyov\python\python.exe rife-exp\run_locked.py pyov\python\python.exe rife-exp\run_with_ov251.py tmp\flowgrid-exp\interleaved_bench.py --rounds 40

# 3) 汇总
py310\python\python.exe -X utf8 tmp\flowgrid-exp\make_flowgrid_summary.py

# 4) live（副本，RE9 前台；占 tmp\gpu-bench.lock）
#    注意：本机用 Start-Process 会弹「打开文件-安全警告」→ 用 Popen 直启的两个脚本。
py310\python\python.exe -X utf8 tmp\flowgrid-exp\live_popen.py       # 默认 focus-pause（前 3 对 infer）
py310\python\python.exe -X utf8 tmp\flowgrid-exp\live_focusoff.py    # XMX_FOCUS_PAUSE=0（19.5fps 降频窗）
#   live_flowgrid.py 是 PowerShell Start-Process 版（本机被安全警告卡住，留作诊断）

# 5) xmx 副本 build（若要重来）
powershell.exe -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-flowgrid\build-mingw.ps1
```

## 7. 文件清单（全部在 `tmp\flowgrid-exp\`，副本在 `xmx-framegen-flowgrid\`）

- 脚本：`convert_flowgrid.py`、`run_eval.py`、`run_speed.py`、`run_speed2.py`、`interleaved_bench.py`、
  `make_flowgrid_summary.py`、`live_popen.py`、`live_focusoff.py`、`live_flowgrid.py`（Start-Process 版，被安全弹窗卡）、
  `dismiss_dialog.ps1`、`debug_launch.py`。
- 模型：`models\rife415_lite_flowonly_{96x160,128x256,160x288,192x320}.xml/.bin`；
  `convert_summary.json`、`convert.log`。
- 质量：`flow_eval_NPU_f16_{96x160,128x256,160x288,192x320}.json`、`eval_npu_f16.log`、`percase_table.md`。
- 速度：`npu_speed_{tag}.json`（run1）、`npu_speed_rep2_{tag}.json`（run2）、`interleaved_bench.json`、
  `interleaved_bench.log`、`speed_npu.log`、`speed_npu_rep2.log`。
- 汇总：`flowgrid_summary.json`、`FLOWGRID_EXP.md`（本文）。
- live：`live_popen_results.json`（默认 focus-pause，前 3 对 infer）、`live_focusoff_results.json`（10 s 降频窗）、
  `live\{tag}.log`、`live_focusoff\{tag}.log`、`live_gpumon_popen.jsonl`、`live_gpumon_focusoff.jsonl`、
  `live_flowgrid.log` / `live_results.json`（Start-Process 失败记录）、`live_popen.log`、`live_focusoff.log`。
- 副本：`xmx-framegen-flowgrid\`；`flowgrid_live.diff` 是可 cherry-pick 的源码 diff；`build_flowgrid.log` 在 `tmp\flowgrid-exp\`。
