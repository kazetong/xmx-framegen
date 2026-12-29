#pragma once
// 公共小工具：错误检查、COM 智能指针、日志
#include <windows.h>
#include <cstdio>
#include <cstdarg>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <share.h>

// ------------------------------------------------ 编译器差异
// 优先用 WRL 的 ComPtr（MSVC 和当前 MinGW 都提供 <wrl/client.h>）；
// 极少数没有 WRL 的工具链才走下面的轻量实现。
#if defined(__has_include)
#  if __has_include(<wrl/client.h>)
#    define XMX_HAVE_WRL 1
#  endif
#endif

#if defined(XMX_HAVE_WRL)
#include <wrl/client.h>
using Microsoft::WRL::ComPtr;
#else
#ifndef _countof
#define _countof(a) (sizeof(a) / sizeof((a)[0]))
#endif

template <typename T>
class ComPtr {
 public:
  ComPtr() = default;
  ComPtr(const ComPtr& o) : p_(o.p_) { if (p_) p_->AddRef(); }
  ComPtr(ComPtr&& o) noexcept : p_(o.p_) { o.p_ = nullptr; }
  ~ComPtr() { Reset(); }

  ComPtr& operator=(const ComPtr& o) {
    if (this != &o) {
      Reset();
      p_ = o.p_;
      if (p_) p_->AddRef();
    }
    return *this;
  }
  ComPtr& operator=(ComPtr&& o) noexcept {
    if (this != &o) {
      Reset();
      p_ = o.p_;
      o.p_ = nullptr;
    }
    return *this;
  }

  T* Get() const { return p_; }
  T** GetAddressOf() { return &p_; }
  T** ReleaseAndGetAddressOf() { Reset(); return &p_; }
  T* operator->() const { return p_; }
  explicit operator bool() const { return p_ != nullptr; }

  void Reset() {
    if (p_) {
      p_->Release();
      p_ = nullptr;
    }
  }

  template <typename U>
  HRESULT As(ComPtr<U>* out) const {
    out->Reset();
    if (!p_) return E_POINTER;
    return p_->QueryInterface(__uuidof(U), reinterpret_cast<void**>(out->GetAddressOf()));
  }

 private:
  T* p_ = nullptr;
};
#endif

// WDA_EXCLUDEFROMCAPTURE：Win10 2004+ 才有，老 SDK / MinGW 头文件里可能没有
#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

// ---- [batch-a-1] 槽数唯一真相 ----
// WGC 帧池（WgcCapture::kMaxTex）、DDA 共享纹理（Capture::kSlots）、Vulkan 流水线槽
// （kPipelineSlots / Renderer::kSlots）全部从此派生，禁止再写裸数字。
// 背景：v10.5 的 P0 = 三处各自写死且不一致（池 12 / 只导入 10）→ 越界 idx 被
// SetSlotTexture/SetSlotPrevTexture 静默跳过 → 绑 stale 纹理出画面错帧（TOGGLE_FIX.md 记录）。
constexpr uint32_t kCaptureSlots = 10;

#define HR_CHECK(expr)                                                                \
  do {                                                                                \
    HRESULT _hr = (expr);                                                             \
    if (FAILED(_hr)) {                                                                \
      Logf("[HR] %hs -> 0x%08X", #expr, static_cast<unsigned>(_hr));                  \
      return false;                                                                   \
    }                                                                                 \
  } while (0)

#define VK_CHECK(expr)                                                                \
  do {                                                                                \
    VkResult _r = (expr);                                                             \
    if (_r != VK_SUCCESS) {                                                           \
      Logf("[VK] %hs -> %d", #expr, static_cast<int>(_r));                            \
      return false;                                                                   \
    }                                                                                 \
  } while (0)

inline void Logf(const char* fmt, ...) {
  char buf[2048];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  OutputDebugStringA(buf);
  OutputDebugStringA("\n");
  fputs(buf, stderr);
  fputs("\n", stderr);
  fflush(stderr);

  // 直接写日志文件：GUI 子系统下 stderr 常常无效，靠它拿不到任何调试信息
  static FILE* logFile = nullptr;
  static bool logTried = false;
  if (!logTried) {
    logTried = true;
    wchar_t path[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, path, MAX_PATH) > 0) {
      wchar_t* slash = wcsrchr(path, L'\\');
      if (slash) wcscpy_s(slash + 1, MAX_PATH - (slash + 1 - path), L"xmx-framegen.log");
      // 共享读：程序运行期间别的进程也能读日志（_wfopen_s 会独占）
      logFile = _wfsopen(path, L"a", _SH_DENYNO);
    }
  }
  if (logFile) {
    fputs(buf, logFile);
    fputs("\n", logFile);
    fflush(logFile);
  }
}

inline double NowSeconds() {
  LARGE_INTEGER f, c;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&c);
  return static_cast<double>(c.QuadPart) / static_cast<double>(f.QuadPart);
}

// ---- 环境变量统一按「值」解析（不设=默认；0/off/false=关；其它=开；不再「存在即开」）----
inline bool EnvFlag(const char* name, bool def) {
  const char* e = std::getenv(name);
  if (!e || !*e) return def;
  if (std::strcmp(e, "0") == 0 || std::strcmp(e, "off") == 0 ||
      std::strcmp(e, "false") == 0)
    return false;
  if (std::strcmp(e, "on") == 0 || std::strcmp(e, "true") == 0) return true;
  return std::atoi(e) != 0;
}

inline int EnvInt(const char* name, int def) {
  const char* e = std::getenv(name);
  return (e && *e) ? std::atoi(e) : def;
}

inline double EnvDouble(const char* name, double def) {
  const char* e = std::getenv(name);
  return (e && *e) ? std::atof(e) : def;
}

// XMX_LOG_VERBOSE=1：恢复每 2s 全部明细（默认只打 5 行摘要）。进程内只读一次。
inline bool LogVerbose() {
  static const bool v = EnvFlag("XMX_LOG_VERBOSE", false);
  return v;
}
