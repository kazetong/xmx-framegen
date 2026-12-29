# PRESENT_QUEUE — 独立 VkQueue 给 present worker（消除 `queue_mu_` 争用）

副本：`xmx-framegen-pstate`（`robocopy /E` 自 `xmx-framegen`，`build-mingw.ps1 -Clean` 全量重建）。
产物：`xmx-framegen-pstate\xmx_framegen.exe`，SHA256 `198F66D85890A7FF45B0E35068E6BE82E8353EFD0DB8F122508D453DF5AADFAB`。
日期：2026-12-19。未改 main / qres / qedge / pace 副本；installed 只做短测，测后逐字节恢复。

## 结论（先看这里）

- **同 family 拿第二条 queue 不可行**：本机 Intel Arc 140V（driver 101.9261）的 graphics+compute
  **family 0 `queueCount = 1`**（present=yes）→ 不能 `queueCount=2`。但 **family 1 = compute-only，
  `queueCount=4`，该 surface 的 present support=true**（`vulkaninfo` + 运行时
  `vkGetPhysicalDeviceSurfaceSupportKHR` 两处都确认）→ **用 family 1 的 queue 0 做 worker 的
  `vkQueuePresentKHR` 队列**。present 不要求 graphics 能力，只要求 queue family 能 present 该 surface。
  family 2 是 transfer-only（queueCount=2，present=yes），family 3 video decode（present=no）。
- **可行，默认开**：`XMX_PRESENT_QUEUE=1`（默认）且 present worker 开 → 双队列；`=0` → 原单队列旧
  路径（逐行为不变，含 acquire 的旧路径）。日志 `[present-queue] ...` 打 family 全貌、选中 family、
  以及每 2s 窗的 `等交换链锁 avg/max (n) | 等锁[queue_mu_] | 等图`。
- **同期 ABBA A/B（30 s × 4，2 轮；新/旧同一个 exe，只差 env；29 vs 28 个 2s 窗）**：
  - `[pace] 等锁`（主线程 submit 等 `queue_mu_`）：**5.45 → 0.00 ms/对**（等锁 avg 约 1.75–2.10 → 0.00 ms/次）
  - 新出现 `等交换链锁`：**0 → 1.86 ms/对**（**不能去掉**：Vulkan 规范要求 acquire↔present 对
    swapchain host 外部同步；见下）
  - `[main] 渲染`：47.75 → **49.80 fps（+4.3%，置换检验 p=0.010）**
  - 输出：103.48 → **107.00 fps（+3.4%，p=0.018）**；输出/源窗口比 1.885 → 1.994；渲染/源 0.869 → 0.926
  - drain 窗内丢：13.59 → **10.50 帧/2s 窗（−22.7%，p=0.007）**
  - `[lat]`：80.5 → **74.4 ms（−7.6%，p=0.0009）**；单帧 14.54 → 10.83 ms；`presblk` 两臂均 0
  - worker 阻塞（worker 自己的 vkQueuePresentKHR，只占 worker 墙钟）11.60 → 14.85 ms/对（+28%）
  - 源窗口 fps 55.23 → 54.28（−1.7%，噪声；两臂同机同时段）
- **另一条未采用的路**：把 acquire 提前到 NPU InferEnd 之前（想藏住 1.86ms 等锁，exe
  `2884A654…025AA`）→ 等交换链锁反而 1.86 → **5.17/5.34 ms/对**（更早碰上还在 FIFO 里的 worker），
  净收益没有更大 → **已回退**（最终 exe 回到 `198F66D8…`，两 selftest 再跑 exit 0）。

## 关键规范约束（必须保留 `swapchain_mu_` 的原因）

- `vkAcquireNextImageKHR` 的 **Host Synchronization：Host access to swapchain must be externally
  synchronized**；`vkQueuePresentKHR` 的 **Host access to pSwapchains[] must be externally
  synchronized**。所以 **queue 分开不等于 swapchain 可以并发**：主线程 acquire 与 worker present
  仍要串行 → 新增 `swapchain_mu_`（worker 只在 `vkQueuePresentKHR` 调用期间持有；主线程 acquire
  用 timeout=0 轮询、每次持锁只做 acquire 调用，拿不到就放锁 Sleep(1)，不会死锁）。
- **`queue_mu_` 现在只保护 `queue_`**（主线程的 submit/初始化 submit）→ 不再与 worker 的 FIFO 阻塞
  相互等待（`QueueSubmitLocked` → `LockQueueTracked` 的 `等锁` 变 0）。
- **swapchain 改 `VK_SHARING_MODE_CONCURRENT`**（`pQueueFamilyIndices = {queue_family_,
  present_family_}`）：EXCLUSIVE 下 present 的 family 必须拥有 image（需逐张 ownership 转移）；
  CONCURRENT 下 graphics 渲染 + family1 present 无需转移。
- **跨 queue semaphore 合法**：`sem_acquire_` 由 `vkAcquireNextImageKHR` signal（device 级调用，不绑
  queue）→ graphics queue 的 present CB submit wait；`sem_render_` 由 graphics queue submit signal
  → 另一队列的 `vkQueuePresentKHR` wait。worker 单线程只碰 `present_queue_`；主线程只碰 `queue_`。
- `TryRetirePresent` / `present_worker_done_` / `MarkPresentPending` / `WaitPresentSlot` 时序未动：
  worker 完成 present 调用（现在在 present_queue_ 上）才置 done，仍由 done+present fence 双门控。
- 生命周期：`PresentWorkerStop()`（排空 + join）→ `vkDeviceWaitIdle` → 才销毁 semaphore/swapchain；
  `vkDestroyDevice` 同时销毁两个 queue（句柄无需 destroy）；`present_queue_` 清零。
  `Shutdown` 的 device_==NULL 分支顺手补了 `vkDestroySurfaceKHR`（CreateSurface 提前后可能有
  surface 而无 device）。

## 改法

`src/vk_renderer.h`
- `PresentPaceStats` 加 `swwait_n/swwait_avg_ms/swwait_max_ms`；新增 `CreateSurface()` 声明；
  `VkQueue present_queue_`、`uint32_t present_family_`、`bool present_queue_on_`、
  `std::mutex swapchain_mu_`、`std::vector<double> pace_swwait_ms_`。

`src/vk_renderer.cpp`
- `Init`：`present_queue_on_=false`；`want_present_queue = EnvFlag("XMX_PRESENT_QUEUE", true) &&
  present_worker_on_`。若是，提前 `CreateSurface()` 并逐 family 打
  `[present-queue] family i: flags=… queueCount=… present=yes/no`；选 **≠queue_family_、
  queueCount≥1、surface present support=true** 的 family（优先 compute-only）→ 本机 = family 1
  queue0。没有候选 / worker 关 / env=0 → 回退旧单队列并打日志。
- `CreateDevice`：`VkDeviceQueueCreateInfo qcis[2]`（各自 queueCount=1，priority 1.0）；
  `ci.queueCreateInfoCount = present_queue_on_ ? 2 : 1`；
  `vkGetDeviceQueue(device_, queue_family_, 0, &queue_)`（不变） +
  `vkGetDeviceQueue(device_, present_family_, 0, &present_queue_)`。
- `CreateSwapchain`：开头 `if (!CreateSurface()) return false;`（surface 从原位置抽成
  `CreateSurface()`，幂等）；present_queue_on_ 时 `imageSharingMode=CONCURRENT`,
  `queueFamilyIndexCount=2`, `pQueueFamilyIndices={queue_family_, present_family_}`，否则 EXCLUSIVE。
- `AcquireSwapImages`：present_queue_on_ 分支：一次持 `swapchain_mu_` 把本对 `frames` 张
  （timeout=0）**批量**拿完（最多一次等锁/对，原来每张一次）；拿不到放锁 Sleep(1) 重试；
  记录 `pace_swwait_ms_`（拿锁时间）+ 原有 `pace_acq_ms_`。否则走原路径（worker 开：queue_mu_
  timeout=0 轮询；worker 关：UINT64_MAX 阻塞）。
- `QueuePresentRecorded`：present_queue_on_ → 锁 `swapchain_mu_`，`vkQueuePresentKHR(present_queue_, pi)`；
  否则原 `queue_mu_` + `queue_`。
- `take_present_pace`：填 `swwait_*` 并清 `pace_swwait_ms_`；`ResetRuntimeState` 清该 vector。
- `Shutdown`：`present_queue_=VK_NULL_HANDLE`；device_==NULL 分支补 `vkDestroySurfaceKHR`。

`src/main.cpp`
- `take_present_pace` 后新增每窗一行（只在 swwait_n>0，即 opened 时）：
  `[present-queue] 等交换链锁 avg … / max … ms (n=…) | 等锁[queue_mu_] avg … ms (n=…) | 等图 … ms`。
- 其余统计/口径不动。`[pace]` 的 `等锁` = 原 `queue_mu_` submit 等锁（现在应为 0）。

## 真机 A/B（旧 =0 vs 新 =1，同一 exe，ABBA，2 轮）

- runner：`bench/run_live.ps1`（同一个 `tmp/gpu-bench.lock` mkdir 目录锁协议）。
  起跑前备份 installed exe/config 到 `bench/installed_before`（exe `ea224176…701a`，
  config `1aa2c11c…8261` = 当时 fg=0 的用户态），并校验 hash 相等才继续。
- 每个 run：把 `xmx-framegen-pstate\xmx_framegen.exe` 拷进 installed；config 临时改
  `fg=1, ifnet=1, bench=0, mult=0, present=fifo`（其余字段取快照原值：capture=wgc、npu=1、
  auto=1、lag=2；**不设** XMX_NPU_TIER → 默认 176×96）；
  env = `XMX_LOG_VERBOSE=1` + `XMX_PRESENT_QUEUE=0|1`（worker=1 默认、defer=0 默认）；
  等 `[main] 运行中` 后跑 **30 s**，`Kill`，取本 run 新增日志 → `bench/live_<tag>.raw.log`。
- specs（第一轮）：`a0|0|30; a1|1|30; b1|1|30; b0|0|30`（ABBA）。窗数 a0=15 / a1=14 / b1=14 / b0=14。
- 游戏 SB-Win64-Shipping pid 10640 全程未动；xmx 的 `[main] 渲染 … | 源窗口 … fps` 取源窗口 fps。

### 表 1 — 汇总（窗级，mean/med；ms/对 = Σ(avg×n)/Σpairs）

| 指标 | =0 旧（29 窗） | =1 新（28 窗） | 变化 | 置换 p |
|---|---:|---:|---:|---:|
| `[main] 渲染` fps mean / med | 47.75 / 47.10 | 49.80 / 49.60 | **+4.3%** | 0.010 |
| 输出 fps mean / med | 103.48 / 103.00 | 107.00 / 107.00 | **+3.4%** | 0.018 |
| 源窗口 fps mean | 55.23 | 54.28 | −1.7%（噪声） | — |
| 输出/源窗口（mean 窗比） | 1.885 | 1.994 | +5.8% | — |
| 渲染/源窗口（mean 窗比） | 0.869 | 0.926 | +6.6% | — |
| drain 窗内丢 /2s 窗 mean / med | 13.59 / 13.0 | 10.50 / 11.0 | **−22.7%** | 0.007 |
| `[lat]` avg mean / med | 80.5 / 81.0 | 74.4 / 75.0 | **−7.6%** | 0.0009 |
| 单帧 `单帧` ms mean | 14.54 | 10.83 | −25.5% | 0.077 |
| `等锁`（`queue_mu_`）ms/对 | **5.45** | **0.00** | →0 | — |
| `等交换链锁` ms/对 | 0 | **1.86** | 新增 | — |
| worker阻塞 ms/对 | 11.60 | 14.85 | +28% | — |
| presblk / defer | 0 / 0 | 0 / 0 | 不变 | — |

### 表 2 — 每个 run

| tag | pq | 窗 | 渲染 mean | 输出 mean | out min | 源 fps med | drain 合计 | [lat] mean | 等锁 ms/对 | 等交换链锁 ms/对 | worker阻塞 ms/对 | 单帧 mean |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| a0 | 0 | 15 | 47.87 | 103.40 | 95 | 54.9 | 204 | 80.9 | 5.67 | 0 | 11.49 | 11.97 |
| a1 | 1 | 14 | 49.11 | 105.71 | 94 | 55.8 | 165 | 75.4 | 0.00 | 1.89 | 14.95 | 11.58 |
| b1 | 1 | 14 | 50.49 | 108.29 | 96 | 55.7 | 129 | 73.4 | 0.00 | 1.83 | 14.75 | 10.08 |
| b0 | 0 | 14 | 47.61 | 103.57 | 96 | 56.2 | 190 | 80.2 | 5.22 | 0 | 11.71 | 17.28 |

- 4 个 run 均 1 次 `[present-queue] 独立 present 队列启用`（=0 的 a0/b0 是
  `关闭/回退: 单队列` 1 次）、`present-worker` 启动 1 次、`present 失败/worker 失败` 0 条、
  `[VK]`/stderr 错误 0 条、无 resize/toggle 事件。坏窗（out<90）new 1/28、old 0/29；
  out<100 new 3/28、old 8/29。out 窗级 CV：旧 a0 5.3% / b0 4.2%，新 a1 4.9% / b1 5.2%（噪声内）。
- 方向两轮一致：第 1 轮 a0→a1（47.9→49.1 render，103.4→105.7 out，drain 13.6→11.8），
  b1→b0（50.5→47.6，108.3→103.6，9.2→13.6）。

### 第二轮（early acquire，已回退）

把 `AcquireSwapImages` 从 CB2 之后挪到 `InferEnd` 之前（与 NPU 推理重叠）：exe `2884A654…025AA`。
specs `c0|0|30; c1|1|30; d1|1|30; d0|0|30`，各 14 窗：
- c0 渲染 49.6 / out 104.0 / drain 168 / lat 79.5；c1 50.0 / 107.0 / 141 / 74.7
- d1 48.0 / 105.5 / 162 / 78.0；d0 47.5 / 101.5 / 189 / 82.4
- **等交换链锁 1.86 → 5.17（c1）/ 5.34（d1）ms/对**：提前去抢锁时 worker 还在 FIFO 里更久 →
  没有额外收益；回退后重建的 exe hash 与第 1 轮完全一致 `198F66D8…`，selftest 再 exit 0。
  该轮日志留在 `bench/live_c*/live_d*.raw.log`、`analysis_round2_earlyacq.txt`。

## 验证 / 安全

- 两个 selftest：`--cadence-selftest` exit 0（`[selftest] PASS (fails=0)`）、
  `--lowfps-selftest` exit 0（`[lowfps-fix selftest] PASS (fails=0)`）→
  `tmp\pstate_cadence_selftest.txt`、`tmp\pstate_lowfps_selftest.txt`。
- 15s smoke（`smoke1|1|15`，7 窗）：`[present-queue] family 0: flags=0xF queueCount=1 present=yes;
  family 1: flags=0xA queueCount=4 present=yes; 选中 family 1 … 独立 present 队列启用: submit/acquire =
  family 0 queue0；present = family 1 queue0`；等锁 0，等交换链锁 0.03–3.5 ms/对，无失败。
- 未做 / 风险：没有开 Vulkan validation layer；只测了 Intel Arc 140V（101.9261）的
  compute-only family present——别的驱动若不允许从 compute-only queue present，worker 会
  `present_worker_failed_` → 走重建（未实测回退）；没有长稳（总 255 s live = 8×30 s + 15 s）
  与 resize/toggle/拖窗热键；CONCURRENT swapchain 的呈现性能代价未单独测（本机实测是净收益）。
- 剩余的 1.86 ms/对 `等交换链锁` 是规范要求串行的 acquire↔present，不能删（删了就是并发 host
  访问 swapchain 的未定义行为）。`queue_mu_` 的 submit 等锁已确定性地归零。

## 测后状态（已恢复）

- installed exe = `ea224176553f5e7e4217f3be51df8941ea0fde8f6ec76a887ac14cc3b4ee701a`（原 EA224176…701A），
  config = `1aa2c11c24a65b6e3d408533f27442b51bd4b39b37cae6d93d3ba124321c8261`（原样 fg=0 / mult=2 /
  window=zenlesszonezero.exe），逐字节核对；原 exe 实例已重启（pid 28488 起，fg=0 空闲）。
- `tmp\gpu-bench.lock` 已释放；游戏 pid 10640 全程在；main / qres / qedge / pace 副本未动。

## 附件

- `PRESENT_QUEUE.diff`（3 个源文件 unified diff：+161 行左右）
- `bench\run_live.ps1`、`bench\analyze_pqueue.py`、`bench\pooled_stats.py`、`bench\round1_stats.py`
- `bench\live_a0.raw.log`、`live_a1.raw.log`、`live_b1.raw.log`、`live_b0.raw.log`（第 1 轮 A/B）
- `bench\analysis_round1.txt`（逐臂）、`analysis_round1_stats.txt`（pooled + 置换检验）、
  `analysis_smoke.txt`、`analysis_round2_earlyacq.txt`
- `bench\live_smoke1.raw.log`；`bench\live_c0/c1/d1/d0.raw.log`（第 2 轮 early-acquire）
- `bench\installed_before\{xmx_framegen.exe,config.ini}`（测前快照）
- `tmp\pstate_*_selftest.txt`（workspace tmp）
