# CAPTURE_EFF — 采集开销归因 + 事件驱动 WGC + fence 批量 Signal（XMX：不）

副本：`xmx-framegen-cap`（`robocopy /E` 自 `xmx-framegen`，`build-mingw.ps1 -Clean` 全量重建）。
产物：`xmx-framegen-cap\xmx_framegen.exe`，SHA256
`8DB410D6762AECC8D96331CDFB4036688A2C80D31DDF91A977586249FA8DE303`
（与 `bench\xmx_framegen_final.exe` 同 hash；测后从源码重建再比对一致）。
日期：2026-12-19 11:01–11:35。main / 其它副本未动；installed 只做短测，测后逐字节恢复。
基线 installed exe `198F66D8…DFAB`、config `1AA2C11C…8261`（fg=0）。

## 结论（先看这里）

1. **采集的钱几乎只有一项：`ID3D12CommandQueue::Signal`。**
   基线（o1，25 s，12 窗，`XMX_WGC_EVENT=0` + `XMX_WGC_FENCE_BATCH=1`）每对：
   `grab 3.393 ms`（= 主循环迭代 19.33 ms 的 17.5%），其中 **`qsignal 3.214 ms`（94.7%）**；
   `WaitCopy/WaitTexture` **0.000 ms/对**（`GetCompletedValue()≥want` 一开始就满足，
   **0/约 103 次等待真正阻塞**）；`TryGetNextFrame 0.012`、drain（含多轮 TryGetNextFrame）
   `0.156`、`GetFrameTexture 0.002`、`GetDesc 0.000`、`tex_[]` 线性查找 `0.000`。
   即：COM/QI/数组查找/drain 全部加起来 <0.2 ms/对，**不是瓶颈**；`sleep1 2.88 ms/对` 是无帧可拿的
   空闲等待（不是浪费），`peek 0.12`。→ 优化方向只能是 **少调 Signal** 与 **不再 Sleep(1) 轮询**。
2. **实现（默认开，可回退），`grab+copy` 从 3.06 → 1.72 ms/对（−44%，p=0.0005）：**
   - **事件驱动 WGC**（`XMX_WGC_EVENT`，默认 1；`=0` 回旧 Sleep(1) 轮询）：
     手写 WinRT delegate 订阅 `FrameArrived`（回调只 `SetEvent`，**真正的 TryGetNextFrame 仍在主线程**）→
     主循环无帧时 `MsgWaitForMultipleObjectsEx(1, &event, XMX_WGC_WAIT_MS=1, QS_ALLINPUT, MWMO_INPUTAVAILABLE)`
     等 event+窗口消息。实测 `sleep1` 2.88→2.22 ms/对（−23%）、迭代 19.33→18.94（−2.0%）、
     `[lat]` 70.4→69.1（−1.9%）、fps 51.9→52.8（+1.9%）、CPU 0.781→0.769 核（单项 25 s 筛选，同一 exe）。
   - **fence 批量 Signal**（`XMX_WGC_FENCE_BATCH`，**默认 3**；`=1` 回旧逐帧 Signal）：
     同一条 D3D12 队列的 Signal 覆盖它之前提交的全部工作 → 一次 Signal 可以给「所有还没赋 fence 的
     持有帧」共用同一个值（它们都在 Signal 之前抓的）。每 3 次成功 Grab 才 Signal 一次；
     `WaitTexture` 遇到 fence==0 的帧会立刻补一次 Signal（正确性兜底）。
     实测 `qsignals` 105→53.6/窗（−49%），`grab 3.06→0.12` + `copy 0→1.60`（WaitTexture 里的兜底
     Signal 挪到这里）→ **grab+copy 3.06→1.72 ms/对**；`wait_block` 仍 0.000 ms（补的 Signal 也立即完成）。
   - `XMX_WGC_WAIT_MS` 默认 1 ms：试过 8 ms（evwait 次数 337→95/窗）但 CPU 0.80→0.79 核无变化
     → 保持 1 ms（丢信号时最多多等 1 ms）。
   - 额外诊断（都默认打在 verbose）：`[loop2]` 增加 `copy … + fence …` 两项；新增 `[loop2-pair]`
     （每对 ms：render/grab/copy/fence/sleep1/peek/rel/spin + WGC 逐段 try/drain/surf/desc/lookup/
     qsignal/wait(阻塞)/polls/sigs/qsignals）；`[wgc-event]` 订阅日志。
3. **两轮 ABBA（8×30 s，58 old 窗 / 59 new 窗，同一 exe 只差 env）净结果：**
   - `grab+copy` **3.062 → 1.717 ms/对（−44%，p=0.0005）**；`qsignals` 105.2→53.6/窗；
   - 每对迭代 **19.180→18.789 ms（−2.0%，p=0.042）**；`[lat]` **68.0→65.3 ms（−3.9%，p=0.031）**；
   - `[main] 渲染` **52.31→53.30 fps（+1.9%，p=0.061）**；输出 113.05→113.42（+0.3%，p=0.63，ns）；
     drain 4.98→4.58 帧/窗（ns）；源窗口 fps 55.0→56.1（噪声）；
   - CPU 0.677→0.690 核（+1.9%，p=0.66，ns）。**省下的主线程时间被更高的渲染速率吃掉了**：
     吞吐只有边缘提升（GPU 才是瓶颈），确定性的收益是每对少 ~1.35 ms 主线程采集开销 + lat 略降。
4. **XMX 做采集：不。** 采集是 WGC（D3D11on12 composite/copy）→ 共享句柄 → Vulkan 采样，没有矩阵运算；
   唯一矩阵味的是 npuin 下采样（1080p→176×96），已经是 GPU compute 0.2–0.5 ms。XMX 是 Xe 核里的
   矩阵 ALU（DPAS），不是独立 copy 引擎——挪过去只是同一个 die 上换引擎抢资源（游戏占 GPU ~96%），
   还要加格式转换/暂存。实测采集 CPU 成本里 95% 是 D3D12 `Signal` API（驱动/队列，不是算力），
   WGC 写入的 GPU 等待 0.000 ms —— **没有任何一项能被 XMX 加速到省 >1 ms**。没有数据支持，故不做。
5. **缩采实验（不合并）：可行。** `CreateFreeThreaded(..., size={1280,720})` / `{960,540}` 都被接受，
   池纹理就是 1280×720 / 960×540（10 张，零拷贝照常，20 s 10 窗不崩；WGC 会把 item 的画面缩放进去）。
   同步修了：① 池尺寸≠窗口尺寸时 `geomMismatch` 会反复 rebuild（探针里用 env 跳过）；
   ② 下游 `capture.width()/height()` 同时兼作覆盖层窗口尺寸、cfg 尺寸、NPU 输入尺寸、resize 判据 →
   要拆开「源窗口/输出尺寸」与「池尺寸」才能合（UV 是归一化的，视图映射可不动）。
   20 s×1 次初测（**非同期对照**，别当定论）：1280×720 fps 54.7 / lat 66.1 / drain 3.6 窗；
   960×540 fps 56.7 / lat 61.3 / drain 2.8 窗（对比 pooled new 53.3 / 65.3 / 4.6）。
   画质未评（WGC 缩放会糊）→ 未合并、探针改动已回退（重建 hash 与 final 完全一致）。

## 1. 测量：采集开销逐项（基线 o1，25 s / 12 窗，verbose）

`[loop2-pair]` 每对平均（ms/对，除注明）：

| 项 | 值 | 说明 |
|---|---:|---|
| iter | 19.328 | 主循环每对墙钟 = 52 fps 的 1/52 |
| render | 9.173 | RenderPair（含 NPU/呈现提交等） |
| **grab** | **3.393** | `capture.Grab`（=GrabTexture）；97% 是下面一项 |
| └ qsignal | **3.214** | `ID3D12CommandQueue::Signal` 实耗（QPC 包住这一次调用） |
| └ try | 0.012 | 第一次 TryGetNextFrame |
| └ drain | 0.156 | 额外 drain 轮询 + CloseCaptureFrame + UpdateSourceTime（每窗 104 次成功 Grab，poll 329 次） |
| └ surf / desc / lookup | 0.002 / 0.000 / 0.000 | get_Surface+QI+GetInterface / GetDesc / tex_[] 线性查找 |
| copy（WaitCopy/WaitTexture） | **0.000** | `GetCompletedValue()≥want` 恒成立，**0/103 次阻塞** |
| fence | 0.000 | 主循环等 compute fence（TryWaitFence/WaitFence） |
| sleep1 | 2.877 | 无帧时的 Sleep(1)（空闲等待） |
| peek | 0.12 | PeekMessage |
| rel | 3.72 | 非阻塞归还已完成 present 的池纹理 |
| spin / stat / z / 2s / other | ~0.0 / 0 / 0.05 / 0 / 0.007 | 归因闭合 |

- `[loop2]` 2 s 合计（均值）：`render 951 + grab 350 + sleep1 306 + rel 384 + peek 12.6 + copy 0 + fence 0 + 2s/stat/z ~1 + other 0.7 ≈ 2005`（闭合）。
- `[grab] gap`：avg 3.46 ms / 窗内 drain 丢 7.4 帧；`[capture]` 轮询 ~329 次 / 新帧 ~104 / 等 D3D12 fence 0.0 ms。
- `[main]` 51.9 fps → 输出 110.6 fps；`[lat]` 70.4 ms；源窗口 56.7 fps（`[main] 单帧` 8.51 ms）。
- 结论：**“采集 6%”在本轮实为 grab ≈ 17.5% 的迭代 wall（3.39/19.33）**，其中 95% 是 Signal；
  WaitCopy/fence=0、COM/drain <0.2 ms/对。优化 Signal 频率 + 去掉 Sleep(1) 轮询是全部空间。

## 2. 改法（`CAPTURE_EFF.diff`，4 个文件）

`src/wgc_capture.h/.cpp`
- `FrameArrivedHandler`：手写 COM vtable 的 WinRT delegate（**4 槽：QueryInterface/AddRef/Release/Invoke**，
  不是 IInspectable 的 6+Invoke）；`QI` 认 IUnknown / IAgileObject / delegate IID
  `51A947F7-79CF-5A3E-A3A5-1289CFA6DFE8`，其余 E_NOINTERFACE。Invoke 只 `InterlockedIncrement` + `SetEvent`。
- `InstallFrameEvent()`（纹理发现完成、`zc_=true` 之后调用；`XMX_WGC_EVENT=0` 则完全不装）：
  `pool->add_FrameArrived(handler, &token)`；`UninstallFrameEvent()` 在 Shutdown 里 remove + Release + CloseHandle。
- `SignalFenceAll()`：`++fence_val_; q->Signal(f, fence_val_);` 给所有 `frame_[i]!=0 && frame_fence_[i]==0` 的帧赋值；
  Grab 里 `frame_fence_[idx]=0; ++fence_unsignaled_; if (batch<=1 || unsignaled>=batch) SignalFenceAll();`
  默认 `batch=EnvInt("XMX_WGC_FENCE_BATCH",3)`；`WaitTexture` 开头 `if (frame_fence_[idx]==0) SignalFenceAll();` 兜底。
- `struct Prof` 逐段计时（QPC 包住：try/drain/surf/desc/lookup/signal/wait/wait_blocked；polls/sigs/qsignals）+
  `take_prof()` 每 2 s 取走清零。`frame_event()` 暴露事件句柄。
- Shutdown 清 prof / fence_unsignaled_ / sig_seen_。

`src/capture.h`：`frame_event()`、`take_wgc_prof()` 透传。

`src/main.cpp`
- `!grabbed` 分支：`HANDLE fev=capture.frame_event(); if (fev) MsgWaitForMultipleObjectsEx(1,&fev,wgc_wait_ms,
  QS_ALLINPUT,MWMO_INPUTAVAILABLE) else Sleep(1);`（两者都计入 `sumSleep1`，事件等待另计 `sumEvWait/nEvWait`）。
- `[loop2]` 加 `copy/fence` 两项；新增 verbose `[loop2-pair]`（每对均值 + WGC 逐段 + evwait 次数/ms）。

环境开关（默认新）：`XMX_WGC_EVENT=0` 回旧轮询；`XMX_WGC_FENCE_BATCH=1` 回旧逐帧 Signal
（InitZeroCopy 里 `EnvInt("XMX_WGC_FENCE_BATCH", 3)` 是真正的默认；头文件成员初值 1 会被它覆盖）；
`XMX_WGC_WAIT_MS`（默认 1）事件等待兜底超时。

### 踩坑（都实测过，写给后来人）
- `add_FrameArrived` 要求 handler 是 agile：只回 IUnknown/IInspectable 会在 QI(IAgileObject) 后被拒
  `0x8000001C RO_E_MUST_BE_AGILE`（要 QI 认 `94EA2B94-E9CC-49E0-C0FF-EE64CA8F5B90`）。
- **delegate vtable 只有 4 槽**（`windows.graphics.capture.h` 的 `__FITypedEventHandler…Vtbl`）。
  按 IInspectable 6 槽布局写时 runtime 调 Invoke 打到第 4 槽（GetIids `*n=0`）→ 把 sender(frame pool) 的
  vptr 低 32 位写 0 → 下一条 `pool->TryGetNextFrame` 在 `call *0x38(%rax)` 处 0xC0000005。
- 也不能写成继承 IInspectable 的 C++ 多态类：MinGW GCC 普通类 vtable 前有 offset-to-top + RTTI 两项
  （Itanium ABI），与 COM 纯函数表错位 → 必须手写 vtable 结构（首成员 vptr）。
- （排查期加的 [fah-dbg] 日志、surface→idx 快路径缓存均已删。）

## 3. 实测

### 3.1 单项筛选（同 exe，25 s × 5，同一时段）

| 臂 | env (event/batch/wait) | fps | out | lat | drain/窗 | grab | copy | sleep1 | iter | qsignals/窗 | ev_n/窗 | CPU 核 |
|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| o1 旧 | 0 / 1 / 1 | 51.9 | 110.6 | 70.4 | 7.4 | 3.39 | 0.00 | 2.88 | 19.33 | 104 | 0 | 0.781 |
| e1 仅事件 | 1 / 1 / 1 | 52.8 | 111.0 | 69.1 | 7.3 | 3.38 | 0.00 | 2.22 | 18.94 | 106 | 240 | 0.769 |
| e3 事件+批量3 | 1 / 3 / 1 | 52.5 | 111.6 | 67.7 | 6.4 | 0.21 | 1.87 | 3.18 | 19.11 | 53 | 337 | 0.800 |
| e3w8 +等待8ms | 1 / 3 / 8 | 52.2 | 110.1 | 69.2 | 8.0 | 0.19 | 1.72 | 3.20 | 19.19 | 53 | 95 | 0.794 |
| elazy 批量99 | 1 / 99 / 1 | 52.8 | 112.2 | 68.1 | 6.1 | 0.16 | 2.07 | 2.99 | 19.01 | 53 | 315 | 0.815 |

逐项：**仅事件** sleep1 −23% / iter −2.0% / fps +1.9% / lat −1.9% / CPU −1.5%；
**批量 3** qsignals 106→53，grab 3.38→0.21 但 copy 0→1.87（兜底 Signal 挪到 WaitTexture），grab+copy −1.30 ms/对；
**等待 8 ms** 只把 evwait 次数 337→95，CPU 没变（0.79）→ 默认仍 1 ms；
**lazy**（batch 99，只在 WaitTexture 补 Signal）与 batch 3 同级（2.23 ms/对），无额外收益。

### 3.2 两轮 ABBA（8×30 s，同 exe 只差 env，64 次成功窗=58 old / 59 new）

| run（时间序） | 臂 | 窗 | fps | out | lat | grab | copy | qsignals/窗 | CPU 核 | drain/窗 |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| a0 | old | 15 | 53.2 | 117.2 | 62.7 | 2.13 | 0.00 | 107 | 0.45 | 0.9 |
| a1 | new | 15 | 52.6 | 111.1 | 67.7 | 0.16 | 1.83 | 53 | 0.79 | 6.6 |
| b1 | new | 15 | 52.3 | 111.1 | 68.9 | 0.20 | 1.81 | 53 | 0.80 | 6.9 |
| b0 | old | 14 | 50.9 | 110.9 | 70.9 | 3.24 | 0.00 | 102 | 0.73 | 6.9 |
| c1 | new | 15 | 55.2 | 117.1 | 58.7 | 0.03 | 0.90 | 55 | 0.40 | 0.9 |
| c0 | old | 14 | 51.9 | 111.1 | 70.1 | 3.43 | 0.00 | 104 | 0.75 | 6.9 |
| d0 | old | 15 | 53.2 | 112.8 | 68.5 | 3.48 | 0.00 | 107 | 0.79 | 5.5 |
| d1 | new | 14 | 53.1 | 114.4 | 66.1 | 0.10 | 1.86 | 53 | 0.77 | 3.8 |

池化（窗口级 mean，置换检验 2000 次）：

| 指标 | old (58 窗) | new (59 窗) | 变化 | p |
|---|---:|---:|---:|---:|
| `[main] 渲染` fps | 52.310 | 53.302 | **+1.9%** | 0.061 |
| 输出 fps | 113.052 | 113.424 | +0.3% | 0.63 |
| `[lat]` avg ms | 67.962 | 65.329 | **−3.9%** | 0.031 |
| drain 帧/窗 | 4.983 | 4.576 | −8.2% | 0.60 |
| **grab ms/对** | 3.062 | 0.121 | −96% | 0.0005 |
| **copy ms/对** | 0.000 | 1.596 | — | 0.0005 |
| **grab+copy ms/对** | **3.062** | **1.717** | **−43.9%** | 0.0005 |
| sleep1 ms/对 | 4.007 | 4.009 | +0.0% | 1.0 |
| **iter ms/对** | 19.180 | 18.789 | **−2.0%** | 0.042 |
| qsignals /窗 | 105.155 | 53.559 | −49% | — |
| sigs(FrameArrived)/窗 | 0 | 111.7 | — | — |
| CPU 核 | 0.677 | 0.690 | +1.9% | 0.66 |
| w_try / w_drain / w_surf ms/对 | .014/.100/.003 | .015/.098/.000 | ~ | — |
| w_wait_blocked ms/对 | 0.000 | 0.000 | — | — |

- 逐窗的 `[loop2]` 2 s 均值：old `render 876 + grab 319 + sleep1 424 + rel 369 + peek 13`；
  new `render 951 + grab 13 + copy 169 + sleep1 434 + rel 421 + peek 12`（总 2000 闭合）。
  → 省下的采集时间买了更高的 fps/更多 render+rel（GPU bound），每对预算 −2%。
- 状态是双峰的（a0/c1 一轮 src 52–55 fps、drain ~0–1 → CPU 0.40–0.45；其它 drain 3–8 → CPU 0.73–0.80），
  所以只比 CPU 会被带偏；ABBA 两轮把两种状态各臂都覆盖到（old 0.45/0.73/0.75/0.79，new 0.79/0.80/0.40/0.77）。
- 吞吐结论：**确定性的收益是每对少 1.35 ms 采集主线程时间（−44%）**；fps +1.9% 只是边缘（p=.061），
  out 不变；lat −3.9%（p=.031）方向一致。省 CPU 不是本轮的实测结论（+1.9% ns）。

## 4. 缩采实验（探针，未合）

- 改法（已回退）：`InitZeroCopy` 里 `XMX_WGC_POOL_SCALE=WxH` 覆盖传给 `CreateFreeThreaded` 的 size 与
  `width_/height_`；main 的 `geomMismatch` 在设了 env 时跳过（否则 1.5 s 一次 rebuild）。
- 结果：1280×720 / 960×540 都 **被接受**；日志 `池纹理发现: 10 张, 1280x720`、`[capture] WGC 零拷贝模式: 10 张池纹理 1280x720`，
  `size_changed` 不触发，10 窗/20 s 正常渲染（无崩溃）；`[wgc-zc][probe] 缩采帧池: item 1920x1050 -> pool …`。
- 初测（每臂 1 次 20 s，**不是同期 AB**）：1280×720 fps 54.7 / out 115.3 / lat 66.1 / drain 3.6 / iter 18.40 /
  grab 0.07 / copy 1.51 / CPU 0.74；960×540 fps 56.7 / out 114.4 / lat 61.3 / drain 2.8 / iter 17.67 /
  grab 0.04 / copy 1.78 / CPU 0.73。对照 pooled new 53.3 / 113.4 / 65.3 / 4.6 / 18.79 / CPU 0.69。
  → 可能 +2.6%/+6.4% fps，但时段/状态不同 + 只有 10 窗，不能当定论。
- 要合必须：拆「源窗口/输出尺寸」与「池尺寸」（覆盖层窗口、cfg、NPU 输入、resize 判据现在都取
  `capture.width()/height()`）；UV 是 0..1 归一化不用改；再做画质评估（WGC 缩采会变糊）。→ **未合并**。
- 探针源码改动已 revert；重建后 exe hash 与 final **完全一致**（`8DB410D6…`）。

## 5. 验证 / 状态 / 附件

- 双 selftest：`--cadence-selftest` exit 0（`[selftest] PASS (fails=0)`）、`--lowfps-selftest` exit 0
  （`[lowfps-fix selftest] PASS (fails=0)`）→ `xmx-framegen-cap\cadence_selftest.txt` / `lowfps_selftest.txt`
  （副本在 `tmp\cap_*_selftest.final.txt`）。
- 运行中：`[wgc-event] FrameArrived 已订阅…`、`[wgc-zc] fence 批量 Signal: 每 3 次成功 Grab 一次`、
  无 `[wgc-event] add_FrameArrived 0x…`、无 crash/toggle/resize 事件；`[grab]` gap 正常。
- 测后 installed：exe `198F66D85890A7FF45B0E35068E6BE82E8353EFD0DB8F122508D453DF5AADFAB`，
  config `1AA2C11C24A65B6E3D408533F27442B51BD4B39B37CAE6D93D3BA124321C8261`（fg=0 原样），
  idle 实例重启（pid 18012，11:30:24），游戏 pid 10640 全程在，`tmp\gpu-bench.lock` 已释放。
- 附件（都在 `xmx-framegen-cap\`）：
  `CAPTURE_EFF.diff`（4 文件 unified diff）、`bench\run_live.ps1`（同一把锁的 live A/B runner；
  spec=`tag|event|fast|wait|batch|sec`，fast 列现已忽略）、`bench\analyze_cap.py`、`bench\show_series.py`、
  `bench\make_diff.py`、`bench\live_{o1,e1,e3,e3w8,elazy,a0,a1,b1,b0,c1,c0,d0,d1,sc720,sc540}.raw.log`
  + `.meta.json`、`bench\analysis_screen.txt` / `analysis_ab_pooled.txt` / `analysis_scale720.txt` /
  `analysis_scale540.txt`、`bench\installed_before\{xmx_framegen.exe,config.ini}`、
  `bench\xmx_framegen_final.exe`（= final exe）。
- 限制：单机单场景（StellarBlade，1920×1050，120 Hz）；环境状态双峰（drain 0–1 vs 3–8）→ fps 差异只能看
  ABBA 池化；Windows/驱动行为（WinRT delegate ABI、Signal 2–3 ms）是这台 Intel Arc 140V + 101.9261 的实测；
  未做长稳（总 live ≈ 8×30+5×25+2×20+… ≈ 7 min）；未开 validation layer；缩采画质未评。
