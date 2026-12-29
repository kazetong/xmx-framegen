# 独立 RIFE 实验版 → Intel NPU 后端（`XMX_FG_BACKEND=rife_npu`）

2026-12-20 · `rife-npu-exp` · 只改副本 `xmx-framegen-gpu\`（**main / installed 未动**：
三处 `xmx_framegen.exe` 仍 `89A32923…4E36`）。默认后端仍是 NPU IFRNet；`rife_gpu` 保留、可切换。

## TL;DR

- 新后端 `XMX_FG_BACKEND=rife_npu` → OpenVINO **2026.5.1 NPU**，**f16 + `NPU_TURBO=YES` +
  `optimization-level=2 performance-hint-override=latency`**，RIFE 4.15 lite flowonly **128×256**
  （H=128 W=256）→ flow 4ch + mask 1ch → 现有 npuout 桥 → `interp.frag` 的 rife 纯 mask blend。
- **质量 30.231 dB / Canny 6.882**（14 case，完整 `flow_eval.py` warp 协议，NPU f16）＝
  `RIFE_NPU_INT8.md` 的 30.23 点；CPU f32 30.205 / 6.905。模型输出与 reshape 后的 ONNX CPU f32
  **maxabs 0.0**。
- **5.1 NPU 纯推理 3.35 ms**（sync 中位，n=50，p10 3.24 / p90 3.49；async 3.19）→ 复现报告的 3.43；
  同 IR f16 默认 config 对照 4.46 ms。compile 冷 1.58 s（Python）/ 1.87 s（xmx C++）。
- **xmx 全桥 4.11 ms/对**：npuin 0.23 + infer 调用 3.46（memcpy 0.06 + ov_infer 3.37）+ npuout 0.38
  + 其他 0.04；**纯推理 n=50 中位 3.36 ms（3.17–3.58）**。
- **live DDA（假游戏 60 fps，15 s）**：**out 120.0 fps**（min/max 120/120）、render 60.0、
  infer 均 3.52 ms、lat_avg 58.41 ms（同期基线 ifnet_npu 59.6 / rife_gpu 61.1）、drain 0。
  改完后 `rife_gpu` 仍可 live（out 120.0、infer 3.31 ms）。
- selftests：cadence **PASS (fails=0)**、lowfps **PASS (fails=0)**。**新 exe**：1,557,967 B，
  SHA-256 `F95192009D77FE382EA5EC2BF4332FEFCBAC7D2E8C2BEF7D56DF778D5C06A746`（`release\` 同 hash）。

## 怎么开

```powershell
.\run-rife-npu.cmd                    # 内部 set XMX_FG_BACKEND=rife_npu 后 start exe
# 或
$env:XMX_FG_BACKEND = 'rife_npu'; .\xmx_framegen.exe
```

- `run-rife-gpu.cmd` / `XMX_FG_BACKEND=rife_gpu` = 原 GPU f16 288×160 档，未回退；不设 /
  `ifnet_npu` / `npu` = 默认 NPU IFRNet（行为未改）。
- `config.ini` 不需要改（副本仍 fg=1 capture=wgc mult=2 auto=1 bench=0）。
- 日志：`[backend] XMX_FG_BACKEND=rife_npu（RIFE flow+mask，NPU f16+NPU_TURBO 128×256）`；
  `[rife-npu] compile_model("NPU", INFERENCE_PRECISION_HINT=f16 + NPU_TURBO=YES +
  NPU_COMPILATION_MODE_PARAMS=optimization-level=2 performance-hint-override=latency) 完成: … s`；
  `[rife-npu] 就绪: device=NPU in [1,7,128,256] …`；`[main] 运行中 … IFRNet=on(RIFE-NPU)`；
  `[rife-npu] pair#N 输出: … (grid 256x128)`；`[rife-npu bench] 平均 … 中位 …`。
- 失败回退：`RifeGpu::Init` 失败 → `[rife-npu] RIFE NPU Init 失败 → 回退默认 NPU IFRNet 路径`
  （同一 Init 继续原 NPU IFRNet 初始化）。rife_npu 下 `XMX_NPU_TIER` 被忽略（固定 256×128 网格）。
  别加 `--no-npu`（`cfg.enable_npu` 门控会连 RIFE 一起关掉，同 rife_gpu）。
- NPU compile 缓存：`weights\gpu\ov-cache-npu\*.blob`（9.48 MB，可删；**cache 命中时 compile 0.04 s**，
  冷编译 1.87 s）。GPU 的 `ov-cache` 未动。

## 模型：dynamic RIFE → 静态 128×256 flow-only IR

`rife-exp\models\rife415_lite_flowonly.onnx` 输入 `[?,7,?,?]`（dynamic）。5.1 `read_model` →
`reshape({input: [1,7,128,256]})` → `ov.save_model(..., compress_to_fp16=False)`：

- `weights\gpu\rife415_lite_flowonly_128x256.xml`（519,305 B，sha `BA172B9B0454D8D9…`）
  + `.bin`（10,466,464 B，sha `0A67857972672B55…`，**与 288×160 的 bin 同 hash**：权重本身与形状无关）。
- 输入 `[1,7,128,256]` f32 NCHW：ch0–2 img0 RGB、ch3–5 img1 RGB、ch6 = t 平面（xmx 填 **0.5**）。
- 输出：`/Add_5_output_0` flow `[1,4,128,256]`（低分辨率像素单位：flow0=ch0..1、flow1=ch2..3），
  `/Sigmoid_output_0` mask `[1,1,128,256]`。
- 转换脚本：`tools\convert_rife_flow_128x256.py`（5.1，经 `rife-exp\run_with_ov251.py` 运行）。
  回读 CPU f32 与 reshape 后 ONNX 对比：flow / mask **maxabs 0.0 / 0.0**。
- 质量复测（`flow_eval.py`，14 case，t=.5，`--hw 128 256 --modes native --variants pure`）：
  CPU f32 **30.205 / 6.905**；NPU f16 **30.231 / 6.882**（与报告 30.231 完全一致）。
  JSON 已拷到副本：`flow_eval_ir128x256_CPU_f32.json`、`flow_eval_ir128x256_NPU_f16.json`。

## 速度（5.1 runtime，同一 IR）

### Python 5.1（`tools\bench_rife_npu_ir.py` → `rife_npu_bench_51.json`，n=50，warmup 5）

| config（均 f16） | compile s | first ms | sync 中位 ms (p10–p90) | async 中位 ms | flow sha16 |
|---|---:|---:|---:|---:|---|
| 默认 | 1.36 | 10.02 | 4.46 (3.80–6.32) | 3.66 | `dc9e5e9bbb644d82` |
| **NPU_TURBO + ol2 latency** | **1.58** | 6.29 | **3.35 (3.24–3.49)** | **3.19** | `dc9e5e9bbb644d82` |
| NPU_TURBO + NPU_TILES=6 | 1.58 | 5.05 | 3.36 (3.22–3.53) | 3.17 | `dc9e5e9bbb644d82` |

- 三个 config 的 flow/mask sha 相同（同画质）；`NPU_TURBO` 在 C API 里的字符串是 `"YES"`（Python 里直接
  `True` 等价）。turbo 后还有 `NPU_TILES=6` 的备选（报告 3.41 ms）；本实现用 report 的
  **turbo + optimization-level=2 performance-hint-override=latency** 组合。
- 与 `rife-npu-int8` 的 3.43 ms 差 0.08 ms（5.1 vs 4.1 测量 + 机时噪声）；结论一致。

### xmx C++ 路径（`gpu_smoke_rife_npu_bench.log`）

- 冷 compile **1.87 s**（cache=on，空目录）；预热首推 6.89 ms；init 合计 1.92 s。
  之后（有 blob）compile **0.04 s**。
- `[rife-npu bench]` 纯推理 n=50：平均 3.37 / **中位 3.36** / 最小 3.17 / 最大 3.58 ms。
- `[ifnet-bench]` 全桥（CB1 npuin → 同步 fence → infer → CB2 npuout → 同步 fence）**4.11 ms/对**：
  npuin 0.23 | infer 调用 3.46（输入 memcpy 0.06 + **ov_infer 3.37**，max 3.49 + 其他 0.03）|
  npuout 0.38 | 其他 0.04 ms。
- 注：该 smoke 没有游戏窗口，auto-target 等满 60 s 后才进 `[main] 运行中`（60 s 空等不属于 bench 耗时）。

### live DDA（假游戏 WinForms 60 fps，`tools\rife_live_npu.py`，14 s，`live_exp_npu\`）

| 指标（末 4 个 2s 窗口） | rife_npu | 基线（rife-live-exp，同 harness） |
|---|---:|---:|
| out fps | **120.0** (120.0–120.0) | ifnet_npu 120.0 / rife_gpu 120.0 |
| render fps | 60.0 | 60.0 |
| perf infer avg | **3.52 ms** (3.51–3.54) | ifnet_npu 6.53 / rife_gpu 3.78 |
| perf_total | 16.11 ms | 16.44 / 16.40 |
| lat_avg（中位） | **58.41 ms** (57.41–58.98) | ifnet_npu 59.60 / rife_gpu 61.08 |
| drain drop/events | 0 / 0 | 0 / 0 |

- 这是 **DDA** 路径（本机从 workspace 起 exe 的 WGC CreateForWindow 恒 0x80070005，xmx 自动回退 DDA
  的已知环境限制；config 的 capture 偏好仍 wgc，运行后已还原）。flow 输出非退化：
  `[rife-npu] pair#480 |flow|=(0.25 0.44 0.25 0.43)px mask mean=0.4401 infer=3.53ms (grid 256x128)`；
  15 s 跑到 pair#720（日志每 240 对一行，有 pair#0/1/2/240/480/720）。
- 改完后复测 `rife_gpu`（10 s）：out 120.0、infer 3.30 ms、lat_avg 60.06 → **并存 OK**。
  （`live_exp_npu\rife_live_gpu_after_refactor.json`；原 rife-npu 结果在 `rife_live_npu.json`）

## 实现（`RIFE_NPU_EXP.diff`，基于 GPU 档之上的增量）

- `src\rife_gpu.h/.cpp`：`RifeGpu::Init(model, openvino_dir, w, h, device="GPU"|"NPU")`。
  `"NPU"` → `ov_core_compile_model_props(core, model, "NPU", 3, props)`，props =
  `INFERENCE_PRECISION_HINT=f16`、`NPU_TURBO=YES`、
  `NPU_COMPILATION_MODE_PARAMS=optimization-level=2 performance-hint-override=latency`；
  `"GPU"` 原 props 不变。设备由 `Init` 的 device 决定日志 tag（`[rife-npu]`/`[rife-gpu]`）；
  NPU 用独立 cache 目录 `weights\gpu\ov-cache-npu`。in/out tensor、host-ptr、async 接口完全共用。
- `src\vk_renderer.h/.cpp`：`XMX_FG_BACKEND` 解析加 `rife_npu`（大小写不敏感）；新增
  `ifnet_rife_npu_`；`rife_npu` → `weights\gpu\rife415_lite_flowonly_128x256.xml`、`flow_nw_=256`、
  `flow_nh_=128`、`npu_flow_w_/h` 同值。`pc.rife` 复用；日志 tag/`bench` 标签随 `ifnet_rife_npu_`；
  Reset/清桥失败时一起复位。
- **flow 尺度**：**没有改任何 shader 常数** —— `ifnet_npuin.comp` 用
  `uv=(p+0.5)/(NW,NH)` 双线性下采样（等价 flow_eval 的 bilinear align_corners=False 缩放），
  `ifnet_npuout.comp` 用 `sx=src_w/NW=2.5`、`sy=src_h/NH=3.75` 乘 flow，
  `interp.frag` rife 分支按全屏 uv 双线性采样 NW×NH 的 RGBA16F flow/mask 图；全部由
  `flow_nw_/flow_nh_` 驱动。128×256 只是 `flow_nw_=256, flow_nh_=128`。
  `interp.frag` 只更新注释（+4 −2），`ifnet_npuin/npuout` 未改；t 平面仍 0.5、A2 odds/2t 流缩放沿用。
- `src\main.cpp`：`[main] 运行中` 的标签 `RIFE-NPU`（`ifnet_rife_npu()`）。
- 新增 `run-rife-npu.cmd`；`tools\rife_gpu_smoke.py` 的 `--backend` 加 `rife_npu`、过滤键加 `[rife-npu]`；
  `tools\convert_rife_flow_128x256.py`、`tools\bench_rife_npu_ir.py`、
  `tools\rife_live_npu.py`（由 rife-live-exp 的 rife_live_dda.py 改 backend 分流/输出目录）、
  `tools\make_npu_diff.py`。
- `weights\gpu\`：新 `rife415_lite_flowonly_128x256.xml/.bin` + `ov-cache-npu\*.blob`；
  旧 `..._288x160.*`、`ov-cache\` 未动。`release\` 镜像：新 exe、新 xml/bin、ov-cache-npu blob。
- 未改：`build-mingw.ps1`、`ifnet_npu.*`、npuin/npuout shader、其它 shader、`config.ini`、weights\npu。

## 验证清单 / 证据（都在 `xmx-framegen-gpu\`）

| 项 | 结果 | 证据 |
|---|---|---|
| 模型转换 / CPU 对照 | 输出 maxabs 0.0 | `convert_rife_flow_128x256.py` 输出（终端）|
| warp 画质（NPU f16 / CPU f32） | 30.231 dB / 6.882；30.205 / 6.905 | `flow_eval_ir128x256_*.json` |
| 5.1 NPU bench（50 次） | turbo 3.35 ms（默认 4.46 对照）| `rife_npu_bench_51.json` |
| 构建 | 成功（incremental 9.7 s，重编 3 cpp + 1 shader）| 构建输出；exe hash 见上 |
| selftests | cadence PASS / lowfps PASS | `npu_cadence_selftest.txt`、`npu_lowfps_selftest.txt` |
| xmx bench（C++） | 全桥 4.11 ms；纯推理中位 3.36 ms；compile 1.87 s | `gpu_smoke_rife_npu_bench.log` |
| live DDA（15 s，假游戏） | out 120.0 fps；infer 3.52；lat_avg 58.41；drain 0 | `live_exp_npu\dda_1_rife_npu.raw.log`、`rife_live_npu.json` |
| rife_gpu 回归 live（10 s） | out 120.0 fps；infer 3.30 ms | `live_exp_npu\rife_live_gpu_after_refactor.json` |
| 无窗口 `--run` smoke | 仅 auto-target 等 60 s、未进 init（**不算 PASS**）| `gpu_smoke_rife_npu_run_nowindow.log` |
| main / installed 未动 | 三处 exe hash `89A32923…4E36` | `live_exp\readonly_baseline_hashes.json` + 本轮 Get-FileHash |

复现关键命令（cwd = 工作区根）：

```powershell
$env:CI='true'; $env:PYTHONIOENCODING='utf-8'
pyov\python\python.exe rife-exp\run_with_ov251.py xmx-framegen-gpu\tools\convert_rife_flow_128x256.py
pyov\python\python.exe rife-exp\flow_eval.py --model xmx-framegen-gpu\weights\gpu\rife415_lite_flowonly_128x256.xml `
   --device NPU --precision f16 --hw 128 256 --t 0.5 --modes native --variants pure `
   --out xmx-framegen-gpu\flow_eval_ir128x256_NPU_f16.json
pyov\python\python.exe rife-exp\run_with_ov251.py xmx-framegen-gpu\tools\bench_rife_npu_ir.py `
   --model xmx-framegen-gpu\weights\gpu\rife415_lite_flowonly_128x256.xml --hw 128 256 `
   --configs f16,turbo_latency,turbo_tiles6 --warmup 5 --repeat 50 --out xmx-framegen-gpu\rife_npu_bench_51.json
py310\python\python.exe -X utf8 xmx-framegen-gpu\tools\rife_gpu_smoke.py --backend rife_npu --bench
py310\python\python.exe -X utf8 xmx-framegen-gpu\tools\rife_live_npu.py --order rife_npu --seconds 14
py310\python\python.exe -X utf8 xmx-framegen-gpu\tools\make_npu_diff.py
```

## 风险 / 限制

1. **30.231 dB 只比 30 高 0.231 dB**（14 个合成 case，t=.5，完整 warp 后），沿用 rife-npu-int8 报告
   的 caveat；`NPU_TURBO` 文档注明持续顶最高频/TDP（长期满载功耗），`turbo` 配置是这把快的关键。
2. live 是 **DDA 路径**（本机 WGC CreateForWindow 0x80070005 的回退；不是 WGC 验证），只跑了
   1 轮 15 s，**没有**做 rife_npu 的 live 抓帧 PSNR（画质证据是 14-case 离线 warp 复测）。
3. shader 里 128×256 的尺度靠 `flow_nw_/flow_nh_` 驱动的 flow 图 + npuout 的 sx/sy，本轮没有
   GPU 像素级抓帧对比；与 GPU 档同一路径、只换网格常数（且 interp.frag 的 rife 分支逻辑零改动）。
4. xmx 的 `rife_npu` 只在 **f16 + turbo** 配置；其它精度/网格不支持（固定 128×256 / H=128 W=256）。
   若删除 `weights\gpu\ov-cache-npu\`：首启 compile 回到 1.87 s（不是错误）。
5. 冷/热 compile 数字来自同一机时（NPU 空闲；rife-live-exp 已释放假窗口与锁）。5.1 与 4.1 的
   `flow_eval` 一致（30.231 精确相同）。

## 合并清单（Lead）

- 源码按 `RIFE_NPU_EXP.diff`：`src\rife_gpu.{h,cpp}`、`src\vk_renderer.{h,cpp}`、`src\main.cpp`、
  `shaders\interp.frag`（仅注释）；新增 `run-rife-npu.cmd`、`tools\convert_rife_flow_128x256.py`、
  `tools\bench_rife_npu_ir.py`、`tools\rife_live_npu.py`、`tools\make_npu_diff.py`；并给
  `tools\rife_gpu_smoke.py` 加 2 行。
- 拷 `weights\gpu\rife415_lite_flowonly_128x256.{xml,bin}`（+ 可选 `ov-cache-npu\`）。
- 重建 exe 或直接拷本副本 exe（1,557,967 B，`F95192…5C06A746`）；`release\` 已同步。
- `build-mingw.ps1`、`ifnet_npu.*`、npuin/npuout shader、weights\npu 不用动；**不要动 main/installed 的
  `89A32923…` exe**。
