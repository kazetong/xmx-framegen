# xmx-framegen GPU RIFE 档（`XMX_FG_BACKEND=rife_gpu`）

2026-12-20 · xmx-gpu-tier · 只在副本 `xmx-framegen-gpu\` 内改动。**main / installed 未动**：
`xmx-framegen\xmx_framegen.exe` 与 `xmx-framegen\release\xmx_framegen.exe` 仍是
`89A32923…4E36`，与开工前一致。**默认后端仍是 NPU IFRNet**，RIFE GPU 是独立 env 开关。

## TL;DR

- 新后端：`XMX_FG_BACKEND=rife_gpu` → OpenVINO 2026.5.1 **GPU f16** 跑 288×160
  `rife415_lite_flowonly`（flow 4ch + mask 1ch）→ 现有 npuout 桥写 RGBA16F 流/掩码图 →
  `interp.frag` 新 rife 分支做**全分辨率纯 mask blend**（无 res、无 A1、无 A3）。
- 不设 / `XMX_FG_BACKEND=ifnet_npu`（或 `npu`）→ 原 NPU IFRNet（默认，未改行为）。
- 离线 shader 数学复算（14 case，fp16 图量化也复刻）：**32.416 dB / Canny 5.180**（t=.5，与实验一致）。
- GPU f16：纯 infer 中位 **2.28–2.58 ms**（n=50）；全桥（npuin 0.22 + infer 2.70 + npuout 0.16）**平均 3.11–3.34 ms/对**；
  compile 冷 2.08 s（写 cache），cache 命中 0.69–0.78 s。60→120 的 8.33 ms/对预算里模型+桥约 3.1–3.3 ms，
  余 ~5 ms 给 interp/present（**未做 live，所以没有游戏内端到端帧率**）。
- 5.1 runtime 也跑通了默认 NPU IFRNet（`--bench`：纯 NPU 中位 5.26–5.91 ms @224×128；selftests PASS）。
- 未做：live 游戏 A/B、实际 GPU 帧的 shader 像素级抓帧对比、320×240 高画质档（只做了 288×160）。

## 怎么开

```powershell
$env:XMX_FG_BACKEND = 'rife_gpu'      # 或 ifnet_npu / npu；不设 = ifnet_npu 默认
.\xmx_framegen.exe                    # config.ini 照旧（副本 config.ini bench=0 已还原）
```

- 日志：`[backend] XMX_FG_BACKEND=rife_gpu（RIFE flow+mask，GPU f16 288×160）`；
  `[rife-gpu] compile_model("GPU", INFERENCE_PRECISION_HINT=f16) 完成: … s (cache=…)`；
  `[rife-gpu] 预热完成: 首推 … ms`；`[rife-gpu] 输出统计(t=.5 warmup): flow|x|=(…) mask mean=…`；
  启动后 `[main] 运行中 … IFRNet=on(RIFE-GPU)`；前 3 对及每 240 对一次 `[rife-gpu] pair#N 输出: |flow|=(…)px mask mean=… infer=…ms`。
- `XMX_FG_BACKEND` 大小写不敏感；未知值打 `[backend] 未知 … → 默认 ifnet_npu`。
- `XMX_NPU_TIER` 在 rife_gpu 下被**忽略**（固定 288×160 网格）。`--no-npu` 会连 RIFE 一起关掉
  （`cfg.enable_npu` 门控）→ 回到旧的 GPU ifnet / 块匹配；要看 RIFE 别加 `--no-npu`。
- **失败回退**：rife_gpu Init 失败（模型/GPU 插件/C API 缺符号）→ 打 `[rife-gpu] RIFE GPU Init 失败 → 回退默认 NPU IFRNet 路径`
  并在同一次 Init 里继续走原 NPU IFRNet 初始化。
- 模型文件：`weights\gpu\rife415_lite_flowonly_288x160.xml`（519,419 B）+ `.bin`（10,466,464 B），
  静态输入 `[1,7,160,288]` f32；输出顺序 `Add_5`=flow `[1,4,160,288]`，`Sigmoid`=mask `[1,1,160,288]`。
  由 `rife-exp\models\rife415_lite_flowonly.onnx` 经 `tools\convert_rife_flow_ir.py` 转出（CPU f32 对照：maxabs 0.0）。
- 运行库：整个 `openvino\` 目录换成 `rife-exp\ov251_site\openvino\libs\` 的 5.1 DLL 全集
  （**2026.5.1-23908-ab249a03430**，含 `openvino_intel_gpu_plugin.dll` / npu / cpu / ir / onnx frontend …，23 个 DLL 222 MB），
  `openvino\include` 同步 5.1 头。`release\openvino` 也镜像了（副本的 release 只做齐包，**没有安装到系统**）。
  compile cache：`weights\gpu\ov-cache\*.blob`（8.9 MB，可删；删了首启回到 ~2 s 编译）。

## 数据流（最小侵入：复用 NPU 异步流水线）

```
uPrev/uCur (全屏) ── npuin.comp（同一 shader，NW×NH=288×160，已有 32 线程/wg）──► in-buf 6 平面 [3,160,288]×2
   in-buf 扩成 7 平面：第 7 平面在 Init 时填 0.5（t 平面常量；npuin 只写前 6 平面，永不覆盖）
   ── RifeGpu::InferBegin（memcpy 2×3 平面 → in_buf[1,7,160,288] → ov_infer_request_start_async("GPU" f16)）
   ── 现有异步流水线照旧：与延迟 present 重叠 → InferEnd(wait + staging 5 平面 → out4[0..5) )
   ── out4 前 5 平面 = flow0[2] | flow1[2] | mask[1]（布局与 IfnetNpu 的 out4 前 5 平面相同；5..8=res 恒 0）
   ── npuout.comp（未改）：F=(flow0.x*640/288, flow0.y*480/160, flow1.x*640/288, flow1.y*480/160)，M=(mask,0,0,0)  RGBA16F
   ── interp.frag pad==2 里 pc.rife!=0 分支：uv 双线性放大 flow/mask → warp prev/cur → pure mask blend → clip
```

- 实现细节：`Renderer::ifnet_npu_` 仍为 true（这样 10 槽 npuin/npuout buffer/图/异步 pending 队列、延迟 present
  全都原样复用）；新增 `ifnet_rife_` 区分引擎。`RifeGpu` 在 `rife_gpu.cpp`，接口与 `IfnetNpu` 同
  （Init/Infer/InferBegin/InferEnd/last_*ms/last_error），内部动态 LoadLibrary `openvino_c.dll`（4.1 没有
  `ov_core_compile_model_props`，5.1 有；用它传 `INFERENCE_PRECISION_HINT=f16`，非变参）。
- 输入/输出绑定：input host-ptr tensor 指向常驻 `in_buf`（7 平面）；两个输出 host-ptr tensor 指向
  `out_stage`（flow@0，mask@4×plane）。`InferEnd` 只 memcpy 5 平面（=5×46080×4 = 921,600 B）到 out4。
- 缓冲尺寸（Init）：RIFE in-buf = 7×288×160 f32 = 1,290,240 B/槽（IFRNet 仍是 2×3×…，未变）；
  buffer/图数量、descriptor、pipeline 都没加新的（npuin/npuout 2 条桥管复用）。
- `interp.frag`：`PushConstants` 末尾新增 `int32_t rife`（36→40 B，push range 仍 128 B；GLSL PC 同位置加 `int rife`）。
  rife 分支在 pad==2 的开头、在 IFRNet A3 早退之前 return：
  `tt=clamp(t,.05,.95); fk=(2tt, 2(1−tt)); m=sigmoid(logit(m)+ln((1−tt)/tt)); w0=tex(uPrev, (frag+fl.xy*fk.x)*inv); w1=tex(uCur, (frag+fl.zw*fk.y)*inv); out=clip(m*w0+(1−m)*w1)`。
  无 res、无 A1 clamp、无 A3 早退（实验：pure 32.416 vs shader 31.167 dB）。
- 网络永远喂 **t=0.5**；t≠.5 走实验推荐的 **scale + A2 odds**（不喂 native t）。
- `ifnet_npu_impl_` 的 10 处调用改成 `Flow*` 小分发（infer begin/end、同步 infer、last_*ms、last_error），
  `MaybeLogRifeStats()` 打输出统计；`BenchIfnetNpu()`（`bench=1` 路径）两种引擎都能跑、`XMX_NPU_DUMP_DIR` 两种都能 dump。

## 改动文件

| 文件 | 改动 |
|---|---|
| `src/rife_gpu.h` / `src/rife_gpu.cpp` | **新**：RifeGpu（OV 5.1 C API 动态加载；GPU f16 compile；[1,7,160,288]→flow+mask；同 IfnetNpu 的同步/异步接口；日志/计时/错误） |
| `src/vk_renderer.h` | include；`PushConstants.rife`；`ifnet_rife_` / `rife_gpu_impl_`；`Flow*` 分发声明；`MaybeLogRifeStats`；`ifnet_rife()` |
| `src/vk_renderer.cpp` | Init 解析 `XMX_FG_BACKEND` + RIFE Init（失败回退 NPU）；rife in-buf 7 平面/t 平面 0.5/out 清零；`pc.rife`；Flow* 分发；bench 两种引擎；Shutdown 清理 |
| `shaders/interp.frag` | PC 加 `int rife`；pad==2 的 rife 纯 mask blend 分支（19 行） |
| `src/main.cpp` | `[main] 运行中` 的 backend 标签：rife → `RIFE-GPU` |
| `build-mingw.ps1` | 源列表加 `rife_gpu`（脚本 BOM 保留、LF 不变） |
| `weights/gpu/*` | **新**：IR xml+bin、ov-cache（见上） |
| `openvino/*`、`release/openvino/*` | 4.1 → 5.1 DLL 全集 + include；`release/xmx_framegen.exe`、`release/weights/gpu` 同步为本副本新 exe/权重（仅副本打包，未安装） |
| `tools/*.py`（新） | convert_rife_flow_ir / bench_rife_ir / bench_rife_io / validate_rife_gpu / validate_rife_dump / rife_gpu_smoke / make_gpu_diff |
| `GPU_RIFE_TIER.diff` | 7 个源码文件的 unified diff（`git` 不在本机，用 difflib 生成：build-mingw +1−1、interp.frag +19、main.cpp +4−1、vk_renderer.cpp +137−25、vk_renderer.h +17、rife_gpu.h +62、rife_gpu.cpp +507） |

未改：`ifnet_npu.*`、`ifnet_npuin/npuout.comp`、其它 shader、`config.ini`（bench=0 已还原）、
`weights/npu/*` 模型与 4.1 时代 npu cache 文件（5.1 可读，实测 cache=on 0.05 s）。

## 验证（全在副本，GPU 测都持 `tmp\gpu-bench.lock`）

### 1) 构建 & selftests

- PS5.1 `build-mingw.ps1 -Clean` 成功（22.8 s）；之后两次日志/文案改动增量重建（7 s）。
- 最终 exe：`--cadence-selftest` **PASS (fails=0)**，`--lowfps-selftest` **PASS (fails=0)**
  （输出 `gpu_cadence_selftest.txt`、`gpu_lowfps_selftest.txt`；这两个是纯逻辑自测，不碰 GPU）。
  *注：在 PowerShell 里 `Start-Process -Wait` 跑 lowfps selftest 会卡住（环境怪癖，不是 exe）；用 Node spawnSync / `& exe` 直接跑正常。*

### 2) 默认 NPU IFRNet 在 OV 5.1 下还能跑（关键）

`tools\rife_gpu_smoke.py --backend ifnet_npu --bench`（临时 config bench=1，跑完还原）：

| 项目 | 结果 |
|---|---|
| `[ifnet-npu] openvino_c.dll 已加载` / IR 读入 | 5.1 runtime OK；IR 43 ms |
| `compile_model("NPU")` | 首次 1.95 s（cache=on，**可用**）；之后 0.05 s |
| 预热首推 | 11.54 ms |
| 纯 NPU 50 次（224×128 默认 tier） | **中位 5.26–5.91 ms**（5.27–7.23 / 4.98–6.13，两次） |
| 全桥平均（npuin→infer→npuout） | 7.94–8.52 ms（enc 7.50–7.90，ov_infer 7.45–7.85） |
| `[main] 运行中` | `IFRNet=on(NPU)`；`XMX_FG_BACKEND=ifnet_npu（默认：IFRNet NPU）` |

→ 5.1 替换后**默认路径的 init + bench 正常**，未做默认路径的 live 游戏验证（本轮无游戏）。
只测了 224×128（默认 tier）；112×64/176×96 没测。

### 3) GPU RIFE 编译 / 推理 / 全桥（bench=1，`XMX_FG_BACKEND=rife_gpu`）

| 项目 | 结果（多次 run 的区间） |
|---|---|
| compile_model("GPU", f16) | **冷 2.08 s**（写 cache 那一次）；**cache 命中 0.69–0.78 s**（cache=on） |
| 预热首推（含权重上传） | 4.82–5.51 ms |
| 纯 infer（n=50，预绑 host-ptr tensor，`ov_infer_request_infer` 墙钟） | **中位 2.28 / 2.58 ms**（min 2.09–2.11，max 3.72–3.84） |
| 全桥 `[ifnet-bench] 平均 … (rife_gpu)` | **3.11–3.34 ms/对** = npuin 0.22–0.23 + infer 调用 2.70–2.89（输入 memcpy 0.09 + ov_infer 2.59–2.77，max 3.55–3.59）+ npuout 0.16–0.21 + 其他 0.02–0.04 |
| 对照 Python 同 IR（`bench_rife_ir.py`，cm([x]) 与 create_infer_request 两种都测） | 中位 2.53 / 2.56 ms；ONNX 2.32 ms → C++ 桥没有引入额外推断开销 |

- 有一次 run 纯 infer 4.04 ms（同时别的 agent 的 CPU flow_eval 在跑；之后两次回到 2.28/2.58）——**噪声，别引用第一次的 4.04**。
- 口径：这里的「全桥」是 bench 的**同步** CB1(npuin)→infer→CB2(npuout) 平均；live 异步流水线（CB1 fence / 延迟 present
  overlap）的每对 epoch 没有单独测（无游戏）。live 的每对实际预算 = 这里 3.1–3.3 ms 的同步负载 + 异步调度开销。
- 60→120 预算 8.33 ms/对：模型+桥 3.1–3.3 ms，余 ~5 ms 给 interp（历史全屏 warp ~0.24–0.37 ms）+ present。
- 320×240 高画质档没做（只实现 288×160 静态 IR）。

### 4) 离线数值（numpy/torch 复刻 shader 数学；14 case）

`tools\validate_rife_gpu.py`：f0/f1 bilinear(align_corners=False)→288×160 → 本副本 **IR + OV 5.1 GPU f16** →
npuout 缩放 (640/288, 480/160) + **float16 RGBA16F 量化** → 双线性放大 flow/mask → warp(align_corners=True,border) →
pure mask blend / t≠.5 时 flow×2t + mask logit odds → clip。结果写 `gpu_rife_validation.json`。

| t / 模式 | 本副本 shader 复刻 PSNR / Canny | 实验数字（rife_exp） |
|---|---:|---:|
| 0.5 pure | **32.416 / 5.180**（median 32.147） | 32.416 / 5.180 |
| 1/3 scale | 32.370 / 5.150 | 32.360 / 5.155 |
| 2/3 scale | 33.071 / 4.784 | 33.071 / 4.784 |

- t=.5 逐 case worst5：zoom_gate 27.71、particles 29.48、xhair_white_shift 29.59、fg_speeds 29.91、rot_dial 30.04（与实验一致）。
- 1/3 的 +0.01 dB 差来自：实验先在低分辨率 mask 上做 A2 odds 再放大，shader 在双线性放大后做（实现差异，量级 0.01 dB）。
- 与实验差别只在 fp16 存图/采样舍入，t=.5 与 2/3 复现到小数点后 3 位。
- **C++ 桥 dump 复核**（`tools\validate_rife_dump.py`，`gpu_smoke_dump\`）：bench 落盘 `npuin.bin`（1,290,240 B = 322,560 floats =
  7×46,080）与 `out4.bin`（1,474,560 B = 368,640 floats = 8×46,080）。Python 用同一 IR + 5.1 GPU f16 重算：
  **flow maxabs 0.0、mask maxabs 0.0**，res 5..8 平面恒 0，t 平面全 0.5（均值 0.500000）。
  ⚠ 这次 bench 的 npuin 来自 DDA 尚未出新帧的**全黑图**（img0/img1 mean 0）→ 它证明的是**打包/规格/桥/主机指针张量接线完全一致**，
  真实图像数值靠上面的 14-case 复刻（不是这个 dump）。

### 5) 启动 smoke（无游戏；`--monitor 0 --mult 2`，9–12 s 后 terminate）

- 12 s run：`[main] 运行中 … IFRNet=on(RIFE-GPU)`，拿到 3 对（静态桌面 DDA 只在画面变化时给帧）：
  `|flow|=(0.01 0.01 0.01 0.01)px mask mean=0.4522`，infer 3.64/3.82/3.90 ms；9 s run（最终 exe）：3 对，
  infer 3.38/3.12/2.94 ms，mask mean 0.4518，`flow=0.01 px`（静止桌面，预期接近 0）。
- 进程是脚本主动 terminate（`forced=True rc=1`，不是崩溃）；日志没有 VK error / 异步推理失败。
- 无游戏 → **没有 live A/B、没有游戏内 quality/fps、没有在游戏 GPU 负载下的 3 ms 数据**。
- interp rife 分支只在上述静止桌面 smoke 里真实跑过（flow≈0.01px，等于近似选一帧）；**没有抓帧做 GPU 像素级对比**。

## 风险 / 限制

1. **无 live**：3 ms 是空载 bench；游戏占 GPU 时 OV GPU 推断可能变慢（与旧 NPU 路径不争 GPU 不同），需实机 A/B 才能定论。
2. **shader 分支的真实 GPU 执行**没有和 14-case 的 numpy 复刻做逐像素对比；数学一致性由复刻（同一公式、同样 fp16 量化）+ 编译通过 + 静止桌面 smoke 支撑。
3. **5.1 runtime 全量替换**：默认 NPU IFRNet 的 init+bench 通过、selftests PASS，但没做默认路径 live。若担心，可另建两份 runtime 目录按 backend 切（本轮没做）。
4. 只支持 288×160 固定 IR（`weights\gpu\..._288x160.xml`）；**没有** 320×240 / native-t / 其它网格。`XMX_NPU_TIER` 在 rife 下无效。
5. rife 复用 NPU 异步流水线（depth 2、lag=2、defer_present=0；日志实况）；没有调 `XMX_NPU_DEPTH` 等。RIFE 期间 `[ifnet-npu]` 日志前缀仍在（桥/排队沿用），引擎日志是 `[rife-gpu]`。
6. 相对实验 32.416 dB 的差别只有 fp16 图舍入/odds 顺序（0.01 dB 级）；相对 IFRNet176 的 +6.7 dB 是**实验**的 14 个合成 case，本轮只复算未做新的游戏评估。
7. 权重 10.5 MB + OV 5.1 运行时 222 MB（原 4.1 121 MB）→ 副本/安装包变大 ~110 MB；GPU plugin 必需。
8. 未动 main/installed；副本 `release\` 已做齐包（新 exe + weights\gpu + 5.1 openvino），Lead 合并时按下面清单搬。

## 合并清单（Lead）

- 拷 `src\rife_gpu.h`、`src\rife_gpu.cpp`；合 `src\vk_renderer.h`、`src\vk_renderer.cpp`、`src\main.cpp`（4 行标签）、`shaders\interp.frag`、`build-mingw.ps1`（源列表）—— 直接看 `GPU_RIFE_TIER.diff`。
- 拷 `weights\gpu\`（xml + bin；ov-cache 可选）。
- 用 5.1 的 DLL 全集 + include 替换 `openvino\`（并同步 `release\openvino\`）：来源 `rife-exp\ov251_site\openvino\libs\{*.dll}` 与 `...\include`。**不换 runtime 的话 5.1 的 `ov_core_compile_model_props` 符号不存在，rife Init 会失败并回退旧 NPU 路径**（默认路径还能跑）。
- 重建 exe；把 exe/weights 同步到 release，再按原流程安装。本轮**没有**执行安装，也没有改 main。

## 产物 / 证据（都在 `xmx-framegen-gpu\`）

- `xmx_framegen.exe`：1,555,512 B，SHA-256 `653B47C612514102D33929338766E2D259B58A7A72C894CA13300EA8355EDB49`
  （`release\xmx_framegen.exe` 同 hash）。
- `weights\gpu\rife415_lite_flowonly_288x160.xml` SHA-256 开头 `A710879C581D8E06…`（519,419 B）；
  `.bin` `0A67857972672B55…`（10,466,464 B）；`ov-cache\*.blob` 8,881,408 B。
- `GPU_RIFE_TIER.diff`（源码 unified diff，46 KB）。
- `gpu_rife_validation.json`（14-case × 3 t 的逐 case + aggregate）。
- `gpu_smoke_rife_gpu_bench.log`、`gpu_smoke_ifnet_npu_bench.log`、`gpu_smoke_rife_gpu_run.log`。
- `gpu_cadence_selftest.txt`、`gpu_lowfps_selftest.txt`、`gpu_smoke_dump\{npuin,out4}.bin`。
- 复现脚本：`tools\rife_gpu_smoke.py`（持锁跑 bench/run）、`tools\validate_rife_gpu.py`、`tools\validate_rife_dump.py`、
  `tools\bench_rife_ir.py`、`tools\bench_rife_io.py`、`tools\convert_rife_flow_ir.py`、`tools\make_gpu_diff.py`。
  例：`py310\python\python.exe -X utf8 xmx-framegen-gpu\tools\rife_gpu_smoke.py --backend rife_gpu --bench`
  （env 里已设 `XMX_FG_BACKEND`，脚本会临时改副本 config bench=1 并还原）。
