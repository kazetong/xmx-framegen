#include "capture.h"
#include <chrono>

namespace {
const D3D_FEATURE_LEVEL kLevels[] = {
    D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1};
}

// [resize] 统一走 Shutdown()：释放 WGC 帧/池/会话 + 共享句柄 + DDA duplication，可重入。
Capture::~Capture() { Shutdown(); }

void Capture::Shutdown() {
  // [resize] 重建用：释放 WGC 帧/纹理引用 + 帧池/会话/共享句柄/DDA duplication，可再次 InitWgc/Init。
  for (uint32_t i = 0; i < kSlots; ++i) {
    if (wgc_frame_[i]) wgc_.ReleaseFrame(wgc_frame_[i]);
    wgc_frame_[i] = nullptr;
    wgc_tex_[i].Reset();
    if (shared_handle_[i]) {
      CloseHandle(shared_handle_[i]);
      shared_handle_[i] = nullptr;
    }
    shared_tex_[i].Reset();
    copy_done_[i].Reset();
    shared_mutex_[i].Reset();
    copy_pending_[i] = false;
  }
  wgc_.Shutdown();
  plain_tex_.Reset();
  dup_.Reset();
  ctx_.Reset();
  device_.Reset();
  zero_copy_ = false;
  wgc_mode_ = false;
  width_ = 0;
  height_ = 0;
  // 诊断计数清零（main 重建时同步清零自己的 delta 基准）
  attempts_ = new_frames_ = timeouts_ = no_frame_ = grabbed_ = 0;
  accum_sum_ = 0.0;
  accum_n_ = 0;
  copy_wait_ms_ = 0.0;
  last_accumulated_ = 1;
  last_grab_src_time_ = 0;
}

bool Capture::Init(IDXGIAdapter1* adapter, IDXGIOutput* output, UINT outputIndex) {
  adapter_ = adapter;
  output_index_ = outputIndex;

  HR_CHECK(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                             D3D11_CREATE_DEVICE_BGRA_SUPPORT, kLevels, _countof(kLevels),
                             D3D11_SDK_VERSION, device_.ReleaseAndGetAddressOf(), nullptr,
                             ctx_.ReleaseAndGetAddressOf()));

  // DuplicateOutput 在 IDXGIOutput1 上，需要 QueryInterface 升级
  ComPtr<IDXGIOutput1> out1;
  HR_CHECK(output->QueryInterface(__uuidof(IDXGIOutput1),
                                  reinterpret_cast<void**>(out1.ReleaseAndGetAddressOf())));
  HR_CHECK(out1->DuplicateOutput(device_.Get(), dup_.ReleaseAndGetAddressOf()));

  DXGI_OUTDUPL_DESC dd{};
  dup_->GetDesc(&dd);
  width_ = dd.ModeDesc.Width;
  height_ = dd.ModeDesc.Height;
  if (width_ == 0 || height_ == 0) {
    Logf("[capture] 输出尺寸为 0，拒绝初始化");
    return false;
  }

  D3D11_QUERY_DESC qd{};
  qd.Query = D3D11_QUERY_EVENT;
  for (uint32_t i = 0; i < kSlots; ++i) {
    HR_CHECK(device_->CreateQuery(&qd, copy_done_[i].ReleaseAndGetAddressOf()));
  }

  return CreateSharedTexture();
}

bool Capture::InitWgc(IDXGIAdapter1* adapter, HWND target) {
  adapter_ = adapter;
  zero_copy_ = false;  // [resize] 重建时按实际路径重设（零拷贝失败→copy 模式不会残留旧 true）
  wgc_mode_ = false;
  // 优先零拷贝：WGC 跑在 D3D11on12 上，帧纹理共享句柄直接给 Vulkan
  if (wgc_.InitZeroCopy(adapter, target)) {
    zero_copy_ = true;
    wgc_mode_ = true;
    width_ = wgc_.width();
    height_ = wgc_.height();
    Logf("[capture] WGC 零拷贝模式: %d 张池纹理 %ux%u", wgc_.texture_count(), width_, height_);
    return true;
  }
  Logf("[capture] 零拷贝初始化失败，退回 WGC+拷贝模式");
  wgc_.Shutdown();
  wgc_mode_ = true;

  HR_CHECK(D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                             D3D11_CREATE_DEVICE_BGRA_SUPPORT, kLevels, _countof(kLevels),
                             D3D11_SDK_VERSION, device_.ReleaseAndGetAddressOf(), nullptr,
                             ctx_.ReleaseAndGetAddressOf()));

  Logf("[capture] InitWgc: 设备已建好");
  if (!wgc_.Init(device_.Get(), target, 10)) { Logf("[capture] WgcCapture::Init 失败"); return false; }
  width_ = wgc_.width();
  height_ = wgc_.height();
  if (width_ == 0 || height_ == 0) {
    Logf("[capture] WGC 尺寸为 0");
    return false;
  }

  D3D11_QUERY_DESC qd{};
  qd.Query = D3D11_QUERY_EVENT;
  for (uint32_t i = 0; i < kSlots; ++i) {
    HR_CHECK(device_->CreateQuery(&qd, copy_done_[i].ReleaseAndGetAddressOf()));
  }
  return CreateSharedTexture();
}

bool Capture::CreateSharedTexture() {
  for (uint32_t i = 0; i < kSlots; ++i) {
    if (shared_handle_[i]) {
      CloseHandle(shared_handle_[i]);
      shared_handle_[i] = nullptr;
    }
    shared_tex_[i].Reset();
    shared_mutex_[i].Reset();
    copy_pending_[i] = false;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = width_;
    td.Height = height_;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    // NT 句柄共享（Win8+）。注意：Intel 驱动要求同时带 KEYEDMUTEX，
    // 否则 CreateTexture2D 直接返回 E_INVALIDARG（实测）。
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

    HR_CHECK(device_->CreateTexture2D(&td, nullptr, shared_tex_[i].ReleaseAndGetAddressOf()));
    HR_CHECK(shared_tex_[i].As(&shared_mutex_[i]));
    ComPtr<IDXGIResource1> res;
    HR_CHECK(shared_tex_[i].As(&res));
    HR_CHECK(res->CreateSharedHandle(nullptr,
                                     DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                     nullptr, &shared_handle_[i]));
  }
  {
    D3D11_TEXTURE2D_DESC pd{};
    pd.Width = width_; pd.Height = height_; pd.MipLevels = 1; pd.ArraySize = 1;
    pd.Format = DXGI_FORMAT_B8G8R8A8_UNORM; pd.SampleDesc.Count = 1;
    pd.Usage = D3D11_USAGE_DEFAULT; pd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    HR_CHECK(device_->CreateTexture2D(&pd, nullptr, plain_tex_.ReleaseAndGetAddressOf()));
  }
  Logf("[capture] 共享纹理（%u 槽）%ux%u handle0=%p handle1=%p", kSlots, width_, height_,
       shared_handle_[0], shared_handle_[1]);
  return true;
}

bool Capture::Recreate() {
  if (wgc_mode_) {
    Logf("[capture] WGC 模式下不重建（由上层重建渲染器/窗口）");
    return true;
  }
  Logf("[capture] 重建 duplication 与共享纹理");
  dup_.Reset();
  ComPtr<IDXGIDevice> dxdev;
  if (FAILED(device_.As(&dxdev))) return false;
  ComPtr<IDXGIAdapter> ad;
  if (FAILED(dxdev->GetAdapter(ad.ReleaseAndGetAddressOf()))) return false;
  ComPtr<IDXGIOutput> out;
  if (FAILED(ad->EnumOutputs(output_index_, out.ReleaseAndGetAddressOf()))) return false;
  ComPtr<IDXGIOutput1> out1;
  if (FAILED(out.As(&out1))) return false;
  if (FAILED(out1->DuplicateOutput(device_.Get(), &dup_))) return false;

  DXGI_OUTDUPL_DESC dd{};
  dup_->GetDesc(&dd);
  if (dd.ModeDesc.Width != width_ || dd.ModeDesc.Height != height_) {
    width_ = dd.ModeDesc.Width;
    height_ = dd.ModeDesc.Height;
  }
  return CreateSharedTexture();
}

void Capture::ReleaseTexture(int idx) {
  if (zero_copy_) wgc_.ReleaseTexture(idx);
}

bool Capture::Grab(uint32_t slot, uint32_t* out_tex) {
  last_grab_src_time_ = 0;  // [opt-p0] 仅本次 Grab 成功时设置（WGC=SystemRelativeTime / DDA=LastPresentTime）
  if (zero_copy_) {
    ++attempts_;
    int idx = -1;
    if (!wgc_.GrabTexture(&idx)) {
      ++no_frame_;
      return false;
    }
    if (out_tex) *out_tex = static_cast<uint32_t>(idx);
    last_grab_src_time_ = wgc_.src_time(idx);
    return true;
  }
  if (wgc_mode_) {
    if (slot >= kSlots) return false;
    if (copy_pending_[slot]) {
      if (!WaitCopy(slot)) return false;
    }
    ++attempts_;
    ComPtr<ID3D11Texture2D> tex;
    void* frame = nullptr;
    if (!wgc_.Grab(tex.ReleaseAndGetAddressOf(), &frame)) {
      ++no_frame_;
      return false;
    }
    // 异步：只提交拷贝，帧对象/纹理先留着，等 WaitCopy 确认拷贝完成后再释放
    if (shared_mutex_[slot]) shared_mutex_[slot]->AcquireSync(0, INFINITE);
    ctx_->CopyResource(shared_tex_[slot].Get(), tex.Get());
    if (shared_mutex_[slot]) shared_mutex_[slot]->ReleaseSync(0);
    ctx_->End(copy_done_[slot].Get());
    ctx_->Flush();
    copy_pending_[slot] = true;
    wgc_frame_[slot] = frame;
    wgc_tex_[slot] = tex;
    return true;
  }
  if (!dup_ || slot >= kSlots) return false;
  if (copy_pending_[slot]) {
    // 同槽上一次拷贝还没被消费（正常流程不会发生），先等它完成再覆盖
    if (!WaitCopy(slot)) return false;
  }
  ++attempts_;

  DXGI_OUTDUPL_FRAME_INFO info{};
  ComPtr<IDXGIResource> resource;
  HRESULT hr = dup_->AcquireNextFrame(0, &info, &resource);
  if (hr == DXGI_ERROR_WAIT_TIMEOUT) { ++timeouts_; return false; }
  if (hr == DXGI_ERROR_ACCESS_LOST) {
    Logf("[capture] ACCESS_LOST");
    dup_.Reset();
    return false;
  }
  if (FAILED(hr)) {
    Logf("[capture] AcquireNextFrame 0x%08X", static_cast<unsigned>(hr));
    return false;
  }

  // LastPresentTime 为 0 表示这次只有光标更新，没有新的桌面图像
  const bool has_new_frame = info.LastPresentTime.QuadPart != 0;
  // [opt-p0] DDA 也有源帧时间戳（QPC 100ns）：供 [grab] gap 与 [lat]（对照/冒烟用）
  last_grab_src_time_ =
      has_new_frame ? static_cast<INT64>(info.LastPresentTime.QuadPart) : 0;
  last_accumulated_ = info.AccumulatedFrames > 0 ? info.AccumulatedFrames : 1;
  if (has_new_frame) {
    ++new_frames_;
    accum_sum_ += double(last_accumulated_);
    ++accum_n_;
  }

  ComPtr<ID3D11Texture2D> tex;
  if (has_new_frame) {
    if (FAILED(resource.As(&tex))) {
      dup_->ReleaseFrame();
      return false;
    }
    if (!skip_copy_) {
      // 必须在 ReleaseFrame 之前提交拷贝（先 Release 再拷贝会读到已回收的纹理 → 黑屏）
      if (!skip_mutex_ && shared_mutex_[slot]) shared_mutex_[slot]->AcquireSync(0, INFINITE);
      ctx_->CopyResource(plain_copy_ ? plain_tex_.Get() : shared_tex_[slot].Get(), tex.Get());
      if (!skip_mutex_ && shared_mutex_[slot]) shared_mutex_[slot]->ReleaseSync(0);
    }
  }
  dup_->ReleaseFrame();
  if (!has_new_frame) { ++no_frame_; return false; }

  if (!skip_copy_) {
    ctx_->End(copy_done_[slot].Get());
    ctx_->Flush();
    copy_pending_[slot] = true;
  }
  return true;  // 不等待，后面由 WaitCopy 回收
}

bool Capture::WaitCopy(uint32_t slot) {
  if (zero_copy_) {
    // 零拷贝：slot 是池纹理下标；等 D3D12 fence（WGC 写入完成）
    const auto wt0 = std::chrono::steady_clock::now();
    const bool ok = wgc_.WaitTexture(static_cast<int>(slot));
    copy_wait_ms_ +=
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - wt0).count();
    if (ok) ++grabbed_;
    return ok;
  }
  if (slot >= kSlots || !copy_pending_[slot]) return true;

  const auto wt0 = std::chrono::steady_clock::now();
  uint32_t spin = 0;
  bool copy_ok = false;
  for (;;) {
    HRESULT r = ctx_->GetData(copy_done_[slot].Get(), nullptr, 0, 0);
    if (r == S_OK) {
      copy_ok = true;
      break;
    }
    if (r != S_FALSE) {
      Logf("[capture] GetData 0x%08X", static_cast<unsigned>(r));
      break;
    }
    // 不要纯自旋：GPU 忙时自旋会白占一个核心
    if ((++spin & 0x3FF) == 0) {
      Sleep(1);
    } else {
      YieldProcessor();
    }
  }
  copy_wait_ms_ +=
      std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - wt0).count();
  copy_pending_[slot] = false;
  // 拷贝已完成（或失败），此时才安全地释放 WGC 帧/纹理
  if (wgc_frame_[slot]) {
    wgc_.ReleaseFrame(wgc_frame_[slot]);
    wgc_frame_[slot] = nullptr;
  }
  wgc_tex_[slot].Reset();
  if (!copy_ok) return false;
  ++grabbed_;
  return true;
}
