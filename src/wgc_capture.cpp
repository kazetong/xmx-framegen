// Windows Graphics Capture 的最小 ABI 实现。
// 参考：
//   Windows SDK 元数据（Windows.Graphics.winmd）里导出的接口定义与 IID
//   LiteFG (MIT) 的抓取流程：GraphicsCaptureItem -> Direct3D11CaptureFramePool -> Session
#include "wgc_capture.h"

#include <unknwn.h>
#include <inspectable.h>
#include <hstring.h>
#include <d3d12.h>
#include <d3d11on12.h>
#include <string>
#include <algorithm>
#include <cstdlib>

// 注意：这些接口**不能**放进匿名命名空间。GCC 会把匿名命名空间里纯虚接口的
// 虚调用错误地去虚化成 __cxa_pure_virtual（未定义符号 → 跳到非法地址），
// 放到全局命名空间后正常走 vtable。
struct SizeInt32 {
  INT32 Width;
  INT32 Height;
};

// WinRT 的 IInspectable / HSTRING 由 MinGW 头文件提供（inspectable.h / hstring.h）

struct IGraphicsCaptureItem : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_DisplayName(HSTRING* name) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_Size(SizeInt32* size) = 0;
  virtual HRESULT STDMETHODCALLTYPE add_Closed(IUnknown* handler, void* token) = 0;
  virtual HRESULT STDMETHODCALLTYPE remove_Closed(void* token) = 0;
};

struct IGraphicsCaptureSession : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE StartCapture() = 0;
};

struct IGraphicsCaptureSession2 : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_IsCursorCaptureEnabled(BOOLEAN* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE put_IsCursorCaptureEnabled(BOOLEAN value) = 0;
};

struct IGraphicsCaptureSession3 : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_IsBorderRequired(BOOLEAN* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE put_IsBorderRequired(BOOLEAN value) = 0;
};

struct IDirect3D11CaptureFrame : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE get_Surface(IUnknown** surface) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_SystemRelativeTime(INT64* value) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_ContentSize(SizeInt32* size) = 0;
};

struct IGraphicsCaptureSessionFwd;

struct IDirect3D11CaptureFramePool : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE Recreate(IInspectable* device, INT32 pixel_format,
                                             INT32 number_of_buffers, SizeInt32 size) = 0;
  virtual HRESULT STDMETHODCALLTYPE TryGetNextFrame(IDirect3D11CaptureFrame** frame) = 0;
  virtual HRESULT STDMETHODCALLTYPE add_FrameArrived(IUnknown* handler, void* token) = 0;
  virtual HRESULT STDMETHODCALLTYPE remove_FrameArrived(void* token) = 0;
  virtual HRESULT STDMETHODCALLTYPE CreateCaptureSession(IGraphicsCaptureItem* item,
                                                           IGraphicsCaptureSession** session) = 0;
  virtual HRESULT STDMETHODCALLTYPE get_DispatcherQueue(IUnknown** queue) = 0;
};

struct IDirect3D11CaptureFramePoolStatics2 : IInspectable {
  virtual HRESULT STDMETHODCALLTYPE CreateFreeThreaded(IInspectable* device, INT32 pixel_format,
                                                      INT32 number_of_buffers, SizeInt32 size,
                                                      IDirect3D11CaptureFramePool** result) = 0;
};

struct IGraphicsCaptureItemInterop : IUnknown {
  virtual HRESULT STDMETHODCALLTYPE CreateForWindow(HWND hwnd, REFIID iid, void** result) = 0;
  virtual HRESULT STDMETHODCALLTYPE CreateForMonitor(HMONITOR monitor, REFIID iid,
                                                     void** result) = 0;
};

struct IDirect3DDxgiInterfaceAccess : IUnknown {
  virtual HRESULT STDMETHODCALLTYPE GetInterface(REFIID iid, void** result) = 0;
};

struct IClosable : IUnknown {
  virtual HRESULT STDMETHODCALLTYPE Close() = 0;
};

namespace {

// ---- IID（从 Windows.Graphics.winmd 生成的 C++/WinRT 头里核对过） ----
const GUID kIID_IGraphicsCaptureItem = {
    0x79C3F95B, 0x31F7, 0x4EC2, {0xA4, 0x64, 0x63, 0x2E, 0xF5, 0xD3, 0x07, 0x60}};
const GUID kIID_IGraphicsCaptureItemInterop = {
    0x3628E81B, 0x3CAC, 0x4C60, {0xB7, 0xF4, 0x23, 0xCE, 0x0E, 0x0C, 0x33, 0x56}};
const GUID kIID_IGraphicsCaptureSession = {
    0x814E42A9, 0xF70F, 0x4AD7, {0x93, 0x9B, 0xFD, 0xDC, 0xC6, 0xEB, 0x88, 0x0D}};
const GUID kIID_IGraphicsCaptureSession2 = {
    0x2C39AE40, 0x7D2E, 0x5044, {0x80, 0x4E, 0x8B, 0x67, 0x99, 0xD4, 0xCF, 0x9E}};
const GUID kIID_IGraphicsCaptureSession3 = {
    0xF2CDD966, 0x22AE, 0x5EA1, {0x95, 0x96, 0x3A, 0x28, 0x93, 0x44, 0xC3, 0xBE}};
const GUID kIID_IDirect3D11CaptureFrame = {
    0xFA50C623, 0x38DA, 0x4B32, {0xAC, 0xF3, 0xFA, 0x97, 0x34, 0xAD, 0x80, 0x0E}};
const GUID kIID_IDirect3D11CaptureFramePool = {
    0x24EB6D22, 0x1975, 0x422E, {0x82, 0xE7, 0x78, 0x0D, 0xBD, 0x8D, 0xDF, 0x24}};
const GUID kIID_IDirect3D11CaptureFramePoolStatics2 = {
    0x589B103F, 0x6BBC, 0x5DF5, {0xA9, 0x91, 0x02, 0xE2, 0x8B, 0x3B, 0x66, 0xD5}};
const GUID kIID_IDirect3DDxgiInterfaceAccess = {
    0xA9B3D012, 0x3DF2, 0x4EE3, {0xB8, 0xD1, 0x86, 0x95, 0xF4, 0x57, 0xD3, 0xC1}};
const GUID kIID_IClosable = {
    0x30D5A829, 0x7FA4, 0x4026, {0x83, 0xBB, 0xD7, 0x5B, 0xAE, 0x84, 0x4B, 0x26}};
// [cap-eff] ITypedEventHandler<Direct3D11CaptureFramePool*, IInspectable*>（Windows.Graphics.capture.h）
const GUID kIID_ITypedEventHandler_FramePool_IInspectable = {
    0x51A947F7, 0x79CF, 0x5A3E, {0xA3, 0xA5, 0x12, 0x89, 0xCF, 0xA6, 0xDF, 0xE8}};
const GUID kIID_Unknown = {
    0x00000000, 0x0000, 0x0000, {0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x46}};
const GUID kIID_Inspectable = {
    0xAF86E2E0, 0xB12D, 0x4C6A, {0x9C, 0x5A, 0xD7, 0xAA, 0x65, 0x10, 0x1E, 0x90}};
// add_FrameArrived 要求 handler 是 agile 的（否则 RO_E_MUST_BE_AGILE 0x8000001C）。
const GUID kIID_AgileObject = {
    0x94EA2B94, 0xE9CC, 0x49E0, {0xC0, 0xFF, 0xEE, 0x64, 0xCA, 0x8F, 0x5B, 0x90}};

constexpr INT32 kB8G8R8A8UIntNormalized = 87;

// [opt-p0] 有界 drain 上限：每次 GrabTexture 最多再取多少张「更新帧」（0 = 关闭 drain）。
// 固定 12：≥ 帧池缓冲数（kMaxTex=10，[pool-10-hotfix] 12→回滚 10）→ 一次能取空，同时循环有界（不是无上限的 while）。
// 环境变量：XMX_WGC_DRAIN=0 关闭（A/B 对照，按值解析）。
int DrainMaxExtra() {
  static const int v = EnvFlag("XMX_WGC_DRAIN", true) ? 12 : 0;
  return v;
}

// ---- 动态加载 combase / d3d11 ----
using PFN_RoInitialize = HRESULT(WINAPI*)(int);
using PFN_RoGetActivationFactory = HRESULT(WINAPI*)(HSTRING, REFIID, void**);
using PFN_WindowsCreateString = HRESULT(WINAPI*)(const wchar_t*, UINT32, HSTRING*);
using PFN_CreateDirect3D11DeviceFromDXGIDevice =
    HRESULT(WINAPI*)(IDXGIDevice*, IInspectable**);

PFN_RoInitialize g_ro_init = nullptr;
PFN_RoGetActivationFactory g_ro_factory = nullptr;
PFN_WindowsCreateString g_create_string = nullptr;
PFN_CreateDirect3D11DeviceFromDXGIDevice g_create_rt_device = nullptr;

bool LoadWinrt() {
  if (g_ro_factory) return true;
  HMODULE combase = LoadLibraryW(L"combase.dll");
  if (!combase) combase = GetModuleHandleW(L"combase.dll");
  if (!combase) {
    Logf("[wgc] 加载 combase.dll 失败");
    return false;
  }
  g_ro_init = reinterpret_cast<PFN_RoInitialize>(
      reinterpret_cast<void*>(GetProcAddress(combase, "RoInitialize")));
  g_ro_factory = reinterpret_cast<PFN_RoGetActivationFactory>(
      reinterpret_cast<void*>(GetProcAddress(combase, "RoGetActivationFactory")));
  g_create_string = reinterpret_cast<PFN_WindowsCreateString>(
      reinterpret_cast<void*>(GetProcAddress(combase, "WindowsCreateString")));
  if (!g_ro_init || !g_ro_factory || !g_create_string) {
    Logf("[wgc] combase 缺少 Ro 函数");
    return false;
  }
  HMODULE d3d11 = LoadLibraryW(L"d3d11.dll");
  if (d3d11) {
    g_create_rt_device = reinterpret_cast<PFN_CreateDirect3D11DeviceFromDXGIDevice>(
        reinterpret_cast<void*>(GetProcAddress(d3d11, "CreateDirect3D11DeviceFromDXGIDevice")));
  }
  if (!g_create_rt_device) {
    Logf("[wgc] 找不到 CreateDirect3D11DeviceFromDXGIDevice");
    return false;
  }
  return true;
}

void SafeRelease(void*& p) {
  if (p) {
    reinterpret_cast<IUnknown*>(p)->Release();
    p = nullptr;
  }
}

// 关闭帧对象（IClosable::Close）并释放引用（原 4 处手写逻辑）
void CloseCaptureFrame(IDirect3D11CaptureFrame* frame) {
  if (!frame) return;
  IClosable* closable = nullptr;
  if (SUCCEEDED(frame->QueryInterface(kIID_IClosable, reinterpret_cast<void**>(&closable))) &&
      closable) {
    closable->Close();
    closable->Release();
  }
  frame->Release();
}

// frame.get_Surface → IDirect3DDxgiInterfaceAccess → ID3D11Texture2D（成功时已 AddRef）
bool GetFrameTexture(IDirect3D11CaptureFrame* frame, ID3D11Texture2D** out_tex) {
  *out_tex = nullptr;
  IUnknown* surface = nullptr;
  if (FAILED(frame->get_Surface(&surface)) || !surface) return false;
  IDirect3DDxgiInterfaceAccess* access = nullptr;
  HRESULT hr = surface->QueryInterface(kIID_IDirect3DDxgiInterfaceAccess,
                                       reinterpret_cast<void**>(&access));
  surface->Release();
  if (FAILED(hr) || !access) return false;
  ID3D11Texture2D* tex = nullptr;
  hr = access->GetInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex));
  access->Release();
  if (FAILED(hr) || !tex) return false;
  *out_tex = tex;
  return true;
}

}  // namespace

// [cap-eff] FrameArrived 的最小 WinRT delegate：ITypedEventHandler<Direct3D11CaptureFramePool*, IInspectable*>。
// 只 SetEvent（自动复位）→ 真正的 TryGetNextFrame 仍在主线程做（不在回调线程里碰帧池）。
// 注意（实测踩坑）：
//  1) 不能写成 C++ 多态类去继承 IInspectable —— MinGW GCC 普通类的 vtable 前面有
//     offset-to-top + RTTI 两项（Itanium ABI），与 COM 的纯函数表错位。
//  2) **delegate 的 ABI vtable 只有 4 项**（QueryInterface, AddRef, Release, Invoke；
//     见 windows.graphics.capture.h 里 __FITypedEventHandler...Vtbl）—— 不是 IInspectable 的
//     6 项 + Invoke！按 IInspectable 布局写，runtime 调 Invoke 会落到第 4 槽（我们误写的
//     GetIids）→ 把 sender（frame pool）首字写 0 → 下一次 TryGetNextFrame 0xC0000005。
// 所以像项目里其它手写 ABI 接口一样：手写 vtable 结构 + 首成员 vptr。
struct FrameArrivedHandler;
struct FrameArrivedHandlerVtbl {
  HRESULT(STDMETHODCALLTYPE* QueryInterface)(FrameArrivedHandler* self, REFIID riid, void** out);
  ULONG(STDMETHODCALLTYPE* AddRef)(FrameArrivedHandler* self);
  ULONG(STDMETHODCALLTYPE* Release)(FrameArrivedHandler* self);
  HRESULT(STDMETHODCALLTYPE* Invoke)(FrameArrivedHandler* self, IUnknown* sender, IUnknown* args);
};

struct FrameArrivedHandler {
  const FrameArrivedHandlerVtbl* vtbl;
  LONG ref;
  HANDLE event;
  volatile LONG signals;
};

static HRESULT STDMETHODCALLTYPE Fah_QueryInterface(FrameArrivedHandler* self, REFIID riid,
                                                    void** out) {
  if (!out) return E_POINTER;
  if (IsEqualIID(riid, kIID_Unknown) || IsEqualIID(riid, kIID_AgileObject) ||
      IsEqualIID(riid, kIID_ITypedEventHandler_FramePool_IInspectable)) {
    *out = static_cast<void*>(self);  // IInspectable 的子对象偏移 0（vptr 在首成员）
    InterlockedIncrement(&self->ref);
    return S_OK;
  }
  *out = nullptr;
  return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE Fah_AddRef(FrameArrivedHandler* self) {
  return (ULONG)InterlockedIncrement(&self->ref);
}
static ULONG STDMETHODCALLTYPE Fah_Release(FrameArrivedHandler* self) {
  const LONG r = InterlockedDecrement(&self->ref);
  if (r == 0) delete self;
  return (ULONG)r;
}
static HRESULT STDMETHODCALLTYPE Fah_Invoke(FrameArrivedHandler* self, IUnknown*, IUnknown*) {
  InterlockedIncrement(&self->signals);
  SetEvent(self->event);
  return S_OK;
}
static const FrameArrivedHandlerVtbl kFahVtbl = {
    Fah_QueryInterface, Fah_AddRef, Fah_Release, Fah_Invoke};

WgcCapture::~WgcCapture() { Shutdown(); }

void WgcCapture::take_prof(Prof* out) {
  if (!out) return;
  *out = prof_;
  if (frame_handler_) {
    const uint64_t total =
        (uint64_t)(ULONG)InterlockedCompareExchange(
            &static_cast<FrameArrivedHandler*>(frame_handler_)->signals, 0, 0);
    out->signals = total - sig_seen_;
    sig_seen_ = total;
  }
  prof_ = Prof{};
}

uint64_t WgcCapture::frame_signals_total() const {
  if (!frame_handler_) return 0;
  return (uint64_t)(ULONG)InterlockedCompareExchange(
      &static_cast<FrameArrivedHandler*>(frame_handler_)->signals, 0, 0);
}

bool WgcCapture::InstallFrameEvent() {
  static const bool on = EnvFlag("XMX_WGC_EVENT", true);
  if (!on || !pool_) return false;
  if (frame_event_) return true;
  auto* h = new FrameArrivedHandler{&kFahVtbl, 1, nullptr, 0};
  h->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
  if (!h->event) {
    delete h;
    return false;
  }
  INT64 token = 0;
  auto* pool = static_cast<IDirect3D11CaptureFramePool*>(pool_);
  const HRESULT hr = pool->add_FrameArrived(reinterpret_cast<IUnknown*>(h), &token);
  if (FAILED(hr)) {
    Logf("[wgc-event] add_FrameArrived 0x%08X → 回退 Sleep(1) 轮询", (unsigned)hr);
    CloseHandle(h->event);
    delete h;
    return false;
  }
  frame_handler_ = h;
  frame_token_ = reinterpret_cast<void*>(token);
  frame_event_ = h->event;
  Logf("[wgc-event] FrameArrived 已订阅（只 SetEvent，主线程 TryGetNextFrame）");
  return true;
}

void WgcCapture::UninstallFrameEvent() {
  if (frame_handler_ && pool_) {
    if (frame_token_) {
      static_cast<IDirect3D11CaptureFramePool*>(pool_)->remove_FrameArrived(frame_token_);
      frame_token_ = nullptr;
    }
    Fah_Release(static_cast<FrameArrivedHandler*>(frame_handler_));
    frame_handler_ = nullptr;
  }
  if (frame_event_) {
    CloseHandle(frame_event_);
    frame_event_ = nullptr;
  }
}

// [cap-eff] 批量/延时 D3D12 fence Signal。
// 每抓一帧 q->Signal 实测 ~2.07 ms/对（占 grab 2.19 的 95%！）——是本次最大采集开销。
// D3D12 同一队列上的 Signal 覆盖「之前所有已提交工作」→ 一次 Signal 可以给所有还没赋值的持有帧
// 共用同一个 fence 值（都在 Signal 之前抓的，WGC 的写入必然排在 Signal 前面）。
// 因此每 N 次成功 Grab 才 Signal 一次（XMX_WGC_FENCE_BATCH，默认 1=旧行为）；
// 若 WaitTexture 遇到还没赋值的帧 → 立刻补一次 Signal（兜底，保证正确性）。
void WgcCapture::SignalFenceAll() {
  if (!queue_ || !fence_) return;
  auto* q = static_cast<ID3D12CommandQueue*>(queue_);
  auto* f = static_cast<ID3D12Fence*>(fence_);
  ++fence_val_;
  const double tsig0 = NowSeconds();
  q->Signal(f, fence_val_);
  prof_.signal_ms += NowSeconds() - tsig0;
  ++prof_.qsignals;
  for (int i = 0; i < tex_count_; ++i) {
    if (frame_[i] && frame_fence_[i] == 0) frame_fence_[i] = fence_val_;
  }
  fence_unsignaled_ = 0;
}

INT64 WgcCapture::UpdateSourceTime(void* frame_ptr) {
  auto* frame = static_cast<IDirect3D11CaptureFrame*>(frame_ptr);
  INT64 st = 0;
  if (SUCCEEDED(frame->get_SystemRelativeTime(&st)) && st > 0) {
    if (last_src_time_ > 0 && st > last_src_time_) {
      const double dt_ms = double(st - last_src_time_) / 10000.0;
      if (dt_ms > 0.5 && dt_ms < 500.0) {
        src_frame_ms_ = src_frame_ms_ > 0.0 ? src_frame_ms_ * 0.8 + dt_ms * 0.2 : dt_ms;
        src_fps_ = src_frame_ms_ > 0.0 ? 1000.0 / src_frame_ms_ : 0.0;
      }
    }
    last_src_time_ = st;
  }
  return st;
}

void WgcCapture::Shutdown() {
  UninstallFrameEvent();
  for (int i = 0; i < kMaxTex; ++i) {
    if (frame_[i]) {
      auto* fr = static_cast<IDirect3D11CaptureFrame*>(frame_[i]);
      fr->Release();
      frame_[i] = nullptr;
    }
    if (tex_[i]) {
      static_cast<ID3D11Texture2D*>(tex_[i])->Release();
      tex_[i] = nullptr;
    }
    if (tex_handle_[i]) {
      CloseHandle(tex_handle_[i]);
      tex_handle_[i] = nullptr;
    }
  }
  tex_count_ = 0;
  zc_ = false;
  SafeRelease(session_);
  SafeRelease(pool_);
  SafeRelease(item_);
  SafeRelease(rt_device_);
  SafeRelease(d11_);
  SafeRelease(queue_);
  SafeRelease(fence_);
  SafeRelease(d12_);
  if (fence_event_) {
    CloseHandle(fence_event_);
    fence_event_ = nullptr;
  }
  pool_ = nullptr;
  item_ = nullptr;
  session_ = nullptr;
  rt_device_ = nullptr;
  // [resize] 清掉本次会话的尺寸变化标记与源帧 EMA：否则 Shutdown→Init 重建后旧标记仍为 true，
  // 会让 main 再触发一次重建（resize 重建 2 次，NPU 模式每次 ~2–3s）。
  size_changed_ = false;
  last_src_time_ = 0;
  src_frame_ms_ = 0.0;
  src_fps_ = 0.0;
  for (auto& t : src_time_) t = 0;
  // [opt-p0] 有界 drain 计数随会话清零（main 重建时同步清自己的 delta 基准）
  drain_dropped_ = 0;
  drain_events_ = 0;
  drain_polls_ = 0;
  drain_max_dropped_ = 0;
  drain_capped_ = 0;
  // [cap-eff] 清空逐段计时（池已换新）
  sig_seen_ = 0;
  fence_unsignaled_ = 0;
  prof_ = Prof{};
}

bool WgcCapture::Init(ID3D11Device* device, HWND target, int buffers) {
  if (!device || !target) return false;
  last_create_hr_ = 0;  // [autotarget-fix] 本次尝试的 CreateForWindow HRESULT（0=未失败）
  if (!LoadWinrt()) return false;

  // WinRT 初始化：MTA 足够，配合 CreateFreeThreaded 帧池
  if (!apartment_) {
    if (g_ro_init(1 /*RO_INIT_MULTITHREADED*/) == S_OK) apartment_ = true;
  }

  target_ = target;

  HRESULT hr = E_FAIL;

  Logf("[wgc] step1 item");
  // 1) 拿 GraphicsCaptureItem（通过 IGraphicsCaptureItemInterop）
  HSTRING cls = nullptr;
  const wchar_t* item_name = L"Windows.Graphics.Capture.GraphicsCaptureItem";
  hr = g_create_string(item_name, static_cast<UINT32>(wcslen(item_name)), &cls);
  if (FAILED(hr) || !cls) {
    Logf("[wgc] WindowsCreateString(item) 0x%08X", static_cast<unsigned>(hr));
    return false;
  }
  Logf("[wgc] step1a classString=%p", (void*)cls);
  IGraphicsCaptureItemInterop* interop = nullptr;
  hr = g_ro_factory(cls, kIID_IGraphicsCaptureItemInterop, reinterpret_cast<void**>(&interop));
  Logf("[wgc] step1b factory hr=0x%08X interop=%p", (unsigned)hr, (void*)interop);
  if (FAILED(hr) || !interop) {
    Logf("[wgc] RoGetActivationFactory(interop) 0x%08X", static_cast<unsigned>(hr));
    return false;
  }
  hr = interop->CreateForWindow(target, kIID_IGraphicsCaptureItem, &item_);
  Logf("[wgc] step1c CreateForWindow hr=0x%08X item=%p", (unsigned)hr, item_);
  interop->Release();
  if (FAILED(hr) || !item_) {
    last_create_hr_ = static_cast<unsigned>(hr);  // [autotarget-fix]
    Logf("[wgc] CreateForWindow 0x%08X", static_cast<unsigned>(hr));
    return false;
  }

  auto* item = static_cast<IGraphicsCaptureItem*>(item_);
  SizeInt32 size{};
  hr = item->get_Size(&size);
  if (FAILED(hr) || size.Width <= 0 || size.Height <= 0) {
    Logf("[wgc] get_Size 失败 0x%08X (%dx%d)", static_cast<unsigned>(hr), size.Width,
         size.Height);
    Shutdown();
    return false;
  }
  width_ = static_cast<UINT>(size.Width);
  height_ = static_cast<UINT>(size.Height);

  Logf("[wgc] step2 dev size=%dx%d", (int)size.Width, (int)size.Height);
  // 2) D3D11 设备 -> WinRT IDirect3DDevice
  ComPtr<IDXGIDevice> dxgi_device;
  hr = device->QueryInterface(__uuidof(IDXGIDevice),
                              reinterpret_cast<void**>(dxgi_device.ReleaseAndGetAddressOf()));
  if (FAILED(hr)) {
    Logf("[wgc] QueryInterface(IDXGIDevice) 0x%08X", static_cast<unsigned>(hr));
    Shutdown();
    return false;
  }
  IInspectable* rt_device = nullptr;
  hr = g_create_rt_device(dxgi_device.Get(), &rt_device);
  if (FAILED(hr) || !rt_device) {
    Logf("[wgc] CreateDirect3D11DeviceFromDXGIDevice 0x%08X", static_cast<unsigned>(hr));
    Shutdown();
    return false;
  }
  rt_device_ = rt_device;

  Logf("[wgc] step3 pool");
  // 3) 帧池（自由线程，2 帧缓冲）
  HSTRING cls_pool = nullptr;
  const wchar_t* pool_name = L"Windows.Graphics.Capture.Direct3D11CaptureFramePool";
  hr = g_create_string(pool_name, static_cast<UINT32>(wcslen(pool_name)), &cls_pool);
  if (FAILED(hr) || !cls_pool) {
    Logf("[wgc] WindowsCreateString(pool) 0x%08X", static_cast<unsigned>(hr));
    Shutdown();
    return false;
  }
  IDirect3D11CaptureFramePoolStatics2* statics = nullptr;
  hr = g_ro_factory(cls_pool, kIID_IDirect3D11CaptureFramePoolStatics2,
                    reinterpret_cast<void**>(&statics));
  if (FAILED(hr) || !statics) {
    Logf("[wgc] RoGetActivationFactory(pool) 0x%08X", static_cast<unsigned>(hr));
    Shutdown();
    return false;
  }
  IDirect3D11CaptureFramePool* pool = nullptr;
  int used_buffers = 0;
  for (int n : {buffers, 6, 4, 2}) {
    hr = statics->CreateFreeThreaded(rt_device, kB8G8R8A8UIntNormalized, n, size, &pool);
    if (SUCCEEDED(hr) && pool) {
      used_buffers = n;
      break;
    }
    pool = nullptr;
  }
  statics->Release();
  if (FAILED(hr) || !pool) {
    Logf("[wgc] CreateFreeThreaded 0x%08X", static_cast<unsigned>(hr));
    Shutdown();
    return false;
  }
  Logf("[wgc] 帧池缓冲数 = %d", used_buffers);
  pool_ = pool;

  Logf("[wgc] step4 session");
  // 4) 会话
  IGraphicsCaptureSession* session = nullptr;
  hr = pool->CreateCaptureSession(item, &session);
  if (FAILED(hr) || !session) {
    Logf("[wgc] CreateCaptureSession 0x%08X", static_cast<unsigned>(hr));
    Shutdown();
    return false;
  }
  session_ = session;

  // 关掉 Win11 的黄色捕获边框（会话3）；失败不影响主流程
  IGraphicsCaptureSession3* s3 = nullptr;
  if (SUCCEEDED(session->QueryInterface(kIID_IGraphicsCaptureSession3,
                                        reinterpret_cast<void**>(&s3))) && s3) {
    s3->put_IsBorderRequired(FALSE);
    s3->Release();
  }
  // 光标由游戏自己画：让 WGC 不要再往每帧里合成系统光标，
  // 既省一次合成，也避免和游戏光标重叠出现双光标
  IGraphicsCaptureSession2* s2 = nullptr;
  if (SUCCEEDED(session->QueryInterface(kIID_IGraphicsCaptureSession2,
                                        reinterpret_cast<void**>(&s2))) && s2) {
    s2->put_IsCursorCaptureEnabled(FALSE);
    s2->Release();
  }

  Logf("[wgc] step5 start");
  hr = session->StartCapture();
  if (FAILED(hr)) {
    Logf("[wgc] StartCapture 0x%08X", static_cast<unsigned>(hr));
    Shutdown();
    return false;
  }
  Logf("[wgc] 已开始捕获 %ux%u hwnd=%p", width_, height_, (void*)target);
  InstallFrameEvent();
  return true;
}

bool WgcCapture::Grab(ID3D11Texture2D** out_tex, void** out_frame) {
  if (!pool_ || !out_tex || !out_frame) return false;
  *out_tex = nullptr;
  *out_frame = nullptr;

  auto* pool = static_cast<IDirect3D11CaptureFramePool*>(pool_);
  IDirect3D11CaptureFrame* frame = nullptr;
  HRESULT hr = pool->TryGetNextFrame(&frame);
  if (FAILED(hr) || !frame) return false;

  ID3D11Texture2D* tex = nullptr;
  if (!GetFrameTexture(frame, &tex)) {
    frame->Release();
    return false;
  }

  // 源帧时间戳（100ns）→ 源窗口出帧率，用来区分「游戏本身掉帧」还是「我们循环慢」
  UpdateSourceTime(frame);
  D3D11_TEXTURE2D_DESC desc{};
  tex->GetDesc(&desc);
  if (desc.Width != width_ || desc.Height != height_) {
    Logf("[wgc] 帧尺寸变化 %ux%u -> %ux%u", width_, height_, desc.Width, desc.Height);
    // 尺寸变化交给上层重建；这里先丢弃
    tex->Release();
    frame->Release();
    return false;
  }
  *out_tex = tex;     // 调用方负责 Release
  *out_frame = frame; // 调用方拷贝完成后传给 ReleaseFrame
  return true;
}

void WgcCapture::ReleaseFrame(void* frame) {
  if (!frame) return;
  CloseCaptureFrame(static_cast<IDirect3D11CaptureFrame*>(frame));
}


// ================== 零拷贝模式 ==================

bool WgcCapture::InitZeroCopy(IDXGIAdapter1* adapter, HWND target) {
  if (!target) return false;
  last_create_hr_ = 0;  // [autotarget-fix] 本次尝试的 CreateForWindow HRESULT（0=未失败）
  if (!LoadWinrt()) return false;
  if (!apartment_) {
    if (g_ro_init(1) == S_OK) apartment_ = true;
  }
  target_ = target;
  HRESULT hr = E_FAIL;

  ID3D12Device* d12 = nullptr;
  hr = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void**)&d12);
  if (FAILED(hr) || !d12) {
    Logf("[wgc-zc] D3D12CreateDevice 0x%08X", (unsigned)hr);
    return false;
  }
  d12_ = d12;

  D3D12_COMMAND_QUEUE_DESC qd{};
  qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
  ID3D12CommandQueue* queue = nullptr;
  hr = d12->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void**)&queue);
  if (FAILED(hr) || !queue) {
    Logf("[wgc-zc] CreateCommandQueue 0x%08X", (unsigned)hr);
    return false;
  }
  queue_ = queue;

  ID3D12Fence* fence = nullptr;
  hr = d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void**)&fence);
  if (FAILED(hr) || !fence) {
    Logf("[wgc-zc] CreateFence 0x%08X", (unsigned)hr);
    return false;
  }
  fence_ = fence;
  fence_event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);

  const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
  IUnknown* queues[] = {queue};
  ID3D11Device* d11 = nullptr;
  ID3D11DeviceContext* ctx = nullptr;
  D3D_FEATURE_LEVEL got{};
  hr = D3D11On12CreateDevice(d12, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 2, queues, 1, 0, &d11,
                             &ctx, &got);
  if (FAILED(hr) || !d11) {
    Logf("[wgc-zc] D3D11On12CreateDevice 0x%08X", (unsigned)hr);
    return false;
  }
  d11_ = d11;

  IDXGIDevice* dxgiDev = nullptr;
  hr = d11->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDev);
  IInspectable* rtDev = nullptr;
  if (SUCCEEDED(hr)) hr = g_create_rt_device(dxgiDev, &rtDev);
  if (FAILED(hr) || !rtDev) {
    Logf("[wgc-zc] CreateDirect3D11DeviceFromDXGIDevice 0x%08X", (unsigned)hr);
    return false;
  }

  HSTRING cls = nullptr;
  const wchar_t* nm = L"Windows.Graphics.Capture.GraphicsCaptureItem";
  g_create_string(nm, (UINT32)wcslen(nm), &cls);
  IGraphicsCaptureItemInterop* interop = nullptr;
  hr = g_ro_factory(cls, kIID_IGraphicsCaptureItemInterop, (void**)&interop);
  if (FAILED(hr) || !interop) {
    Logf("[wgc-zc] interop 0x%08X", (unsigned)hr);
    return false;
  }
  hr = interop->CreateForWindow(target, kIID_IGraphicsCaptureItem, &item_);
  interop->Release();
  if (FAILED(hr) || !item_) {
    last_create_hr_ = static_cast<unsigned>(hr);  // [autotarget-fix]
    Logf("[wgc-zc] CreateForWindow 0x%08X", (unsigned)hr);
    return false;
  }
  auto* item = static_cast<IGraphicsCaptureItem*>(item_);
  SizeInt32 size{};
  item->get_Size(&size);
  if (size.Width <= 0 || size.Height <= 0) {
    Logf("[wgc-zc] bad size %dx%d", (int)size.Width, (int)size.Height);
    return false;
  }
  width_ = (UINT)size.Width;
  height_ = (UINT)size.Height;

  HSTRING pcls = nullptr;
  const wchar_t* pnm = L"Windows.Graphics.Capture.Direct3D11CaptureFramePool";
  g_create_string(pnm, (UINT32)wcslen(pnm), &pcls);
  IDirect3D11CaptureFramePoolStatics2* statics = nullptr;
  hr = g_ro_factory(pcls, kIID_IDirect3D11CaptureFramePoolStatics2, (void**)&statics);
  if (FAILED(hr) || !statics) {
    Logf("[wgc-zc] pool factory 0x%08X", (unsigned)hr);
    return false;
  }
  IDirect3D11CaptureFramePool* pool = nullptr;
  // [pool-10-hotfix] 池 = kMaxTex = 10（必须 ≤ kSlots，见 wgc_capture.h：[rel-fix] 曾扩 12，
  // 但渲染器只导入 10 张 → idx 10/11 静默绑 stale 纹理 = 画面错帧）。rel 扩到 8 + 非阻塞回收后
  // held 实测 1–4，池满有 [grab] 帧池耗尽告警 + rel 自然 retire 兜底，10 张够用。
  hr = statics->CreateFreeThreaded(rtDev, kB8G8R8A8UIntNormalized, kMaxTex, size, &pool);
  statics->Release();
  if (FAILED(hr) || !pool) {
    Logf("[wgc-zc] CreateFreeThreaded 0x%08X", (unsigned)hr);
    return false;
  }
  pool_ = pool;
  Logf("[wgc-zc] 有界 drain: 单次最多丢 %d 帧（XMX_WGC_DRAIN=0 关闭）", DrainMaxExtra());
  fence_batch_ = EnvInt("XMX_WGC_FENCE_BATCH", 3);
  if (fence_batch_ < 1) fence_batch_ = 1;
  Logf("[wgc-zc] fence 批量 Signal: 每 %d 次成功 Grab 一次（XMX_WGC_FENCE_BATCH，默认 3；1=旧）", fence_batch_);

  IGraphicsCaptureSession* session = nullptr;
  hr = pool->CreateCaptureSession(item, &session);
  if (FAILED(hr) || !session) {
    Logf("[wgc-zc] CreateCaptureSession 0x%08X", (unsigned)hr);
    return false;
  }
  session_ = session;
  IGraphicsCaptureSession3* s3 = nullptr;
  if (SUCCEEDED(session->QueryInterface(kIID_IGraphicsCaptureSession3, (void**)&s3)) && s3) {
    s3->put_IsBorderRequired(FALSE);
    s3->Release();
  }
  IGraphicsCaptureSession2* s2 = nullptr;
  if (SUCCEEDED(session->QueryInterface(kIID_IGraphicsCaptureSession2, (void**)&s2)) && s2) {
    s2->put_IsCursorCaptureEnabled(FALSE);
    s2->Release();
  }
  hr = session->StartCapture();
  if (FAILED(hr)) {
    Logf("[wgc-zc] StartCapture 0x%08X", (unsigned)hr);
    return false;
  }

  // [pool-fix] 发现帧池里的纹理并各取共享句柄（池 kMaxTex=10 缓冲 → 必须全部 10 张，见 wgc_capture.h）。
  //   旧代码固定 4s 到点就接受 tex_count_>=2：游戏窗口刚启动、前几秒只交付 4 帧时（log session 129701），
  //   零拷贝带着 4 张的残缺池进流水线 → held=4/4 占满帧池 → 永远 Grab 不到帧 → 卡死。
  //   现在：4s 窗口内不足 kMaxTex → 打日志继续等（总上限默认 12s，XMX_WGC_DISCOVER_MS 可调）；
  //   到总上限仍不足 → 警告 + 返回 false（InitWgc 退回 WGC+拷贝模式），绝不带残缺帧池进零拷贝。
  //   测试钩子（仅测试用；正常不设环境变量时无作用）：
  //     XMX_WGC_TEST_LIMIT_TEX=N  发现上限 N 张（模拟永远凑不够；到点应回退 WGC+拷贝，不再死锁）
  //     XMX_WGC_TEST_STALL_MS=ms  前 ms 内只交付 4 张（模拟窗口刚启动只出 4 帧，之后补齐 6 张）
  const DWORD t0 = GetTickCount();
  const int discoverMs = std::clamp(EnvInt("XMX_WGC_DISCOVER_MS", 12000), 500, 60000);
  const int testLimitTex = EnvInt("XMX_WGC_TEST_LIMIT_TEX", 0);
  const int testStallMs = std::max(0, EnvInt("XMX_WGC_TEST_STALL_MS", 0));
  const DWORD firstPhaseMs = static_cast<DWORD>(std::min(4000, discoverMs));
  bool extendedLogged = false;
  bool stallLogged = false;
  void* held[16] = {};
  int held_n = 0;
  while (tex_count_ < kMaxTex && held_n < 16) {
    const DWORD elapsed = GetTickCount() - t0;
    if (elapsed >= static_cast<DWORD>(discoverMs)) break;
    if (!extendedLogged && elapsed >= firstPhaseMs) {
      extendedLogged = true;
      Logf("[wgc-zc] 池纹理发现: %d 张 < 需要 %d → 继续等（已等 %u ms，总上限 %d ms，XMX_WGC_DISCOVER_MS）",
           tex_count_, kMaxTex, static_cast<unsigned>(elapsed), discoverMs);
    }
    // 模拟「窗口刚启动：前 ms 内只交付 4 张」——这段不取帧，等窗口继续出帧后再把剩下的发现齐。
    if (testStallMs > 0 && elapsed < static_cast<DWORD>(testStallMs) && tex_count_ >= 4) {
      if (!stallLogged) {
        stallLogged = true;
        Logf("[wgc-zc] [test] STALL: 前 %d ms 只交付 4 张（当前 %d 张）→ 暂停取帧，之后继续发现",
             testStallMs, tex_count_);
      }
      Sleep(5);
      continue;
    }
    // 模拟「永远只有 N 张」：达到 N 张后不再取帧（取到也只能丢回 → 池会反复给同一张）。
    if (testLimitTex > 0 && tex_count_ >= testLimitTex) {
      Sleep(2);
      continue;
    }
    IDirect3D11CaptureFrame* frame = nullptr;
    hr = pool->TryGetNextFrame(&frame);
    if (FAILED(hr) || !frame) {
      Sleep(1);
      continue;
    }
    held[held_n++] = frame;  // 先不关帧：关掉会立刻复用同一张纹理，只能发现 1 张
    ID3D11Texture2D* tex = nullptr;
    GetFrameTexture(frame, &tex);
    if (tex) {
      bool known = false;
      for (int i = 0; i < tex_count_; ++i) {
        if (tex_[i] == tex) {
          known = true;
          break;
        }
      }
      if (known) {
        tex->Release();
      } else if (tex_count_ < kMaxTex) {
        IDXGIResource1* res1 = nullptr;
        HANDLE h = nullptr;
        bool added = false;
        if (SUCCEEDED(tex->QueryInterface(__uuidof(IDXGIResource1), (void**)&res1)) && res1) {
          if (SUCCEEDED(res1->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, nullptr, &h)) &&
              h) {
            tex_[tex_count_] = tex;
            tex_handle_[tex_count_] = h;
            ++tex_count_;
            added = true;
          }
          res1->Release();
        }
        if (!added) tex->Release();
      } else {
        tex->Release();
      }
    }
  }
  // 发现完再统一关掉这些帧，把缓冲还给帧池
  for (int i = 0; i < held_n; ++i) {
    CloseCaptureFrame(static_cast<IDirect3D11CaptureFrame*>(held[i]));
  }
  const DWORD discoverElapsed = GetTickCount() - t0;
  if (tex_count_ < kMaxTex) {
    Logf("[wgc-zc] 警告: 池纹理发现不足 %d/%d 张（等了 %u ms，总上限 %d ms）→ 放弃零拷贝，回退 WGC+拷贝（不带着残缺帧池进零拷贝）",
         tex_count_, kMaxTex, static_cast<unsigned>(discoverElapsed), discoverMs);
    return false;
  }
  Logf("[wgc-zc] 池纹理发现: %d/%d 张, %ux%u (持有帧 %d, 耗时 %u ms)", tex_count_, kMaxTex,
       width_, height_, held_n, static_cast<unsigned>(discoverElapsed));
  zc_ = true;
  // [cap-eff] 事件订阅放到纹理发现之后再装：发现循环里会先 TryGetNextFrame 占住帧；
  // 之前放在 pool 创建后 → 紧接着的发现循环里 TryGetNextFrame 崩（pool 对象被回收？见 CAPTURE_EFF.md）。
  InstallFrameEvent();
  return true;
}

bool WgcCapture::GrabTexture(int* out_idx) {
  if (!zc_ || !pool_ || !out_idx) return false;
  auto* pool = static_cast<IDirect3D11CaptureFramePool*>(pool_);
  IDirect3D11CaptureFrame* frame = nullptr;
  const double tt0 = NowSeconds();
  HRESULT hr = pool->TryGetNextFrame(&frame);
  prof_.try_ms += NowSeconds() - tt0;
  ++prof_.polls;
  ++prof_.calls;
  if (FAILED(hr) || !frame) return false;

  // [opt-p0] 有界 drain：WGC 帧池是 FIFO（TryGetNextFrame 拿队首＝最老的一帧）。
  // 我们零拷贝持有 4–5 张池纹理时池里可能积压 3–5 张 → 拿老帧会白背 50–120ms 排队延迟。
  // 拿到第一张后若池里还有更新帧，就 CloseCaptureFrame 把旧帧还池、只留最新一张。
// 单次 Grab 最多丢 DrainMaxExtra() 帧（固定 12 ≥ 池 10 缓冲 → 一次取空）；无积压时
  // 只多一次返回空的 TryGetNextFrame，不丢帧。XMX_WGC_DRAIN=0 可关闭做 A/B 对照。
  const int max_extra = DrainMaxExtra();
  int dropped = 0;
  // [lowfps-fix / task-51] 真源到达率：drain 里**被丢弃的中间帧也要 UpdateSourceTime**。
  //   旧代码（task-50 及之前）注释说「被丢掉的中间帧不调用 UpdateSourceTime（否则源间隔 EMA
  //   会混入被跳过的 dt）」—— 但那正是问题：只对保留帧更新 → src_frame_ms_ 测的是「保留帧间隔」
  //   ≈ 我们的消费速率 + drain 跨度；我们一慢，读数同步变低（事故里 13–20fps 的窗，
  //   (pairs+drain 丢帧)/2s 仍有 37–53 帧/s）→ cadence 误以为源很低 → 加帧 → 更慢。
  //   现在对每一张取到的帧（含被丢弃的）按时间顺序更新：连续时间戳差 = 真源到达间隔；
  //   WGC 池积压/溢出（我们掉队）时 dt 会被拉长 → 读数是保守下界。source_fps()/source_frame_ms()
  //   从此 = 真源到达 EMA；cadence 的 dt 也改用它（不再用渲染帧之间的 drain 跨度）。
  const double tdrain0 = NowSeconds();
  INT64 frame_st = UpdateSourceTime(frame);
  for (int i = 0; i < max_extra; ++i) {
    IDirect3D11CaptureFrame* newer = nullptr;
    HRESULT hr2 = pool->TryGetNextFrame(&newer);
    ++drain_polls_;
    if (FAILED(hr2) || !newer) break;
    CloseCaptureFrame(frame);
    frame = newer;
    ++dropped;
    frame_st = UpdateSourceTime(frame);
  }
  prof_.drain_ms += NowSeconds() - tdrain0;
  if (dropped > 0) {
    drain_dropped_ += static_cast<uint64_t>(dropped);
    ++drain_events_;
    if (static_cast<uint32_t>(dropped) > drain_max_dropped_)
      drain_max_dropped_ = static_cast<uint32_t>(dropped);
    if (max_extra > 0 && dropped >= max_extra) ++drain_capped_;
  }

  // 以下只对最终保留的（最新）帧做：取纹理 / size 检查 / 池下标查找。
  // 源帧时间戳 frame_st 已在上面的 drain 循环里对每张帧（含被丢的）调过 UpdateSourceTime。
  // [cap-eff] 实测：get_Surface 每次返回一个新的 wrapper 指针（surface→idx 缓存命中 ~10%、
  //   还带回収后地址复用的 ABA 风险）→ 不做缓存；逐段计时显示这些 COM 调用的总计 <0.05 ms/对。
  int idx = -1;
  const double ts0 = NowSeconds();
  ID3D11Texture2D* tex = nullptr;
  GetFrameTexture(frame, &tex);
  prof_.surf_ms += NowSeconds() - ts0;
  // [resize] 帧纹理尺寸变化（窗口 resize / 无边框切换）：标记 + 丢弃，交给 main 重建
  if (tex) {
    const double tdsc0 = NowSeconds();
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    prof_.desc_ms += NowSeconds() - tdsc0;
    if (d.Width != width_ || d.Height != height_) {
      Logf("[wgc-zc] 帧尺寸变化 %ux%u -> %ux%u（标记重建）", width_, height_, d.Width, d.Height);
      size_changed_ = true;
      tex->Release();
      CloseCaptureFrame(frame);
      return false;
    }
  }
  const double tlk0 = NowSeconds();
  for (int i = 0; i < tex_count_; ++i) {
    if (tex_[i] == tex) {
      idx = i;
      break;
    }
  }
  if (tex) tex->Release();
  prof_.lookup_ms += NowSeconds() - tlk0;
  if (idx < 0) {
    CloseCaptureFrame(frame);
    return false;
  }
  if (frame_[idx]) ReleaseTexture(idx);
  frame_[idx] = frame;
  frame_fence_[idx] = 0;  // [cap-eff] 等下面批量/兜底 Signal 赋新值
  src_time_[idx] = frame_st;
  ++fence_unsignaled_;
  if (fence_batch_ <= 1 || fence_unsignaled_ >= fence_batch_) SignalFenceAll();
  *out_idx = idx;
  return true;
}

bool WgcCapture::WaitTexture(int idx) {
  if (!zc_ || idx < 0 || idx >= tex_count_ || !frame_[idx]) return false;
  if (frame_fence_[idx] == 0) SignalFenceAll();  // [cap-eff] 兜底：还没赋 fence → 现在补 Signal
  auto* f = static_cast<ID3D12Fence*>(fence_);
  const UINT64 want = frame_fence_[idx];
  const double tw0 = NowSeconds();
  ++prof_.wait_calls;
  if (f->GetCompletedValue() < want) {
    ++prof_.wait_blocked;
    const double tb0 = NowSeconds();
    f->SetEventOnCompletion(want, fence_event_);
    WaitForSingleObject(fence_event_, 2000);
    prof_.wait_block_ms += NowSeconds() - tb0;
  }
  const bool ok = f->GetCompletedValue() >= want;
  prof_.wait_ms += NowSeconds() - tw0;
  return ok;
}

void WgcCapture::ReleaseTexture(int idx) {
  if (idx < 0 || idx >= kMaxTex) return;
  if (!frame_[idx]) return;
  CloseCaptureFrame(static_cast<IDirect3D11CaptureFrame*>(frame_[idx]));
  frame_[idx] = nullptr;
}
