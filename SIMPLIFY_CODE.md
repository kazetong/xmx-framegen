# 代码简化实施 · 副本 `xmx-framegen-simp`（task-46 / simp-code2）

- **基线**：main v9（`xmx-framegen/`），exe `SHA-256 FF6F56B7…B998B1`（1,412,414 B），源码 17,181 行（src 15,694 + shaders 1,487）。
- **产物**：`xmx-framegen-simp/xmx_framegen.exe` SHA-256 **`87EE4E232DEC727AD69007D808DF8C2E01D4F21CA45B605E6ECB81768C512B76`**（1,399,649 B）；`SIMPLIFY_CODE.diff`（unified diff，路径 `a/src/...` → `b/src/...`，共 +326/−637）；本文件。
- **行数**：**17,181 → 16,870（净 −311 行，−1.8%）**：src −306、shaders −5。逐文件：`main.cpp −40`、`vk_renderer.cpp −283`、`vk_renderer.h +4`、`wgc_capture.cpp −4`、`ifnet_npu.cpp −3`、`ifnet_npu.h −2`、`capture.h −2`、`common.h +24`（新增 EnvFlag/EnvInt/LogVerbose）、`interp.frag −5`。
- **构建**：`powershell -File xmx-framegen-simp/build-mingw.ps1`（12 shader 全重编译 + g++ `-std=c++20 -O2 -Wall`），0 warning、链接成功。只改了 9 个源文件；未改 main（main 的 .md 是 simp-docs2 在改）。
- **应用**：在 `xmx-framegen/` 根目录 `git apply ../xmx-framegen-simp/SIMPLIFY_CODE.diff`（或 `patch -p1`）。**注意 main 的 .md 已有别的 agent 改动，本 diff 只含 9 个代码/着色器文件。** diff 是 **LF-only**（与 `tmp/` 里历史 diff 同约定）。`wgc_capture.cpp`、`common.h` 在 main 是 **CRLF**，GNU patch 打在 CRLF 原件上会把行尾变成混合（内容对、行尾不逐字节一致，`patch -p1` 已验证内容等价）；要逐字节一致就直接从 simp 拷贝这 2 个文件（或全部 9 个；simp 的源码 = v9 源 + 本 diff，行尾保持原样）。

> 说明：报告估计 A 档 −400~480 + B 档 −110~140；**实际净 −311**。差额主要是「日志」：报告估 −120~140，实测净 −40（见 §1 的账；为保持 `[main]` 格式兼容 gpu_live 正则、保留 verbose 全部明细与 `[main]` 细节，没有把它压到 430 B 的极简版）。所有 lead 点名的 A/B 项都已落地；未做的只有 D 档（`--synth-t`、`copy/mutex/plaincopy` 等，见 §8）。

---

## 1. 日志瘦身：默认 5 行/2s，`XMX_LOG_VERBOSE=1` 恢复明细

### 默认（WGC/DDA、NPU 同构）每 2s 恰好 5 行
实测样例（DDA 1080p，NPU，20 fps 负载）：

```
[main] 渲染 19.8 fps -> 输出 2x (40 fps), 等帧+拿图 0.0/呈现 3.9/栅栏 0.0 ms, 单帧 4.04 ms | 源窗口 0.0 ms (0.0 fps)
[perf] npuin 0.05 | prevcopy 0.13 | epoch 3.14 ms | 合计 3.33 ms | NPU infer 3.36 (max 4.13) / CB1wait 0.00 / presblk 0.50 (n=40, defer=1)
[lat] 源帧→present 平均 156.83 ms / 最大 165.06 ms (n=40；WGC SystemRelativeTime / DDA LastPresentTime → RenderPair 返回)
[grab] gap avg 1.75 / max 3.82 ms (n=40) | drain 窗内丢 0 帧/0 次 | 累计丢 0 帧/0 次
[pace] present 间隔 p50 0.08 / p90 51.47 / max 58.15 ms | >12ms 40/80 | 阻塞 avg 0.25 / max 1.77 | 等图 avg 0.00 / max 0.02 | loop other 2 ms
```

- **`[main] 渲染`**：保留 v9 原格式（fps/倍率/等帧+拿图/呈现/栅栏/单帧；gpu_live 的 `RE_RENDER`/`RE_RENDER_DETAIL` 仍匹配），末尾追加 `| 源窗口 … ms (… fps)`（原 `[capture]` 里的源 fps；gpu_live `RE_SRC` 的正则能匹配，但它先匹配 RE_RENDER 就 continue 了 → 见 §7 工具兼容）。
- **`[perf]`**：NPU 路径用真实含义 **`npuin | prevcopy | epoch | 合计`**，并把 NPU 每窗统计（infer/max、CB1wait、presblk、n、defer）并进同一行。GPU ifnet / 块匹配路径保持原 `光流 | XMX | 合成 | 合计`（GPU ifnet 才有 `[ifnet-perf]`，不变）。
- **`[lat]`**：原文原样。
- **`[grab]`**：压缩版（gap avg/max、n、窗内 drain、累计）。
- **`[pace]`**：1 行摘要（present p50/p90/max、>12ms、阻塞、等图）+ **`loop other N ms`**（原 `[loop2]` 的未归因量）。
- 默认不再有：`[capture]`、`[ddastat]`、`[capture2]`、`[pace] t`、`[guard]`、`[loop]`、`[fence]`、`[loop2]`、每 30 对的 `[ifnet-npu] 推理`/`[npu-async]`。
- **`[guard]` 状态变化**（开/关）仍即时打（原逻辑保留，未改文案）。
- **`[pacing]`、`[quality]`、`[main] 运行中`、所有启动/[vk]/[ifnet-npu] init 行**保留。

### `XMX_LOG_VERBOSE=1`（默认 0）恢复明细
每 2s 额外输出（实测 13 行/2s，3 个稳态窗）：
`[capture]`（WGC 时写 **`等 D3D12 fence`**，DDA 写 `等 D3D11 拷贝`）、`[ddastat]`（**仅 DDA**）、`[capture2]`（**仅 DDA**，`仅光标`→**`无新帧(no-frame)`**）、`[grab]` 全量、`[pace]` 全量直方图、`[guard]`、`[fence]`、`[loop2]`（迭代次数 + 2s 归因；原 `[loop]` 的平均值并入/由 totals÷次数可得）、`[ifnet-npu] 推理 avg … | CB1 wait …`（格式与旧版相同，n=本窗对数而非固定 30）、`[npu-async] epoch = CB1wait + copy + start + inferwait + outcopy + 其它 | 并行 presblk | defer`。
- NPU 统计从「每 30 对打 2 行」改成「每 2s 窗累计、main 通过 `Renderer::take_npu_stats()` 取走并清零」（`NpuStats` 结构；`npu_frames_` 窗口计数）。默认合进 `[perf]`，verbose 另打两行。
- 删掉的纯统计字段：`win_dt_ms / win_old_t_err / win_ema_ms_sum / win_tstep_sum / win_timing_ms_sum / win_tn / win_tfallback` + 每对 `step_eff` 统计块 + `[pace] t` 行（≈ −55 行；旧 EMA 误差百分比、dt p50 不再输出；`t_mode`、`T_ema` 仍在 `[pacing]` 启动行；`[pace] t` 的下线是报告 §3.2 的建议）。
- `[loop]` 与 `[loop2]` 合并（verbose 只留 `[loop2] 迭代 N 次，…` + `[fence]`）。

### 日志量实测（同一 1080p DDA + NPU 负载，GPU 被 re9 压到 ~92%；同机、同配置、前后相邻）
| | 稳态 2s 窗 | 行/2s | 字节/2s | 换算 |
|---|---|---|---|---|
| v9 基线 | 6 窗 | **15.7** | **1,932** | **3.48 MB/h** |
| 改后默认 | 5 窗 | **5.0** | **653** | **1.18 MB/h**（−68% 行 / −66% 字节） |
| 改后 `XMX_LOG_VERBOSE=1` | 3 窗 | 13.0 | 1,647 | 2.96 MB/h（≈旧量级，但 NPU 从每 30 对折成每 2s） |
| 报告里 50 fps WGC 基线（引用） | 18 窗 | 19.7 | 2,150 | 3.69 MB/h → 同形状默认 5 行 ≈ 0.65 KB ⇒ ~1.2 MB/h（−75% 行） |

（上表 1,932 B 是 UTF-8 字节；与报告“按字符”口径差 ~2 倍，但前后同口径可比。默认行比报告 430 B 略长，因为 `[main]` 保留完整明细 + 源 fps，NPU 统计并进了 `[perf]`。）

### 误名修正
- `[perf]` NPU：`光流 | XMX | 合成` → **`npuin | prevcopy | epoch`**（含义：npuin=GPU 采样+桥；prevcopy=prev 拷贝；epoch=CPU 墙钟）。监控面板同步改成 `npuin … prevcopy … epoch … ms`（GPU 路径仍是 光流/XMX/合成）。
- `[capture]`：WGC 下 **`等 D3D12 fence`**；DDA 仍是 `等 D3D11 拷贝`。
- `[capture2]`：**`无新帧(no-frame)`**（WGC 下 no_frame_ 是 GrabTexture 空轮询）。
- `[ddastat]` / `[capture2]`：仅 DDA 打（WGC 恒 0 → 不进日志；verbose 也不打）。
- `[ifnet-npu] OPT_NPU_ASYNC: async_infer=…` → **`[ifnet-npu] async: defer_present=…`**（去掉内部代号；`异步流水线: 开启（depth=…, lag=…）` 保持原格式以兼容 gpu_bench/gpu_live 的 RE_NPU_PIPE）。

---

## 2. env 清整：27 → 11 个（7 核心 + 2 A/B + 1 回滚 + 1 新日志开关）

**统一按值解析**（`common.h`：`EnvFlag` / `EnvInt`）：未设=默认；`0/off/false`=关；`on/true`/非零=开。**不再有「存在即开」**（`XMX_NPU_EARLY=0` 不再反而开 early）。

保留（11）：
| env | 默认 | 说明 / 变化 |
|---|---|---|
| `XMX_NPU_DEPTH` | 3（范围收紧 **2..4**） | 异步流水线深度；`=1`/非法 → 保持默认 3（同步 MVP 已删，不再可回退） |
| `XMX_NPU_DEFER_PRESENT` | FIFO=1 / 非FIFO=0 | 延迟 present；`=0` 立刻 present |
| `XMX_FPS_GUARD` | 1 | 低帧保护总开关（值型） |
| `XMX_FPS_GUARD_FORCE` | −1 | 1=强制直通、0=强制关（A/B） |
| `XMX_WGC_DRAIN` | 1 | 有界 drain 开关（值型；上限固定 12） |
| `XMX_NPU_DUMP_DIR` | 未设 | npuin/out4 dump（调试） |
| `XMX_TEST_REBUILD_AT` | 未设 | selftest 定时重建（未改） |
| `XMX_T_MODE` | 3 | 只认 **0=旧 D/dt（A/B）、非0→3=等速 t=1−D/T̄**；1/2 分支已删（`=1/2` 现在等价 3；`abc`→atoi 0→0，与 v9 同） |
| `XMX_NPU_EARLY` | 0 | A/B opt-in 早 Finish（值型；现 `=0` 为关、`=1` 为开） |
| `XMX_OVERLAY_ALPHA` | 255 | 回滚保险：`=254` 旧 v8 blend；`EnvInt` 值型 |
| `XMX_LOG_VERBOSE` | 0 | **新增**：恢复 2s 明细（§1） |

删 17：`XMX_OVERLAY_NOREDIR`、`XMX_OVERLAY_DWM`、`XMX_T_REAL`、`XMX_SWAP_IMAGES`、`XMX_SPLITK`、`XMX_IFNET_RINGCLAMP`、`XMX_IFNET_MASK_REWEIGHT`、`XMX_IFNET_STATIC`、`XMX_IFNET_MASK_SHARP`、`XMX_NPU_SYNC`、`XMX_NPU_ASYNC_INFER`、`XMX_NPU_VERIFY_LEGACY`、`XMX_NPU_NO_EARLY`、`XMX_DUMP_TENSOR`、`XMX_FPS_GUARD_LO`、`XMX_FPS_GUARD_HI`、`XMX_WGC_DRAIN_MAX`。

固化值：`FPS_GUARD_LO=15.0 / HI=18.5`（`kGuardLo/kGuardHi` 常量，[pacing] 日志仍打印）；A1–A3 画质全开；`SWAP_IMAGES=8`；`WGC_DRAIN_MAX=12`；`T_REAL=1`（始终用本对真实时间戳，异常回退 EMA）；`OVERLAY` NOREDIR/DWM 去掉；A5 `mask_sharp` 去掉。

---

## 3. A 档其余清理

- **t_mode 1/2**：`FrameTimeStep`（删 mode2 均分、mode1 末端对齐）、`SynthTBase`、main 的 `step_eff` 全部只认 0/3；A/B 的 `T_MODE=0` 保留（实测可跑）。
- **画质 A 档**：`QualityOpts`/`quality_env_on`/`kQq*` 全删（−45 行）；`interp.frag` 的 A1 抗振铃、A2 mask odds 重加权、A3 静态/零流早退 **无条件开启**（等价旧默认 qflags=7）；A5 `mask_sharp` 及 `if ((pc.qflags&8))` 删除；`PushConstants` 删 `net_t`（shader 从未读）、`qflags`、`mask_sharp`，从 44 B → 32 B（C++ 与 GLSL 同步，32B 对齐）。`[quality]` 启动行保留（固定值；每次 Init 打，重建会再打一次，旧版进程只打一次——纯日志差异）。
- **`XMX_SPLITK` 解析器**：整段删（−34 行，含 `all=`/列表/off 解析）；`kSplitKDefault[36]` 原表保留（默认行为不变）。
- **`XMX_DUMP_TENSOR`**：整段 49 行删；`ifnet_tensor_buf_` 的 `TRANSFER_SRC` usage 一并去掉（只为此 dump 存在）。
- **`XMX_NPU_VERIFY_LEGACY`**：整段 32 行删（async-vs-legacy out4 对照；结论已在 OPT_NPU_ASYNC.md）。
- **`XMX_NPU_NO_EARLY`**：删；`XMX_NPU_EARLY` 改为值型并保留（opt-in）。
- **死 API/字段**：`Renderer::last_npu_finished_slot()` + `npu_last_finished_slot_`；`IfnetNpu::infer_inflight()`；`IfnetNpu::last_start_ms()`/`last_start_ms_`；`Capture::wgc_src_time()`；`PushConstants::net_t`（2 处赋值）。
- **重复检查**：main 的 `capture.size_changed()` 在 z-order 0.5s 块里原有一份重复 `flagChanged` 分支，**删**（主循环开头的检查保留，唯一入口）；`[resize]` 注释同步。
- `g_plain_copy` 错位注释改正（原写「0 = 不用分层窗口」）。

## 4. 隐藏 bug 修复：`size_changed_` 永不清零

`WgcCapture::Shutdown()` 新增（`wgc_capture.cpp`）：
```cpp
size_changed_ = false;
last_src_time_ = 0; src_frame_ms_ = 0.0; src_fps_ = 0.0;
for (auto& t : src_time_) t = 0;
```
效果：WGC 尺寸变化 → `rebuild_for_resize` → `capture.Shutdown()` → `InitWgc` 之后 `size_changed()` 不再残留 true → 不会多触发一次重建（旧逻辑：1 次 resize 重建 2 次，NPU 每次 ~2–3s）；源帧 EMA 也从新会话重新起算。DDA 侧由同一 `Capture::Shutdown` → `WgcCapture::Shutdown` 路径调用（无害）。

## 5. B 档：删除 sync-NPU MVP 旧路径

- 删 `RenderPair` 的 `npu_path`：`XMX_NPU_SYNC`/`XMX_NPU_DEPTH=1` 触发的 CB1 同步等 fence → CPU `Infer` → CB2 重录 → 特殊提交分支（含 `npu_path` 条件时间戳）；`NpuInferAndDump()`（−16 行）；`XMX_NPU_ASYNC_INFER=0` 的 else 分支（`FinishOneNpuPair` 现在只走 async infer）；`npu_async_`/`npu_async_infer_` 字段删除（条件改 `ifnet_active_ && ifnet_npu_`、`pass_times` 用 `ifnet_npu_`）。
- **保留**：`IfnetNpu::Infer()` + `BindOut`/`out_binds` 给 **bench**（`bench=1` NPU 实测 rc=0，`[ifnet-bench]`/`[npu-bench]` 正常——见 §6）；`XMX_NPU_DEPTH=2..4` 仍可调；`npu_defer_present_`（含 `XMX_NPU_DEFER_PRESENT`）保留。
- **保留未动**：GPU ifnet 回退（`RecordIfnet` + 5 管线 + split-K 默认表 + `[ifnet-perf]`）、块匹配、`--no-npu` / `--no-ifnet` / `--no-xmx`、`--synth-t`、`copy/mutex/plaincopy`。

---

## 6. 验证（全部在 simp 副本；用 `tmp/gpu-bench.lock`，config 自动备份恢复，未动 installed/main，未 kill re9）

环境：re9 在跑、GPU 引擎 ~92% busy（`gpu_bench.probe_gpu_busy()`）；**DDA 1080p（config capture=dda）**，120 Hz。前后同条件相邻测，控制变量一致。

| # | 运行 | 关键结果 |
|---|---|---|
| 0 | **基线 v9**（simp 里未改的 exe）`gpu_live --no-build --allow-busy --seconds 14` | 19.8→40.0 fps；[lat] 156.78；[perf] 光流0.05/XMX0.13/合成3.14；15.7 行/2s、1,932 B；6 窗 |
| 1 | **改后默认** 同命令 | **19.8→40.0 fps**；[lat] **156.54**；epoch 3.06、infer 3.33、npuin 0.05、prevcopy 0.14；**5.0 行/2s、653 B**；5 窗 |
| 2 | `XMX_LOG_VERBOSE=1` 10s | 13 行/2s；`[capture]/[ddastat]/[capture2]/[grab]full/[pace]full/[guard]/[fence]/[loop2]/[ifnet-npu] 推理/[npu-async]` 都在 |
| 3 | `config npu=0`（GPU ifnet 回退） | IFRNet=on(GPU/XMX)；17.6→35 fps；`[perf] 光流/XMX/合成` 旧格式；`[ifnet-perf]` 出现；5.3 行/2s |
| 4 | `config ifnet=0`（块匹配） | IFRNet=off(块匹配)；19.6→39；`[perf] 光流 0.59 | XMX 0.28 | 合成 0.14`；4.0 行/2s |
| 5 | `XMX_T_MODE=0` | `[pacing] t_mode=0`；19.9→40 fps；正常 |
| 6 | `XMX_FPS_GUARD_FORCE=1` | 20.0 fps → **1x (20 fps)** 直通；[perf] epoch 0.15；正常（guard 直通路径） |
| 7 | `XMX_FPS_GUARD=0` | `[pacing] 低帧保护=0`；19.9→40；正常 |
| 8 | `XMX_NPU_DEFER_PRESENT=0` | `defer_present=0`；presblk 0.00；epoch 3.64；正常 |
| 9 | `XMX_NPU_EARLY=1` | 正常；[lat] 106.14（早 Finish 生效，预期方向） |
| 10 | `XMX_TEST_REBUILD_AT=5` 16s | `[resize] selftest(env)#1` → `重建完成: 1920x1080（耗时 5.23 s）`；Init 重入（`[quality]`/流水线日志 x2）；无崩溃 |
| 11 | `config bench=1`（npu=1） | rc=0；`[ifnet-bench] 平均 … | prep … | enc …` + `[npu-bench] 平均 3.20–3.44 ms/推理`（两次 run）；`Infer/BindOut` 正常 |
| 12 | `config bench=1 npu=0`（GPU ifnet） | rc=0；`[ifnet-bench]` 平均 + 54 dispatch 行正常（DUMP_TENSOR 删后无影响） |
| 13 | `--capture wgc`（从 workspace） | `[wgc] CreateForWindow 0x80070005` → 自动退回 DDA（**与 v9 相同**；workspace 无 WGC 权限，见 §7） |

日志采样口径：稳态窗 = 相邻 `[main] 渲染` 起始之间（基线用同法复算：6 窗 15.7 行/1,932 B → 3.48 MB/h；报告 18 窗的 3.69 MB/h 是 50 fps WGC 口径）。`build_out.txt` 无 warning/error。
（#3/#4/#5/#11/#12 在最终 exe `87EE4E…` 上复跑通过；#2/#6–#10/#13 在上一构建 `18491484…` 上通过——之后只改了 verbose 分支的 `[loop]`→`[loop2]` 合并，默认路径代码逐字未变，且最终 exe 的 #1/#2 已复测。）

## 7. 风险 / 兼容性（需 lead 知道）

1. **`tools/gpu_live.py` 对 NPU 默认日志不再完整解析**（它在 main/tools，不在本副本写范围）：
   - `RE_PERF` 只认旧 `[perf] 光流 … | XMX … | 合成 …` → NPU 默认 `[perf] npuin …` 不匹配（GPU 路径仍匹配）。输出会有「没有 [perf] 行」warning，`perf` 列空。
   - `RE_NPU_ASYNC`（`[ifnet-npu] 推理 avg … | CB1 wait …`）只在 **`XMX_LOG_VERBOSE=1`** 下出现（n 从 30 变成 2s 窗计数）；默认输出无 npu_a 统计。
   - 仍可用：`RE_MODE`/`RE_MODE_BACKEND`/`RE_CFG`/`RE_RENDER`/`RE_RENDER_DETAIL`/`RE_LAT`/`RE_NPU_PIPE`（`[main]` 渲染行、`[lat]`、`[ifnet-npu] 异步流水线` 都兼容）。
   - 建议：要么 `XMX_LOG_VERBOSE=1` 再跑（npu_a 能解析；perf 仍需改 RE_PERF 支持 NPU 新格式），要么更新 `gpu_live.py`：`RE_PERF` 加 `[perf] npuin (\d+\.\d+) \| prevcopy ([\d.]+) \| epoch ([\d.]+) ms \| 合计 ([\d.]+)`；`RE_SRC` 改从 `[main]` 行尾部（或跑 verbose 用 `[capture]`）。`gpu_bench.py` 的 bench 正则/`parse_v6_lines` 的 `[lat]`/`RE_NPU_ASYNC`（verbose）仍可用；`RE_NPU_PIPE` 仍匹配。
2. **行为差异（有意）**：`XMX_NPU_SYNC`/`XMX_NPU_DEPTH=1`（sync 路径）/`XMX_NPU_ASYNC_INFER=0`/`XMX_NPU_VERIFY_LEGACY`/`XMX_NPU_NO_EARLY`/`XMX_DUMP_TENSOR`/`XMX_SPLITK` 不再存在；`XMX_NPU_EARLY=0` 现在是关（旧 presence 语义下是开）；`XMX_T_MODE=1/2` 映射到 3（旧 1/2 无数据）；`XMX_IFNET_*`、`XMX_SWAP_IMAGES`、`XMX_FPS_GUARD_LO/HI`、`XMX_T_REAL`、`XMX_OVERLAY_NOREDIR/DWM`、`XMX_WGC_DRAIN_MAX` 不再生效（固化默认值）；`XMX_NPU_DEPTH=1` 不再回 sync（保持默认 3）；A1–A3 不能再用 env 关掉。`XMX_T_MODE=abc` 仍 atoi→0（=旧行为），`XMX_T_MODE=1/2`→3。
3. **WGC 专属改动未运行验证**：workspace 里 WGC `CreateForWindow` 恒 0x80070005（v9 同样，自动回退 DDA）；`installed` 目录按任务要求不动。因此 WGC 的 `等 D3D12 fence` 文案与 `size_changed_` 清 EMA 修复是**代码审阅 + DDA selftest 覆盖 Shutdown→Init 重入**，未做真 WGC resize 实测。建议 lead 在 installed 目录用 WGC 跑一次 resize 回归（预期：1 次 resize 只重建 1 次，`[resize]` 不再出现第二次 `WGC 帧尺寸变化`）。
4. **`[quality]` 每次 Init 打一行**（重建时多一行；旧版 static 只打一次进程）；`[ifnet-npu] 异步流水线: 开启（depth=…, lag=…）` 保留同格式（RE_NPU_PIPE 兼容）；`[ifnet-npu] async: defer_present=…` 替代 `OPT_NPU_ASYNC: async_infer=…`（新格式）。
5. **`[perf]` 的 NPU 数字窗口 = 2s**（不再每 30 对）；`[grab]` 的 n 是 grab 次数（可能比 `[perf]` 的 n 多 1–4，窗口边界）；`loop other` 可为 −2~+4 ms（与旧 `[loop2]` 一样是舍入残差）。
6. 其它未改但报告点过的：`last_wait_ms_` 保留（GPU fallback 用 + `[main]` 兼容字段）；`--synth-t` / `copy/mutex/plaincopy` 未删（README/使用说明有文档）；`main.cpp` 初始化/rebuild 去重、`wgc_capture` WinRT 样板未重构；GPU ifnet / 块匹配 / `--no-xmx` 未动。

## 8. 没做 / 可继续（若要再 −90 行）

- D 档未做：`--synth-t`/`synth_t`/`SynthTBase`（~−20 行，README:192 有示例「一般不用」）、`copy/mutex/plaincopy`（~−25 行，release/使用说明有 `copy=1`）、`LogWindowCandidates` 等诊断。
- t_mode 机制本身仍保留 `int t_mode_`（只 0/3），未彻底固化成 bool。
- 若要更贴近报告 5 行 430 B：可以把 `[main]` 渲染行缩成最小版（破 gpu_live/gpu_bench 的 `RE_RENDER_DETAIL`）且把 NPU 统计单独一行…省不了几行，故没做。
- 建议 lead 改动 main 的 `tools/gpu_live.py`（§7.1，2 个正则）或在报告中注明「默认日志需 verbose 才能取 NPU avg」。
- 文档（README/使用说明）需同步：env 列表 27→11、`--synth-t` 仍在、日志示例、`[perf]` 新标签、verbose 开关（simp-docs2 负责 main 文档，尚未写这些）。

## 9. 附件 / 证据

- `xmx-framegen-simp/SIMPLIFY_CODE.diff`（SHA-256 `4DA751BE…5701A`，1,570 行 / 86,898 B，LF-only；`a/src/...` → `b/src/...`；已用 patch.exe 打到 v9 源上、按 EOL 归一后逐文件 hash 与 simp 一致）。
- `xmx-framegen-simp/_scratch/`：`smoke.py`（锁/config 备份恢复/多模式冒烟：verbose/no-npu/no-ifnet/t0/guardforce/guardoff/defer0/early1/rebuild/bench/wgc/depth…）、`analyze_log.py`（稳态窗统计）、`build_out.txt`、`code.diff`（旧版备份）、`new_log_block.txt` 等。
- 复跑：`py310\python\python.exe xmx-framegen-simp\_scratch\smoke.py verbose|no-npu|no-ifnet|t0|guardforce|guardoff|defer0|early1|rebuild|bench-npu|bench-gpu|wgc`；默认对照 `python tools/gpu_live.py --project xmx-framegen-simp --no-build --allow-busy --seconds 14 --no-record`（注意 GPU 忙需 `--allow-busy`；gpu_live 的 NPU 列见 §7.1）。
- 基线日志窗 = `xmx-framegen-simp/xmx-framegen.log` 行 468–620（改动前那次运行），改后窗 = 行 1693+（最终版运行）。
