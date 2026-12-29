#pragma once
// Vulkan 渲染端：导入 D3D11 共享纹理、算光流、XMX 精修、合成并呈现到覆盖层交换链。
//
// 异步流水线：kSlots 套完整状态（采集纹理 / prev / flow / flow_ref / 描述符 /
// 命令缓冲 / 栅栏 / 信号量 / 时间戳查询），按槽轮转。每槽的栅栏要等下一圈才回收，
// 因此 GPU 忙时主循环不再每帧阻塞在同步点上。
#include "common.h"
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_win32.h>
#include <dxgi1_2.h>
#include <array>
#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>
#include "ifnet_npu.h"
#include "rife_gpu.h"

constexpr uint32_t kPipelineSlots = kCaptureSlots;  // [batch-a-1] 唯一真相 → common.h

// interp.frag / ifnet shaders 的 push constant（与 GLSL ivec4 布局一致）
struct PushConstants {
  float t;          // 合成帧时间位置
  int32_t use_flow; // 0 = 直接输出当前帧
  int32_t width;    // 全分辨率宽
  int32_t height;
  float inv_width;
  float inv_height;
  int32_t flow_div;
  int32_t pad;
  int32_t mean_cand; // [XMX_MEANCAND] 1=小位移早退走同位置时间均值候选（默认 1；=0 回旧 cur 早退）
  int32_t rife;      // [rife-gpu] 1=XMX_FG_BACKEND=rife_gpu：pad==2 走 RIFE flow+mask 纯 mask blend（无 A1/A3/res）
  // [ui-ghost] rife 分支的「静态高频 UI 守卫」（XMX_RIFE_UI_GUARD，默认 0=关，只影响 rife 分支）：
  //   max|cur(p)-prev(p)|<=ui_thr && 4 邻域高频>=ui_hf && |w0-w1|>=ui_wd  →  out=cur(p)
  int32_t ui_guard;
  float ui_thr;      // max-abs 帧差阈值（0..1，默认 0.012）
  float ui_hf;       // 4 邻域 max-abs 梯度阈值（默认 0.30）
  float ui_wd;       // 两向 warp 颜色不一致阈值 max|w0-w1|（默认 0.015）
  // 画质 A1–A3（抗振铃 clamp / mask odds 按 t 重加权 / 静态早退）已固化在 interp.frag 里。
  // net_t（shader 从未读取）与 A5 mask_sharp 已删除。
};

struct RendererConfig {
  HWND hwnd = nullptr;
  UINT width = 0;
  UINT height = 0;
  std::array<HANDLE, kPipelineSlots> capture_handles{};  // D3D11 NT 共享句柄（每槽一个）
  LUID adapter_luid{};                      // 必须与采集端同一块 GPU
  bool enable_xmx = true;
  int present_mode = 0;  // 0=FIFO(垂直同步) 1=IMMEDIATE(不等待) 2=MAILBOX
  int capture_count = 0; // 传入的抓屏纹理数（0=按 kSlots）；零拷贝时 = WGC 帧池纹理数
  float synth_t = 0.0f;  // 合成帧时间位置相位基值（0=动态 t：t=(i+1)*display/src；--synth-t 可加相位偏移）
  bool enable_ifnet = true;  // IFRNet 权重存在时启用学习型插帧（否则走块匹配）
  bool enable_npu = true;    // ifnet=1 时优先用 Intel NPU 跑 IFRNet（失败自动回退 GPU ifnet）
  int capture_lag = 2;       // main 的采集→渲染滞后（NPU 异步深度上限 = 10 - lag，避免抢槽）
};

class Renderer {
 public:
  static constexpr uint32_t kSlots = kPipelineSlots;

  Renderer() = default;
  ~Renderer();
  Renderer(const Renderer&) = delete;
  Renderer& operator=(const Renderer&) = delete;

  bool Init(const RendererConfig& cfg);
  // 零拷贝：把槽 slot 的 "当前帧" 绑定到第 tex 张抓屏纹理（更新描述符 uCur）
  void SetSlotTexture(uint32_t slot, uint32_t tex);
  // [opt-gpuwork] prev 直采：把槽 slot 的 uPrev（binding 0）直接绑到上一对渲染帧的 WGC 池纹理，
  //   之后 RecordPrevCopy 跳过全屏 prev 拷贝（main 负责保活该纹理到本对 present 完成）。
  //   不调用则保持旧行为（prev_image_ 全屏拷贝）。
  void SetSlotPrevTexture(uint32_t slot, uint32_t tex);
  // frames = 本次采集要呈现的帧数（1=只出真实帧，2..kMaxPresentFrames=补帧倍率；
  //          低帧自适应分数节拍可到 8：源 20fps→6、15fps→8）
  // slot = 采集纹理槽位；调用前必须已经 WaitFence(slot)
  // src_ts = 该对源帧的时间戳（WGC SystemRelativeTime / DDA LastPresentTime，100ns）；[lat] 用
  bool RenderPair(uint32_t frames, uint32_t slot, INT64 src_ts = 0);
  // [lowfps-fix / task-51] 6 → 4：**6 必须弃**。task-50 把上限 4→6 叠加「低帧不再 guard 1x」后，
  //   低帧时 cadence 一次 present 4–6 张 + acquire 6/8 张 → present 阻塞 49→91→758→1516ms →
  //   每对更慢 → WGC 积压/丢帧 → 读到的源更低 → 还 6x（死亡螺旋，installed log 62328–62524）。
  //   4 是 v9 长期实测的安全值（swapchain 8 张，留 4 张给 acquire/present 在途）；
  //   低帧节拍上限由 lowfps_governor.h 的 cap（XMX_LOWFPS_CAP 2..4）与按真源分档再收紧。
  //   sem_acquire_/sem_render_/npu_defer_idx_/npu_defer_sems_、acquire/present 的
  //   idx/wait_sems/signal_sems 与 RecordPresentCommands 的 t 序列都按此常量走。
  static constexpr uint32_t kMaxPresentFrames = 4;
  void Shutdown();
  // 离线基准：同步跑 iters 次 IFRNet 推理，打印分阶段耗时（调试/调优用）
  void BenchIfnet(int iters);

  // 等某个槽上一次提交完成（并复位栅栏）；可以安全复用该槽的所有资源
  bool WaitFence(uint32_t slot);
  // 非阻塞：该槽的渲染是否已完成（完成则回收栅栏并返回 true）
  bool TryWaitFence(uint32_t slot);
  // 非阻塞：该槽上一次 present 命令缓冲是否已完成。完成则复位 present fence、
  // 清 present_pending_ 并返回 true。零拷贝释放 WGC 池纹理 / 改描述符前必须走这里
  // （present CB 的 interp.frag 也采样 uCur=采集纹理，compute fence 不够）。
  bool TryRetirePresent(uint32_t slot);

  bool xmx_active() const { return xmx_active_; }
  bool ifnet_active() const { return ifnet_active_; }
  bool ifnet_npu() const { return ifnet_npu_; }  // true=IFRNet 走 NPU；false=GPU/XMX
  bool ifnet_rife() const { return ifnet_rife_; }  // true=RIFE flow+mask（rife_gpu 或 rife_npu）
  bool ifnet_rife_npu() const { return ifnet_rife_npu_; }  // true=RIFE 走 NPU（XMX_FG_BACKEND=rife_npu）
  // [re9-degrade] 1x 保持期间 NPU 会被闲置：实测 idle 5–10s 后首次推理 ~497ms（CB1wait 正常）
  //   → 2x 探测首对 510ms → present-stall 软复位。1x 时每 1.5s 调一次零输入推理保持 NPU 热。
  bool NpuKeepAlive();
  // [re9-degrade v11.5] GPU 饱和时 NPU 异步流水线深度：depth1(默认 zero) → CB1wait 40ms → 20 对/s；
  //   depth3 → CB1wait 1–3ms、epoch 11ms、out 99–100fps（实测）。自适应切换用。
  int npu_async_depth() const { return npu_async_depth_; }
  void set_npu_async_depth(int d) { npu_async_depth_ = d < 1 ? 1 : (d > 4 ? 4 : d); }
  // 本次 Init 的流图/掩码图网格（NPU 档位网格；GPU ifnet 回退为 112×64）
  uint32_t flow_nw() const { return flow_nw_; }
  uint32_t flow_nh() const { return flow_nh_; }
  // [lat] 口径修正：本次 Finish 的那一对在 Start 时快照的源帧时间戳（0=本次无 Finish）
  INT64 last_npu_finished_src_ts() const { return npu_last_finished_src_ts_; }
  // [pace] 每次 vkQueuePresentKHR 的提交时刻/阻塞时长统计（每 2s 由 main 取走并清零）
  struct PresentPaceStats {
    uint32_t n = 0;         // 相邻 present 间隔样本数
    uint32_t hist[5] = {};  // 间隔直方图：<4 / 4–10 / 10–20 / 20–40 / >40 ms
    double avg_ms = 0.0, p50_ms = 0.0, p90_ms = 0.0, max_ms = 0.0;
    uint32_t over12 = 0;    // 间隔 >12ms 的次数
    uint32_t over20 = 0;    // [pace-smooth] 间隔 >20ms 的次数（~2.4×D 的空洞；直方图 20-40+>40 合计）
    uint32_t blk_n = 0;     // 主线程 vkQueuePresentKHR 调用次数（阻塞样本数；worker 开=0）
    double blk_avg_ms = 0.0, blk_max_ms = 0.0;
    // [present-worker] worker 线程 vkQueuePresentKHR 的调用阻塞（只占 worker 墙钟）
    uint32_t wblk_n = 0;
    double wblk_avg_ms = 0.0, wblk_max_ms = 0.0;
    // [present-worker] 主线程等 queue_mu_ 的时间（submit/acquire 被 worker 的 present 挡住）
    uint32_t qwait_n = 0;
    double qwait_avg_ms = 0.0, qwait_max_ms = 0.0;
    // [present-queue] 独立 present 队列后，主线程等 swapchain 锁的时间（vkAcquireNextImageKHR
    // 与 worker 的 vkQueuePresentKHR 仍必须 host 外部同步）。queue_mu_ 此时只剩主线程。
    uint32_t swwait_n = 0;
    double swwait_avg_ms = 0.0, swwait_max_ms = 0.0;
    // [opt-pacing] 每对 acquire 整段耗时（等 swapchain 图可用）：图数从 8 降到 4/5 时
    // present 阻塞会转移到 acquire 上，必须能和 present 阻塞一起看。
    uint32_t acq_n = 0;
    double acq_avg_ms = 0.0, acq_max_ms = 0.0;
    // [pacing2x] 2x 节拍器：n=被调度的 present 数；gap=src_interval/2 均值；
    //   sleep=每张平均主动等到的时长；late=开始时刻晚于 due 超过 1ms 的次数/均值。
    uint32_t p2x_n = 0;
    double p2x_gap_ms = 0.0, p2x_sleep_avg_ms = 0.0;
    uint32_t p2x_late = 0;
    double p2x_late_avg_ms = 0.0;
  };
  bool take_present_pace(PresentPaceStats* out);
  // NPU 每 2s 的异步流水线统计快照（读数并清零）：
  //   infer / CB1 wait / epoch 分段 / 延迟 present 阻塞。默认日志的 [perf] 行会带上它。
  struct NpuStats {
    uint32_t n = 0;
    double infer_ms = 0.0, infer_max_ms = 0.0;
    double cb1_wait_ms = 0.0, cb1_age_ms = 0.0;
    double epoch_ms = 0.0, copy_ms = 0.0, start_ms = 0.0, inferwait_ms = 0.0;
    double outcopy_ms = 0.0, cb2_ms = 0.0, presblk_ms = 0.0, other_ms = 0.0;
    int depth = 0;
    bool defer = false;
  };
  bool take_npu_stats(NpuStats* out);
  // [view-motion] t 策略：默认 3=等速 t=1-D/T̄（仅 2x）；0=旧 t=D/dt（A/B 对照）
  void set_t_mode(int m) { t_mode_ = m; }
  // 开关切换后清掉历史帧，避免用很久以前的 prev 做插值
  void ResetHistory() { have_prev_ = false; prev_direct_active_ = false; }
  // [onex-1x] 原生直通进入时丢弃未 Finish 的 NPU 对（public 包装；实现走私有 AbortNpuPending）。
  void AbortNpuPendingForBypass() { AbortNpuPending(); }
  // 动态 t：合成帧时间位置 = synth_t_base + 显示节拍相对源帧间隔的相位
  void set_timing(float src_interval_ms, float display_interval_ms) {
    if (src_interval_ms > 1.0f) src_interval_ms_ = src_interval_ms;
    if (display_interval_ms > 0.1f) display_interval_ms_ = display_interval_ms;
  }
  float last_gpu_ms() const { return last_gpu_ms_; }
  // 分段耗时：等上一帧/拿交换链图 / 提交+呈现 / 等栅栏
  float last_acquire_ms() const { return last_acquire_ms_; }
  float last_present_ms() const { return last_present_ms_; }
  float last_wait_ms() const { return last_wait_ms_; }
  // [lowfps-fix] 本次 RenderPair 里 FlushDeferredPresent（vkQueuePresentKHR 阻塞）的实测 ms；
  //   压力退避用（lowfps_governor.h ObservePair）。NPU async 每对一次 Finish；无 Finish 时 0。
  float last_presblk_ms() const { return last_presblk_ms_; }
  // 每段 GPU 耗时（毫秒，最近一个统计窗口的平均值）；数据不足时返回 false。
  // 读取后会清空累计值，按调用间隔形成滑动窗口。
  bool pass_times(float* flow_ms, float* refine_ms, float* render_ms);

 private:
  // [resize] 清掉所有跨帧/待回收的运行时状态（fence_pending_/present_pending_/have_prev_/NPU 队列/统计）。
  // Shutdown() 与 Init() 都调用：Shutdown→Init 复用同一个 Renderer 实例重建后不残留上一代句柄状态。
  void ResetRuntimeState();
  // 栅栏已 signal 后的回收：复位 + 读回 GPU 时间戳（TryWaitFence 成功时同样走这里）
  bool RetireComputeFence(uint32_t slot);
  // IFRNet 全网络推理录制（prep → enc×2 → 4×decoder → out），约 46 个 dispatch
  void RecordIfnet(VkCommandBuffer cmd, VkDescriptorSet ds, uint32_t slot, float t);
  // NPU 桥：npuin（uPrev/uCur 双线性 NH×NW → in-buf f32 NCHW；NW×NH = flow_nw_×flow_nh_ 档位）
  //        npuout（out4 f32 → ifnet_flow_image_/ifnet_mask_image_ RGBA16F）
  void RecordIfnetNpuIn(VkCommandBuffer cmd, VkDescriptorSet ds, uint32_t slot);
  void RecordIfnetNpuOut(VkCommandBuffer cmd, VkDescriptorSet ds);
  // NPU 模式离线基准（bench=1）：纯 NPU 循环 + GPU 桥全链路
  void BenchIfnetNpu(int iters);
  // [rife-gpu] 流引擎分派：默认 IfnetNpu(NPU IFRNet)；XMX_FG_BACKEND=rife_gpu 时 RifeGpu(GPU f16)
  bool FlowInferBegin(const float* in0, const float* in1);
  bool FlowInferEnd(float* out4);
  bool FlowInfer(const float* in0, const float* in1, float* out4);
  const char* FlowInferError() const;
  double FlowLastCopyMs() const;
  double FlowLastWaitMs() const;
  double FlowLastOutcopyMs() const;
  double FlowLastInferMs() const;
  double FlowLastTotalMs() const;
  // [rife-gpu] 首次/周期输出统计日志（infer 后的 out4 前 5 平面）
  void MaybeLogRifeStats(const float* out4);

  // ---- NPU 异步流水线（NPU_ASYNC）----
  // 每次 RenderPair：先 Start 当前对（录 CB1=npuin+prev copy → 提交，不等 fence）→
  // 再 Finish 最老的 pending 对（等它早已完成的 CB1 fence → infer → CB2=npuout → present）。
  bool RenderPairNpuAsync(uint32_t frames, uint32_t slot, INT64 src_ts);
  bool StartNpuPair(uint32_t frames, uint32_t slot, const PushConstants& pc, float t_step,
                    float t_base, INT64 src_ts);
  bool FinishOneNpuPair();
  bool NpuSlotPending(uint32_t slot) const { return slot < kSlots && npu_pending_[slot].active; }
  void AbortNpuPending();
  // OPT_NPU_ASYNC：延迟 present（把上一对的 vkQueuePresentKHR 挪到下一对 Finish 里、与
  // 下一对的 NPU 异步 infer overlap 的 6.5ms present 阻塞段）；flush/清理。
  bool FlushDeferredPresent();
  void DumpNpuPairOnce(const float* in0, const float* out4);

  // --- 初始化分步 ---
  bool CreateInstance();
  bool PickPhysicalDevice();
  bool CreateSurface();  // [present-queue] 提前建 surface（选 present family 要查 surface support）
  bool CreateDevice();
  bool CreateSwapchain();
  bool CreateCommandObjects();
  bool CreateImportTarget();
  bool CreateWorkingImages(const RendererConfig& cfg);
  bool CreateDescriptors();
  bool CreatePipelines();
  bool CreateSyncObjects();
  bool CheckXmxSupport();

  // --- 每帧 ---
  void TransitionImage(VkCommandBuffer cmd, VkImage img, VkImageLayout from,
                       VkImageLayout to, VkAccessFlags src, VkAccessFlags dst,
                       VkPipelineStageFlags src_stage, VkPipelineStageFlags dst_stage);
  VkShaderModule MakeModule(const uint8_t* code, size_t size);
  uint32_t FindHostVisibleMemory(uint32_t type_bits, VkMemoryPropertyFlags want);

  // ---- 同步路径（GPU ifnet / 块匹配）与 async NPU 共用的步骤 ----
  // 这些 helper 是原来两份逐字重复块的唯一实现；调用参数/顺序与原逻辑一致。
  bool AcquireSwapImages(uint32_t slot, uint32_t frames, uint32_t* idx);
  bool PresentSwapImages(const uint32_t* idx, const VkSemaphore* signal_sems, uint32_t count,
                         uint32_t slot);
  // [pace] 包一层 vkQueuePresentKHR：记录提交 QPC 时刻（算间隔直方图）与调用阻塞时长
  // [pacing2x] 追加 job 序号/帧序（仅 XMX_PACE2X_TRACE 的逐帧 trace 用）
  VkResult QueuePresentRecorded(const VkPresentInfoKHR* pi, bool from_worker = false,
                                uint64_t job_seq = 0, uint32_t job_frame = 0,
                                uint32_t job_count = 0);
  bool RecordPresentCommands(uint32_t slot, const uint32_t* idx, uint32_t frames,
                             const PushConstants& pc, float t_base, float t_step);
  void WaitPresentSlot(uint32_t slot);
  bool EnsurePrevImage(uint32_t slot, VkCommandBuffer cmd);  // [batch-a-2] prev 懒分配
  void RecordPrevCopy(VkCommandBuffer cmd, uint32_t slot);
  float FrameTimeStep(uint32_t frames) const;
  float SynthTBase(uint32_t frames) const;
  PushConstants BasePushConstants() const;

  // ---- [present-worker] vkQueuePresentKHR 专用线程（XMX_PRESENT_WORKER，默认开）----
  // 主线程只把 present 请求（image idx + wait sem）入队；worker 在 FIFO 里阻塞不影响主循环。
  // 队列/交换链 host 访问统一由 queue_mu_ 串行（Vulkan 要求 externally synchronized）。
  struct PresentJob {
    uint32_t slot = 0;
    uint32_t count = 0;
    uint64_t seq = 0;  // [pacing2x] 入队序号（trace 诊断）
    uint32_t idx[kMaxPresentFrames] = {};
    VkSemaphore sems[kMaxPresentFrames] = {};
  };
  uint64_t present_job_seq_ = 0;  // [pacing2x] EnqueuePresentJob 的单调序号
  void PresentWorkerStart();
  void PresentWorkerStop();  // 排空所有已入队 job 后 join；Shutdown/重建前必调
  void PresentWorkerLoop();
  bool EnqueuePresentJob(uint32_t slot, const uint32_t* idx, const VkSemaphore* sems, uint32_t count);
  // [pacing2x] 2x 节拍：2 帧批的两张 present 之间按 src_interval_ms_/2 均匀错开（只对 count==2）
  void Pace2xBeforePresent(uint32_t frame, uint32_t count);
  std::unique_lock<std::mutex> LockQueueTracked();
  VkResult QueueSubmitLocked(const VkSubmitInfo* si, VkFence fence);
  void MarkPresentPending(uint32_t slot);

  // --- 配置 ---
  std::array<HANDLE, kPipelineSlots> cfg_handles_{};
  HWND hwnd_ = nullptr;
  UINT width_ = 0;
  UINT height_ = 0;
  LUID luid_{};

  // --- Vulkan 对象 ---
  VkInstance instance_ = VK_NULL_HANDLE;
  VkSurfaceKHR surface_ = VK_NULL_HANDLE;
  VkPhysicalDevice physical_device_ = VK_NULL_HANDLE;
  VkDevice device_ = VK_NULL_HANDLE;
  VkQueue queue_ = VK_NULL_HANDLE;
  // [present-queue] 独立 present 队列（XMX_PRESENT_QUEUE，默认开）。present worker 的
  // vkQueuePresentKHR 走 present_queue_（另一 queue family 的 queue）；queue_ 只给主线程
  // submit → queue_mu_ 不再和 worker 的 FIFO 阻塞互斥。swapchain 的 host 外部同步改由
  // swapchain_mu_ 守护（acquire ↔ present，Vulkan 规范仍然要求串行）。
  VkQueue present_queue_ = VK_NULL_HANDLE;
  uint32_t present_family_ = UINT32_MAX;
  bool present_queue_on_ = false;
  std::mutex swapchain_mu_;
  uint32_t queue_family_ = 0;
  VkCommandPool cmd_pool_ = VK_NULL_HANDLE;
  std::array<VkCommandBuffer, kSlots> cmd_{};
  std::array<VkCommandBuffer, kSlots> cmd_present_{};      // 呈现命令缓冲（等 acquire 信号量）

  // 交换链
  VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
  VkFormat swap_format_ = VK_FORMAT_B8G8R8A8_UNORM;
  VkExtent2D extent_{};
  std::vector<VkImage> swap_images_;
  std::vector<VkImageView> swap_views_;
  VkRenderPass render_pass_ = VK_NULL_HANDLE;
  std::vector<VkFramebuffer> framebuffers_;

  // 每槽一套工作图
  std::array<VkImage, kSlots> capture_image_{};
  std::array<VkDeviceMemory, kSlots> capture_memory_{};
  std::array<VkImageView, kSlots> capture_view_{};
  VkSampler sampler_ = VK_NULL_HANDLE;

  std::array<VkImage, kSlots> prev_image_{};
  std::array<VkDeviceMemory, kSlots> prev_memory_{};
  std::array<VkImageView, kSlots> prev_view_{};
  std::array<VkImage, kSlots> flow_image_{};
  std::array<VkDeviceMemory, kSlots> flow_memory_{};
  std::array<VkImageView, kSlots> flow_view_{};
  std::array<VkImage, kSlots> flow_ref_image_{};
  std::array<VkDeviceMemory, kSlots> flow_ref_memory_{};
  std::array<VkImageView, kSlots> flow_ref_view_{};
  VkBuffer weights_buffer_ = VK_NULL_HANDLE;
  VkDeviceMemory weights_memory_ = VK_NULL_HANDLE;

  // 描述符与管线
  VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
  VkDescriptorPool desc_pool_ = VK_NULL_HANDLE;
  std::array<VkDescriptorSet, kSlots> desc_set_{};
  VkPipelineLayout pipe_layout_ = VK_NULL_HANDLE;
  VkPipeline flow_pipeline_ = VK_NULL_HANDLE;
  VkPipeline flow_match_pipeline_ = VK_NULL_HANDLE;
  VkPipeline refine_pipeline_ = VK_NULL_HANDLE;
  VkPipeline interp_pipeline_ = VK_NULL_HANDLE;
  // IFRNet（XMX 全网络推理）
  VkPipeline ifnet_conv_pipeline_ = VK_NULL_HANDLE;
  VkPipeline ifnet_split_pipeline_ = VK_NULL_HANDLE;  // split-K f32 部分和归约
  VkPipeline ifnet_prep_pipeline_ = VK_NULL_HANDLE;
  VkPipeline ifnet_warp_pipeline_ = VK_NULL_HANDLE;
  VkPipeline ifnet_out_pipeline_ = VK_NULL_HANDLE;
  VkPipeline ifnet_npuin_pipeline_ = VK_NULL_HANDLE;
  VkPipeline ifnet_npuout_pipeline_ = VK_NULL_HANDLE;

  // ifnet：每槽张量池（f16）+ aux（uint 原子/mean）+ 输出图（流 + mask/res）
  std::array<VkBuffer, kSlots> ifnet_tensor_buf_{};
  std::array<VkDeviceMemory, kSlots> ifnet_tensor_mem_{};
  std::array<VkBuffer, kSlots> ifnet_aux_buf_{};
  std::array<VkDeviceMemory, kSlots> ifnet_aux_mem_{};
  // split-K f32 部分和 scratch（每槽一份，避免跨槽在途推理互相覆盖）
  std::array<VkBuffer, kSlots> ifnet_split_buf_{};
  std::array<VkDeviceMemory, kSlots> ifnet_split_mem_{};
  std::array<VkImage, kSlots> ifnet_flow_image_{};
  std::array<VkDeviceMemory, kSlots> ifnet_flow_memory_{};
  std::array<VkImageView, kSlots> ifnet_flow_view_{};
  std::array<VkImage, kSlots> ifnet_mask_image_{};
  std::array<VkDeviceMemory, kSlots> ifnet_mask_memory_{};
  std::array<VkImageView, kSlots> ifnet_mask_view_{};
  VkBuffer ifnet_weights_buf_ = VK_NULL_HANDLE;   // 全网络 f16 权重（共享，只读）
  VkDeviceMemory ifnet_weights_mem_ = VK_NULL_HANDLE;
  void* ifnet_weights_mapped_ = nullptr;          // 常驻映射（权重一次性灌入）

  // NPU 桥接 buffer（每槽一份，host-visible + coherent，常驻映射）：
  //   in  = 2 × [3,NH,NW] f32 NCHW（npuin 写 / CPU 读 → OpenVINO 输入）
  //   out = flow0[2] flow1[2] mask[1] res[3] f32 NCHW（CPU 写 → npuout 读）
  //   NW×NH = flow_nw_×flow_nh_（NPU 档位网格；GPU ifnet 是独立的 112×64）
  std::array<VkBuffer, kSlots> ifnet_npu_in_buf_{};
  std::array<VkDeviceMemory, kSlots> ifnet_npu_in_mem_{};
  std::array<VkBuffer, kSlots> ifnet_npu_out_buf_{};
  std::array<VkDeviceMemory, kSlots> ifnet_npu_out_mem_{};
  std::array<void*, kSlots> ifnet_npu_in_map_{};
  std::array<void*, kSlots> ifnet_npu_out_map_{};
  IfnetNpu ifnet_npu_impl_;                       // OpenVINO C API 封装（NPU）
  RifeGpu rife_gpu_impl_;                         // [rife-gpu]/[rife-npu] OpenVINO C API 封装（GPU f16 288×160 | NPU f16+TURBO 128×256）

  // 同步
  std::array<std::array<VkSemaphore, kMaxPresentFrames>, kSlots> sem_acquire_{};
  std::array<std::array<VkSemaphore, kMaxPresentFrames>, kSlots> sem_render_{};
  std::array<VkSemaphore, kSlots> sem_compute_done_{};     // compute CB -> present CB 链
  std::array<VkFence, kSlots> fence_{};
  std::array<VkFence, kSlots> present_fence_{};            // present fence：惰性回收
  // 分拆呈现（仅同步路径：GPU ifnet / 块匹配 / NPU sync）：一对帧里的最后一帧留到
  // 下一次 RenderPair 开头再 present，让主循环的采集/等待工作落在两次垂直同步之间。
  // NPU 异步路径在 FinishOneNpuPair 里一次 present 完，不读写这三个字段。
  bool pending_present_ = false;
  VkSemaphore pending_present_sem_ = VK_NULL_HANDLE;
  uint32_t pending_present_image_ = 0;
  std::array<bool, kSlots> fence_pending_{};
  std::array<bool, kSlots> present_pending_{};

  bool xmx_active_ = false;
  bool xmx_f16_acc_ = false;  // 是否存在 f16 累加器的 8x16x16 cooperative matrix 形状
  bool ifnet_active_ = false;
  bool ifnet_npu_ = false;    // 本次 Init 的 IFRNet 走 NPU 桥
  bool ifnet_rife_ = false;   // [rife-gpu] 本次 Init 走 RIFE GPU 档（同时 ifnet_npu_=true：复用 NPU 异步流水线）
  bool ifnet_rife_npu_ = false;  // [rife-npu] RIFE 引擎是 NPU 档（128×256，f16+TURBO）；false 且 rife → GPU 288×160
  bool ifnet_gpu_ = false;    // GPU/XMX ifnet 资源（权重/张量池/管线）可用（NPU 失败时的回退）
  uint32_t npu_flow_w_ = 112;  // 选中的 NPU 档位网格（XMX_NPU_TIER；默认 224x128）
  uint32_t npu_flow_h_ = 64;
  uint32_t flow_nw_ = 112;     // 本次 Init 实际流图/掩码图网格：NPU 档位 or GPU ifnet 的 112×64
  uint32_t flow_nh_ = 64;
  bool ready_ = false;
  int present_mode_ = 0;
  int capture_count_ = kSlots;
  std::array<uint32_t, kSlots> slot_tex_{};
  std::array<uint32_t, kSlots> slot_prev_tex_{};
  bool prev_direct_active_ = false;  // [opt-gpuwork] true=uPrev 直采上一对池纹理（跳过 prevcopy）
  bool have_prev_ = false;
  float synth_t_base_ = 0.0f;
  float src_interval_ms_ = 0.0f;
  float display_interval_ms_ = 8.333f;
  int t_mode_ = 0;  // [view-motion] XMX_T_MODE
  float last_gpu_ms_ = 0.0f;
  float last_acquire_ms_ = 0.0f;
  float last_present_ms_ = 0.0f;
  float last_wait_ms_ = 0.0f;
  float last_presblk_ms_ = 0.0f;  // [lowfps-fix] 本对 present 阻塞（见 last_presblk_ms()）
  // [pace] 每次 vkQueuePresentKHR 的 QPC 起始时刻（秒；0=无）与本 2s 窗的间隔/阻塞样本
  double pace_last_present_qpc_ = 0.0;
  std::vector<double> pace_intervals_ms_;
  std::vector<double> pace_blk_ms_;
  std::vector<double> pace_acq_ms_;

  // 运行时解析的扩展入口（系统 vulkan-1.dll 是旧 loader，不导出这些符号）
  PFN_vkGetMemoryWin32HandlePropertiesKHR pfn_get_handle_props_ = nullptr;
  PFN_vkGetPhysicalDeviceCooperativeMatrixPropertiesKHR pfn_get_coop_props_ = nullptr;

  // GPU 时间戳：量出光流 / XMX 精修 / 合成各占多少
  static constexpr uint32_t kQueryCount = 96;  // 0..3 主流程 + 4..11 ifnet 阶段 + 12..63 逐层（bench）
  std::array<VkQueryPool, kSlots> query_pool_{};
  float ts_period_ms_ = 0.0f;   // 每个 tick 多少毫秒
  double acc_flow_ = 0.0;       // 累计毫秒
  double acc_refine_ = 0.0;
  double acc_render_ = 0.0;
  uint32_t acc_frames_ = 0;
  // ifnet 分阶段统计（prep/enc/dec4/dec3/dec2/dec1/out）
  double ifnet_acc_[8] = {};
  uint32_t ifnet_frames_ = 0;
  // NPU 推理统计（每 2s 窗；take_npu_stats 读数后清零）
  double npu_acc_infer_ms_ = 0.0;  // CPU ov_infer_request_infer 墙钟
  double npu_acc_in_ms_ = 0.0;     // npuin 提交→fence 等待（含提交延迟）
  double npu_max_infer_ms_ = 0.0;
  uint32_t npu_frames_ = 0;
  // ---- NPU 异步流水线状态 ----
  struct NpuPendingPair {
    bool active = false;
    uint32_t slot = 0;
    uint32_t frames = 0;
    PushConstants pc{};
    float t_step = 0.0f;   // present CB 的 t 步长（Start 时快照）
    float t_base = 0.0f;   // 快照 synth_t_base_
    double t_submit = 0.0; // CB1 提交时刻（NowSeconds）
    INT64 src_ts = 0;      // [lat] Start 时快照的源帧时间戳（100ns）——Finish 直接用它，不再反查 frame_tex/src_time_
  };
  std::array<NpuPendingPair, kSlots> npu_pending_{};
  std::array<uint32_t, kSlots> npu_q_{};  // pending slot FIFO（按 CB1 提交顺序）
  int npu_q_head_ = 0;
  int npu_q_n_ = 0;
  int npu_async_depth_ = 3;   // 在途 NPU 对上限（含本 call 正在 start 的）
  int capture_lag_ = 2;       // main 的 lag（深度上限 = 10 - lag）
  double npu_acc_age_ms_ = 0.0;    // CB1 提交 → 开始 wait 的间隔（slack，越大越不阻塞）
  double npu_acc_epoch_ms_ = 0.0;  // finish epoch：wait + infer + CB2 提交（CPU 墙钟）
  INT64 npu_last_finished_src_ts_ = 0;  // [lat] FinishOneNpuPair 设（该对 src_ts）；RenderPair 开头清
  uint32_t npu_epoch_n_ = 0;
  // ---- 异步 infer + 延迟 present（NPU 运行时唯一路径）----
  //   Finish 里 InferBegin(copy+start_async) → 其它 CPU 活 → InferEnd(wait)
  //   npu_defer_present_: 把本对的 PresentSwapImages 存起来，下一对 Finish 里在 InferBegin
  //     之后执行（6.5ms present 阻塞与下一对 infer 重叠）。XMX_NPU_DEFER_PRESENT 可覆盖默认。
  bool npu_defer_present_ = false;
  bool npu_defer_active_ = false;
  uint32_t npu_defer_slot_ = 0;  // 被延迟 present 的 pair 所在槽（worker 需要它来置 done）
  uint32_t npu_defer_idx_[kMaxPresentFrames] = {};
  VkSemaphore npu_defer_sems_[kMaxPresentFrames] = {};
  uint32_t npu_defer_count_ = 0;
  // ---- [present-worker] 状态 ----
  bool present_worker_on_ = false;
  // ---- [pacing2x] 2x 节拍器状态（worker 线程独占；on 在 Init 里按 env 设）----
  bool pace2x_on_ = false;
  double pace2x_due_ = 0.0;  // 下一张 present 的目标开始时刻（QPC 秒）；0=未初始化
  uint32_t p2x_n_ = 0;
  uint32_t p2x_late_ = 0;
  double p2x_gap_sum_ = 0.0, p2x_sleep_sum_ = 0.0, p2x_late_sum_ = 0.0;
  std::thread present_thread_;
  bool present_thread_running_ = false;
  std::mutex present_mu_;              // 保护 present_jobs_ / present_stop_
  std::condition_variable present_cv_;
  std::deque<PresentJob> present_jobs_;
  bool present_stop_ = false;
  std::array<std::atomic<bool>, kSlots> present_worker_done_{};  // 该槽 present 调用已全部发出
  std::atomic<bool> present_worker_failed_{false};
  std::atomic<int> present_worker_err_{0};
  std::mutex queue_mu_;  // queue_/swapchain 的 host 访问串行（submit/acquire/present 共用）
  std::mutex pace_mu_;   // 保护 pace_*（主线程 take_present_pace 与 worker 写并发）
  std::vector<double> pace_wblk_ms_;
  std::vector<double> pace_qwait_ms_;
  std::vector<double> pace_swwait_ms_;
  // [npu-async] 每 2s 窗的分段累计（ms；take_npu_stats 读数后清零）
  double na_acc_copy_ = 0.0, na_acc_start_ = 0.0, na_acc_presblk_ = 0.0;
  double na_acc_inferwait_ = 0.0, na_acc_outcopy_ = 0.0, na_acc_cb2_ = 0.0, na_acc_epoch_ = 0.0;
  // bench 模式：逐 dispatch 打点
  bool bench_stamps_ = false;
  int bench_q_ = 12;
};
