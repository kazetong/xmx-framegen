# IFRNet → Intel NPU（OpenVINO C API）MVP 实施报告

> **历史快照（原文 v4 同步 MVP，2026-12-16）** — 结论仅代表当时版本；**当前 = v9，见 `README.md` §一**。
> 本文旧默认/旧 exe 已过时：后被 v5 异步、v6 lag=2、v8/v9 全取代；本文 `~70MB 回退常驻` 在 v7 起按需创建。保留作证据，勿按本文配当前版本。
> 原副本 `xmx-framegen-npu/` 已合并进主项目；本报告保留为 v4 的设计、数值验证与回退记录；文中「真游戏未测」等为当时状态，已由 v5 真游戏实测覆盖。

副本：`xmx-framegen-npu/`（独立副本，未改主项目 `xmx-framegen/`）。
机器：Core Ultra 7 258V / Intel Arc 140V iGPU / Intel AI Boost NPU（OpenVINO pip 包 `pyov`）。
目标：`ifnet=1 && npu=1` 时 IFRNet 全网络在 NPU 上跑（OpenVINO），GPU 只做下采样（npuin）+ 现有
`interp.frag` 合成；`npu=0` 保留原 GPU/XMX ifnet；`ifnet=0` 保留块匹配；NPU 不可用自动回退。

---

## 0. 结果摘要（TL;DR）

| 项 | 结果 |
|---|---|
| 数值：C++ NPU out4 vs pyov Python 同一 IR 同一输入（5 用例 × 4 输出） | **逐元素 max abs diff = 0，mean = 0**（bit-exact；`build/selftest/selftest_results.json`） |
| 数值：C++ 输出 host-ptr 绑定，out4 指针切换（10 槽轮转） | max diff = 0 |
| 数值：真实桌面帧 e2e 桥（npuin 采出的 in-buf → NPU → out4）vs pyov 复算 | max abs diff = 0（输入 img0/img1 ∈ [0.0017, 1.0] 非退化） |
| 纯 NPU 推理（in-process，50 次，out4@112×64） | **平均 2.38–2.47 ms / 中位 2.32–2.45 ms / min 1.73 ms / max 3.98 ms** |
| 独立 selftest（npu_selftest.exe，n=100） | 平均 2.01 ms / 中位 1.95 ms / min 1.56 ms / max 3.03 ms |
| **完整 NPU 桥基准**（`[ifnet-bench]`，gpu_bench --repeat 2 中位） | **4.04 ms/推理**（3.91 / 4.17）：npuin 0.20 + NPU 调用 3.30（其中 `ov_infer` 3.24）+ npuout 0.51 + 其他 0.03 |
| 同期 control：`--no-npu`（原 GPU/XMX ifnet，bench=1） | 9.27 / 10.64 / 11.09 ms/推理（3 次实测范围） |
| 启动一次性成本 | `compile_model("NPU")` 1.52–1.79 s；Init 总 1.51–1.83 s；首推 4.9–6.2 ms（含权重加载） |
| 端到端（真实 DDA 桌面采集，`--mult 2`，120Hz） | 渲染 60 fps → 输出 2x (120 fps)，`IFRNet=on(NPU)`；`[ifnet-npu] 推理 avg 3.09–3.17 ms (n=30)`；`[perf] 光流 0.25–1.82 \| XMX 0.55–2.19 \| 合成 3.92–5.65 \| 合计 4.73–9.66 ms`；无推理失败 |
| 回退（模型缺失 / openvino 目录缺失） | 打日志 → 自动回退 GPU ifnet，bench 正常出数（见 §6.4） |

> 结论：NPU 路径已打通且数值逐元素一致；bench 下 **4.04 ms vs 9.3–11.1 ms（GPU ifnet）**，约 **2.3–2.7×**。
> 实时循环里 `ov_infer` 实测 ~3.1 ms（与 NPU 频率/共享内存/GPU 并发有关），仍是同步 MVP。
>
> 口径：**4.04 ms = `npu-mvp-final` 的 repeat2 中位（3.91/4.17）**；**4.00 ms = 合并主项目后单次（`npu-main-merged`）**——
> 不同轮次，不矛盾；主项目 NPU 桥 bench 记作 **4.00–4.04ms**。

---

## 1. 改动清单

### 新增
| 文件 | 说明 |
|---|---|
| `src/ifnet_npu.h` / `src/ifnet_npu.cpp` | OpenVINO C API 封装 `class IfnetNpu`：**运行时动态加载** `openvino\openvino_c.dll` → `read_model` → `compile_model("NPU")` → infer request → 预热；输入/输出都用 host-ptr tensor（零拷贝），输出 4 张量直写 out4 指针。 |
| `shaders/ifnet_npuin.comp` | bind 0/1 = uPrev/uCur（采样 uv 与 `ifnet_prep` 完全一致），bind 11 = in-buf；把 2×[3,64,112] **NCHW f32 raw RGB**（不减 mean）写入 host-visible buffer。 |
| `shaders/ifnet_npuout.comp` | bind 12 = out4 f32 buffer，bind 3/4 = 现有 `ifnet_flow_image_` / `ifnet_mask_image_`；F=(flow0.x·sx, flow0.y·sy, flow1.x·sx, flow1.y·sy)，M=(mask, res.r, res.g, res.b)，sx=width/112, sy=height/64（与 `ifnet_out.comp` 语义一致）。 |
| `tools/npu_selftest.cpp` | 独立 NPU 数值/测速工具（不依赖 Vulkan/游戏）：读 `<case>_img0.bin/_img1.bin` → 写 `<case>_out4.bin`；打印 `[npu-bench]`；检查 out4 指针切换。 |
| `tools/npu_selftest.py` | 数值自测驱动（pyov python）：从 `tmp/npu-probe/ref_outputs.npz` 生成 5 用例 → 跑 `npu_selftest.exe` → pyov 对同一 IR/NPU/输入复算 → 比较 C++/pyov/ref，写 `build/selftest/selftest_results.json`。 |
| `tools/npu_dump_check.py` | 桥接数值检查：对 `XMX_NPU_DUMP_DIR` 落盘的 `npuin*.bin` 用 pyov 复算，与 `out4*.bin` 比较。 |
| `build-npu-selftest.ps1` | 构建 `build/npu_selftest.exe`（同一把 MinGW g++，只编 `ifnet_npu.cpp` + `npu_selftest.cpp`，不链接 OV）。 |
| `weights/npu/ifrnet_nowarp_out4.xml` + `.bin` | NPU IR（9.83 MB；从 `tmp/npu-probe/models` 拷贝）。 |
| `openvino/*.dll`（10 个，121.2 MB） | NPU-only 运行时子集：`openvino_c.dll`、`openvino.dll`、`openvino_ir_frontend.dll`、`openvino_intel_npu_plugin.dll`、`openvino_intel_npu_compiler.dll`、`openvino_intel_npu_compiler_loader.dll`、`openvino_intel_npu_vm_runtime.dll`、`tbb12.dll`、`tbbmalloc.dll`、`tbbbind_2_5.dll`。 |
| `openvino/include/openvino/c/*` | OpenVINO C 头（构建期 `-I openvino\include`，只用类型/枚举，不链接导入库）。 |
| `NPU_MVP.md` | 本文档。 |

### 修改
| 文件 | 说明 |
|---|---|
| `src/vk_renderer.h` | `RendererConfig::enable_npu`；`ifnet_npu()` 访问器；`ifnet_npu_` / `ifnet_gpu_` 标志；NPU 桥 buffer 数组 + 常驻映射；`ifnet_npuin/out` 两条管线；`IfnetNpu` 成员；3 个新方法；NPU 统计字段。 |
| `src/vk_renderer.cpp` | 资源：NPU 初始化（NPU 优先，GPU ifnet 回退）+ 每槽 in/out buffer（**HOST_VISIBLE\|HOST_COHERENT\|HOST_CACHED** 优先）+ 描述符 11→13（binding 11/12，STORAGE_BUFFER 池 4→6/槽）+ 管线；`RecordIfnetNpuIn`/`RecordIfnetNpuOut`；`RenderPair` NPU 分支（CB1→wait→CPU infer→CB2→present）；`RetireComputeFence` NPU 模式跳过 4..11 的 ifnet 分阶段读；`BenchIfnet` NPU 分支（`BenchIfnetNpu`）；`Shutdown` 释放 NPU 资源。 |
| `src/main.cpp` | config `npu=1` 读写 + 启动日志；CLI `--npu` / `--no-npu`；`cfg.enable_npu`；启动日志 `IFRNet=on(NPU)` / `on(GPU/XMX)` / `off(块匹配)`。 |
| `build-mingw.ps1`（保留 UTF-8 BOM） | 2 个新 shader；`-I$proj\openvino\include`；源码列表加 `ifnet_npu`；注释说明为何不静态链接 `openvino_c.dll`。 |
| `config.ini` | 加 `npu=1`。 |

### 其它
- `tools/bench_history.tsv`（共享工具自动追加）：新增 `npu-mvp-1` … `npu-mvp-final` 行。
- `build/selftest/`：`selftest_results.json`、`modes_log.txt`（模式/回退矩阵摘录）、`dump/*.bin`（桥接数值对照）、`cases/*`（输入）。
- 为跑 bench 杀了 1 个**残留的已安装实例**（`%LOCALAPPDATA%\xmx-framegen\xmx_framegen.exe` PID 22232，fg=0、19:55 启动、日志 19:59 后无更新，占着 `Local\xmx-framegen-single` 单实例 mutex；已获 lead 同意）。它导致副本 bench=1 静默退出（rc=0 无日志）。与主项目源码无关。

---

## 2. 运行时数据流（NPU 模式）

`RenderPair(frames, slot)`，`want_synth && ifnet_active_ && ifnet_npu_`：

```
acquire → 重置/开始 cmd_[slot] → 时间戳0 → host barrier
  CB1: ifnet_npuin.comp  (uPrev/uCur → in-buf f32 NCHW, binding 11)   [ts 4→5, ts1]
       prev copy (原逻辑)                                              [ts2 @ BOTTOM]
  end CB1 → vkQueueSubmit(CB1, fence) → vkWaitForFences（同步）
  CPU: in0=in_map (HOST_CACHED memcpy 0.01ms) → IfnetNpu::Infer → 写入 out4=out_map
  CB2: HOST_WRITE→COMPUTE barrier →
       ifnet_npuout.comp (out4 → ifnet_flow_image_/ifnet_mask_image_, binding 12→3/4) →
       COMPUTE→FRAGMENT barrier → ts3 @ BOTTOM
  end CB2 → 录制 present CB（原 interp.frag，pc.pad=2, net_t=t0_synth 不变）
  vkQueueSubmit(CB2, fence) + signal sem_compute_done_[slot]
  vkQueueSubmit(cmd_present, present_fence) ← 等 comp_done + acquire 信号量（原逻辑）
  present（原逻辑）
```

- **时间戳（NPU 模式）**：`0=开始 1=npuin结束 2=CB1结束(prev copy后) 3=CB2结束(npuout后)`。
  → `[perf]` 的「光流=npuin」「XMX=prev copy」「合成=NPU epoch（CPU infer+提交，墙钟）」「合计=ts3-ts0」。
  `RetireComputeFence` 在 NPU 模式不读 query 4..11（不产生 `[ifnet-perf]`）；改为每 30 次推理打：
  `[ifnet-npu] 推理 avg 3.12 ms (n=30, max 3.45) | npuin 提交→fence 1.03 ms（每 30 对帧）`。
- **描述符**：layout 11→13 binding；binding 11=in-buf、12=out4（STORAGE_BUFFER）。非 NPU 模式绑
  `weights_buffer_` 占位。binding 2/3/4/9 的流图/掩码图选择仍由 `ifnet_active_` 控制（NPU 下为真）。
- **`ifnet_active_` 语义不变**（统计/日志/描述符）：NPU 模式下仍为 true；新增 `ifnet_npu_`、`ifnet_gpu_`。
- **缓冲**：每槽 `in = 2×3×64×112 f32 = 168 KB`、`out = 8×64×112 f32 = 224 KB`，host-visible +
  coherent + cached，常驻映射（Shutdown 时 unmap）。选 `HOST_CACHED` 很关键：默认先匹配到的
  host-visible 类型是 type2（非缓存/WC），CPU 读 172KB 要 ~1.13 ms；type3（0xf=cached）只要 0.01 ms。
- **输出零拷贝**：`IfnetNpu::Infer` 用 `ov_infer_request_set_output_tensor_by_index` 把 4 个
  host-ptr 张量（指向 out4 的 4 段）直接绑给 OpenVINO，infer 结果直接写进 out-buf，省掉
  `get_output_tensor_by_index`+4×memcpy 的 ~1.16 ms；按 out4 指针缓存（渲染器 10 槽轮转 → 10 份）。
  实测切换指针后结果逐元素一致（selftest max diff 0，pyov 对照 max diff 0）。
- **OpenVINO 生命周期**：`IfnetNpu::Init`（动态加载 → read → compile("NPU") → request → host-ptr 输入 →
  预热 2 次，校验 4 个输出字节数 57344/57344/28672/86016）；`Shutdown` 逆序释放 + `FreeLibrary`，
  恢复 `SetDllDirectoryW`。**不静态链接** `openvino_c.dll`：否则缺 DLL 会在 main 之前 0xc0000135，
  无法回退；动态加载还能把运行时留在 exe 旁 `openvino\` 子目录（不必把 120MB 散在 exe 根目录）。
  `LoadLibraryExW(abs_path, LOAD_WITH_ALTERED_SEARCH_PATH)` + `SetDllDirectoryW(openvino_dir)` 让
  OpenVINO 自己加载的 NPU plugin/compiler 也能找到同目录依赖（实测无需改 PATH）。

---

## 3. 配置 / CLI / 回退

`config.ini`：`ifnet=1`（默认）、**`npu=1`（默认）**、`bench=1` 只跑基准后退出。

| CLI | 行为 |
|---|---|
| `--npu` / `npu=1`（默认） | `ifnet=1` 时优先 NPU；NPU 初始化失败 → 回退 GPU ifnet；GPU ifnet 也不行 → 块匹配 |
| `--no-npu` / `npu=0` | 原 GPU/XMX ifnet 路径（没动）；`[ifnet-perf]` 照旧 |
| `--ifnet` / `ifnet=1`（默认） | 启用 IFRNet（NPU 或 GPU） |
| `--no-ifnet` / `ifnet=0` | 块匹配（不初始化 NPU / GPU ifnet；`[ifnet-bench] ifnet 未启用，跳过`） |

回退逻辑（`CreateWorkingImages`）：先按原逻辑加载 GPU ifnet 权重/资源（`ifnet_gpu_`），再试 NPU
（`ifnet_npu_impl_.Init`）。`ifnet_npu_=true` → 走 NPU；否则 `ifnet_active_=ifnet_gpu_`。
NPU 初始化成功后若桥接 buffer 分配/映射失败 → Shutdown NPU 回退 GPU ifnet。
**运行时单次 infer 失败**：打日志（每 60 次节流一次）→ out4 清零（flow=0,mask=0,res=0 → `interp.frag`
退化成当前帧 uCur），不崩、不切模式（见 §7）。

日志示例（启动）：
```
[ifnet] 权重加载成功：9687 KB，36 层（学习型插帧）
[ifnet-npu] openvino_c.dll 已加载: ...\xmx-framegen-npu\openvino\openvino_c.dll
[ifnet-npu] IR 已读入: ...\xmx-framegen-npu\weights\npu\ifrnet_nowarp_out4.xml (16.81 ms)
[ifnet-npu] compile_model("NPU") 完成: 1.65 s
[ifnet-npu] 预热完成: 首推 6.15 ms（含权重加载）
[ifnet-npu] NPU 就绪: out4 = flow0[2]+flow1[2]+mask[1]+res[3] @ 112x64 f32（229376 B/次）
[ifnet-npu] NPU init 总耗时 1.68 s（compile+预热，一次性）
[ifnet-npu] IFRNet 走 NPU 推理（GPU ifnet 回退: 可用）
[ifnet-npu] 桥接 buffer x 10 槽: in 168.0 KB + out 224.0 KB / 槽（host-visible coherent 常驻映射）
...
[main] 运行中：Ctrl+Alt+Q 退出。XMX=on  IFRNet=on(NPU)  刷新率=120Hz  倍率=自适应(刷新率/源帧率)
```

---

## 4. 构建 / 运行

### 构建
```powershell
$env:TMP=$env:TEMP='C:\Users\xiaozheng\Documents\deepseek-harness\default-workspace\tmp\gcc-tmp'
powershell.exe -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-npu\build-mingw.ps1
# → xmx-framegen-npu\xmx_framegen.exe（~1.35 MB）+ build\shaders_gen.h（12 个 shader）
```
- `build-mingw.ps1` 保留 UTF-8 BOM（并保持 CRLF）；新增 2 个 shader、`-I$proj\openvino\include`、
  源码 `ifnet_npu`。
- **没有链接 `openvino_c.dll`**（与任务书建议的 smoke 直链不同，原因见 §2 生命周期）：CUDA 式导入表
  会让缺 DLL 直接启动失败，无法实现“回退不崩”。头文件仍来自 `openvino\include`。
- 自测工具：`powershell.exe -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-npu\build-npu-selftest.ps1`
  → `xmx-framegen-npu\build\npu_selftest.exe`。

### 运行（双击 / 快捷方式也可）
目录必须保持 exe 同级：`xmx_framegen.exe` + `openvino\`（DLL + include）+ `weights\npu\`（IR）
+ `weights\ifrnet_f16.bin`（GPU 回退仍需）+ `config.ini`。exe 自己按 `GetModuleFileNameW` 定位，
不依赖当前目录/PATH。OpenVINO 依赖系统自带的 `MSVCP140/VCRUNTIME140`、`ze_loader.dll`
（本机 System32 都有；换机若缺需装 VC++ 运行库/Intel NPU 驱动）。

```powershell
# 正常用（NPU 默认）
xmx-framegen-npu\xmx_framegen.exe --monitor 0 --mult 2
xmx-framegen-npu\xmx_framegen.exe --no-npu        # 原 GPU/XMX ifnet
xmx-framegen-npu\xmx_framegen.exe --no-ifnet      # 块匹配
# 离线基准（bench=1 只跑基准后退出；gpu_bench.py 会自动写 config）
py310\python\python.exe tools\gpu_bench.py --project xmx-framegen-npu --label npu-mvp
```
> 从其它 cwd 启动（例如快捷方式 `cwd=workspace 根`）也正常：`openvino_c.dll`/IR 都按 exe 目录解析
> （实测 bench `平均 4.09 ms/推理`）。
>
> `bench=1` 时的 `[ifnet-bench]` 行：`prep=npuin`、`enc=NPU 调用(ov_infer+输入memcpy)`、
> `out=npuout`、`dec4=其余(录制/提交)`、`dec3/dec2/dec1=0`。`gpu_bench.py` 会提示“无 dispatch(ms) 行”，
> 这是预期的（NPU 模式不写 54 个逐 dispatch GPU 时间戳）。`[npu-bench]` 是纯 NPU（50 次，不含 GPU 桥）。

---

## 5. 自测与证据

所有数字来自本副本实跑（GPU 锁内 `gpu_bench.py`；GPU 空闲 busy≈10%）。

### 5.1 数值：C++ NPU out4 vs pyov Python（同一 IR、同一输入、同一 NPU）
`pyov\python\python.exe xmx-framegen-npu\tools\npu_selftest.py --iters 100`
输入 = `tmp/npu-probe/ref_outputs.npz` 的 figures / smooth-shift / colorcast / noise / flat（112×64）。

| 用例 | flow0 max\|Δ\| vs pyov | flow1 | mask | res | 与 PyTorch fp32 参考 max\|Δ\|（flow0/flow1/mask/res） |
|---|---:|---:|---:|---:|---|
| figures | 0 | 0 | 0 | 0 | 0.0083 / 0.0075 / 0.0044 / 0.00081 |
| smooth-shift | 0 | 0 | 0 | 0 | 0.0126 / 0.0129 / 0.0026 / 0.00031 |
| colorcast | 0 | 0 | 0 | 0 | 0.0124 / 0.0112 / 0.0033 / 0.00025 |
| noise | 0 | 0 | 0 | 0 | 0.204 / 0.165 / 0.039 / 0.0255 |
| flat | 0 | 0 | 0 | 0 | 0.0129 / 0.0126 / 0.0014 / 3.4e-5 |

- 20/20 个输出 **max abs diff = 0.0，mean = 0.0**（bit-exact 一致）。
- 与 PyTorch fp32 参考的误差是 IR 的 fp16 量化误差（与 npu-probe REPORT §5 的 out4 误差同量级），
  不是桥接引入；独立验证者 npu-verify 的 sha256 对照也确认了 5 个 `*_out4.bin` 与 pyov 参考逐字节一致。
- 输出 host-ptr 绑定指针切换：`[selftest] 输出指针切换 A/B: max diff 0 (OK)`。
- 真实桌面 e2e 落盘对照（`XMX_NPU_DUMP_DIR`，见 §6.3）：npuin img0/img1 ∈ [0.0017,1.0]（非退化），
  `C++ npuin→NPU→out4 vs pyov(NPU): max abs diff = 0, mean = 0 (OK)`。
- 独立 verifier（npu-verify，task-14）结论：out4 语义/flow 缩放/输入方向/offsets 与实施一致；
  1080p 端到端（NPU out4 → 现有 interp）vs fp32 参考合成 PSNR = 68.38 / 69.43 dB（figures1080/shift1080），
  112×64 pred 80.97 dB。

### 5.2 性能（bench=1）
**最终版**（`gpu_bench.py --project xmx-framegen-npu --no-build --repeat 2 --label npu-mvp-final`）：
```
[ifnet-bench] 平均 3.91 ms/推理 | prep 0.17 | enc 3.25 | dec4 0.03 | dec3 0.00 | dec2 0.00 | dec1 0.00 | out 0.45 ms (NPU)
[ifnet-bench] NPU 分段: npuin 0.17 | infer 调用 3.25 = 输入 memcpy 0.01 + ov_infer 3.24 (max 3.58) + 其他 0.00 | npuout 0.45 | 其他(录制/提交) 0.03 ms
[npu-bench] 平均 2.38 ms/推理 | 中位 2.32 | 最小 1.79 | 最大 3.81 (n=50, out4@112x64, 纯 NPU 不含 GPU 桥)
（第 2 次）平均 4.17 ms/推理 | prep 0.22 | enc 3.35 | out 0.57 | npuin 0.22 | ov_infer 3.34 | npuout 0.57
→ 中位 4.04 ms/推理（3.91 / 4.17）
```
同期 GPU ifnet control（`bench=1 --no-npu`）：**11.09 ms**（另两次回退测量 10.64 / 9.27 ms）→ 约 2.3–2.7×。
调优轨迹（`tools/bench_history.tsv`）：

| label | 总 ms | 说明 |
|---|---:|---|
| npu-mvp-1..5 | 4.86 → 5.63 | 初版：`get_output_tensor`+4×memcpy 读回 ~1.16 ms；in-buf 非缓存 memcpy ~1.13 ms |
| npu-mvp-6 | 4.03 | in-buf 改 `HOST_CACHED` 类型（输入 memcpy 1.13→0.01 ms） |
| npu-mvp-final | **4.04**（repeat 2 中位） | + 输出 host-ptr 零拷贝（省 1.16 ms）后的稳定值；纯 NPU 2.38–2.47 ms |

> `ov_infer` 在整条链路循环里 ~3.2–3.4 ms，而纯 NPU 50 次循环是 2.32–2.45 ms（NPU 频率爬升/并发差异）；
> 实时循环里也是 ~3.1 ms。保守按 **3.1–3.3 ms** 规划。

### 5.3 端到端（真实 RenderPair，非 bench）
`xmx_framegen.exe --mult 2`（DDA 桌面 1920×1080，120Hz；无游戏），8 s 摘录（`build/selftest/modes_log.txt` A）：
```
[main] 运行中：Ctrl+Alt+Q 退出。XMX=on  IFRNet=on(NPU)  刷新率=120Hz  倍率=手动
[ifnet-npu] 推理 avg 3.09 ms (n=30, max 3.28) | npuin 提交→fence 0.95 ms（每 30 对帧）
...
[main] 渲染 60.6 fps -> 输出 2x (121 fps), 等帧+拿图 7.9/呈现 16.0/栅栏 0.0 ms, 单帧 8.16 ms
[perf] 光流 0.25 ms | XMX 0.55 ms | 合成 3.92 ms | 合计 4.73 ms
...
[main] 渲染 60.0 fps -> 输出 2x (120 fps), ..., 单帧 9.57 ms
[perf] 光流 1.82 ms | XMX 2.19 ms | 合成 5.65 ms | 合计 9.66 ms
```
- 合成链路确实走 NPU：`IFRNet=on(NPU)`、`[ifnet-npu] 推理 avg 3.09–3.17 ms` 每 30 对帧；
  无 `推理失败`、无 `渲染失败`；渲染 60fps → 2x 120fps。
- 注意 `npuin 提交→fence` 前 2 s 约 0.95–1.44 ms，之后 4.2–5.6 ms：**同步 wait 排在 GPU 队列里
  先前 FIFO present 之后**（MVP 的已知代价，见 §7）。此时 `[perf] 合计` 被 `npu epoch` 撑到 5–9.7 ms。
- 真实桌面帧桥数值对照：`XMX_NPU_DUMP_DIR=...\build\selftest\dump` 跑 `--mult 2` 4 s →
  `pyov\python\python.exe xmx-framegen-npu\tools\npu_dump_check.py <dump> npuin_e2e.bin out4_e2e.bin`
  → `npuin img0 [0.0017,1.0000] img1 [0.0017,1.0000]`；`max abs diff = 0, mean = 0 (OK)`。

### 5.4 模式 / 回退矩阵（`build/selftest/modes_log.txt`）
| 场景 | 日志/结果 |
|---|---|
| A. `--mult 2` 默认（npu=1,ifnet=1） | `IFRNet=on(NPU)`；`[ifnet-npu] 推理 avg 3.09–3.17 ms`；`[perf]` 正常；无失败 |
| B. `--no-npu --mult 2`（GPU ifnet） | `IFRNet=on(GPU/XMX)`；`[ifnet-perf] prep 0.10 \| enc 2.2 \| dec4 .. \| dec1 ..`；`[perf] 光流 14.6–15.8 ms`（原路径未动） |
| C. `--no-ifnet --mult 2` | `IFRNet=off(块匹配)`；无 NPU 初始化日志；`[perf] 光流 3.5–6.6` |
| D. `bench=1 --no-npu` | `[ifnet-bench] 平均 11.09 ms/推理` + `dispatch(ms)` 54 项（GPU ifnet bench 正常） |
| E. bench=1，删/改 `weights\npu\ifrnet_nowarp_out4.xml` | `[ifnet-npu] 初始化失败: 模型不存在…` → `NPU 不可用 → 回退 GPU ifnet` → `[ifnet-bench] 平均 10.64 ms` |
| F. bench=1，`openvino\` 目录缺失 | `[ifnet-npu] 初始化失败: 运行时不存在: …\openvino\openvino_c.dll` → 回退 GPU ifnet → `9.27 ms` |
| G. `bench=1 --no-ifnet` | `IFRNet=off(块匹配)`；`[ifnet-bench] ifnet 未启用，跳过` |

---

## 6. 复现命令速查

```powershell
cd C:\Users\xiaozheng\Documents\deepseek-harness\default-workspace
$env:TMP=$env:TEMP="$PWD\tmp\gcc-tmp"

# 1) NPU 构建（主 exe）+ 自测工具
powershell -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-npu\build-mingw.ps1
powershell -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-npu\build-npu-selftest.ps1

# 2) 数值自测（C++ out4 vs pyov NPU vs torch fp32 ref；写 build\selftest\selftest_results.json）
pyov\python\python.exe xmx-framegen-npu\tools\npu_selftest.py --iters 100

# 3) 基准（自动 build/config/lock；--no-build 复用已构建 exe）
py310\python\python.exe tools\gpu_bench.py --project xmx-framegen-npu --no-build --repeat 2 --label npu-mvp-final

# 4) 端到端（真实桌面采集 8s 杀掉；日志 xmx-framegen-npu\xmx-framegen.log）
xmx-framegen-npu\xmx_framegen.exe --mult 2
# 桥接 e2e 数值：设 XMX_NPU_DUMP_DIR=<dir> 后跑 4s，再
pyov\python\python.exe xmx-framegen-npu\tools\npu_dump_check.py <dir> npuin_e2e.bin out4_e2e.bin

# 5) 回退：--no-npu / --no-ifnet / 临时改名 weights\npu\*.xml 或 openvino 目录
```
> 跑基准前先确认没有别的 `xmx_framegen.exe` 在跑（单实例 mutex 会让 bench 静默 rc=0 无日志；
> 本机 tasklist 有时看不到跨权限实例，用 `Get-Process xmx_framegen` 确认）。

---

## 7. 已知限制 / 未做（建议下一步）

1. **同步 MVP**：`RenderPair` 里 CB1 提交后立刻 `vkWaitForFences`，再 CPU infer，再 CB2；没有和上一对帧
   的呈现/下一帧采集重叠。实时循环里 `npuin` 的 fence 会排在先前 FIFO present 后（4–5.6 ms），
   所以 `[perf] 合计` 被 NPU epoch 撑到 5–9.7 ms（bench 下无 present 队列时 4.04 ms）。
   下一步：独立 compute 队列 / 双缓冲 request / 把 infer 放到 worker 线程 + 下一帧再 wait，
   或把 npuin 提前到上一轮 present 之前提交。
2. **`ov_infer` 实测 3.1–3.3 ms**（bench 循环）/ 2.3–2.5 ms（纯 NPU 50 次）；不是 probe 报告里最热的
   1.8–2.5 ms（频率爬升 + GPU/CPU 并发 + host-ptr 共享内存路径）——按 3.1–3.3 ms 保守规划。
3. **GPU ifnet 资源仍被创建**（作为回退：f16 权重 9.7 MB、张量池 36.9 MB、split-K scratch 26.2 MB、
   5 条 GPU 管线）。NPU 激活时可以不建它们省 ~70 MB/启动时间；MVP 保留以便 Init 失败直接回退。
4. **无 OpenVINO 模型缓存**：每次启动 `compile_model("NPU")` 1.5–1.8 s（一次性；probe 测 cache 可降到 ~1.1 s）。
   可加 `CACHE_DIR`（`ov_core_set_property`）——未做。
5. **运行时单次 infer 失败** → out4 清零（mask=0 → interp 输出当前帧），不会热切 GPU ifnet；
   只有 Init 失败才回退 GPU。失败日志每 60 次一条。
6. **模式在 Init 固定**：`ifnet_npu_` 之后不热切（无 UI 开关；`--npu/--no-npu` 或 config 重启生效）。
7. **e2e 只测了 2x**（`--mult 2`，60→120 fps，桌面 DDA）。3x/4x 的 `interp.frag` 路径/`net_t` 未改；
   未验证 3x/4x 实际画面。**真游戏（RE9 等）未测**（当前无游戏运行；桌面 DDA 端到端已跑通）。
8. **F/M 图未落盘做 16F 读回验证**：npuout 的公式按 `ifnet_out.comp` 对照实现，并通过
   out4 逐元素一致 + 独立 verifier 语义结论间接保证；没有直接读回 RGBA16F 图与 GPU ifnet 输出逐像素比。
9. 只支持本机 x64 Windows / Intel NPU 驱动；OpenVINO DLL 子集 10 个 121 MB（全部从 pyov 包拷贝，
   `openvino_intel_npu_vm_runtime.dll` 依赖系统 `ze_loader.dll`；另外依赖系统 `MSVCP140/VCRUNTIME140`）。
10. `gpu_bench.py` 的 `any_xmx_running()` 在本机没识别出跨权限/已安装实例的 `tasklist` 异常（与本改动无关，
    需 `Get-Process` 手工确认）。
