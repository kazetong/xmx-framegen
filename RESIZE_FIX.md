# RESIZE_FIX — 窗口改无边框 / 改分辨率后，WGC 采集 + 覆盖层自动跟随

> **历史快照（原文 v7，2026-12-16）** — 结论仅代表当时版本；**当前 = v9，见 `README.md` §一**。
> 本文旧默认/旧 exe 已过时：v7 报告（v6 基线）；已合入 main v7；20:28 真 WGC resize 已实测 4.39s。保留作证据，勿按本文配当前版本。

副本：`xmx-framegen-resize/`（基线 = `xmx-framegen/` v6，exe SHA256 `8010CB43…6B84`）
日期：2026-12-16
范围：只改 `xmx-framegen-resize/`；主项目 `xmx-framegen/` 未动。

## 0. 结论（TL;DR）

- **根因**：主循环 0.5s 的「跟随目标窗口」块只比较 `VisibleWindowRect` 的 `left/top`，`SetWindowPos`
  的宽高仍用初始 `capture.width()/height()`；WGC 的 frame pool 是 `InitWgc` 时按旧尺寸建的。
  窗口 1282×759 → 无边框 1920×1080 后，WGC 继续给旧尺寸帧（日志没有「帧尺寸变化」）→ overlay 仍 1282×759。
  只有重启 exe 才会重新按新尺寸建 pool。
- **修复**：0.5s 块现在比较窗口可见宽高 vs `capture.width()/height()`（并检查 WGC 的 `size_changed_` 标记），
  不一致 → `rebuild_for_resize()`：`renderer.Shutdown()` → `capture.Shutdown()` → 重新 `InitWgc`（重试，失败回退 DDA）
  → 新 `cfg` 宽高 + `FillCaptureCfg` → `renderer.Init(cfg)` → overlay/`overlay_rect`/监控面板挪到新窗口矩形
  → 清空主循环状态 + `renderer.ResetHistory()`。
- **同时修了 audit #2 的状态 bug**：`Renderer::Shutdown()`/`Init()` 不清 `present_pending_ / fence_pending_ / have_prev_`。
  新增 `Renderer::ResetRuntimeState()`，在 `Init()` 开头与 `Shutdown()` 末尾（含 early-return）调用；另外清
  `pending_present_`/NPU 异步队列/统计等跨帧状态。否则重建后 `TryRetirePresent` 会 `Sleep(0)` 自旋、
  `vkWaitForFences(UINT64_MAX)` 死等，或拿未初始化的 `prev_image_` 插值花屏。
- **验证**：WGC 测试窗口在本机 `CreateForWindow` 返回 `0x80070005`（拿不到权限），**真 WGC 改尺寸只能靠用户实测**。
  已用 DDA 强制重建 selftest（`XMX_TEST_REBUILD_AT=<秒>[,<秒>…]`）验证 `Shutdown→Init` 重入：
  NPU 异步路径 1 次重建、块匹配路径 1 次重建、块匹配 3 次连续重建、NPU 异步 3 次连续重建均完成并恢复 60→120fps；
  DDA live / bench 见 §4。
- **exe**：`xmx-framegen-resize/xmx_framegen.exe`，SHA256 见 §4.0。

## 1. 根因链路（修复前）

1. `main.cpp` 旧 0.5s 块（只跟位置）：
   ```cpp
   if (wr.left != cur.left || wr.top != cur.top)
     SetWindowPos(hwnd, HWND_TOPMOST, wr.left, wr.top,
                  capture.width(), capture.height(), SWP_NOACTIVATE);
   ```
   宽高是 `InitWgc` 时缓存的 `capture.width()/height()`（1282×759），且 `sizeChanged` 条件根本不存在。
2. `wgc_capture.cpp::InitZeroCopy` 用 `item->get_Size()` 的尺寸 `CreateFreeThreaded(..., size, ...)` 建 pool；
   窗口改无边框后 WGC 的 pool 仍是旧尺寸 → `GrabTexture` 里的 `desc.Width != width_` 尺寸变化分支
   不触发（日志无「帧尺寸变化」）→ 一直送旧尺寸帧。
3. `Renderer::Init` 用 `cfg.width/height` 建 swapchain 与所有工作图；不重建时覆盖层 swapchain 仍是旧尺寸。

## 2. 改了什么

### 2.1 触发：0.5s 跟随块 + `size_changed_`（`src/main.cpp`）

`main.cpp:1370-1394`（0.5s z-order 块）：
- `ww/wh = VisibleWindowRect(target_window)` 的宽高；与 `capture.width()/height()` 不一致 → 需要重建。
- 同时把 `capture.size_changed()`（WGC 真送到不同尺寸帧时置位）纳入同一触发条件。
- **限频**：`zNow - lastResizeT > 1.5`（`lastResizeT` 在重建**完成**时重新计时，NPU 模式一次重建 ~2–5s）。
- **同尺寸重试上限**：`sameWrRebuilds >= 2` 且窗口尺寸没再变 → 不再自动重建（防 WGC item 尺寸口径与 DWM
  `DWMWA_EXTENDED_FRAME_BOUNDS` 差 1px 时每 1.5s 无限重建/重编译 NPU 模型）；窗口尺寸再变会重新计数。
- **最小化/隐藏保护**：`targetWindowUsable()` = 窗口存在 + `IsWindowVisible` + `!IsIconic`（且 ww/wh>0）。
  最小化时 `VisibleWindowRect` 可能是 (-32000,-32000) 的假矩形，按它重建会让 WGC `get_Size()` 拿不到合理尺寸
  → 重试失败 → 误回退 DDA 全屏。不可用时只保留旧的「跟随 left/top」行为，窗口恢复后再按真实尺寸重建。
- 尺寸没变时保持旧行为：只跟 `left/top` 移动 overlay。

`main.cpp:1108-1125`：循环顶部另查 `capture.size_changed()`（Grab 失败后能更快响应，0.5s 限频），
同样受 `sameWrRebuilds` 上限保护。两条触发最终都进同一个 `rebuild_for_resize()`。

### 2.2 `rebuild_for_resize()`（`src/main.cpp:907` `targetWindowUsable()`，`929-1031` `rebuild_for_resize()`）

顺序（关键顺序不能换）：
1. `lastResizeT`/窗口尺寸计数与日志；`renderer.Shutdown()`（`vkDeviceWaitIdle` 后销毁旧 Vulkan 对象）。
2. `capture.Shutdown()`（释放 WGC 帧/池/会话/共享纹理/句柄/DDA duplication，可重入）。
3. WGC：`capture.InitWgc(adapter, target_window)` 最多 20 次 ×100ms 重试；**每次失败先 `capture.Shutdown()`**
   清掉 `InitWgc/InitZeroCopy` 的半成品（旧会话/帧池/设备）。全部失败 → `g_capture_wgc = false`、回退 DDA。
4. 新尺寸几何：WGC → 读 `VisibleWindowRect` 后再 `overlay_rect = {wr.left, wr.top, wr.left+w, wr.top+h}`；
   `SetWindowPos(overlay, HWND_TOPMOST, ..., w, h)`。DDA 回退 → 恢复整块显示器 `rect`。
   **`SetWindowPos` 必须在 `renderer.Init` 之前**：win32 surface 的 `caps.currentExtent` 跟随窗口，
   交换链按新窗口大小建。
5. `stats` 面板挪到 `overlay_rect.left+24, top+24`；零拷贝按新 `texture_count()` 重新 clamp `g_lag`。
6. `cfg.width/height = capture.width()/height()`、`FillCaptureCfg(cfg, capture)`（新共享句柄/池纹理句柄）、
   `cfg.capture_lag = g_lag` → `renderer.Init(cfg)` → `renderer.ResetHistory()`。
7. 清主循环状态：`pending[]`、`frame_tex[]`、`rel_n`、`pipeK`、`fps_count/fps_t0`、`ema_dt`、`last_capture`、
   `stat_t0/stat_g`、`lastAttempts/lastGrabbed/lastRawNew/lastTimeouts/lastNoFrame/lastCopyWait`、`sum*/n*`、
   `loopCount`、`last_flow/refine/render`、`disp_*`、`last_stats`、`lat_*`。`frames`/`last_frames` 下一对会重算。
8. 日志 `[resize] 重建完成: WxH（耗时 x.xx s）`。

失败处理：`capture.Init(DDA)` 也失败 → 返回 false → 主循环 `break` 走正常退出清理（不会半死循环）。
`renderer.Init` 失败 → 返回 false → 同样退出。

### 2.3 状态 bug（red-code audit #2）：`Renderer::ResetRuntimeState()`

`src/vk_renderer.h:101-103` 声明；`src/vk_renderer.cpp:2937-2963` 实现；调用点：
- `Renderer::Init()` 开头（`vk_renderer.cpp:1398-1403`，Init 现在可重入）
- `Renderer::Shutdown()` 末尾（`vk_renderer.cpp:3113-3114`）与 `device_==VK_NULL_HANDLE` early-return 分支（`:2966-2973`）

清零内容：`fence_pending_.fill(false)`、`present_pending_.fill(false)`、`pending_present_`（+sem/image）、
**`have_prev_ = false`**、`ready_`、`xmx_active_/ifnet_active_/ifnet_npu_/ifnet_gpu_/npu_async_`、
`npu_pending_/npu_q_/npu_q*`、`npu_last_finished_slot_`、`acc_*`、`ifnet_acc_*`、`npu_acc_*`、`last_*_ms_`。

为什么必须：
- 新 `present_fence_` 创建时不 signal（`CreateSyncObjects`）。旧 `present_pending_[slot]==true` 残留 →
  `TryRetirePresent` 的 `while (!TryRetirePresent(r)) Sleep(0)`（`main.cpp` 零拷贝路径）永远自旋；
  同步路径 `vkWaitForFences(present_fence_, UINT64_MAX)` 死等。
- `fence_pending_[slot]==true` 残留 → 新 `fence_` 没提交过，`WaitFence` 等一个永不 signal 的 fence。
- `have_prev_==true` 残留 → 第一对 `frames>1` 用新分配、未初始化的 `prev_image_` 插值 → 花屏。
- `pending_present_` 残留 → 下次 RenderPair 用上一代已销毁的 `sem_render_`/swapchain image present。

### 2.4 重建时旧句柄清零（WIP 已定位的 0xC0000005，保留）

`vk_renderer.cpp:3057-3107`：`Shutdown()` 以前只 destroy 不置空，重建时 `CreateSwapchain` 的
`ci.oldSwapchain = swapchain_` 会拿已销毁句柄 → `vkCreateSwapchainKHR` 访问违例（npu-impl 的 DDA selftest
在第 2 次重建复现 0xC0000005，日志停在初始化中段）。现在 `Shutdown` 把 swapchain/surface/pipelines/
render_pass/desc_pool/set_layout/sampler/cmd_pool/weights/ifnet tensor+image+view/sem/fence/query_pool 等
全部置 `VK_NULL_HANDLE`，`Init` 才能重入。

### 2.5 Capture / WgcCapture 可重入与清理

- `src/capture.h:33-34` 新增 `Capture::Shutdown()`；`capture.cpp:12-42` 释放 WGC 帧（`wgc_.ReleaseFrame`）、
  `wgc_.Shutdown()`、共享句柄（`CloseHandle`）、共享纹理、copy query/mutex、DDA duplication、设备；
  重置 `zero_copy_/wgc_mode_/width_/height_/诊断计数`。`~Capture()` 改为直接 `Shutdown()`（`capture.cpp:10`）。
- `Capture::InitWgc`：进入时先清 `zero_copy_ = false; wgc_mode_ = false;`（避免上次零拷贝 true 残留）。
- `wgc_capture.cpp::Shutdown`（`:163-210`）：在原有释放之外，重置 `width_/height_/target_/src_frame_ms_/
  src_fps_/last_src_time_/fence_val_/size_changed_/frame_fence_/src_time_`。
- `WgcCapture::Init` / `InitZeroCopy` 开头 `Shutdown()`（可重入，清上一代会话/帧池/纹理）。
- `InitZeroCopy` 修了两个每次重建都泄漏的 COM 引用：`dxgiDev`、`rtDev`（`:490`、`:534`）。
- `main.cpp:755`：启动阶段 `InitWgc` 失败 → 先 `capture.Shutdown()` 再回退 DDA（不然旧 WGC 会话/设备会带过去）。
- WGC 帧尺寸变化分支：`wgc_capture.cpp:404-413`（copy 模式）与 `:669-685`（零拷贝）置 `size_changed_ = true`
  并丢弃该帧；`capture.h:49-50` 暴露 `Capture::size_changed()`；`main` 两条路径都走 `rebuild_for_resize`。

### 2.6 测试钩子（仅调试用）

`XMX_TEST_REBUILD_AT=<秒>[,<秒>…]`：主循环开始后到点强制调用 `rebuild_for_resize("selftest(env)#n")`。
例如 `set XMX_TEST_REBUILD_AT=5,12,19`。仅用于 DDA 下验证 `Shutdown→Init` 重入（WGC 测试窗口拿不到权限）；
正常使用不设该环境变量时完全无影响。`--capture dda/--mult/--no-ifnet/--no-npu` 为原有 CLI。

### 2.7 文件清单

| 文件 | 改动 |
|---|---|
| `src/main.cpp` | 触发（0.5s 块 + size_changed）、`rebuild_for_resize`、selftest 钩子、启动失败清理 |
| `src/vk_renderer.h` | `ResetRuntimeState()` 声明 |
| `src/vk_renderer.cpp` | `ResetRuntimeState()` 实现+Init/Shutdown 调用；Shutdown 句柄清零 |
| `src/capture.h` / `src/capture.cpp` | `Capture::Shutdown()`、`size_changed()` 透传、`InitWgc` 重入、析构走 Shutdown |
| `src/wgc_capture.h` / `src/wgc_capture.cpp` | `size_changed_` 标记；Shutdown 状态重置；Init 可重入；COM 引用泄漏修复 |
| `RESIZE_FIX.md` / `evidence/` | 本文档 / 自测脚本 + 日志 + 与基线的 diff |

与基线 `xmx-framegen/src/` 的完整 diff 在 `evidence/diff-*.diff`（7 个文件）。

## 3. 怎么测（用户实测步骤）

1. 用 `xmx-framegen-resize/xmx_framegen.exe`（先关掉旧 `xmx_framegen.exe`，单实例互斥）。
   游戏以窗口模式启动 → 等 overlay 对齐（日志 `[main] 覆盖层调整为 WxH @ x,y`）。
2. 游戏内把显示模式改成**无边框窗口**（或改分辨率）。约 0.5s 内应看到日志：
   ```
   [resize] 窗口尺寸变化: 采集 1282x759 / 窗口 1920x1080（WGC）→ 重建采集+渲染器
   [capture] WGC 零拷贝模式: 10 张池纹理 1920x1080
   [resize] 覆盖层调整为 1920x1080 @ ...
   [vk] swapchain 1920x1080, ...
   [resize] 重建完成: 1920x1080（耗时 x.xx s）
   ```
   overlay 应覆盖到新窗口区域、画面不再停在旧区域；**不用重启 exe**。
3. 再改回 1282×759 / 再改无边框：应再次出现 `[resize] …` 并恢复。
4. 若 WGC 重建失败（如 CreateForWindow 暂时拒绝）：日志出现
   `[resize] WGC 重建失败 → 回退桌面复制采集（DDA）` + `[resize] 覆盖层恢复全屏 1920x1080（WGC 重建失败→DDA）`，
   overlay 变整屏（DDA 模式，仍可插帧）。
5. 失败时看 `xmx-framegen.log`；`[resize]` 开头的行是本次新增的完整链路。

DDA 自测（本机验证用，不需要游戏）：
```powershell
cd xmx-framegen-resize
$env:XMX_TEST_REBUILD_AT = "5,12,19"
.\xmx_framegen.exe --capture dda --mult 2            # NPU 异步；初始化后 5/12/19s 各重建一次
# 或 .\xmx_framegen.exe --capture dda --mult 2 --no-ifnet   # 块匹配（pending_present_ 路径）
```
期望：每次 `[resize] selftest(env)#n …` → `[resize] 重建完成: 1920x1080（耗时 … s）` → `[main] 渲染 60→120fps`
继续；进程不崩、退出前不死等。测试完 `Remove-Item Env:XMX_TEST_REBUILD_AT`。

## 4. 验证记录

### 4.0 产物

| 项 | 值 |
|---|---|
| exe | `xmx-framegen-resize/xmx_framegen.exe` |
| SHA256 | `8B8BC7571C48121C67210DCE02A6D6E0A34807681B28ED1EDE24DF270B344665`（`evidence/final_sha256.txt`） |
| size / mtime | 1,388,541 B / 2026-12-16 22:30:33 |
| 基线 `xmx-framegen/xmx_framegen.exe` | `8010CB4375FD862C629FE8B3A9E57AB822B12573A215363D437F702072656B84`（未改） |
| 构建 | `powershell -ExecutionPolicy Bypass -File build-mingw.ps1`，`EXIT=0`（w64devkit g++，shaders 重新嵌入） |

### 4.1 DDA 强制重建 selftest（`evidence/run_resize_selftest.py`）

| # | tag | 参数 | 重建时刻 | 运行 | 结果（最终 exe） |
|---|---|---|---|---|---|
| 1 | blockmatch-3x | `--capture dda --mult 2 --no-ifnet` | 4,8,12s | 23.3s | 3 次全部完成，耗时 0.26/0.30/0.26s；重建前 60.6→121 fps，重建后 60.7→121 / 60.8→122 / 60.8→122，稳定后 60.0→120（`evidence/selftest-blockmatch-3x.log`） |
| 2 | npu-async-3x | `--capture dda --mult 2`（NPU 异步） | 5,12,19s | 36.4s | 3 次全部完成，耗时 2.60/2.06/1.96s；重建前 61.1→122 / 60.0→120，重建后 60.9→122 ×3，稳定后 60.0→120；CB1 wait 0.00（`evidence/selftest-npu-async-3x.log`） |
| 3 | gpu-ifnet | `--capture dda --mult 2 --no-npu` | 8s | 22.6s | 存活；重建 0.27s；重建前 51.3→103 / 51.8→104 / 53.3→107 fps、重建后 51.1→102 / 50.8→102 fps（GPU ifnet 本身慢，重建前后一致；`evidence/selftest-gpu-ifnet.log`） |

说明：#1/#3 的 `frames>1` 同步路径在重建瞬间 `pending_present_==true`（旧代码重建后第一次
RenderPair 会用已销毁的 sem/swapchain image present 或死等）——现在重建后照常 100–120fps，直接验证了
`ResetRuntimeState()` 的 `pending_present_` 清零（audit #2）。
#2 的 NPU 异步路径重建瞬间有 `npu_pending_` 对在途；重建后照常 60 对/s、CB1 wait 0.00。
所有 run 都检查了进程存活（结束时由测试脚本 terminate 自己启动的进程，非崩溃；`rc=1` 为 TerminateProcess，
日志无异常、无挂起）。

### 4.2 DDA live / bench 回归（tools/gpu_live.py、tools/gpu_bench.py，持 GPU 锁）

- **bench**（NPU；`tools/gpu_bench.py --project xmx-framegen-resize --no-build --label resize-check-final`）：
  `总耗时 4.24 ms/推理 | prep 0.22 | enc 3.70 | out 0.27`（NPU）；`[npu-bench] 平均 2.63 / 中位 2.58 ms`；
  wall 2.4s；GPU busy 9%；`ifnet-npu 异步流水线 depth=3, lag=2`。
  同一时段主项目/clean 的 NPU bench control 行：4.00–4.30 ms（`tools/bench_history.tsv`）；本副本前一次
  bench 3.84 ms（标签 `resize-check`）→ 在噪声范围内，无回归。证据：`evidence/bench-resize.log`。
  已追加 `tools/bench_history.tsv` 两行（`resize-check`、`resize-check-final`）。
- **live**（`tools/gpu_live.py --project xmx-framegen-resize --ifnet 1 --seconds 10 --label resize-live-npu-final --no-build --no-record`）：
  实际后端 NPU；渲染中位 **60.0 fps**（60.0–61.1）→ 输出 2x 中位 **120.0 fps**（120–122）；
  `[perf]` 合计 5.13 ms；`[ifnet-npu]` 推理 3.25 ms、CB1 wait 0.00、depth=3 lag=2；GPU busy 9%。
  证据：`evidence/live-resize-npu.log`。
- 测试后 `config.ini` 与基线一致（hash 相同），无残留改动。

### 4.3 无法在本机验证的部分

- **真 WGC 改尺寸路径**：测试环境 WGC `CreateForWindow` 返回 `0x80070005`（与前一位实现者一致），
  无法自动验证「1282×759 → 1920×1080 后重新 CreateForWindow + 建 pool + 重新导入 10 张共享纹理」。
  DDA selftest 只验证了同一个 `Renderer` 实例的 `Shutdown→Init` 重入与主循环状态重置；
  WGC 的 `Capture::Shutdown→InitWgc` 代码路径、0.5s 几何触发、overlay 几何更新按代码审查覆盖，需用户实测。
- WGC `size_changed_` 分支（真送不同尺寸帧）同属上面这条，未能在真 WGC 下触发。

## 5. 风险 / 未验证点 / 注意事项

1. **WGC 重建耗时**：`InitWgc` 重新建 D3D12/D3D11on12/pool、发现 10 张池纹理（最多 4s 循环，正常 <1s）、
   重新导入共享纹理；NPU 模式还要重新 `compile_model("NPU")`（本机实测重建总耗时 ~2–3s；首次启动 compile 2–4.5s）。
   期间无插帧（画面停在旧 overlay 尺寸），完成后恢复。块匹配路径重建 0.26s。
2. **拖动窗口连续 resize**：限频 1.5s（从上一次重建**完成**起算），且同一尺寸最多试 2 次；
   拖动中会反复重建（NPU 每次 ~2–3s），体验会卡；建议直接切显示模式/分辨率（一次到位）。
   `sameWrRebuilds>=2` 之后不再自动重试，直到窗口尺寸再次变化（防止 1px 口径差导致无限重建）。
3. **重建会清空统计窗口**（fps、延迟、[perf]/[ifnet-npu] 累计），所以重建后第一个 2s 统计窗数字从零开始，
   属预期；日志 `重建完成` 行有耗时。
4. **WGC 重建失败回退 DDA**：overlay 变成整屏（DDA 采集整个显示器），此时不再按目标窗口尺寸跟随
   （`g_capture_wgc=false`，0.5s 块不再走 WGC 分支）。继续插帧，但覆盖整个屏幕；日志有明确行。
   如果想要 WGC 可重启 exe。
5. **最小化/隐藏游戏窗口**：`targetWindowUsable()` 为 false 时不按窗口矩形重建（仍按旧逻辑跟随 left/top），
   避免最小化时 `VisibleWindowRect` 的 (-32000,-32000) 假矩形让 WGC Init 失败 → 误回退 DDA；窗口恢复后
   下一个 0.5s tick 发现尺寸不一致会重建。此分支只做了代码审查，未在真 WGC 下实测。
6. **`g_fg_on=false`（暂停）期间**主循环 `continue`，0.5s 块不执行 → 暂停期间改窗口尺寸不会重建；
   按 F 恢复后，下一个 0.5s tick 检测到尺寸不一致会重建（依赖 `lastZOrder` 已过期），需用户实测确认。
7. **WGC 尺寸与 DWM 扩展边框口径**：已加同尺寸重试上限 2 次。如果 WGC `get_Size` 与 `VisibleWindowRect`
   长期不同（极罕见），重建 2 次后停止重试并打 `[resize] WGC 帧尺寸已变但同一窗口尺寸 … 不再自动重建`；
   此时 overlay 仍以 `capture.width()/height()` 为准。
8. **`XMX_TEST_REBUILD_AT`** 仅是调试钩子；不设时无行为变化。
9. DDA 模式行为除「启动 InitWgc 失败时多一次 Shutdown」外无变化（0.5s 块仍只在 `g_capture_wgc` 下做尺寸判断）；
   `Capture::~Capture()` 改为 `Shutdown()`（多关几个句柄，退出路径安全）。
10. 未修改主项目 `xmx-framegen/`、`xmx-framegen-clean/`、`-lat/`、`-async/`。

## 6. 证据文件

- `evidence/diff-*.diff`：与基线 7 个源文件的 unified diff
- `evidence/build.log`：构建记录
- `evidence/selftest-*.log`、`evidence/summary-*.txt`：DDA 强制重建日志与摘要
- `evidence/run_resize_selftest.py`：自测驱动（拒绝在已有 xmx 运行时启动；只杀自己启动的进程）
- `evidence/bench-*.log`、`evidence/live-*.log`：DDA bench/live 回归记录
- `evidence/final_sha256.txt`：最终 exe hash/size/mtime
- `evidence/summarize.py`、`evidence/mk_diffs.py`、`evidence/run_tool_capture.py`：日志摘要 / 生成 diff / 工具输出 UTF-8 捕获脚本
