#pragma once
// Windows Graphics Capture（WGC）采集：抓一个窗口，拿到 D3D11 纹理。
// 这里不依赖 Windows SDK / C++/WinRT 头文件：直接手写所需的 WinRT ABI 接口，
// 通过 combase.dll 的 RoGetActivationFactory 激活，d3d11.dll 的
// CreateDirect3D11DeviceFromDXGIDevice 转换设备。
#include "common.h"
#include <d3d11.h>
#include <dxgi1_2.h>

class WgcCapture {
 public:
  WgcCapture() = default;
  ~WgcCapture();
  WgcCapture(const WgcCapture&) = delete;
  WgcCapture& operator=(const WgcCapture&) = delete;

  // device 必须带 BGRA 支持；target 是要抓的游戏窗口
  // buffers = 帧池缓冲数（默认 8，可容纳流水线里多帧在途）
  bool Init(ID3D11Device* device, HWND target, int buffers = 8);
  // 有新帧则返回一张已 AddRef 的纹理 + 对应的帧句柄；两者都必须在拷贝完成后回收
  bool Grab(ID3D11Texture2D** out_tex, void** out_frame);
  // 拷贝完成后调用，关闭该帧让 WGC 回收缓冲
  void ReleaseFrame(void* frame);
  void Shutdown();

  // ---- 零拷贝模式：WGC 跑在 D3D11on12 上，帧纹理取共享句柄直接给 Vulkan ----
  bool InitZeroCopy(IDXGIAdapter1* adapter, HWND target);
  int texture_count() const { return tex_count_; }
  HANDLE texture_handle(int i) const {
    return (i >= 0 && i < tex_count_) ? tex_handle_[i] : nullptr;
  }
  // 取下一帧所在的池纹理下标（Out）；成功时持有该帧，等 WaitTexture 后再 ReleaseTexture
  bool GrabTexture(int* out_idx);
  // 等我们队列上的 D3D12 fence：确保这帧的 WGC 写入已完成
  bool WaitTexture(int idx);
  void ReleaseTexture(int idx);

  UINT width() const { return width_; }
  UINT height() const { return height_; }
  bool valid() const { return pool_ != nullptr; }
  // [autotarget-fix] 最近一次 Init/InitZeroCopy 里 CreateForWindow 失败的 HRESULT（0=没有失败）。
  // 用来区分 E_INVALIDARG（幽灵窗/不可采集窗 → 立即拉黑）和其它瞬时失败。
  unsigned last_create_for_window_hr() const { return last_create_hr_; }
  // WGC 帧自带的时间戳 -> 源窗口实际出帧间隔（与我们的轮询频率无关）
  double source_frame_ms() const { return src_frame_ms_; }
  double source_fps() const { return src_fps_; }
  // [focus-pause] 失焦暂停前后清源帧 EMA 基准：暂停期间不抓帧，失焦期的低 fps 读数不能带进恢复窗
  void ResetSourceStats() {
    last_src_time_ = 0;
    src_frame_ms_ = 0.0;
    src_fps_ = 0.0;
  }
  // [resize] 抓到的帧尺寸与初始化时不一致（窗口 resize / 无边框切换）→ 上层重建
  bool size_changed() const { return size_changed_; }
  // 零拷贝：某池纹理最近一帧的 SystemRelativeTime（100ns 单位，QPC 时基）；
  // 用于 [lat] 打点：源帧时间戳 → present 的延迟。
  INT64 src_time(int idx) const { return (idx >= 0 && idx < tex_count_) ? src_time_[idx] : 0; }
  // ---- [opt-p0] 有界 drain 诊断（GrabTexture 里池中还有更新帧时丢旧留新）----
  uint64_t drain_dropped() const { return drain_dropped_; }          // 累计丢掉的旧帧数
  uint64_t drain_events() const { return drain_events_; }            // 发生过丢弃的 Grab 次数
  uint64_t drain_polls() const { return drain_polls_; }              // 额外 TryGetNextFrame 次数
  uint32_t drain_max_dropped() const { return drain_max_dropped_; }  // 单次 Grab 最多丢几帧
  uint64_t drain_capped() const { return drain_capped_; }            // 达到单次上限的次数
  // [toggle-fix] 当前仍被我们持有的 WGC 帧数（帧池 10 张；耗尽 → 永远 Grab 不到帧）
  int held_count() const {
    int c = 0;
    for (int i = 0; i < kMaxTex; ++i)
      if (frame_[i]) ++c;
    return c;
  }
  // [cap-eff] 事件驱动 WGC：FrameArrived 回调只 SetEvent；主循环 MsgWait 等它（XMX_WGC_EVENT=0 关闭）。
  HANDLE frame_event() const { return frame_event_; }
  // [cap-eff] 采集侧逐段计时（窗口内累计；take_prof 取走并清零；signals = FrameArrived 次数）
  struct Prof {
    uint64_t calls = 0, polls = 0, wait_calls = 0, wait_blocked = 0, signals = 0;
    uint64_t qsignals = 0;
    double try_ms = 0, drain_ms = 0, surf_ms = 0, desc_ms = 0, lookup_ms = 0, signal_ms = 0;
    double wait_ms = 0, wait_block_ms = 0;
  };
  void take_prof(Prof* out);
  // [focus-pause] FrameArrived 累计次数（只读；[fg] 行拿它和 Grab 轮询数对照：事件有、但没帧 / 没抓）
  uint64_t frame_signals_total() const;

 private:
  // 读帧的 SystemRelativeTime(100ns) 并更新源帧间隔 EMA；返回该时间戳（无则 0）
  INT64 UpdateSourceTime(void* frame);
  bool InstallFrameEvent();
  void UninstallFrameEvent();
  // [cap-eff] 延时/批量 Signal：所有未赋 fence 的持有帧一起拿到新值（≤1 次 Signal / N 帧）
  void SignalFenceAll();

  void* item_ = nullptr;     // IGraphicsCaptureItem*
  void* pool_ = nullptr;     // IDirect3D11CaptureFramePool*
  void* session_ = nullptr;  // IGraphicsCaptureSession*
  void* rt_device_ = nullptr;

  HWND target_ = nullptr;
  UINT width_ = 0;
  UINT height_ = 0;
  bool apartment_ = false;

  // 零拷贝
  bool zc_ = false;
  void* d12_ = nullptr;     // ID3D12Device*
  void* queue_ = nullptr;   // ID3D12CommandQueue*
  void* fence_ = nullptr;   // ID3D12Fence*
  HANDLE fence_event_ = nullptr;
  UINT64 fence_val_ = 0;
  void* d11_ = nullptr;     // ID3D11Device*（D3D11on12）
  // [batch-a-1] 帧池大小 = 唯一真相 kCaptureSlots（common.h），禁止裸数字。
  //   历史：[rel-fix] 曾写死 12 而渲染器只导 10 → idx 10/11 静默绑 stale 纹理（P0，见 TOGGLE_FIX.md）；
  //   [pool-10-hotfix] 回 10；现在两边同源，不可能再分叉。
  static constexpr int kMaxTex = static_cast<int>(kCaptureSlots);
  void* tex_[kMaxTex] = {};        // ID3D11Texture2D*（池纹理，持有引用）
  HANDLE tex_handle_[kMaxTex] = {};
  void* frame_[kMaxTex] = {};      // IDirect3D11CaptureFrame*
  UINT64 frame_fence_[kMaxTex] = {};
  int tex_count_ = 0;
  double src_frame_ms_ = 0.0;
  double src_fps_ = 0.0;
  INT64 last_src_time_ = 0;
  INT64 src_time_[kMaxTex] = {};
  bool size_changed_ = false;
  unsigned last_create_hr_ = 0;  // [autotarget-fix] 见 last_create_for_window_hr()
  // [opt-p0] 有界 drain 计数（Shutdown 清零）
  uint64_t drain_dropped_ = 0;
  uint64_t drain_events_ = 0;
  uint64_t drain_polls_ = 0;
  uint32_t drain_max_dropped_ = 0;
  uint64_t drain_capped_ = 0;
  // [cap-eff]
  void* frame_handler_ = nullptr;    // FrameArrivedHandler*
  void* frame_token_ = nullptr;      // EventRegistrationToken.Value
  HANDLE frame_event_ = nullptr;     // 自动复位；FrameArrived → SetEvent
  uint64_t sig_seen_ = 0;
  int fence_batch_ = 1;              // XMX_WGC_FENCE_BATCH：每 N 次成功 Grab 才 Signal 一次（默认 1=旧）
  int fence_unsignaled_ = 0;
  Prof prof_;
};
