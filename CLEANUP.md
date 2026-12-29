# xmx-framegen-clean · 代码清理报告（task-21）

> **历史快照（原文 v7，2026-12-16）** — 结论仅代表当时版本；**当前 = v9，见 `README.md` §一**。
> 本文旧默认/旧 exe 已过时：v7 报告（v6 基线）；已合入 main v7（−128 行、NPU 成功不预建 GPU ifnet 回退）。保留作证据，勿按本文配当前版本。

- 源：`xmx-framegen/`（v6，复制时 exe SHA256 `8010CB43…6B84`）→ 复制为 `xmx-framegen-clean/`，**只在副本内**改动。
  未改 `xmx-framegen/`，未改 `xmx-framegen-resize/`。
- 清理后 exe：`xmx-framegen-clean/xmx_framegen.exe`，SHA256 **`18074A5415820A380ED79369A420237514ACC9B2D879171AA99515EDDC4CC4E3`**（1,325.9 KB；清理前 1,329.2 KB）。
- 源码净变化：**−128 行**（−587 / +459；`src/` 6616 → 6488 行，9 个文件）。
- 完整 diff：`xmx-framegen-clean/cleanup.diff`（同 `verify/cleanup.diff`）。
- 构建：`build-mingw.ps1` 成功（12 shader + 5 cpp），`-Wall` **0 warning**（`verify/build-after.log`）。
  未改源码的基准重建也复现了原始 exe hash `8010CB43…`，说明构建可复现。

> 依据：`tmp/redundancy/code.md`（red-code 审计）。只做安全局部清理；行为保持不变。
> 验证脚本（新增，都在副本内）：`tools/verify_cli.py`、`tools/verify_numeric.py`、`tools/verify_saveconfig.py`、`verify/run_baseline_live.ps1`。

---

## 1. 做了什么

### a) 删 async 路径不可达的 `pending_present_` 块 + 改过时注释
- `src/vk_renderer.cpp`：`RenderPairNpuAsync` 开头 19 行 “上一轮遗留的最后一帧 present” 块整体删除
  （原 2176–2194；现见 `RenderPairNpuAsync` 开始处 2244–2250 的注释）。该块在 async 路径永远进不去：
  唯一 writer 在同步 `RenderPair`（`frames>1`），async 模式下 `pending_present_` 恒为 false。
- `src/vk_renderer.h` 的 `pending_present_*` 字段注释改为 “仅同步路径（GPU ifnet / 块匹配 / NPU sync）使用，
  NPU 异步在 `FinishOneNpuPair` 一次 present 完，不读写这三个字段”。**三个字段保留**（同步路径还在用）。
- async 里的步骤编号注释同步改为 0) 1) 2) 2b)。

### b) 删 dead descriptor binding 9（保留 10/11/12 原编号）
- 12 个 shader 的 `binding = N` 集合里没有 9（重新扫描确认：`interp.frag` 用 0/1/2/7/8，mask 是 8）。
- `src/vk_renderer.cpp::CreateDescriptors`：
  - layout：删 `b[9]`(binding 9)；数组 13→12；`b[9..11]` 改为 binding 10/11/12；`bindingCount` 13→12；
  - pool：`COMBINED_IMAGE_SAMPLER 5*kSlots → 4*kSlots`（storage image/buffer 数量不变）；
  - write：`w[13]→w[12]`，用 `kWriteBinding[12] = {0..8,10,11,12}` 设置 `dstBinding`；删重复的 `w[9]`；
    原 `view9/ii9` 改名 `view8/ii8`（binding 8 的 mask 图绑定值与原来 `w[8]` 完全一致）；
  - binding 10/11/12 的 buffer 绑定（split-K / npu in / npu out）不变。
- 验证：build + 全部 live/bench 路径（NPU / GPU ifnet / 块匹配）均跑通，无 validation 报错。

### c) 删零引用字段 / API（逐项 grep 调用点 0 后删除）
| 项 | 位置 | 处理 |
|---|---|---|
| `Renderer::Resize` | `vk_renderer.h` + cpp 实现 | 删（0 调用，TODO 返回 false） |
| `Renderer::npu_async()` | `vk_renderer.h` | 删 accessor（0 调用） |
| `Renderer::set_synth_t()` | `vk_renderer.h` | 删（0 调用；synth_t 只走 RendererConfig） |
| `Renderer::slot_tex()` | `vk_renderer.h` | 删 accessor（字段 `slot_tex_` 保留，内部仍用） |
| `bench_qmax_` | `vk_renderer.h` | 删（仅声明） |
| `debug_messenger_` + `VK_EXT_DEBUG_UTILS_EXTENSION_NAME` | `vk_renderer.h/.cpp` | 删字段 + 删请求的扩展（4→3）+ 删只为它的重试回退（从未创建 messenger） |
| `IfnetNpu::ready()` | `ifnet_npu.h/.cpp` | 删（0 调用） |
| `IfnetNpu::last_out_ms()` / `last_out_ms_` | `ifnet_npu.h/.cpp` | 删（恒 0；host-ptr 输出后无读回阶段） |
| `Impl::openvino_dir` | `ifnet_npu.cpp` | 删只写不读字段（Init 的 `openvino_dir` 参数保留） |
| `WgcCapture::zero_copy()` / `target()` | `wgc_capture.h` | 删（0 调用；Capture 用自己的字段） |
| `Capture::set_small_copy` / `small_copy_` + 64×64 分支 | `capture.h/.cpp` | 删（setter 0 调用 → 恒 false） |
| `Capture::set_no_flush` / `no_flush_` | `capture.h/.cpp` | 删；条件改回 `if (!skip_copy_)`（默认等价） |
| `main.cpp` `if (false) RegisterHotKey(...)` | `main.cpp` | 删死语句 |
| 排除名单重复 | `main.cpp` | `Progman`、`shellexperiencehost.exe` 各删 1 项（保留一份） |
| 注释 / 文案 | 多处 | `capture.cpp` “双缓冲”→“10 槽”；main 注释 “6 帧”→`g_lag`；`ifnet_npu.h` `last_total_ms` 注释去掉“输出拷贝”；XMX_SPLITK “缺省 0”→“未列出的层沿用 kSplitKDefault”；`capture_lag` 默认 3→2 与 main 对齐（main 每次都会设置）；`capture_lag_` 成员默认同样 3→2 |

删除后全局 grep：`Resize` / `set_synth_t` / `slot_tex(` / `npu_async()` / `last_out_ms` / `bench_qmax_` /
`debug_messenger_` / `VK_EXT_DEBUG_UTILS` / `set_small_copy` / `small_copy_` / `set_no_flush` / `no_flush_` /
`if (false)` / `.target()` 均 **0 命中**；`Progman` / `shellexperiencehost` 各剩 1 处。
`openvino_dir` 只剩 `IfnetNpu::Init` 的公开参数名/注释（原字段已删）。

### d) 修 `SaveConfig` 丢键（14 → 18 键）
- `src/main.cpp::SaveConfig` 补写 `mutex`、`plaincopy`、`diag`、`bench`（位置与 LoadConfig 语义一致：
  `mutex=%d` 用 `g_skip_mutex ? 0 : 1`，`plaincopy=%d` 用 `g_plain_copy ? 1 : 0`）。
  现在与 `LoadConfig` 读的 18 个键一一对应（`window` 仍只在非空时写，原逻辑不变）。
- 验证：`tools/verify_saveconfig.py` 把 `mutex=0, diag=1, plaincopy=0, bench=0` 写进 config，`diag=1` 跑起来后
  向 overlay 发 `WM_CLOSE` 正常退出（rc=0），再读 config：
  - 17 个键齐全（`window` 空 → 不写），**4 个曾经丢失的键都在**：`mutex=0, plaincopy=0, diag=1, bench=0`；
  - 非默认值 `mutex=0`、`diag=1` 被保留。结果：`PASS`。

### e) 去重 sync / async 逐字重复块（约 −100 行）
新增 8 个 `Renderer` 私有 helper（`vk_renderer.h` 声明、`vk_renderer.cpp` 实现，放在 NPU async 段之前）：

| helper | 替换的重复块 | 调用点 |
|---|---|---|
| `AcquireSwapImages(slot, frames, idx)` | acquire 循环 8 行 | async 2172 / sync 2348 |
| `PresentSwapImages(idx, sems, count)` | present 循环 17 行 | async 2216 / sync 2569 |
| `RecordPresentCommands(slot, idx, frames, pc, t_base, t_step)` | present CB 录制（reset/begin + draw lambda 17 行 + 循环 + end） | async 2176 / sync 2509 |
| `NpuInferAndDump(slot)` | NPU Infer + 失败退化 + `XMX_NPU_DUMP_DIR` 落盘 13+17 行 | async 2158 / sync 2484 |
| `WaitPresentSlot(slot)` | `if (present_pending_[slot]) { wait/reset/clear }` | async 2249 / sync 2345 |
| `RecordPrevCopy(cmd, slot)` | prev copy + barrier 11 行 | StartNpuPair 2111 / sync 2462 |
| `FrameTimeStep(frames)` | t_step 计算（3 处重复） | async / sync ifnet / sync present |
| `BasePushConstants()` | PushConstants 6 字段初始化（2 处） | async / sync |

- `t_base`/`t_step` 由调用方传：async 用 Start 时快照的 `P.t_base / P.t_step`（与原逻辑一致），sync 用 `synth_t_base_` + `FrameTimeStep(frames)`。
- `NpuInferAndDump` 合并了两份 `static int npu_fail_logs` / `npu_dump_n`：同一进程内 `npu_async_` 在 Init 后固定，
  只有一条路径会调用该 helper（async 为 frames>1 的 Finish；sync 为 npu_path），所以日志节奏/落盘文件名不变。
- 未合并 submit/semaphore 结构段（sync 的 `si[2]` 与 async 的 `s2/sp` 值不同，审计也建议不无脑合并）。
- 净 −128 行里，e) 贡献最大（`vk_renderer.cpp` −450/+370；`wgc_capture.cpp` 见 g）。

### f)（可选，已做）NPU 成功时不再预建 GPU ifnet 回退资源（约 72.6 MiB + 5 管线）
`CreateWorkingImages` 的初始化顺序改为 **先试 NPU**：
- 把原来 734–804 的 GPU ifnet 权重加载 + “无 f16 coopmat” 日志收进局部 lambda `initGpuIfnet()`（幂等，按需调用）。
- NPU Init 成功 → `ifnet_npu_=true; ifnet_active_=true;` **不调用** `initGpuIfnet()`；
  `ifnet_gpu_` 保持 false → 张量池 `if (ifnet_gpu_)`、split-K scratch、5 条 GPU ifnet 管线、5/6/10 描述符真 buffer 全部跳过；
  NPU 桥（b11/b12、npuin/npuout 管线、flow/mask 图、aux）照旧创建。
- NPU 不可用（`npu=0` / Init 失败）→ `initGpuIfnet()` → 原有 GPU ifnet 路径（行为同清理前）。
- NPU 桥接 buffer 分配/映射失败 → 关闭 NPU 后**再** `initGpuIfnet()` 按需回退 GPU ifnet（原来靠预建），日志改为失败后打印。
- NPU 成功时的日志改为：`[ifnet-npu] IFRNet 走 NPU 推理（GPU ifnet 回退资源未预建，NPU 不可用时按需创建）`。
- 省下（仅 NPU 成功路径）：权重 9,919,728 B（9.46 MiB）+ 张量池 1,934,496 f16×2B×10 = 38,689,920 B（36.9 MiB）
  + split-K 688,128 f32×4B×10 = 27,525,120 B（26.25 MiB） = **76,134,768 B ≈ 72.6 MiB**，外加 5 条 compute pipeline + 5 shader module。

证据（`xmx-framegen-clean/xmx-framegen.log` 的 NPU 成功 run）：
- 没有 `[ifnet] 权重加载成功` / `[ifnet] 张量池 …` / `[ifnet] split-K …` / `[ifnet] 5 条 GPU ifnet 管线创建完成`；
- 有 `[ifnet-npu] … 未预建…` → `桥接 buffer x 10 槽` → `流图/掩码图就绪` → `npuin/npuout 2 条桥接管线创建完成`；
- 回退路径日志正常（`npu=0` 与 NPU 缺失两种都验证）：`[ifnet] 权重加载成功：9687 KB，36 层` → `张量池 … 36.9 MB` →
  `split-K partial 2.62 MB x 10 槽` → `5 条 GPU ifnet 管线创建完成`。

### g)（可选，已做）`wgc_capture.cpp` 小重复抽 helper
- 新增文件内 `CloseCaptureFrame()`（IClosable::Close + Release，原 4 处）、`GetFrameTexture()`（surface→DxgiInterfaceAccess→ID3D11Texture2D，原 3 处）；
  新增 `WgcCapture::UpdateSourceTime(void*)`（源帧时间戳 EMA，原 2 处，Grab 返回值忽略、GrabTexture 记 `frame_st`）。
- 只抽了这 3 个（审计里的低风险项）；`Init` / `InitZeroCopy` 的大段 WinRT 装配样板（~55 行）**没抽**（风险中）。

---

## 2. 没做 / 留待后续（风险或超出“安全局部清理”）

| 审计项 | 未做原因 |
|---|---|
| §2 重建路径状态重置（`fence_pending_ / present_pending_ / have_prev_` 在 `Init/Shutdown` 不清 → 重建可能永久等 fence/自旋） | 真实潜在 bug，但要设计 `ResetRuntimeState()` 并做故障注入验证；超出本次“安全清理”，未改（建议单独修）。 |
| §5 NPU sync 的 `pass_times` 语义（sync 的 `render_ms` 不含 CPU infer） | 仅日志/统计语义，改统计口径属行为变更；未改。 |
| §6 `Init` vs `InitZeroCopy` 大段样板去重（~55 行） | WinRT 引用计数/失败清理路径多，风险中；未做。 |
| §7 陈旧构建文件（`CMakeLists.txt`/`cmake/`/`Makefile`/`build.ps1`，约 235 行） | 属于主项目 `fix-tools` 的范围；副本里原样保留（未动）。 |
| §9.2 `lag` 收紧 1→2..8 / 零拷贝 `lag` 下限 | 行为变更（用户配 lag=1 会从“卡死”变“忽略”）；未改，保留原逻辑。 |
| §9.3 `XMX_SPLITK` 列表语义 | 只改了注释；未改解析（“未列出的层沿用默认表”）。 |
| §9.4 env 存在即生效（`XMX_NPU_SYNC=0` 仍同步） | 行为变更/文档事项；未改。 |
| §11 `ifnet_npu.cpp` 预热仍走 `RunInfer`（~55 行 + 3 个 DLL 必需符号） | 可减但需改预热路径并复测 NPU；风险中，未做。 |
| §12 main 重建片段重复 / 常量 static_assert | 低价值、非本次清单；未做。 |
| §15 陈旧副本 `src_prev`、backup-*、旧 exe/log | 属于 `fix-assets`；复制时已排除 `release/`、`backup-*`、`src_prev`。 |
| 文档 / README / CLI docs 的出入 | 属于 `fix-docs`；未动任何 `.md`（本报告除外）。 |

---

## 3. 验证证据

环境：本机 Arc 140V + Intel NPU；测试时**没有 RE9 进程**，DDA 采桌面 1920×1080@120Hz。
所有 GPU 测试走 `tools/gpu_bench.py` 锁 + GPU 空闲检查（`gpu_live.py` 同）；每次 live 10s。
注意：`xmx_framegen.exe` 用 `Local\xmx-framegen-single` 单实例 Mutex（跨副本），
测试期间 `fix-resize` 也在跑它的 exe；有一次 baseline bench 与它重叠 → 我们的 exe 撞 Mutex 直接 rc=0 无日志，
等它退出后重试成功（见 `verify_numeric.py` 的等待重试逻辑）。所有数据均在没有别的 xmx 进程时测得。

### 3.1 bench（`gpu_bench.py --no-build --repeat 3`，中位数；NPU 路径）
| | 总 ms/推理 | prep | enc | dec4 | out | wall |
|---|---|---|---|---|---|---|
| 清理前 `clean-baseline-npu` | **4.17**（4.05–5.07，范围 24.5%） | 0.39 | 3.53 | 0.04 | 0.24 | 9.6 s |
| 清理后 `clean-after-npu` | **4.13**（4.00–4.18，范围 4.4%） | 0.22 | 3.60 | 0.04 | 0.23 | 8.7 s |

→ 差 −0.04 ms（−1.0%），在噪声内（首次 baseline 4.05–5.07 波动较大）。数据已记入 `tools/bench_history.tsv`。

### 3.2 DDA live（`gpu_live.py --seconds 10`，10s 窗口）
| 场景 | exe | 渲染 → 输出 fps | `[perf]` 光流/XMX/合成/合计 ms | 其他 |
|---|---|---|---|---|
| 默认 NPU 异步 | 清理前 | 60.0 → 120.0 | 0.65 / 0.57 / 4.13 / 5.35 (n=5) | — |
| 默认 NPU 异步 | 清理后 | 60.0 → 120.0 | 0.56 / 0.45 / 4.03 / 5.06 (n=5) | `[ifnet-npu]` 推理 avg 3.19 ms, CB1 wait 0.00, depth=3 |
| `XMX_NPU_SYNC=1`（NPU 同步） | 清理前 | 60.0 → 120.0 | 0.93 / 2.87 / 4.50 / 8.47 | avg 3.12 ms, npuin wait 4.67 |
| `XMX_NPU_SYNC=1`（NPU 同步） | 清理后 | 60.0 → 120.0 | 1.21 / 2.67 / 4.69 / 8.51 | avg 3.14 ms, npuin wait 4.58；日志确认 `异步流水线: 关闭→同步 MVP` |
| `npu=0`（GPU ifnet） | 清理前 | 51.0 → 102.0 | 14.46 / 0.00 / 0.76 / 15.11 | ifnet-perf n=17 |
| `npu=0`（GPU ifnet） | 清理后 | 52.1 → 104.0 | 14.51 / 0.00 / 0.54 / 15.20 | ifnet-perf n=17；`GPU/XMX` 后端 |
| `ifnet=0`（块匹配） | 清理前 | 60.0 → 120.0 | 5.55 / 1.06 / 0.57 / 7.21 | n=4 |
| `ifnet=0`（块匹配） | 清理后 | 60.0 → 120.0 | 5.23 / 0.91 / 0.43 / 6.58 | n=5 |
| **NPU 缺失**（把 `openvino/` 临时改名，npu=1） | 清理后 | 51.0 → 102.0 | 14.65 / 0.01 / 0.60 / 15.25 | 回退 GPU ifnet；`NPU 初始化失败: 运行时不存在` → `NPU 不可用 → 回退 GPU ifnet` |
| CLI `--no-npu`（config npu=1） | 清理后 | 51.3 → 103 / 50.8 → 102 | — | 后端 `GPU/XMX`；`verify_cli.py` PASS |
| CLI `--no-ifnet`（config ifnet=1） | 清理后 | 60.0 → 120.0 | — | 后端 `块匹配`；`verify_cli.py` PASS |
| CLI `--no-npu --no-ifnet` | 清理后 | 60.0 → 120.0 | — | 后端 `块匹配`；`verify_cli.py` PASS |

（清理前后 live 用同一台机、同一 DDA 桌面源、同一 10s 窗口；波动主要来自源 fps/系统负载，量级/行为一致。）

### 3.3 数值等价（baseline exe vs clean exe，bench 落盘逐字节比）
用 `tools/verify_numeric.py`：同一 bench、同一初始状态落盘，比较 SHA256：
| 产物 | 大小 | baseline SHA256 | clean SHA256 | 结果 |
|---|---|---|---|---|
| NPU bench `npuin.bin` | 172,032 B | `2cbbeef1249170a43854962fa5b19fba628470c70beb9ce23e15a0f05cb891f2` | 同左 | **IDENTICAL** |
| NPU bench `out4.bin` | 229,376 B | `c597193e6324787f543a5577cff2eec574641dbb3cf57c5b469a0919a0a2db33` | 同左 | **IDENTICAL** |
| GPU ifnet 张量池（`XMX_DUMP_TENSOR`） | 3,868,992 B | `ecab49c449caba14a258d3c308f59fa82b98d87547c151752f0962a85484a961` | 同左 | **IDENTICAL** |

→ NPU 输入/输出与 GPU ifnet 整网络 36 层张量池（slot0）逐字节一致（清理没有改任何计算/采样/权重）。
产物留在 `verify/npu_base|npu_after/*.bin`、`verify/gpu_tensors_{base,after}.bin`。

### 3.4 SaveConfig（见 d）
`verify_saveconfig.py` → `keys=17 missing=[] preserved {mutex:0, plaincopy:0, diag:1, bench:0}`，PASS。

### 3.5 行为/静态检查
- 12 开 shader 的 binding 使用集重新扫描：无 binding 9；binding 10/11/12 仍被对应 shader 使用（`ifnet_conv`/`splitk_reduce`: 5,6,10；`ifnet_npuin`: 0,1,11；`ifnet_npuout`: 12,3,4）。
- 清理后 grep：被删符号 0 引用（见 c）。
- 未改 `build-mingw.ps1`（BOM 保留）、shader、权重、`embed_shaders.py`。
- 运行日志中无 Vulkan validation/`acquire 失败`/`present 失败`/`VK` error；正常退出路径（WM_CLOSE）rc=0。

---

## 4. 风险 / 兼容性注意（合并前请确认）

1. **日志文案变了**（脚本若 grep 旧行需注意）：
   - NPU 成功路径不再出现 `[ifnet] 权重加载成功…` / `[ifnet] 张量池 …` / `[ifnet] split-K …` / `[ifnet] 5 条 GPU ifnet 管线创建完成`，
     改为 `[ifnet-npu] IFRNet 走 NPU 推理（GPU ifnet 回退资源未预建，NPU 不可用时按需创建）`。
     `tools/gpu_bench.py` / `gpu_live.py` 的解析规则不依赖这些行（grep 过），本次验证也确认 NPU/gpu 两种 bench 都能被工具解析。
   - NPU 初始化失败的 `NPU 不可用 → 回退 %s` 改到 `initGpuIfnet()` 之后打印（内容/语义相同，顺序略变）。
2. **`ifnet_gpu_` 语义**：现在表示“GPU ifnet 回退资源已创建”（NPU 成功时为 false）。仅内部变量，已 grep 全部使用点；
   `CreateDescriptors` 在 NPU 模式下把 binding 5/6/10 绑到 `weights_buffer_` 占位（与“GPU ifnet 不可用”时一致，
   NPU 路径的 shader 只读 0/1/2/8/11/12 等，不读 5/6/10；live/bench 已验证）。
   若今后 NPU 运行时失败要热回退 GPU ifnet：**仍然没有**运行期回退（清理前也没有），Init 阶段才回退。
3. **f 的一个未实测分支**：NPU init 成功但 NPU 桥 buffer 分配/映射失败的“再回退 GPU ifnet”路径，只做了代码检查（低概率失败）；
   NPU 缺失 / npu=0 / bridge 未触发失败的路径均已实测。
4. **SaveConfig 写入的 config.ini 多 4 行**（`mutex/plaincopy/diag/bench`）——这是修复目的；下次保存后会补上这 4 个键。
5. `RendererConfig::capture_lag` / `capture_lag_` 默认 3→2（main 每次都赋值，实际无影响）。
6. 行号整体前移（`vk_renderer.cpp` 3037→2957 等）；以后在主项目 cherry-pick 其他基于旧行号的补丁需重定位
   （`fix-resize` 的改动也在副本里，合并时以函数/文本为锚点）。
7. `pending_present_*` 三字段和同步路径“最后一帧留到下次 RenderPair 开头 present”的逻辑**保留**（GPU ifnet / 块匹配 / NPU sync 的延迟特性依赖它）。
8. e) 合并后 helper 的 `static` 计数器（`npu_fail_logs` / `npu_dump_n`）由一份持有，但同进程只走一条路径（`npu_async_` Init 后固定）。
9. `XMX_NPU_DUMP_DIR` 落盘从 sync 的“前 2 帧”/async 的“前 2 对”合并为一份文件名（`npuin_e2e.bin` / `out4_e2e.bin`）——清理前两边文件名就相同；行为一致。

---

## 5. 交付物 / 改动清单（均在 `xmx-framegen-clean/`）

- 源码（9 个）：`src/vk_renderer.cpp`(−80)、`src/vk_renderer.h`(+5)、`src/main.cpp`(+3)、`src/capture.cpp`(−5)、`src/capture.h`(−4)、
  `src/wgc_capture.cpp`(−39)、`src/wgc_capture.h`(+1)、`src/ifnet_npu.cpp`(−6)、`src/ifnet_npu.h`(−3)；**未改** `common.h`、`ifrnet_layers.h`、`stats_window.h`、`app.rc`、shaders、build 脚本。
- 文档/验证：`CLEANUP.md`（本文件）、`cleanup.diff`、`tools/verify_cli.py`、`tools/verify_numeric.py`、`tools/verify_saveconfig.py`、
  `verify/run_baseline_live.ps1`、`verify/build-after.log`、`verify/config.raw.ini`、`verify/npu_base|npu_after/*.bin`、
  `verify/gpu_tensors_{base,after}.bin`、`verify/xmx_framegen.after.exe`。
- `baseline-xmx_framegen.exe` = 清理前 exe（`8010CB43…`，用于 A/B）。
- 共享工作区**只**追加了 `tools/bench_history.tsv` 6 行（gpu_bench 自动写入，label：`clean-baseline-npu`、`clean-after-npu`、
  `clean-baseline-npu-dump`、`clean-after-npu-dump`、`clean-baseline-gpu-dump`、`clean-after-gpu-dump`）；
  未改 `tools/*.py`（fix-tools 在并行改，本报告依赖的 gpu_bench/gpu_live 接口当时可用）。
- `xmx-framegen-clean/xmx-framegen.log` 为测试追加的日志（非源码）；`config.ini` 已恢复为原始内容（sha256 与 `verify/config.raw.ini` 一致）。

## 6. 复现命令（workspace 根）

```powershell
$env:TMP = "$PWD\tmp\gcc-tmp"; $env:TEMP = $env:TMP
powershell.exe -NoProfile -ExecutionPolicy Bypass -File xmx-framegen-clean\build-mingw.ps1
# bench（NPU，中位）：
python tools\gpu_bench.py --project xmx-framegen-clean --no-build --repeat 3 --label clean-after-npu
# live（默认 NPU async / sync / npu=0 / ifnet=0）：
python tools\gpu_live.py --project xmx-framegen-clean --ifnet 1 --npu 1 --seconds 10 --no-build --no-record
$env:XMX_NPU_SYNC='1'; python tools\gpu_live.py --project xmx-framegen-clean --ifnet 1 --npu 1 --seconds 10 --no-build --no-record; Remove-Item Env:XMX_NPU_SYNC
python tools\gpu_live.py --project xmx-framegen-clean --ifnet 1 --npu 0 --seconds 10 --no-build --no-record
python tools\gpu_live.py --project xmx-framegen-clean --ifnet 0 --seconds 10 --no-build --no-record
# 数值 A/B / CLI 烟测 / SaveConfig（会临时换 exe/config，自动恢复）：
python xmx-framegen-clean\tools\verify_numeric.py
python xmx-framegen-clean\tools\verify_cli.py
python xmx-framegen-clean\tools\verify_saveconfig.py
```
**注意**：`xmx_framegen.exe` 有 `Local\xmx-framegen-single` 全局单实例 Mutex（跨副本）——跑测试前先确认没有别的
`xmx_framegen.exe`（包括 `xmx-framegen-resize` 的实例），否则新进程会直接 rc=0 退出且不写日志。
