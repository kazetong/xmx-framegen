#pragma once
// DXGI Desktop Duplication 采集端。
// 把桌面合成结果拷到一块「有 NT 共享句柄的 D3D11 纹理」，供 Vulkan 侧 import。
//
// 异步流水线：
//   Grab(slot) 只提交拷贝，不等待；WaitCopy(slot) 在该槽被渲染前再等
//   拷贝等待因此被延迟到 1~2 帧之后，GPU 忙时不再阻塞主循环。
#include "common.h"
#include "wgc_capture.h"
#include <d3d11.h>
#include <dxgi1_2.h>

class Capture {
 public:
  static constexpr uint32_t kSlots = kCaptureSlots;  // [batch-a-1] 唯一真相 → common.h

  Capture() = default;
  ~Capture();
  Capture(const Capture&) = delete;
  Capture& operator=(const Capture&) = delete;

  // adapter/output 由调用方选定（应与 Vulkan 物理设备同一块 GPU）
  bool Init(IDXGIAdapter1* adapter, IDXGIOutput* output, UINT outputIndex);
  // Windows Graphics Capture 窗口级采集（绕开 Desktop Duplication 的拷贝阻塞）
  bool InitWgc(IDXGIAdapter1* adapter, HWND target);
  // 有新帧则把画面异步拷贝到 slot 对应的共享纹理并返回 true（不等待拷贝完成）
  // WGC 零拷贝时 out_tex 返回帧所在的池纹理下标（slot 仅用于 DDA/旧路径）
  bool Grab(uint32_t slot, uint32_t* out_tex = nullptr);
  // 等待 slot 上一次拷贝真正落地；没有待完成的拷贝时立即返回 true
  bool WaitCopy(uint32_t slot);
  // ACCESS_LOST 后重建（分辨率切换 / 全屏切换 / 锁屏都会触发）
  bool Recreate();
  // [resize] 释放全部采集资源（WGC 会话/帧池/共享纹理/DDA duplication）→ 可再次 InitWgc/Init
  void Shutdown();

  HANDLE shared_handle(uint32_t slot) const { return shared_handle_[slot]; }
  bool zero_copy() const { return zero_copy_; }
  int texture_count() const { return wgc_.texture_count(); }
  HANDLE texture_handle(int i) const { return wgc_.texture_handle(i); }
  void ReleaseTexture(int idx);
  UINT width() const { return width_; }
  UINT height() const { return height_; }
  bool valid() const { return dup_ != nullptr || (wgc_mode_ && wgc_.valid()); }
  // [autotarget-fix] 最近一次 InitWgc 里 CreateForWindow 失败的 HRESULT（0=没有失败；见 WgcCapture）
  unsigned last_create_for_window_hr() const { return wgc_.last_create_for_window_hr(); }
  // WGC 源窗口实际出帧率（由帧时间戳算出；DDA 模式返回 0）
  double source_fps() const { return wgc_mode_ ? wgc_.source_fps() : 0.0; }
  double source_frame_ms() const { return wgc_mode_ ? wgc_.source_frame_ms() : 0.0; }
  // [focus-pause] 失焦暂停前后清 WGC 源帧 EMA（DDA 无此统计，空操作）
  void reset_source_stats() {
    if (wgc_mode_) wgc_.ResetSourceStats();
  }
  // [focus-pause] FrameArrived 事件累计数（窗口对照：事件数 vs Grab 轮询数）
  uint64_t frame_signals_total() const { return wgc_mode_ ? wgc_.frame_signals_total() : 0; }
  // 最近一次成功 Grab 的源帧时间戳（100ns，QPC 时基）：WGC=SystemRelativeTime，DDA=LastPresentTime；0=无
  INT64 last_grab_src_time() const { return last_grab_src_time_; }
  // [opt-p0] WGC 有界 drain 诊断（DDA 恒 0）——透传 WgcCapture
  uint64_t drain_dropped() const { return wgc_.drain_dropped(); }
  uint64_t drain_events() const { return wgc_.drain_events(); }
  uint64_t drain_polls() const { return wgc_.drain_polls(); }
  uint32_t drain_max_dropped() const { return wgc_.drain_max_dropped(); }
  uint64_t drain_capped() const { return wgc_.drain_capped(); }
  // [resize] WGC 抓到的帧尺寸与 capture.width()/height() 不一致 → main 触发重建
  bool size_changed() const { return wgc_mode_ && wgc_.size_changed(); }
  // [toggle-fix] WGC 帧池当前被持有的帧数（0..10；耗尽=拿不到帧）
  int held_count() const { return wgc_mode_ ? wgc_.held_count() : 0; }
  // [cap-eff] WGC FrameArrived 事件句柄（nullptr=无事件 → 主循环走旧 Sleep(1) 轮询）
  HANDLE frame_event() const { return wgc_mode_ ? wgc_.frame_event() : nullptr; }
  // [cap-eff] 取走 WGC 逐段计时（窗口增量；非 WGC 返回 false）
  bool take_wgc_prof(WgcCapture::Prof* out) {
    if (!wgc_mode_) return false;
    wgc_.take_prof(out);
    return true;
  }
  // DXGI 上报的「自上次采集以来累积了多少源帧」
  uint32_t last_accumulated_frames() const { return last_accumulated_; }
  // 诊断计数：采集尝试次数 / 拿到新画面的次数 / 等拷贝落地的总毫秒数
  uint64_t grab_attempts() const { return attempts_; }
  // 注意：grabbed_ 只在 WaitCopy() 里 ++ → 它是「被消费/渲染的帧数」，不是源 fps！
  uint64_t grab_frames() const { return grabbed_; }
  // 审计新增：DDA 的 AcquireNextFrame 真正返回「有新画面」的次数（不经消费口径）
  uint64_t grab_new_frames() const { return new_frames_; }
  // 审计新增：DDA 的 AccumulatedFrames 累计均值（>1 表示我们处理期间桌面又更新了多次）
  double accum_frames_avg() const { return accum_n_ ? double(accum_sum_) / double(accum_n_) : 0.0; }
  uint64_t grab_timeouts() const { return timeouts_; }
  uint64_t grab_no_frame() const { return no_frame_; }
  double copy_wait_ms() const { return copy_wait_ms_; }
  void set_skip_copy(bool v) { skip_copy_ = v; }
  void set_skip_mutex(bool v) { skip_mutex_ = v; }
  void set_plain_copy(bool v) { plain_copy_ = v; }

 private:
  bool CreateSharedTexture();

  IDXGIAdapter1* adapter_ = nullptr;
  UINT output_index_ = 0;

  ComPtr<ID3D11Device> device_;
  ComPtr<ID3D11DeviceContext> ctx_;
  ComPtr<IDXGIOutputDuplication> dup_;
  ComPtr<ID3D11Texture2D> shared_tex_[kSlots];
  ComPtr<ID3D11Query> copy_done_[kSlots];
  // Intel 驱动要求 SHARED_NTHANDLE 必须与 SHARED_KEYEDMUTEX 同时使用
  ComPtr<IDXGIKeyedMutex> shared_mutex_[kSlots];
  HANDLE shared_handle_[kSlots] = {};
  bool copy_pending_[kSlots] = {};
  UINT width_ = 0;
  UINT height_ = 0;
  uint32_t last_accumulated_ = 1;
  uint64_t attempts_ = 0;
  uint64_t new_frames_ = 0;      // DDA: has_new_frame 的次数
  double accum_sum_ = 0.0;       // DDA: AccumulatedFrames 累加
  uint64_t accum_n_ = 0;
  uint64_t timeouts_ = 0;
  uint64_t no_frame_ = 0;
  uint64_t grabbed_ = 0;
  double copy_wait_ms_ = 0.0;
  bool skip_copy_ = false;
  bool skip_mutex_ = false;
  bool plain_copy_ = false;
  ComPtr<ID3D11Texture2D> plain_tex_;
  INT64 last_grab_src_time_ = 0;  // [opt-p0] 最近一次成功 Grab 的源帧时间戳（100ns，QPC 时基）
  // WGC 源窗口实际出帧率（由帧时间戳算出；DDA 模式返回 0）
  bool wgc_mode_ = false;
  bool zero_copy_ = false;
  WgcCapture wgc_;
  // WGC：帧对象与纹理要活到拷贝完成，由 WaitCopy 回收
  void* wgc_frame_[kSlots] = {};
  ComPtr<ID3D11Texture2D> wgc_tex_[kSlots];
};
