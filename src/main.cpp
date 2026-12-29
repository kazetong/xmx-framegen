// xmx-framegen：用 Intel Arc 的 XMX（cooperative matrix）做 2x 帧生成。
//
// 流程：DXGI Desktop Duplication 采集 -> Vulkan 导入共享纹理 ->
//       半分辨率 LK 光流 -> XMX 精修 -> 合成 -> 呈现到置顶覆盖层窗口。
//
// 只工作在「窗口化/无边框」的游戏上。不注入 DLL，不动游戏进程。
#include "common.h"
#include "capture.h"
#include "stats_window.h"
#include "vk_renderer.h"
#include "lowfps_cadence.h"   // [lowfps-cadence] 低帧自适应分数节拍（纯逻辑；--cadence-selftest 共用）
#include "lowfps_governor.h"  // [lowfps-fix] 防螺旋策略：有界 cap + 真源分档 + 压力退避 + guard（--lowfps-selftest）
#include "lowfps_replay_data.h"  // [lowfps-fix] 62328 / 62525 窗口重放表（lowfps_replay_gen.py 自动生成）

#include <d3d11.h>
#include <dxgi1_2.h>
#include <dwmapi.h>
#include <cwctype>
#include <io.h>
#include <shellapi.h>
#include <cwchar>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

// [lat] 用：QPC 当前时间换算成 100ns 单位（与 WGC SystemRelativeTime 同时基）
double QpcNow100ns() {
  LARGE_INTEGER f, c;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&c);
  return double(c.QuadPart) * 1e7 / double(f.QuadPart);
}

// MinGW 的头文件不一定声明 SetProcessDpiAwarenessContext，
// 用 GetProcAddress 动态取，顺便兼容老系统。
#ifndef DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2
#define DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 ((HANDLE)(LONG_PTR)-4)
#endif

void EnableDpiAwareness() {
  using Fn = BOOL(WINAPI*)(HANDLE);
  HMODULE user32 = GetModuleHandleW(L"user32.dll");
  if (!user32) return;
  auto fn = reinterpret_cast<Fn>(
      reinterpret_cast<void*>(GetProcAddress(user32, "SetProcessDpiAwarenessContext")));
  if (fn) {
    if (fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) return;
  }
  // 退路：Win8.1+
  using Fn2 = BOOL(WINAPI*)();
  auto fn2 = reinterpret_cast<Fn2>(
      reinterpret_cast<void*>(GetProcAddress(user32, "SetProcessDPIAware")));
  if (fn2) fn2();
}

struct Options {
  int monitor = 0;
  float synth_t = 0.0f;       // --synth-t：首个合成帧的固定时间位置；0 = 自适应（按帧间隔算）
  bool enable_xmx = true;
  bool no_ifnet = false;     // --no-ifnet：关掉 IFRNet 学习型插帧，走块匹配
  bool enable_ifnet = false; // --ifnet：开启 IFRNet 学习型插帧（已是默认；保留用于覆盖 config）
  bool no_npu = false;       // --no-npu：IFRNet 用 GPU/XMX 跑（不走 Intel NPU）
  bool enable_npu = false;   // --npu：IFRNet 优先用 Intel NPU（已是默认；覆盖 config）
  bool list_only = false;
  int force_mult = 0;   // --mult N 强制倍率（0=自适应）
  bool auto_toggle = false;  // --selftoggle 每 2 秒自动开关一次（验证用）
  bool show_console = false; // --console 保留控制台窗口
  int capture = -1;           // --capture wgc|dda（-1=按配置）
  std::wstring window;        // --window 目标窗口标题片段
};

void ParseArgs(int argc, wchar_t** argv, Options* opt) {
  for (int i = 1; i < argc; ++i) {
    const std::wstring a = argv[i];
    auto next = [&](float* dst) {
      if (i + 1 < argc) *dst = static_cast<float>(_wtof(argv[++i]));
    };
    if (a == L"--monitor" && i + 1 < argc) {
      opt->monitor = _wtoi(argv[++i]);
    } else if (a == L"--synth-t") {
      next(&opt->synth_t);
    } else if (a == L"--no-xmx") {
      opt->enable_xmx = false;
    } else if (a == L"--no-ifnet") {
      opt->no_ifnet = true;
    } else if (a == L"--ifnet") {
      opt->enable_ifnet = true;
    } else if (a == L"--no-npu") {
      opt->no_npu = true;
    } else if (a == L"--npu") {
      opt->enable_npu = true;
    } else if (a == L"--list") {
      opt->list_only = true;
    } else if (a == L"--mult" && i + 1 < argc) {
      opt->force_mult = _wtoi(argv[++i]);
    } else if (a == L"--selftoggle") {
      opt->auto_toggle = true;
    } else if (a == L"--console") {
      opt->show_console = true;
    } else if (a == L"--capture" && i + 1 < argc) {
      const std::wstring v = argv[++i];
      opt->capture = (v == L"wgc") ? 1 : 0;
    } else if (a == L"--window" && i + 1 < argc) {
      opt->window = argv[++i];
    }
  }
  if (opt->synth_t <= 0.05f || opt->synth_t >= 0.95f) opt->synth_t = 0.0f;
}

// ---------------- 目标窗口选择（WGC） ----------------
static std::wstring ToLowerW(std::wstring s) {
  for (auto& c : s) c = static_cast<wchar_t>(towlower(c));
  return s;
}

static RECT VisibleWindowRect(HWND hwnd) {
  RECT r{};
  if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r)))) {
    GetWindowRect(hwnd, &r);
  }
  return r;
}

static bool IsOurWindow(HWND h) {
  DWORD pid = 0;
  GetWindowThreadProcessId(h, &pid);
  return pid == GetCurrentProcessId();
}

// 取进程名（小写，不带 .exe 也可以，这里保留全名）
static std::wstring ProcessName(HWND h) {
  DWORD pid = 0;
  GetWindowThreadProcessId(h, &pid);
  if (!pid) return L"";
  HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  std::wstring name;
  if (p) {
    wchar_t path[MAX_PATH]{};
    DWORD sz = MAX_PATH;
    if (QueryFullProcessImageNameW(p, 0, path, &sz)) {
      std::wstring full(path);
      const size_t pos = full.find_last_of(L'\\');
      name = pos == std::wstring::npos ? full : full.substr(pos + 1);
    }
    CloseHandle(p);
  }
  return ToLowerW(name);
}

static bool IsExcludedClass(HWND h) {
  wchar_t cls[128]{};
  GetClassNameW(h, cls, 128);
  // [autotarget-fix] 精确类名（片段匹配会误伤）：Ghost = 2026-12-19 18:02 事故元凶
  //（标题 "PEAK ("、proc 空、1920×1080、CreateForWindow 0x80070057）；IME / MSCTFIME UI /
  // CiceroUIWndFrame = 输入法 / Text Services 的 UI 窗口。注意不能对 "IME" 做子串匹配（会误伤含 IME 的类名）。
  static const wchar_t* kExcludedClassExact[] = {L"Ghost", L"IME", L"MSCTFIME UI",
                                                 L"CiceroUIWndFrame"};
  for (auto* e : kExcludedClassExact) {
    if (_wcsicmp(cls, e) == 0) return true;
  }
  // [auto] 类名按「片段」匹配：Chrome_WidgetWin_1（Electron/浏览器）、Windows.UI.Core.CoreWindow（UWP）、
  // Qt5QWindowIcon（Qt 应用）、XamlExplorerHostIslandWindow_WASDK、TaskManagerWindow… 都不是游戏。
  // 注意：绝区零/RE9 是 UnityWndClass / 带标题的窗口化游戏，不含这些片段 —— 不能按「有 caption」排除。
  static const wchar_t* kExcludedClassSub[] = {
      L"Chrome_WidgetWin", L"ApplicationFrameWindow", L"Windows.UI.Core", L"Shell_TrayWnd",
      L"Shell_SecondaryTrayWnd", L"Progman", L"WorkerW", L"IslandWindow", L"TaskManagerWindow",
      L"Qt", L"XmxFgStats", L"MultitaskingViewFrame", L"ForegroundStaging",
      L"TaskListThumbnailWnd", L"XamlExplorerHostIslandWindow", L"NarratorHelperWindow",
      L"ThumbnailDeviceHelperWnd", L"EdgeUiInputTopWndClass", L"DummyDWMListenerWindow",
      L"MSCTFIME", L"CiceroUIWndFrame", L"tooltips_class32"};
  for (auto* e : kExcludedClassSub) {
    if (wcsstr(cls, e) != nullptr) return true;
  }
  return false;
}

static bool IsExcludedProcessName(const std::wstring& proc) {
  // [auto] 系统外壳 / 浏览器 / 游戏平台 / 系统工具 / OSD 覆盖层进程（小写，按片段匹配），不是要插帧的游戏。
  static const wchar_t* kProcExcluded[] = {
      L"explorer.exe",             L"clicktodo.exe",            L"textinputhost.exe",
      L"applicationframehost.exe", L"systemsettings.exe",       L"searchhost.exe",
      L"searchindexer.exe",        L"startmenuexperiencehost.exe",
      L"shellexperiencehost.exe",  L"lockapp.exe",              L"dwm.exe",
      L"shelldllhost.exe",         L"widgets.exe",              L"widgetservice.exe",
      L"screenclippinghost.exe",   L"deepseek harness.exe",     L"msedge.exe",
      L"msedgewebview2.exe",       L"chrome.exe",               L"firefox.exe",
      L"steam.exe",                L"steamwebhelper.exe",       L"steamservice.exe",
      L"taskmgr.exe",              L"mcmosdinfo.exe",           L"rtkuwp.exe",
      L"intelgraphicsoftware",     L"dsatray.exe",              L"dsaservice.exe",
      L"msi center",               L"gamebar.exe",              L"gamebarpresencewriter.exe",
      L"narrator.exe"};
  for (auto* e : kProcExcluded) {
    if (proc.find(e) != std::wstring::npos) return true;
  }
  return false;
}

static bool IsExcludedWindow(HWND h) {
  return IsExcludedClass(h) || IsExcludedProcessName(ProcessName(h));
}

static std::wstring WindowTitle(HWND h) {
  wchar_t buf[512]{};
  GetWindowTextW(h, buf, 512);
  return buf;
}

static std::wstring WindowClass(HWND h) {
  wchar_t buf[128]{};
  GetClassNameW(h, buf, 128);
  return buf;
}

// ---- [focus-pause] 前景窗口判定（只读 GetForegroundWindow；绝不 SetForegroundWindow）----
// 严格「前台就是目标」：fg==target，或 fg 是 target 的子窗口，或 target 是 fg 的子窗口，
// 或二者同一根窗口（borderless / Unity 子窗口 / owner 链的常见形态）。
static bool IsTargetForegroundNow(HWND target) {
  HWND fg = GetForegroundWindow();
  if (!fg || !target) return false;
  if (fg == target) return true;
  if (IsChild(target, fg)) return true;
  if (IsChild(fg, target)) return true;
  return GetAncestor(fg, GA_ROOT) == GetAncestor(target, GA_ROOT);
}
// 日志用的进程名标签：小写、空格→下划线、非 ASCII→'?'（[fg] 一行用 %s，避免空格把字段拆碎）
static std::string ProcLabelForLog(HWND h) {
  if (!h) return std::string("none");
  std::wstring w = ProcessName(h);
  std::string s;
  for (wchar_t c : w) {
    if (c == L' ') c = L'_';
    if (c >= 32 && c < 127)
      s.push_back(static_cast<char>(c));
    else if (c >= 128)
      s.push_back('?');
  }
  if (s.empty()) s = "none";
  return s;
}

// 窗口是否盖住了整块显示器（全屏/最大化）——自动选目标时优先"窗口化/无边框"的窗口
static bool IsFullscreenWindow(HWND h, const RECT& r) {
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  HMONITOR mon = MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST);
  if (!GetMonitorInfoW(mon, &mi)) return false;
  const RECT& m = mi.rcMonitor;
  return r.left <= m.left + 2 && r.top <= m.top + 2 && r.right >= m.right - 2 &&
         r.bottom >= m.bottom - 2;
}

// ---- [autotarget-fix 2026-12-19] WGC 失败窗口黑名单 + 候选拒绝原因 ----
// 现场（tmp\stuck_1802.txt 172877–173112）：Ghost 窗（标题 "PEAK ("、proc 空、1920×1080）通过旧候选
// → 切过去 → CreateForWindow 0x80070057 → resize 对同一 hwnd 连试 20 次（含零拷贝发现 12s）
// → 盲回退 DDA（耗时 19.40s）；g_capture_wgc=false 还被 toggle 的 SaveConfig 持久化成 capture=dda。
// 修：① 候选拒绝原因统一由 GameWindowCandidateRejectReason 给出（日志与筛选同源）
//     ② InitWgc 失败 → 立刻把该 hwnd 拉黑 60s（窗口消失即清）→ 重新选目标（上次好目标优先）；
//        不再对同一 hwnd 连试，也不再自动回退 DDA。
struct AutoTargetBadEntry {
  HWND hwnd = nullptr;
  double until = 0.0;
};
static std::vector<AutoTargetBadEntry> g_autoBadTargets;
static double g_autoBadTtlSec = 60.0;        // XMX_AUTOTARGET_BAD_TTL_MS 可调（测试用）
static HWND g_autoLastGoodTarget = nullptr;  // 上一次 InitWgc 成功的窗口（失败后优先切回它）

static bool IsAutoTargetBlacklisted(HWND h) {
  if (!h) return false;
  const double now = NowSeconds();
  for (size_t i = 0; i < g_autoBadTargets.size();) {
    // 过期或窗口已消失 → 清掉（窗口消失后 hwnd 即使被复用也不受旧条目影响）
    if (!IsWindow(g_autoBadTargets[i].hwnd) || g_autoBadTargets[i].until <= now) {
      g_autoBadTargets[i] = g_autoBadTargets.back();
      g_autoBadTargets.pop_back();
      continue;
    }
    if (g_autoBadTargets[i].hwnd == h) return true;
    ++i;
  }
  return false;
}

static void MarkAutoTargetBad(HWND h) {
  if (!h) return;
  const double until = NowSeconds() + g_autoBadTtlSec;
  for (auto& e : g_autoBadTargets) {
    if (e.hwnd == h) {
      e.until = until;
      return;
    }
  }
  g_autoBadTargets.push_back({h, until});
}

// 拒绝日志去重：同一个 hwnd+reason 只打一次（0.5s 巡检不刷屏）。
static HWND g_autoRejectLogHwnd = nullptr;
static std::wstring g_autoRejectLogReason;
static void LogAutoCandidateReject(HWND h, const wchar_t* reason) {
  if (!h || !reason) return;
  if (h == g_autoRejectLogHwnd && g_autoRejectLogReason == reason) return;
  g_autoRejectLogHwnd = h;
  g_autoRejectLogReason = reason;
  Logf("[auto] 拒绝 \"%ls\" (class=%ls proc=%ls hwnd=%p reason=%ls)", WindowTitle(h).c_str(),
       WindowClass(h).c_str(), ProcessName(h).c_str(), (void*)h, reason);
}

// [auto] 自动跟随前景游戏窗口的「游戏候选」判定（nullptr = 通过）：
//   可见、非最小化、非我方、不在排除列表（类名/进程名，见 IsExcludedWindow）；DWM 未 cloak；
//   有进程名（GetWindowThreadProcessId → OpenProcess / QueryFullProcessImageName 成功）、
//   有标题（Unity/Unreal 类允许空标题——绝区零等窗口标题是空串）、非 tool/layered/owned、
//   WS_VISIBLE；盖满所在显示器 或 可见面积 ≥ 显示器面积的 60%。
static const wchar_t* GameWindowCandidateRejectReason(HWND h) {
  if (!h) return L"null";
  if (!IsWindow(h)) return L"not-window";
  if (!IsWindowVisible(h)) return L"not-visible";
  if (IsIconic(h)) return L"iconic";
  if (IsOurWindow(h)) return L"ours";
  if (IsAutoTargetBlacklisted(h)) return L"blacklisted-wgc";
  const LONG_PTR style = GetWindowLongPtrW(h, GWL_STYLE);
  if (!(style & WS_VISIBLE)) return L"style-not-visible";
  const LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
  if (ex & WS_EX_TOOLWINDOW) return L"exstyle-toolwindow";
  if (ex & WS_EX_LAYERED) return L"exstyle-layered";
  if (GetWindow(h, GW_OWNER) != nullptr) return L"owned";
  if (IsExcludedClass(h)) return L"class-excluded";
  const std::wstring proc = ProcessName(h);
  // 无进程：GetWindowThreadProcessId 给 pid=0，或 OpenProcess/QueryFullProcessImageName 取不到 exe。
  // 18:02 的 Ghost 窗就是 proc 空 → 旧代码只按类名/进程黑名单过滤 → 它通过了。
  if (proc.empty()) return L"proc-empty";
  if (IsExcludedProcessName(proc)) return L"proc-excluded";
  // 被 DWM cloak（隐藏）的 UWP 后台窗口：IsWindowVisible 仍为 true，但用户看不见 → 不是候选。
  DWORD cloaked = 0;
  if (SUCCEEDED(DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) &&
      cloaked != 0)
    return L"cloaked";
  if (GetWindowTextLengthW(h) <= 0) {
    // 标题为空：只放行 Unity/Unreal 类（绝区零等 Unity 游戏标题就是空串，旧注释明确不能一刀切）。
    const std::wstring cl = ToLowerW(WindowClass(h));
    if (cl.find(L"unity") == std::wstring::npos && cl.find(L"unreal") == std::wstring::npos)
      return L"no-title";
  }
  const RECT r = VisibleWindowRect(h);
  const long long w = static_cast<long long>(r.right - r.left);
  const long long hh = static_cast<long long>(r.bottom - r.top);
  if (w < 640 || hh < 360) return L"too-small";
  if (IsFullscreenWindow(h, r)) return nullptr;
  MONITORINFO mi{};
  mi.cbSize = sizeof(mi);
  if (!GetMonitorInfoW(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi))
    return L"no-monitor";
  const long long mw = static_cast<long long>(mi.rcMonitor.right - mi.rcMonitor.left);
  const long long mh = static_cast<long long>(mi.rcMonitor.bottom - mi.rcMonitor.top);
  if (mw <= 0 || mh <= 0) return L"no-monitor";
  // ≥ 屏 60%（整数运算；绝区零窗口化 1922×1119 在 1920×1080 屏上 ≈ 104%）
  if (w * hh * 10 >= mw * mh * 6) return nullptr;
  return L"area<60%";
}

static bool IsGameWindowCandidate(HWND h) {
  return GameWindowCandidateRejectReason(h) == nullptr;
}

// [auto] 在所有顶层窗口里挑面积最大的「游戏候选」。
// 不要求标题非空：绝区零等 Unity 游戏的窗口标题是空串，旧 PickLargestVisibleWindow 会漏掉。
static HWND PickGameWindowCandidate(HWND skip = nullptr) {
  struct Ctx {
    HWND skip;
    HWND best;
    long long area;
    HWND rejected;
    long long rejectedArea;
    const wchar_t* rejectedReason;
  } st{skip, nullptr, 0, nullptr, 0, nullptr};
  EnumWindows(
      [](HWND hwnd, LPARAM lp) -> BOOL {
        auto* c = reinterpret_cast<Ctx*>(lp);
        if (hwnd == c->skip) return TRUE;
        const wchar_t* reason = GameWindowCandidateRejectReason(hwnd);
        if (reason) {
          // 只记录「大窗」的拒绝（≥640×360，且可见/非最小化），小窗口不刷日志。
          if (IsWindowVisible(hwnd) && !IsIconic(hwnd)) {
            const RECT r = VisibleWindowRect(hwnd);
            const long long a = (long long)(r.right - r.left) * (r.bottom - r.top);
            if (a >= 640LL * 360 && a > c->rejectedArea) {
              c->rejected = hwnd;
              c->rejectedArea = a;
              c->rejectedReason = reason;
            }
          }
          return TRUE;
        }
        const RECT r = VisibleWindowRect(hwnd);
        const long long a = (long long)(r.right - r.left) * (r.bottom - r.top);
        if (a > c->area) {
          c->area = a;
          c->best = hwnd;
        }
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&st));
  if (st.rejected) LogAutoCandidateReject(st.rejected, st.rejectedReason);
  return st.best;
}

static HWND FindTargetWindow(const std::wstring& query) {
  if (query.empty()) return nullptr;
  if (HWND exact = FindWindowW(nullptr, query.c_str())) return exact;
  struct Search {
    std::wstring q;
    HWND found = nullptr;
  } state{ToLowerW(query)};
  EnumWindows(
      [](HWND hwnd, LPARAM lp) -> BOOL {
        auto* st = reinterpret_cast<Search*>(lp);
        if (!IsWindowVisible(hwnd) || IsIconic(hwnd) || IsOurWindow(hwnd) ||
            IsExcludedWindow(hwnd))
          return TRUE;
        const int len = GetWindowTextLengthW(hwnd);
        std::wstring title;
        if (len > 0) {
          title.assign(static_cast<size_t>(len) + 1, L'\0');
          GetWindowTextW(hwnd, title.data(), len + 1);
          title.resize(static_cast<size_t>(len));
        }
        // 标题匹配为主；同时也匹配窗口类名 / 进程名 —— Unity 系游戏（如「绝区零」）窗口标题常为空，
        // 这时 window=zenlesszonezero.exe（或 window=UnityWndClass）也能选到。
        bool hit = !title.empty() && ToLowerW(title).find(st->q) != std::wstring::npos;
        if (!hit) {
          const std::wstring cls = ToLowerW(WindowClass(hwnd));
          const std::wstring proc = ToLowerW(ProcessName(hwnd));
          hit = cls.find(st->q) != std::wstring::npos || proc.find(st->q) != std::wstring::npos;
        }
        if (hit) {
          st->found = hwnd;
          return FALSE;
        }
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&state));
  return state.found;
}

// 把可见窗口打进日志（含被排除/最小化的），方便确认目标窗口选择
static void LogWindowCandidates() {
  struct Info {
    HWND hwnd;
    RECT r;
    std::wstring title;
    std::wstring cls;
    std::wstring proc;
    long long area;
    bool fullscreen;
    bool iconic;
    bool excluded;
  };
  std::vector<Info> list;
  EnumWindows(
      [](HWND hwnd, LPARAM lp) -> BOOL {
        auto* v = reinterpret_cast<std::vector<Info>*>(lp);
        if (!IsWindowVisible(hwnd) || IsOurWindow(hwnd)) return TRUE;
        const RECT r = VisibleWindowRect(hwnd);
        const long long a = (long long)(r.right - r.left) * (r.bottom - r.top);
        if (a < 320 * 180) return TRUE;
        v->push_back({hwnd, r, WindowTitle(hwnd), WindowClass(hwnd), ProcessName(hwnd), a,
                      IsFullscreenWindow(hwnd, r), IsIconic(hwnd) != FALSE,
                      IsExcludedWindow(hwnd)});
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&list));
  std::sort(list.begin(), list.end(), [](const Info& a, const Info& b) {
    return a.area > b.area;
  });
  for (size_t i = 0; i < list.size() && i < 12; ++i) {
    const auto& c = list[i];
    Logf("[main] 窗口 #%u: \"%ls\" cls=%ls proc=%ls hwnd=%p %ld,%ld %ldx%ld%s%s%s", (unsigned)i,
         c.title.c_str(), c.cls.c_str(), c.proc.c_str(), (void*)c.hwnd, c.r.left, c.r.top,
         c.r.right - c.r.left, c.r.bottom - c.r.top, c.fullscreen ? " [全屏]" : "",
         c.iconic ? " [最小化]" : "", c.excluded ? " [排除]" : "");
  }
}

// 自动选目标：优先非全屏（窗口化/无边框）的最大窗口；没有的话取全屏窗口中最大的
static HWND PickLargestVisibleWindow() {
  struct Entry {
    HWND hwnd = nullptr;
    long long area = 0;
  };
  struct Search {
    Entry windowed;
    Entry full;
  } st;
  EnumWindows(
      [](HWND hwnd, LPARAM lp) -> BOOL {
        auto* s = reinterpret_cast<Search*>(lp);
        if (!IsWindowVisible(hwnd) || IsIconic(hwnd) || IsOurWindow(hwnd) ||
            IsExcludedWindow(hwnd))
          return TRUE;
        if (GetWindowTextLengthW(hwnd) <= 0) return TRUE;
        const RECT r = VisibleWindowRect(hwnd);
        const long long a = (long long)(r.right - r.left) * (r.bottom - r.top);
        if (a < 640 * 360) return TRUE;
        Entry& e = IsFullscreenWindow(hwnd, r) ? s->full : s->windowed;
        if (a > e.area) {
          e.area = a;
          e.hwnd = hwnd;
        }
        return TRUE;
      },
      reinterpret_cast<LPARAM>(&st));
  return st.windowed.hwnd ? st.windowed.hwnd : st.full.hwnd;
}

// 状态（托盘、热键、配置文件都改这几个）
static bool g_fg_on = true;
static bool g_stats_on = true;
static int g_force_mult = 0;
static bool g_xmx = true;
// IFRNet 学习型插帧默认开启（Arc 140V 实测约 9ms/帧对，60→120fps 实时）。
// 可用 config.ini 的 ifnet=0 或 --no-ifnet 切回 XMX 块匹配路径。
static bool g_ifnet = true;
// IFRNet 优先用 Intel NPU（OpenVINO）跑；npu=0 / --no-npu → 原来的 GPU/XMX ifnet。
// NPU 初始化失败（DLL/模型缺失、NPU 不可用）自动回退 GPU ifnet（ifnet=0 时回退块匹配）。
static bool g_npu = true;
static bool g_layered = true;
static bool g_wda = true;
static bool g_hide_overlay = false;
// [lowfps-fix / task-51] 低帧 guard 回归 + 默认开（真源 EMA）：
//   task-50 把它默认关 + 阈值 8/12 —— 低帧靠 cadence 补帧的前提是「读到的源是真的」；
//   实际源读数被 drain 跨度污染（事故里真源仍有 37–53 帧/s 却读成 13–20fps），
//   于是「源越低→帧越多→present 阻塞→更慢」的正反馈无人踩刹车。
//   现在：真源 EMA < 12fps 持续 2s → 1x 直通（不插帧/NPU）；≥ 18fps 持续 2s → 恢复；
//   XMX_FPS_GUARD=0 关 / =1 开（默认开）；XMX_FPS_GUARD_FORCE=1/0 强制。
//   低源分档封顶（<22 → 2x、22–30 → 3x、≥30 → cap）见 lowfps_governor.h CapForSource。
static constexpr double kGuardLo = 12.0;
static constexpr double kGuardHi = 18.0;
static constexpr double kGuardHoldSec = 2.0;
// [present-opt] 覆盖层窗口样式：v9 默认 alpha=255 不透明（DWM 不再每帧全屏 blend，
// OPT_PRESENT.md：DWM GPU 7.1–7.7% → 1.7–1.9%）；WGC 采集不受影响，点击穿透/命中自检不变。
//   XMX_OVERLAY_ALPHA=254   回滚旧 v8 行为（仅此一个回滚开关；按值解析）
// NOREDIR / DWM 窗口属性（实测无差）已删除。
static bool g_skip_copy = false;
static bool g_skip_mutex = false;
static bool g_plain_copy = false;  // DDA 调试：copy 目标写 plain_tex_ 而不是共享纹理
static bool g_capture_wgc = false;    // true = Windows Graphics Capture 窗口级采集
// [autotarget-fix] 用户配置的 capture 偏好（wgc/dda）：SaveConfig 只写这个，**不写**运行期回退后的
// g_capture_wgc。否则 WGC 失败→DDA 后按一下 F（SaveConfig）就把 capture=dda 持久化 → 重启永远 DDA、
// auto-target 失效（18:03:57 的现场就是如此）。回退只是本次运行的临时状态。
static bool g_capture_pref_wgc = false;
static int g_present = 0;             // 0=FIFO 1=IMMEDIATE 2=MAILBOX
static bool g_diag = false;           // diag=1：只采集不渲染/不呈现（隔离诊断）
static bool g_bench = false;          // bench=1：只跑 IFRNet 离线基准后退出
static int g_lag = 2;                 // 流水线滞后帧数（越小延迟越低，但要盖得住拷贝延迟）
static std::wstring g_window_title;   // 目标窗口标题片段（空=自动选最大的前台可见窗口）
// [auto] 自动跟随前景游戏窗口：默认开；XMX_AUTO_TARGET=0 或 config auto=0 关。
// window=（以及 --window）只作「初始提示」：开局匹配到就先用它；之后前景换成别的游戏 → 自动切过去。
static bool g_auto_target = true;

// 由热键/托盘置位、主循环消费
static volatile bool g_toggle_fg = false;
static volatile bool g_toggle_stats = false;

static constexpr UINT WM_TRAYICON = WM_APP + 1;
static constexpr int kMenuFg = 1001;
static constexpr int kMenuStats = 1002;
static constexpr int kMenuMultBase = 1010;
static constexpr int kMenuQuit = 1020;
static NOTIFYICONDATAW g_nid{};

static std::wstring ConfigPath() {
  wchar_t buf[MAX_PATH]{};
  GetModuleFileNameW(nullptr, buf, MAX_PATH);
  std::wstring pth(buf);
  const size_t pos = pth.find_last_of(L'\\');
  return (pos == std::wstring::npos ? std::wstring(L".") : pth.substr(0, pos)) + L"\\config.ini";
}

static void LoadConfig() {
  FILE* f = nullptr;
  if (_wfopen_s(&f, ConfigPath().c_str(), L"r") != 0 || !f) return;
  wchar_t line[256];
  while (fgetws(line, 256, f)) {
    if (line[0] == L'#' || line[0] == L'\n' || line[0] == L'\r') continue;
    wchar_t* eq = wcschr(line, L'=');
    if (!eq) continue;
    *eq = 0;
    wchar_t* val = eq + 1;
    for (size_t n = wcslen(val); n > 0 && (val[n - 1] == L'\n' || val[n - 1] == L'\r'); --n) {
      val[n - 1] = 0;
    }
    const int v = _wtoi(val);
    if (wcscmp(line, L"fg") == 0) g_fg_on = v != 0;
    else if (wcscmp(line, L"stats") == 0) g_stats_on = v != 0;
    else if (wcscmp(line, L"mult") == 0) g_force_mult = v;
    else if (wcscmp(line, L"xmx") == 0) g_xmx = v != 0;
    else if (wcscmp(line, L"ifnet") == 0) g_ifnet = v != 0;
    else if (wcscmp(line, L"npu") == 0) g_npu = v != 0;
    else if (wcscmp(line, L"layered") == 0) g_layered = v != 0;
    else if (wcscmp(line, L"wda") == 0) g_wda = v != 0;
    else if (wcscmp(line, L"hide") == 0) g_hide_overlay = v != 0;
    else if (wcscmp(line, L"copy") == 0) g_skip_copy = v == 0;
    else if (wcscmp(line, L"mutex") == 0) g_skip_mutex = v == 0;
    else if (wcscmp(line, L"plaincopy") == 0) g_plain_copy = v != 0;
    else if (wcscmp(line, L"capture") == 0) {
      g_capture_wgc = wcscmp(val, L"wgc") == 0;
      g_capture_pref_wgc = g_capture_wgc;  // [autotarget-fix] 用户偏好（SaveConfig 只写这个）
    }
    else if (wcscmp(line, L"diag") == 0) g_diag = v != 0;
    else if (wcscmp(line, L"bench") == 0) g_bench = v != 0;
    else if (wcscmp(line, L"lag") == 0) { if (v >= 1 && v <= 8) g_lag = v; }
    else if (wcscmp(line, L"auto") == 0) g_auto_target = v != 0;
    else if (wcscmp(line, L"present") == 0) {
      g_present = wcscmp(val, L"immediate") == 0 ? 1 : (wcscmp(val, L"mailbox") == 0 ? 2 : 0);
    }
    else if (wcscmp(line, L"window") == 0) {
      std::wstring t = val;
      while (!t.empty() && (t.back() == L'\n' || t.back() == L'\r')) t.pop_back();
      g_window_title = t;
    }
  }
  fclose(f);
  Logf("[main] 已读配置 fg=%d stats=%d mult=%d xmx=%d ifnet=%d npu=%d", (int)g_fg_on, (int)g_stats_on,
       g_force_mult, (int)g_xmx, (int)g_ifnet, (int)g_npu);
}

static void SaveConfig() {
  FILE* f = nullptr;
  if (_wfopen_s(&f, ConfigPath().c_str(), L"w") != 0 || !f) return;
  fwprintf(f, L"# xmx-framegen 配置\n");
  fwprintf(f, L"fg=%d\n", g_fg_on ? 1 : 0);
  fwprintf(f, L"stats=%d\n", g_stats_on ? 1 : 0);
  fwprintf(f, L"mult=%d\n", g_force_mult);
  fwprintf(f, L"xmx=%d\n", g_xmx ? 1 : 0);
  fwprintf(f, L"ifnet=%d\n", g_ifnet ? 1 : 0);
  fwprintf(f, L"npu=%d\n", g_npu ? 1 : 0);
  fwprintf(f, L"layered=%d\n", g_layered ? 1 : 0);
  fwprintf(f, L"wda=%d\n", g_wda ? 1 : 0);
  fwprintf(f, L"hide=%d\n", g_hide_overlay ? 1 : 0);
  fwprintf(f, L"copy=%d\n", g_skip_copy ? 0 : 1);
  fwprintf(f, L"mutex=%d\n", g_skip_mutex ? 0 : 1);
  fwprintf(f, L"plaincopy=%d\n", g_plain_copy ? 1 : 0);
  // [autotarget-fix] 只写用户配置的偏好，不写运行期回退（DDA fallback）后的 g_capture_wgc。
  fwprintf(f, L"capture=%ls\n", g_capture_pref_wgc ? L"wgc" : L"dda");
  fwprintf(f, L"diag=%d\n", g_diag ? 1 : 0);
  fwprintf(f, L"bench=%d\n", g_bench ? 1 : 0);
  fwprintf(f, L"present=%ls\n", g_present == 1 ? L"immediate" : (g_present == 2 ? L"mailbox" : L"fifo"));
  fwprintf(f, L"lag=%d\n", g_lag);
  fwprintf(f, L"auto=%d\n", g_auto_target ? 1 : 0);
  if (!g_window_title.empty()) fwprintf(f, L"window=%ls\n", g_window_title.c_str());
  fclose(f);
}

static void AddTray(HWND hwnd) {
  g_nid.cbSize = sizeof(g_nid);
  g_nid.hWnd = hwnd;
  g_nid.uID = 1;
  g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
  g_nid.uCallbackMessage = WM_TRAYICON;
  g_nid.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
  if (!g_nid.hIcon) g_nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
  wcscpy_s(g_nid.szTip, L"xmx-framegen");
  Shell_NotifyIconW(NIM_ADD, &g_nid);
}

static void ShowTrayMenu(HWND hwnd) {
  HMENU menu = CreatePopupMenu();
  AppendMenuW(menu, MF_STRING | (g_fg_on ? MF_CHECKED : MF_UNCHECKED), kMenuFg,
              L"插帧\tCtrl+Alt+F");
  AppendMenuW(menu, MF_STRING | (g_stats_on ? MF_CHECKED : MF_UNCHECKED), kMenuStats,
              L"监控面板\tCtrl+Alt+S");
  HMENU sub = CreatePopupMenu();
  const wchar_t* names[] = {L"自适应", L"1x（不插帧）", L"2x", L"3x", L"4x"};
  for (int i = 0; i < 5; ++i) {
    AppendMenuW(sub, MF_STRING | (g_force_mult == i ? MF_CHECKED : 0), kMenuMultBase + i, names[i]);
  }
  AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(sub), L"倍率");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, kMenuQuit, L"退出");

  POINT pt{};
  GetCursorPos(&pt);
  // 托盘菜单在任务栏上弹出：把窗口钉到最顶 + 限制在工作区并向左上展开，
  // 否则菜单会伸到任务栏后面（被任务栏盖住）。
  SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  SetForegroundWindow(hwnd);
  const int cmd = TrackPopupMenu(menu,
                                 TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_WORKAREA |
                                     TPM_BOTTOMALIGN | TPM_RIGHTALIGN,
                                 pt.x, pt.y, 0, hwnd, nullptr);
  PostMessageW(hwnd, WM_NULL, 0, 0);
  DestroyMenu(menu);

  if (cmd == kMenuFg) {
    g_toggle_fg = true;
  } else if (cmd == kMenuStats) {
    g_toggle_stats = true;
  } else if (cmd >= kMenuMultBase && cmd <= kMenuMultBase + 4) {
    g_force_mult = cmd - kMenuMultBase;
    SaveConfig();
  } else if (cmd == kMenuQuit) {
    PostQuitMessage(0);
  }
}


LRESULT CALLBACK OverlayProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
  // 关键：WS_EX_TRANSPARENT 只影响绘制顺序，不改变命中测试。
  // 必须显式返回 HTTRANSPARENT，鼠标 / 触摸 / 笔才会一起穿透到下层窗口。
  if (msg == WM_TRAYICON) {
    const UINT ev = LOWORD(lp);
    if (ev == WM_RBUTTONUP) {
      ShowTrayMenu(hwnd);
    } else if (ev == WM_LBUTTONDBLCLK) {
      g_toggle_fg = true;
    }
    return 0;
  }
  // WS_EX_NOACTIVATE 只挡鼠标激活；触摸/笔走 WM_POINTERACTIVATE，必须显式拒绝
  // 诊断：如果触摸真的落到了我们窗口上，记一条日志（便于判断是不是被覆盖层吃了）
  if (msg == WM_POINTERDOWN) {
    static int touchHits = 0;
    if (touchHits++ < 5) Logf("[overlay] 收到触摸 WM_POINTERDOWN，说明触摸落到了覆盖层上");
  }
  if (msg == WM_POINTERACTIVATE) return PA_NOACTIVATE;
  if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
  if (msg == WM_NCHITTEST) return HTTRANSPARENT;
  if (msg == WM_HOTKEY) {
    if (wp == 1) {
      PostQuitMessage(0);
    } else if (wp == 2) {
      g_toggle_fg = true;
    } else if (wp == 3) {
      g_toggle_stats = true;
    } else if (wp >= 10 && wp <= 13) {
      g_force_mult = wp - 9;
    } else if (wp == 14) {
      g_force_mult = 0;
    }
    return 0;
  }
  if (msg == WM_DESTROY) {
    PostQuitMessage(0);
    return 0;
  }
  return DefWindowProcW(hwnd, msg, wp, lp);
}

HWND CreateOverlay(const RECT& rc) {
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = OverlayProc;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = L"XmxFrameGenOverlay";
  wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  wc.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
  wc.hIconSm = wc.hIcon;
  RegisterClassExW(&wc);

  // 关键：WS_EX_LAYERED + WS_EX_TRANSPARENT 才会让系统整体跳过命中测试（跨进程有效）。
  // 仅靠 WM_NCHITTEST 返回 HTTRANSPARENT 只在同线程窗口间生效，管不到游戏进程。
  const DWORD ex = WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT |
                   (g_layered ? WS_EX_LAYERED : 0);
  HWND hwnd = CreateWindowExW(ex, wc.lpszClassName, L"xmx-framegen overlay", WS_POPUP,
                              rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top, nullptr,
                              nullptr, wc.hInstance, nullptr);
  if (!hwnd) {
    Logf("[main] CreateWindowEx 失败: %lu", GetLastError());
    return nullptr;
  }

  // 分层窗口要显式设置层属性；alpha 255 表示画面不透明，分层只用于穿透。
  // [present-opt] v8 的 254 让 DWM 每帧全屏 blend（DWM GPU 7–8%）；255 → DWM 跳过 blend
  // （1.7–1.9%）。WGC CreateForWindow 下采集不受影响（旧注释「alpha 255 → 采不到新帧」不成立；
  // 见 OPT_PRESENT.md §0.2），点击穿透（WS_EX_LAYERED|WS_EX_TRANSPARENT）不变。
  // 回退旧行为：XMX_OVERLAY_ALPHA=254。
  int overlay_alpha = EnvInt("XMX_OVERLAY_ALPHA", 255);
  if (overlay_alpha < 1) overlay_alpha = 1;
  if (overlay_alpha > 255) overlay_alpha = 255;
  if (g_layered && !SetLayeredWindowAttributes(hwnd, 0, static_cast<BYTE>(overlay_alpha), LWA_ALPHA)) {
    Logf("[main] SetLayeredWindowAttributes 失败 %lu", GetLastError());
  }

  // 必须先 ShowWindow：WDA_EXCLUDEFROMCAPTURE 只对已显示的顶层窗口生效
  ShowWindow(hwnd, g_hide_overlay ? SW_HIDE : SW_SHOWNOACTIVATE);

  Logf("[overlay] 窗口样式: layered=%d alpha=%d", (int)g_layered, overlay_alpha);

  // 关键：把自己排除在屏幕捕获之外，否则 Desktop Duplication 会拍到自己 -> 无限反馈
  if (g_wda && !SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE)) {
    Logf("[main] WDA_EXCLUDEFROMCAPTURE 设置失败 (%lu)，可能导致采集自反馈", GetLastError());
  }
  return hwnd;
}

// 选采集用的 DXGI 适配器（跳过软件适配器）
bool PickAdapter(int monitor_index, ComPtr<IDXGIAdapter1>* adapter, ComPtr<IDXGIOutput>* output,
                 int* output_count) {
  ComPtr<IDXGIFactory1> factory;
  if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(factory.ReleaseAndGetAddressOf())))) return false;

  ComPtr<IDXGIAdapter1> chosen;
  for (UINT i = 0;; ++i) {
    ComPtr<IDXGIAdapter1> a;
    if (factory->EnumAdapters1(i, a.ReleaseAndGetAddressOf()) == DXGI_ERROR_NOT_FOUND) break;
    DXGI_ADAPTER_DESC1 d{};
    a->GetDesc1(&d);
    if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
    Logf("[main] 适配器 %u: %ls (Vendor=0x%04X)", i, d.Description, d.VendorId);
    if (!chosen) chosen = a;
  }
  if (!chosen) return false;

  int total = 0;
  ComPtr<IDXGIOutput> pick;
  for (UINT i = 0;; ++i) {
    ComPtr<IDXGIOutput> o;
    if (chosen->EnumOutputs(i, o.ReleaseAndGetAddressOf()) == DXGI_ERROR_NOT_FOUND) break;
    ++total;
    if (static_cast<int>(i) == monitor_index) pick = o;
  }
  *output_count = total;
  *adapter = chosen;
  *output = pick;  // 可能为空：编号越界时由调用方决定怎么报错
  return true;
}

RECT OutputRect(IDXGIOutput* output) {
  DXGI_OUTPUT_DESC d{};
  output->GetDesc(&d);
  return d.DesktopCoordinates;
}

}  // namespace


// 把采集端提供的句柄/纹理数填进渲染器配置（零拷贝时用 WGC 池纹理句柄）
static void FillCaptureCfg(RendererConfig& cfg, const Capture& capture) {
  if (capture.zero_copy()) {
    cfg.capture_count = capture.texture_count();
    // [batch-a-1] 回归哨兵：池 > 槽数正是 v10.5 P0 根因；kMaxTex 现由 kCaptureSlots 派生，理论不可达
    if (cfg.capture_count > (int)Capture::kSlots)
      Logf("[cfg] 警告：WGC 池纹理 %d > kSlots %d —— 检查 wgc_capture.h kMaxTex（越界 idx 会绑 stale 纹理！）",
           cfg.capture_count, (int)Capture::kSlots);
    for (uint32_t i = 0; i < Capture::kSlots; ++i)
      cfg.capture_handles[i] = capture.texture_handle(i < (uint32_t)cfg.capture_count ? (int)i : 0);
  } else {
    cfg.capture_count = Capture::kSlots;
    for (uint32_t i = 0; i < Capture::kSlots; ++i)
      cfg.capture_handles[i] = capture.shared_handle(i);
  }
}

// ---- [lowfps-cadence] 离线数值自测：--cadence-selftest [--cadence-selftest-out <txt>] ----------
// 不建窗口 / 不碰 GPU / 不占单实例锁：验证分数节拍 frames 序列与 t 序列（与 Renderer 同式）。
// 输出 UTF-8 文本（默认 exe 旁 cadence_selftest.txt）；返回码 0=全部断言通过，1=有断言失败。
static int RunCadenceSelfTest(int argc, wchar_t** argv) {
  std::wstring outPath;
  for (int i = 1; i < argc; ++i) {
    if (wcscmp(argv[i], L"--cadence-selftest-out") == 0 && i + 1 < argc) outPath = argv[++i];
  }
  if (outPath.empty()) {
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring p(buf);
    const size_t sl = p.find_last_of(L'\\');
    outPath = (sl == std::wstring::npos ? std::wstring(L".") : p.substr(0, sl)) +
              L"\\cadence_selftest.txt";
  }
  FILE* f = nullptr;
  if (_wfopen_s(&f, outPath.c_str(), L"w") != 0 || !f) return 2;
  const double D = 1000.0 / 120.0;  // 120Hz 显示间隔
  const uint32_t kMaxF = Renderer::kMaxPresentFrames;
  int fails = 0;
  auto check = [&](bool ok, const char* what) {
    if (!ok) {
      ++fails;
      fprintf(f, "FAIL: %s\n", what);
    }
  };

  fprintf(f, "[selftest] lowfps cadence: display=120Hz D=%.4f ms max_frames=%u min_frames=%u\n", D,
          kMaxF, LowfpsCadence::kMinFrames);
  fprintf(f, "[selftest] formula: acc+=dt/D; raw=floor(acc); n=clamp(raw,2,%u); acc-=n; "
             "t_i=i*D/dt (i=1..n-1), real frame t=1\n\n",
          kMaxF);

  // ---- 固定源间隔：frames 序列（120 对；平均倍率 × 帧率 ≈ 输出 fps） ----
  auto run_const = [&](double fps, double dt, int pairs) {
    LowfpsCadence c;
    uint32_t hist[16] = {};
    uint32_t ns[256] = {};
    double sum = 0.0;
    for (int i = 0; i < pairs; ++i) {
      const uint32_t n = c.Step(dt, D, kMaxF);
      ns[i] = n;
      ++hist[n < 16 ? n : 15];
      sum += n;
    }
    const double avg = sum / pairs;
    fprintf(f, "[const] src=%6.2f fps dt=%7.4f ms x%3d -> avg n=%.4f -> out=%.2f fps | n:",
            fps, dt, pairs, avg, fps * avg);
    for (uint32_t k = 1; k < 16; ++k)
      if (hist[k]) fprintf(f, " %ux%u", k, hist[k]);
    fprintf(f, " | first12:");
    for (int i = 0; i < 12 && i < pairs; ++i) fprintf(f, " %u", ns[i]);
    fprintf(f, "\n");
    return avg;
  };
  {
    const double a60 = run_const(60.0, 1000.0 / 60.0, 120);
    check(a60 == 2.0, "60fps must be exactly 2 frames/pair (all pairs)");
    // [lowfps-fix] 近 2x 区（ratio<2.5，真源 >~48fps）固定四舍五入：50fps→2（旧 v9 行为，100fps）。
    const double a50 = run_const(50.0, 20.0, 120);
    check(a50 == 2.0, "50fps (ratio 2.4 < 2.5 near-2x zone) → fixed 2 frames (not 2/3)");
    const double a45 = run_const(45.0, 1000.0 / 45.0, 120);
    check(a45 > 2.65 && a45 < 2.68, "45fps avg ~2.667 (2/3)");
    const double a40 = run_const(40.0, 25.0, 120);
    check(a40 == 3.0, "40fps must be exactly 3 frames/pair");
    const double a333 = run_const(33.333, 30.0, 120);
    check(a333 > 3.58 && a333 < 3.61, "33.3fps avg ~3.6 (3/4)");
    const double a30 = run_const(30.0, 1000.0 / 30.0, 120);
    check(a30 == 4.0, "30fps must be exactly 4 frames/pair");
    // [lowfps-fix] cap 6 → 4（kMaxPresentFrames=4）：25/20/18/15/12fps 一律封顶 4 张（≥18fps 的
    // 「6 张/对」必须弃：6 张 present + acquire 6/8 张是死亡螺旋放大器，见 vk_renderer.h）。
    const double a25 = run_const(25.0, 40.0, 120);
    check(a25 == 4.0, "25fps capped at 4 frames/pair (cap=4)");
    const double a20 = run_const(20.0, 50.0, 120);
    check(a20 == 4.0, "20fps capped at 4 frames/pair (cap=4)");
    const double a18 = run_const(18.0, 1000.0 / 18.0, 120);
    check(a18 == 4.0, "18fps capped at 4 frames/pair (cap=4)");
    const double a15 = run_const(15.0, 1000.0 / 15.0, 120);
    check(a15 == 4.0, "15fps capped at 4 frames/pair (cap=4)");
    const double a12 = run_const(12.0, 1000.0 / 12.0, 120);
    check(a12 == 4.0, "12fps capped at 4 frames/pair (cap=4)");
    const double a70 = run_const(70.0, 1000.0 / 70.0, 120);
    check(a70 == 2.0, "70fps high-refresh rule -> 2x (old rounding)");
    const double a90 = run_const(90.0, 1000.0 / 90.0, 120);
    check(a90 == 1.0, "90fps high-refresh rule -> 1x passthrough (old rounding)");
  }

  // ---- [pace-smooth 2026-12-19] 48–60fps 分数节拍（传源 EMA）；60fps 安全区仍 2 ----
  {
    // 源 EMA 55、dt 含 0.98 headroom（17.82×0.98=17.46ms → ratio 2.095）→ 2/3 交替，avg≈2.138
    {
      LowfpsCadence c;
      uint32_t sum = 0, h3 = 0, bad = 0;
      c.Reset();
      for (int i = 0; i < 600; ++i) {
        const uint32_t n = c.Step((1000.0 / 55.0) * 0.98, D, kMaxF, 55.0, 59.5);
        sum += n;
        if (n == 3) ++h3;
        if (n < 2 || n > 4) ++bad;
      }
      const double avg = sum / 600.0;
      check(h3 > 0 && std::fabs(avg - 2.138) <= 0.03, "48–60: src EMA 55 → 2/3 Bresenham avg ~2.138");
      check(bad == 0, "48–60: src EMA 55 frames stay in 2..4");
      fprintf(f, "[frac48-60] srcEMA 55 x600 → avg=%.4f out=%.1f fps, 3x=%u\n", avg, 55.0 * avg, h3);
    }
    // 50 → avg 2.352；48 → avg 2.450（0.98 headroom，目标 117.6fps）
    const double f48[] = {50.0, 48.0};
    for (double fps : f48) {
      LowfpsCadence c;
      uint32_t sum = 0;
      for (int i = 0; i < 600; ++i) sum += c.Step((1000.0 / fps) * 0.98, D, kMaxF, fps, 59.5);
      const double avg = sum / 600.0;
      const double expect = (1000.0 / fps) * 0.98 / D;
      check(std::fabs(avg - expect) <= 0.03, "48–60: avg frames must equal ratio with 0.98 headroom");
      fprintf(f, "[frac48-60] srcEMA %4.1f x600 → avg=%.4f out=%.1f fps (expect %.3f)\n", fps, avg,
              fps * avg, expect);
    }
    // 60fps 安全区：源 EMA 60 → ratio 1.96 (<1.97) → 旧四舍五入 → 恒 2；显式 ratio≥1.97 也固定 2
    {
      LowfpsCadence c;
      int bad = 0;
      for (int i = 0; i < 600; ++i) {
        if (c.Step((1000.0 / 60.0) * 0.98, D, kMaxF, 60.0, 59.5) != 2) ++bad;
      }
      check(bad == 0, "48–60: 60fps with headroom must stay exactly 2 frames/pair");
      LowfpsCadence c2;
      int bad2 = 0;
      for (int i = 0; i < 600; ++i) {
        if (c2.Step(17.2, D, kMaxF, 60.0, 59.5) != 2) ++bad2;  // ratio 2.064, EMA 60 → fixed2 zone
      }
      check(bad2 == 0, "48–60: ratio≥1.97 + EMA≥59.5 must use fixed-2 safety zone");
      fprintf(f, "[frac48-60] 60fps*0.98 x600 bad=%d | ratio 2.064+EMA60 x600 bad=%d\n", bad, bad2);
    }
  }

  // ---- 抖动 / drain 跨度：60fps 抖动仍全 2；丢一帧（dt=2T）自动补到 4 ----
  {
    LowfpsCadence c;
    uint32_t h[16] = {};
    for (int i = 0; i < 90; ++i) ++h[c.Step((i % 3 == 0) ? 16.5 : (i % 3 == 1) ? 16.7 : 16.9, D, kMaxF)];
    fprintf(f, "[jitter] 60fps dt={16.5,16.7,16.9}x30 -> n:");
    for (uint32_t k = 1; k < 16; ++k)
      if (h[k]) fprintf(f, " %ux%u", k, h[k]);
    fprintf(f, "\n");
    check(h[2] == 90, "60fps jitter (+-0.2ms) must stay 2 frames/pair");
  }
  auto run_seq = [&](const char* label, const double* dts, int n, uint32_t* out) -> void {
    LowfpsCadence c;
    fprintf(f, "[seq] %s -> n:", label);
    for (int i = 0; i < n; ++i) {
      out[i] = c.Step(dts[i], D, kMaxF);
      fprintf(f, " %u", out[i]);
    }
    fprintf(f, "\n");
  };
  {
    const double d1[] = {16.6667, 16.6667, 33.3333, 16.6667, 33.3333, 16.6667, 16.6667, 50.0};
    uint32_t o1[8] = {};
    run_seq("60fps with dropped span (33.3/50ms)", d1, 8, o1);
    check(o1[0] == 2 && o1[1] == 2 && o1[2] >= 3 && o1[3] == 2 && o1[4] >= 3 && o1[5] == 2 &&
              o1[6] == 2 && o1[7] == 4,
          "dropped spans: dt=2T -> 3–4, dt=3T -> 4 (cap4), steady -> 2");
    const double t30 = 1000.0 / 30.0;
    const double d2[] = {t30, t30, t30 * 2.0, t30, t30 * 3.0};
    uint32_t o2[5] = {};
    run_seq("30fps with dropped span (66.7/100ms)", d2, 5, o2);
    check(o2[0] == 4 && o2[1] == 4 && o2[2] == 4 && o2[3] == 4 && o2[4] == 4,
          "30fps dropped span: 2T -> 4, 3T -> 4 (cap4)");
    const double t25 = 40.0;
    const double d3[] = {t25, t25, t25 * 2.0, t25, t25, t25};
    uint32_t o3[6] = {};
    run_seq("25fps with dropped span (80ms)", d3, 6, o3);
    check(o3[2] == 4, "25fps dropped span dt=80ms -> 4 frames (cap4)");
  }
  {
    // Reset()：切多倍率/开关后余数清零
    LowfpsCadence c;
    for (int i = 0; i < 3; ++i) c.Step(40.0, D, kMaxF);
    c.Reset();
    check(c.Step(1000.0 / 60.0, D, kMaxF) == 2, "Reset() must clear accumulator (60fps -> 2)");
  }

  // ---- t 序列：t_i = i*D/dt（float 同式：t_step=D/dt, t=clamp(t_base+(i+1)*t_step)） ----
  fprintf(f, "\n[t] t_i = i*D/dt, real frame t=1.0 (float, same as Renderer::RecordPresentCommands "
             "with t_base=0, t_step=D/dt)\n");
  struct TCase {
    const char* label;
    double dt;
    uint32_t n;
    bool capped;  // 封顶（dt/D > n）：t_step=1/n（t_i=i/n 均分源间隔），不再 D/dt
  };
  const TCase tc[] = {
      {"60fps n=2", 1000.0 / 60.0, 2, false},   {"50fps n=2", 20.0, 2, false},
      {"50fps n=3", 20.0, 3, false},            {"40fps n=3", 25.0, 3, false},
      {"30fps n=4", 1000.0 / 30.0, 4, false},   {"25fps cap4", 40.0, 4, true},
      {"20fps cap4", 50.0, 4, true},            {"18fps cap4", 1000.0 / 18.0, 4, true},
      {"15fps cap4", 1000.0 / 15.0, 4, true},
  };
  for (const auto& c : tc) {
    const float Df = 1000.0f / 120.0f;
    const float dtf = c.capped ? static_cast<float>(c.n) * Df : static_cast<float>(c.dt);
    fprintf(f, "[t] %-11s dt=%7.3f%s -> t=[", c.label, c.dt, c.capped ? " (cap: dt_eff=n*D)" : "");
    for (uint32_t i = 1; i <= c.n - 1; ++i) {
      const float t = LowfpsTAt(i, dtf, Df);
      fprintf(f, "%s%.4f", i > 1 ? ", " : "", t);
    }
    fprintf(f, "] (+ real t=1.0; step=D/dt=%.4f)\n", LowfpsTStep(dtf, Df));
    // 断言：t 严格递增、落在 [0.05,0.95]、= clamp(i*D/dt_eff)（未封顶时 dt_eff=dt）
    float prev = 0.0f;
    for (uint32_t i = 1; i <= c.n - 1; ++i) {
      const float t = LowfpsTAt(i, dtf, Df);
      check(t > prev && t <= 0.95f + 1e-6f, "t sequence must be increasing in [0.05,0.95]");
      const float raw = float(i) * (Df / dtf);
      const float expect = raw < 0.05f ? 0.05f : (raw > 0.95f ? 0.95f : raw);
      check(std::fabs(t - expect) < 1e-5f, "t_i must equal clamp(i*D/dt)");
      prev = t;
    }
  }

  // 25fps（cap=4）：n 恒 4（封顶）；main 对封顶对用 t_step=1/n → t=[0.25,0.50,0.75]
  {
    LowfpsCadence c;
    fprintf(f, "\n[trace] 25fps cap4 (dt=40ms, D=8.333ms) first 8 pairs:\n");
    for (int k = 0; k < 8; ++k) {
      const uint32_t n = c.Step(40.0, D, kMaxF);
      const float Df = 1000.0f / 120.0f;
      const float dtf = c.last_capped ? float(n) * Df : 40.0f;
      fprintf(f, "  pair %d: n=%u t=[", k, n);
      for (uint32_t i = 1; i <= n - 1; ++i)
        fprintf(f, "%s%.4f", i > 1 ? "," : "", LowfpsTAt(i, dtf, Df));
      fprintf(f, "] acc=%.4f capped=%d\n", c.acc, (int)c.last_capped);
    }
    c.Reset();
    for (int k = 0; k < 8; ++k)
      check(c.Step(40.0, D, kMaxF) == 4, "25fps (cap4) must be 4 frames/pair (capped)");
    fprintf(f, "[t] 25fps cap4 n=4 t=[0.2500, 0.5000, 0.7500] + real 1.0 (t_step=1/n)\n");
  }

  // ---- [pacing2x 2026-12-21] 2x 节拍器（present worker）纯逻辑仿真 ----
  // 模型：45fps 源 → pair 每 22.222ms；每对 2 帧 gap=11.111ms；每次 vkQueuePresentKHR
  // 阻塞到下一个 8.333ms vblank（与 live trace 的 blk/间隔同量级）。
  {
    const double pair_ms = 1000.0 / 45.0;
    const double gap_ms = pair_ms / 2.0;
    double due = 0.0, t = 0.0, last_start = -1.0, sum_iv = 0.0;
    int n = 0, bad = 0;
    double mn = 1e9, mx = 0.0;
    for (int p = 0; p < 90; ++p) {
      const double arr = p * pair_ms / 1000.0;
      if (arr > t) t = arr;
      for (int k = 0; k < 2; ++k) {
        const Pace2xStep st = Pace2xDecide(t, due, gap_ms);
        t += st.wait_ms / 1000.0;
        const double start = t;
        if (last_start >= 0.0) {
          const double iv = (start - last_start) * 1000.0;
          sum_iv += iv;
          if (iv < mn) mn = iv;
          if (iv > mx) mx = iv;
          ++n;
          if (std::fabs(iv - gap_ms) > 0.05) ++bad;
        }
        last_start = start;
        due = Pace2xNextDue(start, gap_ms);
        // FIFO：present 调用阻塞到下一个 vblank（8.333ms 网格）
        t = (std::floor(t / 0.008333333333333 + 1e-9) + 1.0) * 0.008333333333333;
      }
    }
    const double avg_iv = sum_iv / std::max(1, n);
    fprintf(f, "[pacing2x] 45fps 2-frame x90 with vblank-quantized blocking: intervals n=%d avg=%.4f "
               "min=%.3f max=%.3f bad=%d (gap %.4f) → out %.2f fps\n",
            n, avg_iv, mn, mx, bad, gap_ms, 1000.0 / avg_iv);
    check(bad == 0, "pacing2x: 45fps → all present starts spaced at gap 11.111ms (+-0.05)");
    check(std::fabs(1000.0 / avg_iv - 90.0) < 0.05, "pacing2x: 45fps → 90.0 fps output");
    // 60fps（gap=D=8.333）不退化：仍全 2 帧、间隔≈8.333
    {
      const double g60 = 1000.0 / 120.0;
      double d2 = 0.0, t2 = 0.0, last2 = -1.0, sum2 = 0.0;
      int n2 = 0, bad2 = 0;
      for (int p = 0; p < 90; ++p) {
        const double arr = p * (1000.0 / 60.0) / 1000.0;
        if (arr > t2) t2 = arr;
        for (int k = 0; k < 2; ++k) {
          const Pace2xStep st = Pace2xDecide(t2, d2, g60);
          t2 += st.wait_ms / 1000.0;
          if (last2 >= 0.0) {
            const double iv = (t2 - last2) * 1000.0;
            sum2 += iv;
            ++n2;
            if (std::fabs(iv - g60) > 0.05) ++bad2;
          }
          last2 = t2;
          d2 = Pace2xNextDue(t2, g60);
          t2 = (std::floor(t2 / 0.008333333333333 + 1e-9) + 1.0) * 0.008333333333333;
        }
      }
      fprintf(f, "[pacing2x] 60fps: intervals n=%d avg=%.4f bad=%d (expect %.4f)\n", n2,
              sum2 / std::max(1, n2), bad2, g60);
      check(bad2 == 0, "pacing2x: 60fps stays at 8.333ms (no regression)");
    }
    // 迟到（block 超过 gap）→ 立即 present 但不补 burst：下一张 due = 实际开始 + gap
    {
      const double g = 1000.0 / 90.0;
      double due = Pace2xNextDue(0.0, g);  // 11.111ms
      const Pace2xStep late = Pace2xDecide(0.024, due, g);
      check(late.wait_ms == 0.0 && late.late_ms > 12.0 && late.late_ms < 14.0,
            "pacing2x: late start (block>gap) → wait 0, late counted");
      due = Pace2xNextDue(0.024, g);
      const Pace2xStep nx = Pace2xDecide(0.0241, due, g);
      check(nx.wait_ms > 10.8 && nx.wait_ms < 11.2,
            "pacing2x: after late start next due = start+gap (no catch-up burst)");
      fprintf(f, "[pacing2x] late 13ms → wait=%.2fms (next start at +%.2fms, gap %.3f)\n",
              nx.wait_ms, nx.wait_ms + 0.1, g);
    }
  }

  fprintf(f, "\n[selftest] %s (fails=%d)\n", fails == 0 ? "PASS" : "FAIL", fails);
  fclose(f);
  return fails == 0 ? 0 : 1;
}

// [flicker-fix 2026-12-21] 用户 live A/B 反馈「闪动确实变少了」→ XMX_LOWFPS_T_PAIR 默认开。
//   XMX_LOWFPS_3X_CEIL=90：2×src_EMA ≥ 90 → 固定 2x（不高帧硬补 ×3）；< 90 → 现有分数节拍。
static constexpr bool kLowfpsTPairDefault = true;
static constexpr double kLowfps3xCeilDefault = 90.0;

// ---- [lowfps-fix] 防螺旋策略自测：--lowfps-selftest [--lowfps-selftest-out <txt>] ----------
// 不建窗口/不碰 GPU/不占单实例锁。覆盖：60fps 不变、真源分档 cap、guard 滞回、pair 级/窗级退避、
// level2(1x) 升级与逐级恢复、以及从 installed log 重建的 62328 螺旋段 / 62525 AUTO=0 段窗口重放。
static int RunLowfpsSelfTest(int argc, wchar_t** argv) {
  std::wstring outPath;
  for (int i = 1; i < argc; ++i) {
    if (wcscmp(argv[i], L"--lowfps-selftest-out") == 0 && i + 1 < argc) outPath = argv[++i];
  }
  if (outPath.empty()) {
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring p(buf);
    const size_t sl = p.find_last_of(L'\\');
    outPath = (sl == std::wstring::npos ? std::wstring(L".") : p.substr(0, sl)) +
              L"\\lowfps_selftest.txt";
  }
  FILE* f = nullptr;
  if (_wfopen_s(&f, outPath.c_str(), L"w") != 0 || !f) return 2;
  const double D = 1000.0 / 120.0;
  int fails = 0;
  auto check = [&](bool ok, const char* what) {
    if (!ok) {
      ++fails;
      fprintf(f, "FAIL: %s\n", what);
    }
  };
  fprintf(f, "[lowfps-fix selftest] 120Hz D=%.4f ms | cap base=%u (kMaxPresentFrames=%u)\n\n", D,
          LowfpsPolicyConfig{}.base_cap, Renderer::kMaxPresentFrames);

  // A) 60fps：120 对全 2x + cadence；无 guard/退避；happy window 不触发
  {
    LowfpsGovernor g;
    g.UpdateGuard(0.0, 60.0);
    double t = 0.0;
    int bad = 0;
    for (int i = 0; i < 120; ++i) {
      const LowfpsDecision d = g.Decide(t, 1000.0 / 60.0, 60.0, D);
      if (d.frames != 2 || !d.drive || d.backoff || d.guard_on) ++bad;
      t += (1000.0 / 60.0) / 1000.0;
    }
    check(bad == 0, "60fps: all 120 pairs must be frames=2, cadence drive, no guard/backoff");
    LowfpsWindow w;
    w.pairs = 113; w.frames = 226; w.dropped = 8; w.win_sec = 2.016; w.src_fps = 59.8;
    w.display_hz = 120.0; w.presblk_ms = 8.7; w.steps_ms = 4.0; w.out_fps = 112.0;
    const int why = g.ObserveWindow(2.016, w);
    check(why == 0, "60fps happy window (out 112, presblk 8.7, steps 4, drop 8/121) must NOT trigger");
    fprintf(f, "[A] 60fps x120: frames=2 all | happy-window why=%d level=%d (expect 0/0)\n",
            why, g.backoff_level);
  }

  // B) [pace-smooth 2026-12-19] 48–60fps 分数节拍 + 高置信 60fps 安全区；中低帧真源 → 分档 cap
  {
    // 60/59.5fps：源 EMA ≥ 门槛 → 固定 2x 安全区（150 对全 2，frac 不进入；60fps 不退化）
    const double fixed2[] = {60.0, 59.5};
    for (double fps : fixed2) {
      LowfpsGovernor g;
      g.UpdateGuard(0.0, fps);
      int bad = 0;
      double t = 0.0;
      for (int i = 0; i < 150; ++i) {
        const LowfpsDecision d = g.Decide(t, 1000.0 / fps, fps, D);
        if (d.frames != 2) ++bad;
        t += 1000.0 / fps / 1000.0;
      }
      check(bad == 0, "B: 59.5–60fps (EMA fixed2 zone) must be fixed 2 frames");
      fprintf(f, "[B60] src=%5.1f → 150 pairs all 2x: %s (bad=%d frac_on=%d)\n", fps,
              bad == 0 ? "OK" : "FAIL", bad, (int)g.frac_on);
    }
    // 48–59fps：0.8s 滞回后 Bresenham → 2/3 交替，avg ≈ max(2, (1000/fps)*0.98/D)（117.6 目标）
    const double fr[] = {59.0, 58.5, 55.0, 50.0, 48.0};
    for (double fps : fr) {
      LowfpsGovernor g;
      g.UpdateGuard(0.0, fps);
      double t = 0.0, sum = 0.0;
      int n = 0, badr = 0, threes = 0;
      uint32_t mx = 0;
      for (int i = 0; i < 240; ++i) {
        const LowfpsDecision d = g.Decide(t, 1000.0 / fps, fps, D);
        if (i >= 60) {
          sum += d.frames; ++n;
          if (d.frames > mx) mx = d.frames;
          if (d.frames == 3) ++threes;
          if (d.frames < 2 || d.frames > 4) ++badr;
        }
        t += 1000.0 / fps / 1000.0;
      }
      const double avg = sum / n;
      const double expect = std::min(4.0, std::max(2.0, (1000.0 / fps) * 0.98 / D));
      check(std::fabs(avg - expect) <= 0.02,
            "B: 48–59.5fps avg must fill 120Hz slots with 0.98 headroom");
      check(g.frac_on, "B: 48–59.5fps must enter frac mode after 0.8s hold");
      check(badr == 0 && mx <= 4, "B: 48–59.5fps frames must stay in 2..4");
      if (fps <= 58.0) check(threes > 0, "B: 48–58fps must produce 3-frame pairs (2/3)");
      fprintf(f, "[B48-60] src=%5.1f → avg=%.3f (expect %.3f) out=%.1f fps | max=%u 3x=%d frac_on=%d\n",
              fps, avg, expect, fps * avg, mx, threes, (int)g.frac_on);
    }
    // 60fps + 0.98 headroom 的 ratio=1.96 < 1.97（near-2x 区外）→ 仍恒 2（不因 3 帧退化）
    {
      LowfpsCadence c;
      int bad = 0;
      for (int i = 0; i < 300; ++i) {
        const uint32_t n = c.Step((1000.0 / 60.0) * 0.98, D, Renderer::kMaxPresentFrames, 60.0, 59.5);
        if (n != 2) ++bad;
      }
      check(bad == 0, "B: 60fps with 0.98 headroom must stay 2 frames/pair");
      fprintf(f, "[B60h] 60fps*0.98 x300: bad(non-2)=%d\n", bad);
    }
    // 源 EMA 56（headroom 后 55 左右）→ Bresenham 2/3 交替（平均 2.14 → out 117.6）
    {
      LowfpsCadence c;
      uint32_t sum = 0, h3 = 0;
      for (int i = 0; i < 300; ++i) {
        const uint32_t n = c.Step(17.6, D, Renderer::kMaxPresentFrames, 56.0, 59.5);
        sum += n;
        if (n == 3) ++h3;
      }
      check(h3 > 0 && sum > 600 && sum < 660, "B: 56fps EMA must produce 2/3 fractional cadence");
      fprintf(f, "[Bfrac] 56fps EMA x300: avg=%.3f, 3x=%u (2/3 alternation)\n", sum / 300.0, h3);
    }
    struct BCase { double fps; double lo, hi; uint32_t maxf; const char* note; };
    // headroom 0.98：avg ≈ (T/D)×0.98 → 目标 ~117.6fps
    const BCase bc[] = {
        {44.0, 2.60, 2.70, 3, "44fps 2/3 (avg 2.67)"},
        {40.0, 2.90, 2.97, 3, "40fps 3x (avg 2.94)"},
        {33.333, 3.46, 3.58, 4, "33.3fps 3/4 (avg 3.53)"},
        {30.0, 3.84, 3.97, 4, "30fps 4x (avg 3.92)"},
        {36.6, 3.14, 3.26, 4, "36.6fps 3/4 (avg 3.21)"},
    };
    for (const auto& c : bc) {
      LowfpsGovernor g;
      g.cfg.frac_hysteresis = false;  // 测稳态分数节拍（不等 0.8s 进入）
      g.UpdateGuard(0.0, c.fps);
      double sum = 0.0, t = 0.0;
      uint32_t mx = 0;
      const double dt = 1000.0 / c.fps;
      for (int i = 0; i < 150; ++i) {
        const LowfpsDecision d = g.Decide(t, dt, c.fps, D);
        sum += d.frames;
        if (d.frames > mx) mx = d.frames;
        t += dt / 1000.0;
      }
      const double avg = sum / 150.0;
      check(avg >= c.lo && avg <= c.hi, "B: average frames off (see [B] row)");
      check(mx <= c.maxf, "B: frames exceeded cap");
      check(g.backoff_level == 0 && !g.guard_on, "B: no backoff/guard at steady mid/low source");
      fprintf(f, "[B] %-24s avg=%.3f -> %.1f fps | max frames=%u (cap %u) | level=%d guard=%d\n",
              c.note, avg, c.fps * avg, mx, c.maxf, g.backoff_level, (int)g.guard_on);
    }
    // 分数节拍滞回：44fps 持续 → 前 0.8s 固定 2x，之后才切 Bresenham（2/3 → 117fps）
    {
      LowfpsGovernor g;
      g.UpdateGuard(0.0, 44.0);
      double t = 0.0, on_at = -1.0;
      int early_frames = 0, later3 = 0;
      for (int i = 0; i < 200; ++i) {
        const LowfpsDecision d = g.Decide(t, 1000.0 / 44.0, 44.0, D);
        if (i < 20 && d.frames != 2) ++early_frames;
        if (i > 60 && d.frames == 3) ++later3;
        if (g.frac_on && on_at < 0.0) on_at = t;
        t += 0.02;
      }
      check(early_frames == 0, "B3: 44fps first 0.4s must be fixed 2x (before frac hysteresis)");
      check(on_at >= 0.78 && on_at <= 0.86, "B3: frac mode must turn on at ~0.8s at 44fps");
      check(later3 > 0, "B3: after frac on, 44fps must produce 3-frame pairs (2/3)");
      fprintf(f, "[B3] 44fps: frac_on at %.2fs; first 0.4s fixed 2x; after: 3-frame pairs=%d\n", on_at,
              later3);
    }
    // 60fps 源短暂抖动到 45fps（0.33s）→ 不切分数节拍、不出 3 帧
    {
      LowfpsGovernor g;
      g.UpdateGuard(0.0, 60.0);
      double t = 0.0;
      int bad = 0;
      for (int i = 0; i < 200; ++i) {
        const double fps = (i >= 50 && i < 70) ? 45.0 : 60.0;
        const LowfpsDecision d = g.Decide(t, 1000.0 / fps, fps, D);
        if (d.frames != 2) ++bad;
        t += 1.0 / 60.0;
      }
      check(bad == 0 && !g.frac_on, "B4: transient 60→45fps (0.33s) jitter must stay fixed 2x");
      fprintf(f, "[B4] 60fps with 0.33s dip to 45fps: bad(non-2)=%d frac_on=%d\n", bad, (int)g.frac_on);
    }
  }

  // C) 真源分档封顶：>=30 → 4；22–30 → 3；<22 → 2；且 frames 永不超过 cap
  {
    struct CCase { double fps; uint32_t cap; };
    const CCase cc[] = {{40.0, 4}, {30.0, 4}, {29.0, 3}, {25.0, 3},
                        {22.0, 3}, {21.0, 2}, {15.0, 2}};
    bool ok = true;
    for (const auto& c : cc) {
      LowfpsGovernor g;
      g.UpdateGuard(0.0, c.fps);
      double t = 0.0;
      uint32_t mx = 0, sum = 0;
      for (int i = 0; i < 60; ++i) {
        const LowfpsDecision d = g.Decide(t, 1000.0 / c.fps, c.fps, D);
        if (d.cap != c.cap || d.frames > d.cap) ok = false;
        if (d.frames > mx) mx = d.frames;
        sum += d.frames;
        t += 1000.0 / c.fps / 1000.0;
      }
      fprintf(f, "[C] src=%5.1f → cap=%u | 60 pairs: avg=%.2f max=%u (≤cap)\n", c.fps, c.cap,
              sum / 60.0, mx);
    }
    check(ok, "C: source-rate gate cap / frames exceeded cap");
  }

  // D) guard：真源 EMA 10 <12 持续 2s → 1x；19>=18 持续 2s → 恢复；13（lo..hi）不触发
  {
    LowfpsGovernor g;
    double on_t = -1.0, off_t = -1.0, t = 0.0;
    for (int i = 0; i < 190; ++i) {  // 1.9s < hold 2.0 → 还不能开
      g.UpdateGuard(t, 10.0);
      t += 0.01;
    }
    check(!g.guard_on, "D: guard must not turn on before 2s hold");
    for (int i = 0; i < 40; ++i) {
      g.UpdateGuard(t, 10.0);
      if (g.guard_on && on_t < 0.0) on_t = t;
      t += 0.01;
    }
    check(g.guard_on && on_t >= 1.99 && on_t <= 2.06, "D: guard must turn on at ~2.0s when EMA 10");
    LowfpsDecision d = g.Decide(t, 100.0, 10.0, D);
    check(d.frames == 1 && !d.drive && d.guard_on, "D: guard on → frames=1 passthrough (no cadence)");
    double t0 = t;
    for (int i = 0; i < 210; ++i) {
      g.UpdateGuard(t, 19.0);
      if (!g.guard_on && off_t < 0.0) off_t = t;
      t += 0.01;
    }
    check(!g.guard_on && off_t >= t0 + 1.99 && off_t <= t0 + 2.06,
          "D: guard must turn off at ~2.0s when EMA 19 >= hi 18");
    d = g.Decide(t, 1000.0 / 19.0, 19.0, D);
    check(d.frames == 2 && d.drive && !d.guard_on, "D: after guard off, cadence resumes (src 19 → cap2/2x)");
    LowfpsGovernor g2;
    for (int i = 0; i < 400; ++i) g2.UpdateGuard(i * 0.01, 13.0);
    check(!g2.guard_on, "D: EMA 13 (between lo 12 and hi 18) must not turn guard on");
    fprintf(f, "[D] guard on at %.2fs, off at %.2fs (+%.2fs); EMA 13 stays normal\n", on_t, off_t,
            off_t - t0);
  }

  // E) pair 级压力退避：frames>=3 + pair wall 80ms → level1(frames=2) 立刻；2.5s 迟滞；恢复
  {
    LowfpsGovernor g;
    g.UpdateGuard(0.0, 40.0);
    LowfpsDecision d;
    for (int i = 0; i < 8; ++i) {  // 40fps ratio≈2.94：Bresenham 前几对 2/3/3 → 等到 frames=3
      d = g.Decide(i * 0.025, 25.0, 40.0, D);
      if (d.frames == 3) break;
    }
    check(d.frames == 3 && d.drive && d.backoff_level == 0, "E: steady 40fps → 3 frames cadence");
    const int why = g.ObservePair(0.20, 3, 80.0, 10.0, 0.0);
    check(why == kBoPairWall && g.backoff_level == 1, "E: pair 80ms @frames=3 → level1");
    d = g.Decide(0.06, 25.0, 40.0, D);
    check(d.frames == 2 && d.backoff && d.backoff_level == 1 && !d.drive,
          "E: backoff level1 → frames=2, drive=false");
    d = g.Decide(2.60, 25.0, 40.0, D);
    check(d.frames == 2 && d.backoff, "E: hysteresis — still backoff before 2.5s hold");
    bool resumed = false;
    for (int i = 0; i < 8; ++i) {  // 2.5s 到期 → cadence 恢复（Bresenham acc 从 0 重新累积 → 2/3/3）
      d = g.Decide(2.76 + i * 0.025, 25.0, 40.0, D);
      if (d.drive && !d.backoff) {
        resumed = true;
        if (d.frames == 3) break;
      }
    }
    check(resumed && d.frames == 3 && d.drive && !d.backoff, "E: cadence resumes after 2.5s hold");
    LowfpsGovernor g2;
    g2.UpdateGuard(0.0, 60.0);
    g2.Decide(0.0, 1000.0 / 60.0, 60.0, D);
    check(g2.ObservePair(0.01, 2, 200.0, 100.0, 50.0) == 0,
          "E: frames=2 (60fps) must never trigger pair-level backoff");
    fprintf(f, "[E] pair 80ms → level1 frames=2; hold 2.5s; 60fps frames=2 never triggers\n");
  }

  // F) 窗口级：2x 掉队（out 60 vs 期望 116、steps 25ms、drop 20）→ 直接 level2(1x)；
  //    2.5s 后 level2→level1(2x) 探测；再 2.5s → 回 cadence。轻级(drop 32/117)→ level1。
  {
    LowfpsGovernor g;
    g.UpdateGuard(0.0, 58.0);
    LowfpsWindow w;
    w.pairs = 60; w.frames = 120; w.dropped = 20; w.win_sec = 2.0; w.src_fps = 58.0;
    w.display_hz = 120.0; w.presblk_ms = 7.0; w.steps_ms = 25.0; w.out_fps = 60.0;
    const int why = g.ObserveWindow(2.0, w);
    check(why == kBoWinOut && g.backoff_level == 2, "F: 2x-behind window → level2 immediately");
    LowfpsDecision d = g.Decide(2.01, 1000.0 / 58.0, 58.0, D);
    check(d.frames == 1 && d.backoff && d.backoff_level == 2, "F: level2 → 1x passthrough");
    d = g.Decide(4.49, 1000.0 / 58.0, 58.0, D);
    check(d.frames == 1 && d.backoff_level == 2, "F: level2 still 1x before 2.5s expiry");
    d = g.Decide(4.52, 1000.0 / 58.0, 58.0, D);
    check(d.frames == 2 && d.backoff && d.backoff_level == 1, "F: level2 expires → level1 probe (2x)");
    d = g.Decide(7.05, 1000.0 / 58.0, 58.0, D);
    check(d.drive && !d.backoff && d.backoff_level == 0, "F: level1 expires → cadence resumes");
    LowfpsGovernor g3;
    g3.UpdateGuard(0.0, 57.67);
    LowfpsWindow wm;
    wm.pairs = 85; wm.frames = 220; wm.dropped = 32; wm.win_sec = 2.029; wm.src_fps = 57.67;
    wm.display_hz = 120.0; wm.presblk_ms = 14.55; wm.steps_ms = 1.32; wm.out_fps = 116.0;
    const int wm_why = g3.ObserveWindow(2.029, wm);
    check(wm_why == kBoWinDrop && g3.backoff_level == 1,
          "F: window drop 32/117 → level1 (frames=2) only (not 1x)");
    fprintf(f, "[F] severe window → level2 1x → (+2.5s) level1 2x → (+2.5s) cadence; mild(drop 32/117) → level1 (why=%d)\n",
            wm_why);
  }

  // F2) [re9-degrade] 2x 探测失败 → 1x 保持时长指数翻倍（2.5→5→10→20s 封顶）；探测窗安然度过 → 归零。
  {
    LowfpsGovernor g;
    g.UpdateGuard(0.0, 50.0);
    LowfpsWindow w;
    w.pairs = 40; w.frames = 90; w.dropped = 60; w.win_sec = 2.0; w.src_fps = 50.0;
    w.display_hz = 120.0; w.presblk_ms = 0.0; w.steps_ms = 48.0; w.out_fps = 45.0;
    g.ObserveWindow(2.0, w);
    check(g.backoff_level == 2 && g.backoff_probe_fails == 0 && g.BackoffLeft(2.0) == 2.5,
          "F2: severe → level2, base 1x hold 2.5s");
    LowfpsDecision d = g.Decide(4.52, 20.0, 50.0, D);
    check(d.backoff && d.backoff_level == 1 && g.backoff_probe, "F2: level2 expires → level1 2x probe");
    g.ObserveWindow(6.5, w);
    check(g.backoff_level == 2 && g.backoff_probe_fails == 1 && g.BackoffLeft(6.5) == 5.0,
          "F2: probe fail #1 → level2 hold 5s");
    d = g.Decide(11.0, 20.0, 50.0, D);
    check(d.frames == 1 && d.backoff_level == 2, "F2: still 1x inside escalated hold");
    d = g.Decide(11.52, 20.0, 50.0, D);
    check(d.backoff && d.backoff_level == 1, "F2: 5s hold expires → probe again");
    g.ObserveWindow(13.5, w);
    check(g.backoff_level == 2 && g.backoff_probe_fails == 2 && g.BackoffLeft(13.5) == 10.0,
          "F2: probe fail #2 → level2 hold 10s");
    d = g.Decide(23.52, 20.0, 50.0, D);
    g.ObserveWindow(25.5, w);
    check(g.backoff_level == 2 && g.backoff_probe_fails == 3 && g.BackoffLeft(25.5) == 20.0,
          "F2: probe fail #3 → level2 hold capped 20s");
    d = g.Decide(45.52, 20.0, 50.0, D);
    check(d.backoff && d.backoff_level == 1, "F2: 20s hold expires → probe");
    d = g.Decide(48.1, 20.0, 50.0, D);
    check(d.drive && d.backoff_level == 0 && g.backoff_probe_fails == 0,
          "F2: probe survived → cadence resumes, streak reset");
    fprintf(f, "[F2] probe fail escalates 1x hold 2.5→5→10→20s; clean probe resets\n");
  }

  // F3) [re9-degrade] present-stall 软复位不清 GPU 饱和退避 streak：level1 探测中的软复位
  //     算一次探测失败 → level2 hold 5s（不是 2.5s）；level2 中软复位保留 level2/剩余时间。
  {
    LowfpsGovernor g;
    g.UpdateGuard(0.0, 50.0);
    LowfpsWindow w;
    w.pairs = 40; w.frames = 90; w.dropped = 60; w.win_sec = 2.0; w.src_fps = 50.0;
    w.display_hz = 120.0; w.presblk_ms = 0.0; w.steps_ms = 48.0; w.out_fps = 45.0;
    g.ObserveWindow(2.0, w);  // level2, hold 2.5s
    LowfpsDecision d = g.Decide(4.52, 20.0, 50.0, D);  // level1 2x probe
    check(d.backoff && d.backoff_level == 1 && g.backoff_probe, "F3: probe entered");
    const bool kept = g.ResetSoftKeepBackoff(5.0);  // present-stall soft reset during probe
    check(kept && g.backoff_level == 2 && g.backoff_probe_fails == 1 &&
              g.BackoffLeft(5.0) == 5.0,
          "F3: soft reset during probe → level2 hold 5s (streak kept)");
    d = g.Decide(9.9, 20.0, 50.0, D);
    check(d.frames == 1 && d.backoff_level == 2, "F3: still 1x before hold expiry");
    g.ResetSoftKeepBackoff(7.0);  // soft reset while in level2 → keep level2 + remaining
    check(g.backoff_level == 2 && g.backoff_probe_fails == 1 && g.BackoffLeft(7.0) > 2.5,
          "F3: soft reset in level2 keeps level2 + remaining");
    fprintf(f, "[F3] soft reset keeps/escalates GPU-bound backoff (probe fail → 5s hold)\n");
  }

  // F4) [re9-degrade v11.3] 原生直通后的「短探测」状态机：BeginProbe level2→level1；
  //     ProbeFailNow 一对失败→level2 且 hold 按 fails 指数升级（5→10→20→20…）。
  {
    LowfpsGovernor g;
    g.UpdateGuard(0.0, 50.0);
    LowfpsWindow w;
    w.pairs = 40; w.frames = 90; w.dropped = 60; w.win_sec = 2.0; w.src_fps = 50.0;
    w.display_hz = 120.0; w.presblk_ms = 0.0; w.steps_ms = 48.0; w.out_fps = 45.0;
    g.ObserveWindow(2.0, w);  // level2 hold 2.5
    g.BeginProbe(4.52);
    check(g.backoff_level == 1 && g.backoff_probe && g.BackoffLeft(4.52) == 2.5,
          "F4: level2 到期 → BeginProbe level1 (2x, 2.5s 上限)");
    check(g.ProbeFailNow(4.60) && g.backoff_level == 2 && g.backoff_probe_fails == 1 &&
              g.BackoffLeft(4.60) == 5.0,
          "F4: 一对 pair 慢 → ProbeFailNow → level2 hold 5s");
    check(!g.ProbeFailNow(4.61), "F4: ProbeFailNow level2 时 no-op");
    g.BeginProbe(9.61);
    check(g.ProbeFailNow(9.70) && g.backoff_probe_fails == 2 &&
              g.BackoffLeft(9.70) == 10.0,
          "F4: 第 2 次失败 → hold 10s");
    g.BeginProbe(19.71);
    g.ProbeFailNow(19.80);
    g.BeginProbe(39.81);
    g.ProbeFailNow(39.90);
    check(g.backoff_level == 2 && g.backoff_probe_fails == 4 && g.BackoffLeft(39.90) == 20.0,
          "F4: 封顶 20s");
    fprintf(f, "[F4] short probe: BeginProbe / one-pair ProbeFailNow → level2 5→10→20s\n");
  }

  // H) [srcpause-fix] 源暂停（RE9 菜单）不是 GPU 压力：清退避 streak，真低帧退避路径保持。
  {
    // H1) 现场数值（log 200125：pair 407.9ms / acq 400.7ms / presblk 0.0 / frames=3）
    LowfpsGovernor g;
    g.UpdateGuard(0.0, 52.0);
    LowfpsDecision d = g.Decide(0.0, 1000.0 / 52.0, 52.0, D);
    check(d.frames >= 2, "H1: normal cadence before menu");
    check(g.IsSourcePausePair(407.9, 400.7),
          "H1: menu pair (acq 400.7 / pair 407.9) must be source pause");
    check(g.ObserveSourcePause(0.2, 407.9, 400.7), "H1: ObserveSourcePause must return true");
    check(g.backoff_level == 0 && g.backoff_probe_fails == 0 && !g.backoff_probe,
          "H1: source pause leaves backoff 0");
    check(g.srcpause_count == 1, "H1: srcpause_count++");
    d = g.Decide(0.25, 1000.0 / 52.0, 52.0, D);
    check(d.drive && !d.backoff && d.frames >= 2, "H1: next Decide is normal cadence (no backoff)");

    // H2) 退避/l1 探测中遇到源暂停 → 全清（level 0, probe_fails 0），之后 ProbeFailNow 无效
    LowfpsGovernor g2;
    g2.UpdateGuard(0.0, 50.0);
    LowfpsWindow w;
    w.pairs = 40; w.frames = 90; w.dropped = 60; w.win_sec = 2.0; w.src_fps = 50.0;
    w.display_hz = 120.0; w.presblk_ms = 0.0; w.steps_ms = 48.0; w.out_fps = 45.0;
    g2.ObserveWindow(2.0, w);  // → level2
    g2.BeginProbe(4.52);        // → level1 probe
    check(g2.backoff_level == 1 && g2.backoff_probe, "H2: probe setup");
    check(g2.ObserveSourcePause(5.0, 407.9, 400.7), "H2: source pause during probe");
    check(g2.backoff_level == 0 && g2.backoff_probe_fails == 0 && !g2.backoff_probe,
          "H2: source pause clears level2/probe_fails streak");
    check(!g2.ProbeFailNow(5.01), "H2: ProbeFailNow after pause is no-op");

    // H3) 真低帧（42fps，acq 15–30ms，pair 40–60ms）不能判 pause → 原 pair 级退避仍触发
    LowfpsGovernor g3;
    g3.UpdateGuard(0.0, 42.0);
    const double acqs[] = {15.0, 20.0, 30.0};
    for (double a : acqs) {
      check(!g3.IsSourcePausePair(45.0, a), "H3: true-lowfps acq 15–30ms must NOT be source pause");
    }
    check(!g3.IsSourcePausePair(60.0, 30.0), "H3: acq<200ms / <80% pair is not pause");
    check(!g3.ObserveSourcePause(0.1, 50.0, 20.0), "H3: ObserveSourcePause false for lowfps");
    const int why3 = g3.ObservePair(0.2, 3, 50.0, 5.0, 20.0);
    check((why3 == kBoPairAcq || why3 == kBoPairWall) && g3.backoff_level == 1,
          "H3: true lowfps pair still → level1");

    // H4) 阈值边界 & env 关闭（XMX_SRCPAUSE_RECOVER=0 = 旧行为）
    LowfpsGovernor g4;
    g4.cfg.srcpause_recover = false;
    check(!g4.IsSourcePausePair(407.9, 400.7), "H4: switch off → incident pair not pause");
    check(!g4.ObserveSourcePause(0.2, 407.9, 400.7), "H4: switch off → ObserveSourcePause false");
    g4.UpdateGuard(0.0, 52.0);
    g4.Decide(0.0, 1000.0 / 52.0, 52.0, D);
    const int why4 = g4.ObservePair(0.2, 3, 407.9, 0.0, 400.7);
    check(why4 == kBoPairWall && g4.backoff_level == 1, "H4: switch off → old pair-wall trigger intact");
    LowfpsGovernor g5;
    check(g5.IsSourcePausePair(407.9, 400.7) && g5.IsSourcePausePair(400.0, 320.0),
          "H4: acq>200 and >=80% pair → pause");
    check(!g5.IsSourcePausePair(407.9, 200.0) && !g5.IsSourcePausePair(500.0, 250.0),
          "H4: acq==200 or acq<80% → not pause");
    check(!g5.IsSourcePausePair(20.0, 18.0), "H4: normal 20ms pair, acq 18 → not pause");

    // H5) [srcgap] 离群规则：52fps 菜单 275ms 空档 → pause；稳态 4fps 250ms 空档 → 不算暂停
    LowfpsGovernor g6;
    check(g6.IsSourceGapPause(275.0, 19.1, 150.0), "H5: 275ms gap vs steady 19ms → pause");
    check(!g6.IsSourceGapPause(250.0, 250.0, 150.0), "H5: steady 4fps 250ms gap → not pause");
    check(!g6.IsSourceGapPause(140.0, 0.0, 150.0), "H5: <150ms gap → not pause");
    check(g6.IsSourceGapPause(200.0, 0.0, 150.0), "H5: >150ms gap, no EMA → pause");

    // H6) NoteSourcePause 也清 guard（source pause = restart）
    LowfpsGovernor g7;
    for (int i = 0; i < 400; ++i) g7.UpdateGuard(i * 0.01, 10.0);
    check(g7.guard_on, "H6: guard on at 10fps");
    g7.NoteSourcePause(4.0);
    check(!g7.guard_on && g7.backoff_level == 0, "H6: pause reset clears guard");

    // H7) [srcpause-fix v2] live 23:30:35 实测：开菜单那一下 pair 725.1ms / acq 17.2ms（acq 不主导）
    //     → 单对极端 stall 也算暂停；真低帧 40–60ms pair 不算。
    LowfpsGovernor g8;
    g8.UpdateGuard(0.0, 42.7);
    check(!g8.IsSourcePausePair(725.1, 17.2), "H7: 725.1/acq17.2 is not acq-pause");
    check(g8.IsSourceStallPair(725.1), "H7: pair 725.1ms → extreme stall = source pause");
    check(g8.ObserveSourcePause(0.2, 725.1, 17.2), "H7: ObserveSourcePause catches extreme stall");
    check(g8.backoff_level == 0 && g8.backoff_probe_fails == 0, "H7: extreme stall leaves backoff 0");
    check(!g8.IsSourceStallPair(60.0) && !g8.IsSourceStallPair(120.0),
          "H7: true lowfps pair 40–120ms is not extreme stall");
    LowfpsGovernor g9;
    g9.cfg.srcpause_recover = false;
    check(!g9.IsSourceStallPair(725.1), "H7: switch off → extreme stall not pause");

    fprintf(f, "[H] srcpause: incident (pair 407.9/acq 400.7) → pause, backoff=0; "
               "low-fps (acq 15–30) → level1 intact; extreme stall 725.1/acq 17.2 → pause; "
               "switch off → level1\n");
  }

  // I) [flicker-fix 2026-12-21] XMX_LOWFPS_T_PAIR 默认开 + XMX_LOWFPS_3X_CEIL=90 规则。
  //    ceil: 2×src_EMA < 90（src EMA<45）→ 分数节拍（×3）；≥90（src EMA≥45）→ 固定 2x。
  {
    check(kLowfpsTPairDefault,
          "I: XMX_LOWFPS_T_PAIR must default ON (user-verified flicker fix, live A/B)");
    check(std::fabs(kLowfps3xCeilDefault - 90.0) < 1e-9, "I: XMX_LOWFPS_3X_CEIL default must be 90");
    LowfpsPolicyConfig c;
    LowfpsApply3xCeil(c, kLowfps3xCeilDefault);
    check(std::fabs(c.frac_enter_fps - 45.0) < 1e-9 && std::fabs(c.frac_exit_fps - 45.5) < 1e-9,
          "I: ceil 90 → enter<45.0 fps / exit>=45.5 fps");
    const double keep2x[] = {59.0, 55.0, 50.0, 48.0, 46.0, 45.5, 45.0};
    for (double fps : keep2x) {
      LowfpsGovernor g;
      g.cfg = c;
      g.UpdateGuard(0.0, fps);
      double t = 0.0;
      int bad = 0, three = 0;
      for (int i = 0; i < 240; ++i) {
        const LowfpsDecision d = g.Decide(t, 1000.0 / fps, fps, D);
        if (i >= 60) {
          if (d.frames != 2) ++bad;
          if (d.frames == 3) ++three;
        }
        t += 1000.0 / fps / 1000.0;
      }
      check(bad == 0 && three == 0 && !g.frac_on,
            "I: src EMA >=45 (2x predicted >=90) must stay fixed 2x");
      fprintf(f, "[I2x] src=%5.1f → fixed 2x: bad=%d 3x=%d frac_on=%d (2x predicted %.1f)\n",
              fps, bad, three, (int)g.frac_on, 2.0 * fps);
    }
    {
      LowfpsGovernor g;
      g.cfg = c;
      g.UpdateGuard(0.0, 44.0);
      double t = 0.0, sum = 0.0, on_at = -1.0;
      int n = 0, three = 0;
      for (int i = 0; i < 240; ++i) {
        const LowfpsDecision d = g.Decide(t, 1000.0 / 44.0, 44.0, D);
        if (i >= 60) {
          sum += d.frames; ++n;
          if (d.frames == 3) ++three;
        }
        if (g.frac_on && on_at < 0.0) on_at = t;
        t += 0.02;
      }
      const double avg = sum / n;
      check(g.frac_on && on_at >= 0.48 && on_at <= 0.56,
            "I: 44fps (2x=88<90) must enter fractional cadence after ~0.5s (fast enter hold)");
      check(std::fabs(avg - (1000.0 / 44.0) * 0.98 / D) <= 0.02 && three > 0,
            "I: 44fps fractional cadence must fill 117.6fps (2/3)");
      fprintf(f, "[I3x] 44fps → frac_on at %.2fs; avg=%.3f (expect %.3f); 3x pairs=%d\n",
              on_at, avg, (1000.0 / 44.0) * 0.98 / D, three);
    }
    {
      LowfpsGovernor g;
      g.cfg = c;
      g.UpdateGuard(0.0, 44.9);
      double t = 0.0;
      bool prev = g.frac_on;
      int sw = 0;
      for (int i = 0; i < 600; ++i) {
        const double fps = (i % 10 < 5) ? 44.9 : 45.2;
        g.Decide(t, 1000.0 / fps, fps, D);
        if (g.frac_on != prev) {
          ++sw;
          prev = g.frac_on;
        }
        t += 0.02;
      }
      check(sw <= 1, "I: 44.9/45.2 EMA jitter must not oscillate frac (≤1 transition: into frac once)");
      fprintf(f, "[Ihyst] 44.9/45.2 alternating x600 → frac toggles=%d frac_on=%d\n", sw,
              (int)g.frac_on);
    }
    {
      // [flicker-fix] live 00:49 实测：源 EMA（0.8/0.2 每帧）在 45.5 附近抖动 → frac_exit 的 2s hold
      //   攒不满（src EMA 47→50.8→52.7 仍 frac_on=1）。ceil 模式判据改用 τ=1s 慢平滑后应能退出。
      LowfpsGovernor g;
      g.cfg = c;
      g.UpdateGuard(0.0, 44.0);
      double t = 0.0;
      for (int i = 0; i < 100; ++i) {
        g.Decide(t, 1000.0 / 44.0, 44.0, D);
        t += 0.02;
      }
      const bool entered = g.frac_on;
      bool prev = g.frac_on;
      int toggles = 0;
      for (int i = 0; i < 800; ++i) {
        const double f = ((i / 3) % 2) ? 50.0 : 43.0;  // jitter around 46.5 every ~0.12s
        g.Decide(t, 1000.0 / f, f, D);
        if (g.frac_on != prev) {
          ++toggles;
          prev = g.frac_on;
        }
        t += 0.02;
      }
      check(entered, "I: 44fps must enter frac before the smoothing jitter test");
      check(toggles >= 1 && !g.frac_on,
            "I: raw src EMA jitter around 45.5 must still exit frac via the τ=1s slow EMA");
      fprintf(f, "[Islow] 44fps → frac_on; then 43/50 jitter x800 → toggles=%d frac_on=%d\n",
              toggles, (int)g.frac_on);
    }
    {
      LowfpsPolicyConfig c0;
      LowfpsApply3xCeil(c0, 0.0);
      check(std::fabs(c0.frac_enter_fps - 59.5) < 1e-9 &&
                std::fabs(c0.frac_exit_fps - 60.0) < 1e-9,
            "I: ceil=0 must keep legacy enter 59.5 / exit 60");
      LowfpsGovernor g;
      g.cfg = c0;
      g.UpdateGuard(0.0, 50.0);
      double t = 0.0;
      int non2 = 0;
      for (int i = 0; i < 240; ++i) {
        const LowfpsDecision d = g.Decide(t, 0.02, 50.0, D);
        if (i >= 60 && d.frames != 2) ++non2;
        t += 0.02;
      }
      check(g.frac_on && non2 > 0, "I: ceil=0 → 50fps falls back to legacy fractional cadence");
      fprintf(f, "[Ioff] ceil=0 → enter %.1f exit %.1f; 50fps frac_on=%d non2=%d\n",
              c0.frac_enter_fps, c0.frac_exit_fps, (int)g.frac_on, non2);
    }
    fprintf(f, "[I] T_PAIR default ON; 3X_CEIL default 90 (2x predicted >=90 → fixed 2x)\n");
  }

  // J) [flicker-fix 2026-12-21] v11.9 live 高负载启动卡 depth1 的修复：
  //    depth1 慢(20fps) → 1s 窗<20 → present-stall soft reset 500ms → srcgap 300–440ms → srcpause grace 6s
  //    每 4–5s 续期 → 窗级 ObserveWindow 永远被 grace 跳过 → 从不 level2 → 从不 depth3（70s 卡 20fps）。
  //    修：watchdog（逐对 1s 窗 / worker阻塞 / 2s 窗）在 srcpause grace 内也静默（原来只看 2.5s srcgap grace）。
  {
    check(LowfpsStallWatchdogSuppressed(3.0, 2.5, 6.0),
          "J: present-stall watchdog must be silent inside the srcpause grace");
    check(!LowfpsStallWatchdogSuppressed(6.1, 2.5, 6.0),
          "J: watchdog re-arms after the srcpause grace expires");
    // grace 到期后，live 那一窗 (out 40 / src 48 / avg frames 2) 必须照常 severe → level2（→短探测→depth3）。
    LowfpsGovernor g;
    g.UpdateGuard(0.0, 48.0);
    LowfpsWindow w;
    w.pairs = 40; w.frames = 80; w.dropped = 54; w.win_sec = 2.0; w.src_fps = 48.0;
    w.display_hz = 120.0; w.presblk_ms = 0.0; w.steps_ms = 48.0; w.out_fps = 40.0;
    const int why = g.ObserveWindow(10.0, w);
    check(why == kBoWinOut && g.backoff_level == 2,
          "J: high-load low-out window after grace → level2 (then depth3 probe chain)");
    fprintf(f, "[J] watchdog suppressed in grace (t=3<6), re-armed at 6.1; live-like window out40/src48 → why=%d level=%d\n",
            why, g.backoff_level);
  }

  // K) [startup-fast 2026-12-21] 启动卡顿修（live 213148–213291：depth1 20fps → 6s srcpause grace →
  //    2.5→5→10→20s hold 链 → 43.7s 才 depth3 好）。验证两件事：
  //    K1 启动期 severe 窗 → 直接 depth 1→3 + gov.Reset() → 下一对就回 cadence（不是 level2 1x hold）。
  //    K2 depth1 短探测失败 → 切 depth3 后立刻 BeginProbe（不再等 5/10/20s hold）。
  //    K3 轻级窗不算 severe（不触发快路）。
  {
    LowfpsWindow w;
    w.pairs = 40; w.frames = 80; w.dropped = 54; w.win_sec = 2.0; w.src_fps = 48.0;
    w.display_hz = 120.0; w.presblk_ms = 0.0; w.steps_ms = 48.0; w.out_fps = 40.0;
    {
      LowfpsGovernor g;
      g.UpdateGuard(0.0, 48.0);
      const int why = g.ObserveWindow(2.0, w);
      check(LowfpsWindowReasonIsSevere(why) && why == kBoWinOut, "K1: startup severe window reason");
      check(g.backoff_level == 2 && g.backoff_probe_fails == 0, "K1: severe window → level2 base state");
      // main 的 startup-fast 分支：switch_npu_depth3() 成功 → gov.Reset() + stall_reset_due=false。
      g.Reset();
      check(g.backoff_level == 0 && !g.backoff_probe && g.backoff_probe_fails == 0,
            "K1: startup fast cancels the 1x hold (Reset)");
      const LowfpsDecision d = g.Decide(2.01, 1000.0 / 48.0, 48.0, D);
      check(d.drive && !d.backoff && d.frames >= 2,
            "K1: after depth3 switch → cadence immediately (no 1x hold)");
      // stall_reset_due 若留着，下一次进 stall 分支会 ResetSoftKeepBackoff/软复位 —— 由 main 清掉；
      // governor 侧确认 Reset 后不是 probe 状态（ResetSoftKeepBackoff 返回 false → 普通 Reset）。
      check(!g.ResetSoftKeepBackoff(2.02), "K1: no phantom probe failure after startup Reset");
      check(g.backoff_level == 0 && g.backoff_probe_fails == 0, "K1: ResetSoftKeepBackoff after Reset stays clean");
      fprintf(f, "[K1] startup severe window → depth3 shortcut → gov.Reset → cadence next pair (level=%d)\n",
              g.backoff_level);
    }
    {
      LowfpsGovernor g;
      g.UpdateGuard(0.0, 48.0);
      g.ObserveWindow(2.0, w);  // level2 hold 2.5s
      g.BeginProbe(4.52);
      check(g.ProbeFailNow(4.60) && g.backoff_level == 2 && g.backoff_probe_fails == 1 &&
                g.BackoffLeft(4.60) == 5.0,
            "K2: depth1 short probe fail → level2 5s hold");
      g.BeginProbe(4.60);  // [startup-fast] 切 depth3 后立即再探测（不等 hold）
      check(g.backoff_level == 1 && g.backoff_probe && g.BackoffLeft(4.60) == 2.5,
            "K2: after depth 1→3 retry BeginProbe immediately (no 5/10/20s wait)");
      const LowfpsDecision d = g.Decide(7.11, 1000.0 / 48.0, 48.0, D);
      check(d.drive && !d.backoff && g.backoff_level == 0 && g.backoff_probe_fails == 0,
            "K2: depth3 probe survives → cadence resumes, fail streak resets");
      fprintf(f, "[K2] depth1 probe fail → depth3 immediate BeginProbe → survive → level0 (fails=%d)\n",
              g.backoff_probe_fails);
    }
    {
      check(!LowfpsWindowReasonIsSevere(kBoWinDrop) && !LowfpsWindowReasonIsSevere(kBoWinMild) &&
                !LowfpsWindowReasonIsSevere(kBoNone) && !LowfpsWindowReasonIsSevere(kBoWinOut - 1),
            "K3: mild/drop/none reasons must not trigger the startup depth3 fast path");
      LowfpsGovernor g;
      LowfpsWindow wm;
      wm.pairs = 85; wm.frames = 220; wm.dropped = 32; wm.win_sec = 2.029; wm.src_fps = 57.67;
      wm.display_hz = 120.0; wm.presblk_ms = 14.55; wm.steps_ms = 1.32; wm.out_fps = 116.0;
      const int why = g.ObserveWindow(2.029, wm);
      check(why == kBoWinDrop && g.backoff_level == 1 && !LowfpsWindowReasonIsSevere(why),
            "K3: mild window → level1 only (startup fast path must not fire)");
      fprintf(f, "[K3] mild window → why=%d level=%d (not severe → no depth3 shortcut)\n", why,
              g.backoff_level);
    }
  }

  // G) 重放：installed log 62328 螺旋段 / 62525 AUTO=0 段（src=真源到达下界；压力=日志原值）。
  //    NOTE: 重放验证的是「策略响应」（cap/退避/1x），用的是旧行为下观测到的 pairs/out；不是闭环 fps。
  auto replay = [&](const char* name, const LowfpsReplayRow* rows, size_t n) {
    LowfpsGovernor g;
    double t = 0.0;
    uint32_t max_frames = 0;
    int l1 = 0, l2 = 0, frame1 = 0;
    fprintf(f, "\n[replay] %s (%zu windows; src=真源到达下界, presblk/steps/drop/out=日志原值)\n",
            name, n);
    fprintf(f, "  # pairs  src   out  avgPair  pres  steps drop | lvlIn frames why              lvlOut\n");
    for (size_t i = 0; i < n; ++i) {
      const LowfpsReplayRow& r = rows[i];
      g.UpdateGuard(t, r.src_fps);
      const int lvl_in = g.backoff_level;
      const LowfpsDecision d = g.Decide(t, 1000.0 / r.src_fps, r.src_fps, D);
      LowfpsWindow w;
      w.pairs = r.pairs;
      w.dropped = r.drop;
      w.win_sec = r.win_sec;
      w.src_fps = r.src_fps;
      w.display_hz = 120.0;
      w.presblk_ms = r.presblk_ms;
      w.steps_ms = r.steps_ms;
      w.frames = r.pairs * d.frames;
      w.out_fps = r.out_fps;
      t += r.win_sec;
      const int why = g.ObserveWindow(t, w);
      fprintf(f, "%3zu %4u %5.1f %4.0f %7.1f %5.1f %5.1f %4u | %d %5u %-16s %d\n", i + 1, r.pairs,
              r.src_fps, r.out_fps, r.win_sec * 1000.0 / double(r.pairs), r.presblk_ms,
              r.steps_ms, r.drop, lvl_in, d.frames, LowfpsBackoffReasonName(why),
              g.backoff_level);
      if (d.frames > max_frames) max_frames = d.frames;
      if (d.frames >= 5) check(false, "replay: frames must never reach 5–6 (cap=4)");
      if (d.frames == 1) ++frame1;
      if (g.backoff_level == 2) ++l2;
      else if (g.backoff_level == 1) ++l1;
    }
    fprintf(f, "[replay] %s: max_frames=%u (≤4), windows ending level1=%d level2=%d, 1x windows=%d\n",
            name, max_frames, l1, l2, frame1);
    check(max_frames <= 4, "replay: cap must be ≤4 in every window");
    return std::make_pair(l2, frame1);
  };
  {
    const size_t na = sizeof(kReplayCadenceSpiral) / sizeof(kReplayCadenceSpiral[0]);
    const auto ra = replay("62328 低帧节拍螺旋段 (task-50 6x)", kReplayCadenceSpiral, na);
    check(ra.first >= 1, "replay A: must reach level2 (1x) during the spiral");
    check(ra.second >= 3, "replay A: must have ≥3 windows at 1x after spiral triggers");
    const size_t nb = sizeof(kReplayAutoOff) / sizeof(kReplayAutoOff[0]);
    const auto rb = replay("62525 XMX_LOWFPS_AUTO=0 2x 掉队段", kReplayAutoOff, nb);
    check(rb.first >= 1, "replay B: 2x-behind windows must reach level2 (1x)");
  }

  fprintf(f, "\n[lowfps-fix selftest] %s (fails=%d)\n", fails == 0 ? "PASS" : "FAIL", fails);
  fclose(f);
  return fails == 0 ? 0 : 1;
}

// ---- [onex-1x] 1x 原生直通判定（主循环与 --onex-selftest 共用；不碰 GPU/窗口）----
// 覆盖「持续性 1x 选择」：手动 1x（托盘/hotkey/--mult 1）+ XMX_FPS_GUARD_FORCE=1 强制 guard，
// 以及与 v11.3 已有的 level2 退避共用同一原生直通状态机；fg=0 时主循环本来就不采集/渲染。
static bool OnexWantNativeBypass(bool fgOn, int forceMult, int guardForce, int backoffLevel) {
  return fgOn && (forceMult == 1 || guardForce == 1 || backoffLevel == 2);
}

static int RunOnexSelfTest(int argc, wchar_t** argv) {
  std::wstring outPath;
  for (int i = 1; i < argc; ++i) {
    if (wcscmp(argv[i], L"--onex-selftest-out") == 0 && i + 1 < argc) outPath = argv[++i];
  }
  if (outPath.empty()) {
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::wstring p(buf);
    const size_t sl = p.find_last_of(L'\\');
    outPath = (sl == std::wstring::npos ? std::wstring(L".") : p.substr(0, sl)) +
              L"\\onex_selftest.txt";
  }
  FILE* f = nullptr;
  if (_wfopen_s(&f, outPath.c_str(), L"w") != 0 || !f) return 2;
  struct Case { bool fg; int mult; int gf; int lvl; bool want; const char* name; };
  const Case cases[] = {
      {true, 0, -1, 0, false, "auto 2x (normal overlay path)"},
      {true, 2, -1, 0, false, "manual 2x (normal overlay path)"},
      {true, 3, -1, 0, false, "manual 3x (normal overlay path)"},
      {true, 4, -1, 0, false, "manual 4x (normal overlay path)"},
      {true, 1, -1, 0, true, "manual 1x -> native bypass"},
      {true, 0, 1, 0, true, "XMX_FPS_GUARD_FORCE=1 -> native bypass"},
      {true, 2, 1, 0, true, "guard force + mult 2 -> native bypass"},
      {true, 2, -1, 2, true, "backoff level2 -> native bypass (v11.3)"},
      {true, 0, -1, 2, true, "backoff level2 autos -> native bypass"},
      {true, 0, -1, 1, false, "backoff level1 2x probe -> overlay"},
      {true, 4, -1, 0, false, "manual 4x not hijacked by bypass"},
      {true, 0, 0, 0, false, "guard explicitly off"},
      {false, 1, 1, 2, false, "fg=0 idle -> no bypass state machine"},
  };
  int fails = 0;
  for (const Case& c : cases) {
    const bool got = OnexWantNativeBypass(c.fg, c.mult, c.gf, c.lvl);
    const bool ok = got == c.want;
    if (!ok) ++fails;
    fprintf(f, "[onex-selftest] %s fg=%d mult=%d guard_force=%d backoff=%d -> %s (expect %d) | %s\n",
            ok ? "OK  " : "FAIL", c.fg ? 1 : 0, c.mult, c.gf, c.lvl, got ? "native" : "overlay",
            c.want ? 1 : 0, c.name);
  }
  fprintf(f, "\n[onex-selftest] %s (cases=%zu fails=%d)\n", fails == 0 ? "PASS" : "FAIL",
          sizeof(cases) / sizeof(cases[0]), fails);
  fclose(f);
  return fails == 0 ? 0 : 1;
}

static int RunApp(int argc, wchar_t** argv) {
  // [lowfps-cadence] 离线数值自测：在单实例锁/窗口之前处理（可与正在运行的实例并存）。
  for (int i = 1; i < argc; ++i) {
    if (wcscmp(argv[i], L"--cadence-selftest") == 0) return RunCadenceSelfTest(argc, argv);
    if (wcscmp(argv[i], L"--lowfps-selftest") == 0) return RunLowfpsSelfTest(argc, argv);
    if (wcscmp(argv[i], L"--onex-selftest") == 0) return RunOnexSelfTest(argc, argv);
  }
  // 提高系统定时器精度到 1ms：默认 15.6ms 粒度会让 Sleep(1) 实际睡 15.6ms，
  // 采集循环因此被压到 60 次/秒以下，在游戏里会漏帧（表现为“只采到 20 帧”）。
  {
    HMODULE winmm = LoadLibraryW(L"winmm.dll");
    if (winmm) {
      auto fn = reinterpret_cast<UINT(WINAPI*)(UINT)>(
          reinterpret_cast<void*>(GetProcAddress(winmm, "timeBeginPeriod")));
      if (fn) fn(1);
    }
  }
  // 单实例
  // Local\ 命名空间不需要全局特权；Global\ 在低权限下可能创建失败，单实例会失效
  HANDLE once = CreateMutexW(nullptr, FALSE, L"Local\\xmx-framegen-single");
  if (FindWindowW(L"XmxFrameGenOverlay", nullptr) != nullptr ||
      (once && GetLastError() == ERROR_ALREADY_EXISTS)) {
    MessageBoxW(nullptr, L"xmx-framegen 已经在运行了。", L"xmx-framegen", MB_ICONINFORMATION);
    return 0;
  }

  EnableDpiAwareness();
  SetConsoleOutputCP(CP_UTF8);  // Logf 写的是 UTF-8

  Options opt;
  ParseArgs(argc, argv, &opt);

  LoadConfig();
  if (opt.force_mult > 0) g_force_mult = opt.force_mult;
  if (!opt.enable_xmx) g_xmx = false;
  if (opt.no_ifnet) g_ifnet = false;
  if (opt.enable_ifnet) g_ifnet = true;
  if (opt.no_npu) g_npu = false;
  if (opt.enable_npu) g_npu = true;
  if (opt.capture == 1) { g_capture_wgc = true; g_capture_pref_wgc = true; }
  else if (opt.capture == 0) { g_capture_wgc = false; g_capture_pref_wgc = false; }
  if (!opt.window.empty()) g_window_title = opt.window;
  // [auto] 自动跟随前景游戏窗口：默认开；XMX_AUTO_TARGET=0（或 off/false）关，=1 强开（覆盖 config auto=0）。
  g_auto_target = EnvFlag("XMX_AUTO_TARGET", g_auto_target);
  Logf("[auto] 自动跟随前景游戏窗口: %s（候选=可见/非最小化/非我方/非排除 + 全屏或面积≥屏60%%；稳定≥1.0s 才切）",
       g_auto_target ? "开启" : "关闭");
  // [autotarget-fix] 测试可调：WGC 失败窗口的黑名单 TTL（默认 60s）。
  g_autoBadTtlSec = std::clamp(EnvInt("XMX_AUTOTARGET_BAD_TTL_MS", 60000) / 1000.0, 0.5, 600.0);
  if (g_auto_target && !g_capture_wgc) {
    // [autotarget-fix] DDA 模式下 auto-target 不生效（auto_tick 只在 WGC 模式跑）→ 启动时明确提示。
    Logf("[auto] 注意：当前 capture=dda（%s）→ 自动跟随前景游戏只在 WGC 模式生效；"
         "把 config.ini 的 capture 改成 wgc 再重启即可（本修复起不再把回退后的 dda 写回配置）",
         g_capture_pref_wgc ? "配置是 wgc，但本会话 WGC 初始化失败临时回退 DDA"
                            : "配置 capture=dda");
  }
  // [v11.0] 默认低延迟档：XMX_LAT_PRESET 不设 = zero（lag=1 + depth=1）。
  //   XMX_LAT_PRESET=zero   → lag=1 + XMX_NPU_DEPTH 默认 1
  //   XMX_LAT_PRESET=fast   → lag=1 + depth 默认 2（DDA 36.6ms）
  //   XMX_LAT_PRESET=buffered → lag=2 + depth 默认 2（旧默认；DDA 52.4ms）
  // XMX_NPU_DEPTH 若已显式设置仍优先（不覆盖用户值）。
  const char* lp = std::getenv("XMX_LAT_PRESET");
  if (lp == nullptr || lp[0] == '\0') lp = "zero";  // [v11.0] 默认低延迟档
  {
    std::string s(lp);
    for (char& ch : s) if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    int nl = 0;
    const char* nd = "2";
    if (s == "zero" || s == "zerolag" || s == "0") { nl = 1; nd = "1"; }
    else if (s == "fast" || s == "microlag") { nl = 1; nd = "2"; }
    else if (s == "buffered" || s == "smooth" || s == "1f") { nl = 2; nd = "2"; }
    if (nl) {
      g_lag = nl;
      if (!std::getenv("XMX_NPU_DEPTH")) _putenv_s("XMX_NPU_DEPTH", nd);
      Logf("[latency] XMX_LAT_PRESET=%s → lag=%d, XMX_NPU_DEPTH 默认=%s（显式 XMX_NPU_DEPTH 优先）",
           lp, g_lag, nd);
    } else {
      Logf("[latency] 未知 XMX_LAT_PRESET=%s（忽略；可选 zero/fast/buffered）", lp);
    }
  }

  // GUI 子系统没有控制台，日志一律写文件；带 --console 时可以另开一个
  if (!opt.show_console || GetConsoleWindow() == nullptr) {
    if (HWND con = GetConsoleWindow()) ShowWindow(con, SW_HIDE);
    // 控制台藏起来后日志会丢，重定向到 exe 旁边的日志文件
    std::wstring logPath = ConfigPath();
    const size_t slash = logPath.find_last_of(L'\\');
    logPath = logPath.substr(0, slash) + L"\\xmx-framegen.log";
    FILE* redir = nullptr;
    if (_wfopen_s(&redir, logPath.c_str(), L"a") == 0 && redir) {
      _dup2(_fileno(redir), _fileno(stderr));
    }
  }

  ComPtr<IDXGIAdapter1> adapter;
  ComPtr<IDXGIOutput> output;
  int output_count = 0;
  if (!PickAdapter(opt.monitor, &adapter, &output, &output_count)) {
    Logf("[main] 找不到可用的显示适配器");
    MessageBoxW(nullptr, L"找不到可用的显示适配器。", L"xmx-framegen", MB_ICONERROR);
    return 1;
  }
  if (opt.list_only) {
    Logf("[main] 共 %d 个输出，可用 --monitor 0..%d", output_count, output_count - 1);
    return 0;
  }
  if (!output) {
    Logf("[main] 找不到显示器 #%d（共 %d 个），用 --list 查看", opt.monitor, output_count);
    MessageBoxW(nullptr, L"找不到指定的显示器，请先运行 --list 查看可用编号。",
                L"xmx-framegen", MB_ICONERROR);
    return 1;
  }

  const RECT rect = OutputRect(output.Get());
  Logf("[main] 目标输出: %ld,%ld %ldx%ld", rect.left, rect.top, rect.right - rect.left,
       rect.bottom - rect.top);

  HWND target_window = nullptr;
  RECT overlay_rect = rect;

  HWND hwnd = CreateOverlay(overlay_rect);
  if (!hwnd) return 1;
  ShowWindow(hwnd, SW_HIDE);  // 初始化完成后再显示（等待目标窗口时只显示监控面板）

  StatsWindow stats;
  stats.Create(rect.left + 24, rect.top + 24, 430, 190);
  stats.SetVisible(g_stats_on);
  stats.SetText(L"xmx-framegen 启动中...\n等待游戏窗口（标题含 RESIDENT EVIL）…\n请切到游戏窗口（不要最小化）");

  struct HotkeyReg { int id; UINT vk; } regs[] = {{1, 'Q'}, {2, 'F'}, {3, 'S'},
                                                    {10, '1'}, {11, '2'}, {12, '3'}, {13, '4'}, {14, '0'}};
  for (auto& r : regs) {
    if (!RegisterHotKey(hwnd, r.id, MOD_CONTROL | MOD_ALT, r.vk)) {
      Logf("[main] 热键注册失败 id=%d vk=0x%X err=%lu", r.id, r.vk, GetLastError());
    }
  }
  Logf("[main] 热键已注册: Ctrl+Alt+Q 退出, F 插帧, S 监控, 1-4 倍率, 0 复位");
  AddTray(hwnd);
  Logf("[main] 托盘已创建，右键图标可开关；热键见上");

  // WGC 窗口级采集：选目标窗口（找不到就等待；等待期间监控面板/热键/托盘都已可用）
  if (g_capture_wgc) {
    auto try_pick = [&]() -> HWND {
      // [auto] window= 只是「初始提示」：命中就先用它（开局挑选逻辑不变）；
      // 自动模式下匹配不到时继续按当前前景游戏 / 最大游戏候选选，不再死等 window=。
      if (!g_window_title.empty()) {
        if (HWND w = FindTargetWindow(g_window_title)) return w;
        if (!g_auto_target) return nullptr;
      }
      HWND fg = GetForegroundWindow();
      if (g_auto_target) {
        // 自动模式：只认「游戏候选」（排除浏览器/系统 UI/覆盖层等非游戏窗口）；
        // 前景不是游戏（例如刚启动时焦点在 DSH）→ 退到最大的游戏候选窗口。
        if (fg && IsGameWindowCandidate(fg)) return fg;
        return PickGameWindowCandidate();
      }
      // 非自动：保持旧逻辑（前景任意大窗口 → 最大的可见窗口）。
      if (fg && IsWindowVisible(fg) && !IsIconic(fg) && !IsOurWindow(fg) &&
          !IsExcludedWindow(fg)) {
        const RECT r = VisibleWindowRect(fg);
        if ((long long)(r.right - r.left) * (r.bottom - r.top) >= 640 * 360) return fg;
      }
      return PickLargestVisibleWindow();
    };
    target_window = try_pick();
    LogWindowCandidates();
    if (!target_window) {
      Logf("[main] 还没找到目标窗口（window=%ls），等待 60 秒；期间可看面板/用热键",
           g_window_title.c_str());
      for (int i = 0; i < 300 && !target_window; ++i) {
        Sleep(200);
        MSG wm{};
        while (PeekMessageW(&wm, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&wm);
        target_window = try_pick();
      }
    }
    if (!target_window) {
      Logf("[main] 找不到目标窗口（window=%ls），退回桌面复制采集", g_window_title.c_str());
      g_capture_wgc = false;
    } else {
      overlay_rect = VisibleWindowRect(target_window);
      Logf("[main] WGC 目标窗口: \"%ls\" hwnd=%p rect=%ld,%ld %ldx%ld",
           WindowTitle(target_window).c_str(), (void*)target_window, overlay_rect.left,
           overlay_rect.top, overlay_rect.right - overlay_rect.left,
           overlay_rect.bottom - overlay_rect.top);
      SetWindowPos(hwnd, HWND_TOPMOST, overlay_rect.left, overlay_rect.top,
                   overlay_rect.right - overlay_rect.left, overlay_rect.bottom - overlay_rect.top,
                   SWP_NOACTIVATE);
    }
  }
  // 自检：确认覆盖层真的不吃输入（鼠标 / 触摸 / 笔共用这条命中测试路径）
  {
    const int cx = overlay_rect.left + (overlay_rect.right - overlay_rect.left) / 2;
    const int cy = overlay_rect.top + (overlay_rect.bottom - overlay_rect.top) / 2;
    LRESULT ht = SendMessageW(hwnd, WM_NCHITTEST, 0, MAKELPARAM(cx, cy));
    HWND under = WindowFromPoint(POINT{cx, cy});
    Logf("[main] 输入穿透自检: WM_NCHITTEST=%lld (%s), 命中窗口=%p (overlay=%p)", (long long)ht,
         ht == HTTRANSPARENT ? "HTTRANSPARENT 会穿透" : "!! 会吞输入 !!", (void*)under,
         (void*)hwnd);
    if (under == hwnd) Logf("[main] 警告：屏幕中心命中的仍是覆盖层，输入会被挡住");
  }

  DXGI_ADAPTER_DESC1 adesc{};
  adapter->GetDesc1(&adesc);

  Capture capture;
  capture.set_skip_copy(g_skip_copy);
  capture.set_skip_mutex(g_skip_mutex);
  capture.set_plain_copy(g_plain_copy);
  bool capture_ok = false;
  if (g_capture_wgc && target_window) {
    if (capture.InitWgc(adapter.Get(), target_window)) {
      capture_ok = true;
      g_autoLastGoodTarget = target_window;  // [autotarget-fix] 记录「上一次好目标」
    } else {
      Logf("[main] WGC 初始化失败，退回桌面复制采集（仅本次运行；config 的 capture 偏好保持 wgc）");
      capture.Shutdown();  // [resize] 清掉 InitWgc 失败时留下的半成品（否则旧 WGC 会话/设备会带到 DDA 路径）
    }
  }
  if (!capture_ok) {
    g_capture_wgc = false;
    if (!capture.Init(adapter.Get(), output.Get(), static_cast<UINT>(opt.monitor))) {
      Logf("[main] 采集初始化失败");
      return 1;
    }
    // 退回桌面复制：覆盖层恢复为整块显示器
    overlay_rect = rect;
    SetWindowPos(hwnd, HWND_TOPMOST, rect.left, rect.top, rect.right - rect.left,
                 rect.bottom - rect.top, SWP_NOACTIVATE);
  } else {
    // 覆盖层改成 WGC 帧尺寸，并叠在目标窗口上
    const RECT wr = VisibleWindowRect(target_window);
    SetWindowPos(hwnd, HWND_TOPMOST, wr.left, wr.top, static_cast<int>(capture.width()),
                 static_cast<int>(capture.height()), SWP_NOACTIVATE);
    overlay_rect = {wr.left, wr.top, wr.left + static_cast<LONG>(capture.width()),
                    wr.top + static_cast<LONG>(capture.height())};
    Logf("[main] 覆盖层调整为 %ux%u @ %ld,%ld", capture.width(), capture.height(), wr.left,
         wr.top);
  }

  if (capture.zero_copy()) {
    // 零拷贝持有帧直到渲染完：池里要给 WGC 留空闲缓冲，lag 不能超过 纹理数-2
    const int max_lag = capture.texture_count() - 2;
    if (g_lag > max_lag) {
      g_lag = max_lag < 1 ? 1 : max_lag;
      Logf("[main] 零拷贝: 池纹理 %d 张，lag 降到 %d", capture.texture_count(), g_lag);
    }
  }

  Renderer renderer;
  SetWindowPos(stats.hwnd(), HWND_TOPMOST, overlay_rect.left + 24, overlay_rect.top + 24, 0, 0,
               SWP_NOSIZE | SWP_NOACTIVATE);
  // hide=1 必须在这里也生效：之前无条件 ShowWindow，--hide 测试变成 no-op
  if (g_fg_on && !g_diag && !g_hide_overlay) ShowWindow(hwnd, SW_SHOWNOACTIVATE);
  RendererConfig cfg{};
  cfg.hwnd = hwnd;
  cfg.width = capture.width();
  cfg.height = capture.height();
  FillCaptureCfg(cfg, capture);
  cfg.adapter_luid = adesc.AdapterLuid;
  cfg.enable_xmx = g_xmx;
  cfg.enable_ifnet = g_ifnet;
  cfg.enable_npu = g_npu;
  cfg.capture_lag = g_lag;  // NPU 异步流水线深度上限 = 10 - lag（避免 pending 槽撞上采集槽）
  cfg.present_mode = g_present;
  if (opt.synth_t > 0.0f) cfg.synth_t = opt.synth_t;  // --synth-t 固定基值；0 = 纯自适应
  if (!renderer.Init(cfg)) {
    Logf("[main] 渲染初始化失败");
    return 1;
  }

  int display_hz = 0;
  {
    HDC dc = GetDC(nullptr);
    if (dc) {
      display_hz = GetDeviceCaps(dc, VREFRESH);
      ReleaseDC(nullptr, dc);
    }
  }
  if (display_hz < 30) display_hz = 60;
  Logf("[main] 运行中：Ctrl+Alt+Q 退出。XMX=%s  IFRNet=%s(%s)  刷新率=%dHz  倍率=%s",
       renderer.xmx_active() ? "on" : "off",
       renderer.ifnet_active() ? "on" : "off",
       renderer.ifnet_active()
           ? (renderer.ifnet_rife()
                  ? (renderer.ifnet_rife_npu() ? "RIFE-NPU" : "RIFE-GPU")
                  : (renderer.ifnet_npu() ? "NPU" : "GPU/XMX"))
           : "块匹配",
       display_hz,
       g_force_mult > 0 ? "手动" : "自适应(刷新率/源帧率)");

  // ---- [lowfps-fix / task-51] 帧节奏 / 防螺旋开关（环境变量；默认即推荐值）----
  //   XMX_LOWFPS_AUTO=0        关低帧自适应分数节拍 → 回旧 v9 公式 round(显示/源) clamp 1..4；
  //                            默认为开：Bresenham 分数累计器按**真源到达间隔**算 frames（cap 2..4）
  //   XMX_LOWFPS_CAP=2..4      新节拍frames 硬上限（默认 4 = Renderer::kMaxPresentFrames）
  //   XMX_LOWFPS_SRC_GATE=0    关「按真源 EMA 分档 cap」（≥30→cap，22–30→3，<22→2）
  //   XMX_LOWFPS_BACKOFF=1     开「压力退避」（presblk/pair wall/acquire/GPU 步骤/drain 丢帧/输出不达标
  //                            → level1 frames=2；严重/持续 → level2 1x；2.5s 迟滞逐级恢复）
  //                            **默认关（2026-12-18 实测）：1x 并不省时间（pair 23.5→24.4ms）只把输出砍半
  //                            （85→41fps），bad 窗反而由退避自己造成**；开着压力退避 → bad 9–11/12 窗，
  //                            关掉 → 0–4/12 窗（out 中位 88–92）。<12fps 的真·低帧 guard 仍默认开。
  //   XMX_FPS_GUARD=0|1        低帧 guard（默认开：真源 EMA<12fps 持续 2s → 1x，≥18 持续 2s → 恢复）
  //   XMX_FPS_GUARD_FORCE=1/0  强制直通 / 强制关（A/B 验证直通路径用）
  //   XMX_T_MODE=0|3           [view-motion] t 策略（仅旧路径/固定倍率）：3=等速 t=1-D/T̄（默认）
  //                            低帧分数节拍路径固定用 t_i=i*D/dt（60fps 时与 t_mode=3 相同）
  //   XMX_LOWFPS_TRACE=1       每个低帧节拍对打一行 [lowfps-trace]（dt→frames→t 序列，验证用）
  //   测试专用（不写 config）：XMX_LOWFPS_TEST_DT_MS=N 强制 cadence 的 dt（模拟低帧）；
  //                            XMX_LOWFPS_TEST_EMA= N 强制 governor 用的真源 EMA（测 guard/分档）。
  struct PacingOpts {
    bool guard = true;
    int guard_force = -1;
    int t_mode = 3;
    bool lowfps_auto = true;
    bool lowfps_trace = false;
    bool lowfps_t_pair = false;  // [flicker-fix] 分数节拍 t 用「对周期 EMA」而不是源到达 EMA（A/B；默认关）
    uint32_t lowfps_cap = 4;
    bool lowfps_gate = true;
    bool lowfps_backoff = false;
    double test_dt_ms = 0.0;
    double test_ema_fps = 0.0;
  } pacing;
  {
    pacing.guard = EnvFlag("XMX_FPS_GUARD", true);
    pacing.guard_force = EnvInt("XMX_FPS_GUARD_FORCE", -1);
    pacing.t_mode = EnvInt("XMX_T_MODE", 3) == 0 ? 0 : 3;  // 只留 0（旧）与 3（默认）
    pacing.lowfps_auto = EnvFlag("XMX_LOWFPS_AUTO", true);
    pacing.lowfps_trace = EnvFlag("XMX_LOWFPS_TRACE", false);
    pacing.lowfps_t_pair = EnvFlag("XMX_LOWFPS_T_PAIR", kLowfpsTPairDefault);
    pacing.lowfps_cap = static_cast<uint32_t>(std::clamp(
        EnvInt("XMX_LOWFPS_CAP", static_cast<int>(Renderer::kMaxPresentFrames)), 2,
        static_cast<int>(Renderer::kMaxPresentFrames)));
    pacing.lowfps_gate = EnvFlag("XMX_LOWFPS_SRC_GATE", true);
    // [re9-degrade 2026-12-20] 默认开：v11.1 zero 档下 RE9 GPU 饱和时 1x 远便宜于 2x
    //   （实测 1x 0.14ms/对、源帧回 60fps；2x 时 CB1wait ~43ms、out 43）。旧 StellarBlade
    //   「1x 不省时间」的结论不适用于 v11 的 RIFE-NPU zero 路径。仍可 XMX_LOWFPS_BACKOFF=0 回旧。
    pacing.lowfps_backoff = EnvFlag("XMX_LOWFPS_BACKOFF", true);
    pacing.test_dt_ms = EnvDouble("XMX_LOWFPS_TEST_DT_MS", 0.0);
    pacing.test_ema_fps = EnvDouble("XMX_LOWFPS_TEST_EMA", 0.0);
    Logf("[pacing] t_mode=%d 低帧保护=%d (lo=%.1f hi=%.1f fps, force=%d, 持续=%.1fs) 低帧自适应分数节拍=%d (2..%u frames) cap=%u gate=%d backoff=%d",
         pacing.t_mode, pacing.guard ? 1 : 0, kGuardLo, kGuardHi, pacing.guard_force, kGuardHoldSec,
         pacing.lowfps_auto ? 1 : 0, Renderer::kMaxPresentFrames, pacing.lowfps_cap,
         pacing.lowfps_gate ? 1 : 0, pacing.lowfps_backoff ? 1 : 0);
    if (pacing.lowfps_auto) {
      Logf("[lowfps] 分数节拍开启(防螺旋)：dt=真源到达间隔EMA; acc+=dt/D, n=floor(acc) clamp [2,%u] "
           "(真源EMA分档 cap: >=%.0f→%u, %.0f-%.0f→3, <%.0f→2); 压力退避/guard; D=%.3f ms @%dHz | "
           "XMX_LOWFPS_AUTO=0 回旧",
           pacing.lowfps_cap, 30.0, pacing.lowfps_cap, 22.0, 30.0, 22.0,
           1000.0 / static_cast<double>(display_hz), display_hz);
    }
  }
  renderer.set_t_mode(pacing.t_mode);
  // [lowfps-fix] 防螺旋 governor：真源分档 cap + guard + 压力退避（纯逻辑，--lowfps-selftest 共用）
  LowfpsGovernor gov;
  {
    gov.cfg.base_cap = pacing.lowfps_cap;
    gov.cfg.gate_by_source = pacing.lowfps_gate;
    gov.cfg.guard_enabled = pacing.guard;
    gov.cfg.guard_forced_on = pacing.guard_force == 1;
    gov.cfg.guard_forced_off = pacing.guard_force == 0;
    // AUTO=0 回旧：guard 用 v9 的 15/18.5 阈值，并按旧口径（帧数公式）跑；AUTO=1：12/18 + 2s。
    gov.cfg.guard_lo = pacing.lowfps_auto ? kGuardLo : 15.0;
    gov.cfg.guard_hi = pacing.lowfps_auto ? kGuardHi : 18.5;
    gov.cfg.guard_hold_s = kGuardHoldSec;
    gov.cfg.backoff_enabled = pacing.lowfps_auto && pacing.lowfps_backoff;
    gov.cfg.backoff_hold_s = 2.5;
    // [re9-degrade] 2x 探测失败 → 下一次 1x 保持时间翻倍（2.5→5→10→20s 封顶）
    gov.cfg.backoff_escalate = EnvFlag("XMX_LOWFPS_BACKOFF_ESCALATE", true);
    gov.cfg.backoff_hold_max_s = std::max(2.5, EnvDouble("XMX_LOWFPS_BACKOFF_MAX_S", 20.0));
    // [srcpause-fix] 源暂停（菜单/加载等不出新帧）≠ GPU 压力：acq 等图极大 → 清退避 streak 回正常。
    gov.cfg.srcpause_recover = EnvFlag("XMX_SRCPAUSE_RECOVER", true);
    gov.cfg.srcpause_acq_ms = std::max(1.0, EnvDouble("XMX_SRCPAUSE_ACQ_MS", 200.0));
    gov.cfg.srcpause_acq_frac = std::clamp(EnvDouble("XMX_SRCPAUSE_ACQ_FRAC", 0.8), 0.1, 1.0);
    gov.cfg.srcpause_stall_ms = std::max(1.0, EnvDouble("XMX_SRCPAUSE_STALL_MS", 200.0));
    Logf("[pacing] 源暂停恢复=%d（acq>%.0fms 且 ≥%.2f×pair，或 pair>%.0fms 极端 stall → 视为暂停、清退避；XMX_SRCPAUSE_RECOVER=0 回旧）",
         gov.cfg.srcpause_recover ? 1 : 0, gov.cfg.srcpause_acq_ms, gov.cfg.srcpause_acq_frac,
         gov.cfg.srcpause_stall_ms);
    // [pace-smooth 2026-12-19] 48–60fps 纳入分数节拍（目标 120Hz）。默认 enter<59.5 / exit>=60.0 /
    //   fixed2 安全区 EMA 门 59.5。XMX_PACE_FRAC_MIN_FPS=N（1..60）设门槛做 A/B；=0 还原 v10.9
    //   旧行为（enter 46 / exit 50 / 近 2x 区一律固定 2x）。--lowfps-selftest 可用 g.cfg 直接测。
    {
      const double pf = EnvDouble("XMX_PACE_FRAC_MIN_FPS", 59.5);
      if (pf <= 0.0) {
        gov.cfg.frac_enter_fps = 46.0;
        gov.cfg.frac_exit_fps = 50.0;
        gov.cfg.frac_fixed2_min_fps = 0.0;  // 0 → 近 2x 区一律固定 2x（旧行为）
      } else {
        gov.cfg.frac_enter_fps = pf;
        gov.cfg.frac_exit_fps = std::min(100.0, pf + 0.5);
        gov.cfg.frac_fixed2_min_fps = pf;
      }
      Logf("[pacing] 近2x分数节拍: enter<%.1f fps / exit>=%.1f fps (hold %.1fs/%.1fs) | fixed2 EMA门=%.1f fps | XMX_PACE_FRAC_MIN_FPS=%s",
           gov.cfg.frac_enter_fps, gov.cfg.frac_exit_fps, gov.cfg.frac_enter_hold_s,
           gov.cfg.frac_exit_hold_s, gov.cfg.frac_fixed2_min_fps,
           pf <= 0.0 ? "0(旧行为)" : (pf == 59.5 ? "默认59.5" : "自定义"));
    }
    // [flicker-fix 2026-12-21] XMX_LOWFPS_3X_CEIL（默认 90）：2×src_EMA≥90 → 固定 2x；<90 才用分数节拍（×3）。
    //   判据是「2×源 EMA 的预测输出」不是切换后的 out；+0.5fps 滞回 + 既有 0.8s/2s hold 防抖。0 = 关（回旧门槛）。
    {
      const double c3 = EnvDouble("XMX_LOWFPS_3X_CEIL", kLowfps3xCeilDefault);
      LowfpsApply3xCeil(gov.cfg, c3);
      Logf("[pacing] 3x ceiling=%.1f fps（2×src_EMA<ceil 才分数节拍；≥ → 固定 2x）→ enter<%.1f / exit>=%.1f fps | slowτ=%.1fs hold=%.1f/%.1fs | XMX_LOWFPS_3X_CEIL 可调，0=关",
           c3, gov.cfg.frac_enter_fps, gov.cfg.frac_exit_fps, gov.cfg.frac_src_tau_s,
           gov.cfg.frac_enter_hold_s, gov.cfg.frac_exit_hold_s);
    }
    // [pace-smooth] 目标余量 A/B：XMX_PACE_HEADROOM（默认 0.98 → 目标 117.6fps）。调低（如 0.94）
    //   给 FIFO/queue_mu_ 更多松弛，看能否减少等锁/等图停顿时被 drain 掉的帧。
    {
      const double ph = EnvDouble("XMX_PACE_HEADROOM", gov.cfg.cadence_headroom);
      gov.cfg.cadence_headroom = std::clamp(ph, 0.5, 1.0);
      Logf("[pacing] 分数节拍 headroom=%.3f → 目标 %.1f fps @%dHz | XMX_PACE_HEADROOM 可调",
           gov.cfg.cadence_headroom, gov.cfg.cadence_headroom * display_hz, display_hz);
    }
  }
  if (g_bench) {
    renderer.BenchIfnet(5);
    renderer.Shutdown();
    Shell_NotifyIconW(NIM_DELETE, &g_nid);
    stats.Destroy();
    if (once) CloseHandle(once);
    DestroyWindow(hwnd);
    return 0;
  }

  double ema_dt = 1.0 / 60.0;
  double last_capture = 0.0;
  double stat_t0 = 0.0;
  uint64_t stat_g = 0;
  uint32_t last_frames = 2;
  uint32_t frames = 2;          // 当前倍率（按源帧率自适应）
  uint64_t lastAttempts = 0;
  uint64_t lastGrabbed = 0;
  uint64_t lastRawNew = 0;   // 审计：DDA AcquireNextFrame 真拿到新画面的次数
  double lastCopyWait = 0.0;
  uint32_t pipeK = 0;
  bool pending[Capture::kSlots] = {};
  uint32_t frame_tex[Capture::kSlots] = {};     // 零拷贝：槽对应的池纹理下标
  // 零拷贝：待释放的池纹理（渲染完成后归还帧池；非阻塞检查，避免等刚提交的渲染造成卡顿）
  // [rel-fix 2026-12-18] rel 列表 4→8：GPU 饱和时 present fence 迟迟不完成 → rel 老是顶到 4 →
  // 下面的「强制回收」块 `WaitFence + while(!TryRetirePresent) Sleep(0)` 未计入 [loop other]，
  // 实测 48–70 次/2s × ~20ms = 1160ms/2s → 30–45fps 的正反馈（这就是「帧稳不住」的直接原因）。
  // 扩到 8 让在途 present 条目能自然退掉。WGC 池保持 10 张（[pool-10-hotfix]：渲染器只导入
  // Capture::kSlots=10 张，池 >10 会让 idx 10/11 静默绑 stale 纹理 = 画面错帧；非阻塞回收
  // 生效后 rel 不再顶格，held 实测 1–4，10 张有余量）。
  uint32_t rel_tex[8] = {};
  uint32_t rel_slot[8] = {};
  int rel_n = 0;
  // [opt-gpuwork] prev 直采（XMX_PREV_DIRECT，默认开；=0 回旧的全屏 prev 拷贝）：
  //   prev_hold_tex = 上一对渲染帧的 WGC 池纹理；本对的 uPrev 直接绑它、并保活到本对 present
  //   fence 完成（把它的 rel_slot 改成消费它的那一对 r）。rel 循环跳过它，不许提前 ReleaseTexture。
  int prev_hold_tex = -1;
  static const bool prev_direct_on = EnvFlag("XMX_PREV_DIRECT", true);
  double sumFence = 0, sumCopy = 0, sumRender = 0, sumGrab = 0;
  // [opt7] main-loop 时间归因（诊断用；[loop2]）：每 2s 窗各段合计
  double sumSleep1 = 0, sumRel = 0, sumSpin = 0, sumZ = 0, sumStat = 0, sumPeek = 0, sum2s = 0,
         sumIter = 0;
  double sumFenceGrab = 0, sumFenceRender = 0;   // 审计：区分「抓前等槽 c」/「渲前等槽 r」
  uint32_t nFenceGrab = 0, nFenceRender = 0;
  // [cap-eff] 事件驱动等待统计（XMX_WGC_EVENT=1 时用 MsgWaitForMultipleObjectsEx 等 FrameArrived）
  double sumEvWait = 0;
  uint32_t nEvWait = 0;
  const int wgc_wait_ms = EnvInt("XMX_WGC_WAIT_MS", 1);
  uint32_t loopCount = 0;
  uint64_t lastTimeouts = 0, lastNoFrame = 0;
  // [lat] 延迟打点：WGC 源帧 SystemRelativeTime → 本对 RenderPair 返回（present 已发出）
  double lat_sum = 0.0, lat_max = 0.0;
  uint32_t lat_n = 0;
  // [opt-p0] 源帧时间戳按槽快照（Grab 成功时记；pair r 的 src_ts 随 RenderPair 进 pending，Finish 直接用）
  INT64 frame_src_ts[Capture::kSlots] = {};
  // [lowfps-fix] 低帧保护状态由 LowfpsGovernor 管（gov.guard_on / 计时）；这里只留窗口计数。
  bool lowfps_guard_on = false;
  uint32_t guard_sw_on = 0, guard_sw_off = 0;
  uint32_t guard_win_pairs = 0;
  // [lowfps-fix] 防螺旋 governor 状态别名（兼容旧引用：lowfps_cad == gov.cad）
  LowfpsCadence& lowfps_cad = gov.cad;
  // [lowfps-fix] 窗口诊断：span（渲染帧 ts 差）/ 退避
  uint32_t lowfps_win_span_n = 0;
  double lowfps_win_span_sum = 0.0;
  uint32_t lowfps_backoff_events = 0;  // 累计退避触发（日志用）
  // [lowfps-cadence] 低帧自适应分数节拍状态 + 每 2s 窗统计（验证用）
  uint32_t lowfps_hist[Renderer::kMaxPresentFrames + 1] = {};  // 本窗 frames 分布（下标=frames）
  uint32_t lowfps_win_n = 0;       // 本窗实际渲染的对数
  uint32_t lowfps_win_frames = 0;  // 本窗实际输出帧数合计（Σframes）
  uint32_t lowfps_drive_n = 0;     // 本窗走分数节拍的对数（auto 且未 guard/未强制）
  double lowfps_win_dt_sum = 0.0;  // 本窗分数节拍 dt 合计
  double lowfps_last_dt = 0.0;     // 末对 dt（分数节拍）
  double lowfps_last_acc = 0.0;    // 末对 acc（Step 后的余数）
  uint32_t lowfps_last_frames = 0; // 末对 frames（分数节拍）
  uint32_t lowfps_last_cap = Renderer::kMaxPresentFrames;  // 末对生效 cap（日志）
  int last_seen_mult = g_force_mult;  // 热键改倍率 → 清分数节拍余数
  INT64 last_rendered_src_ts = 0;  // 上一对渲染的 cur 源帧时间戳（算真实源间隔 / prev 槽校验）
  int last_rendered_slot = -1;
  double ema_pair_ms = 0.0, last_pair_wall = 0.0;  // [view-motion] RenderPair 调用间隔 EMA（mode 3 等速 t 用）
  // [opt-p0] [grab] gap（源帧时间戳→Grab 完成）窗口统计 + drain 计数基准
  double grab_gap_sum = 0.0, grab_gap_max = 0.0, grab_gap_min = 0.0;
  uint32_t grab_gap_n = 0;
  uint64_t lastDrainDropped = 0, lastDrainEvents = 0;
  float last_flow = 0, last_refine = 0, last_render = 0;
  float disp_fence = 0, disp_copy = 0, disp_render = 0, disp_grab = 0;
  uint64_t disp_to = 0, disp_nf = 0;
  double last_stats = 0.0;

  auto update_stats = [&](double src_fps) {
    std::wstring t;
    wchar_t buf[512];
    if (!g_fg_on) {
      t = L"xmx-framegen  OFF\n(Ctrl+Alt+F 开启; 1-4 切倍率; Q 退出)";
    } else {
      // NPU 模式下这三项的真实含义：npuin | prevcopy | epoch（不再是 光流|XMX|合成）。
      wchar_t perf[128];
      if (renderer.ifnet_npu()) {
        swprintf_s(perf, L"npuin %.2f  prevcopy %.2f  epoch %.2f ms\n", last_flow, last_refine,
                   last_render);
      } else {
        swprintf_s(perf, L"光流 %.2f  XMX %.2f  合成 %.2f ms\n", last_flow, last_refine,
                   last_render);
      }
      // [v10.14] 面板「采集」改用真源到达 EMA（原来用 0.5s 窗内抓帧计数 → 读数天然过山车
      //   + 被 drain 拉低；真源 EMA 更平滑、也反映游戏真实出帧）。输出 = EMA × 本窗帧数。
      const double src_disp = capture.source_fps() > 0.0 ? capture.source_fps() : src_fps;
      swprintf_s(buf, L"xmx-framegen  ON   倍率 %ux   %ls%s%s   lag %d\n"
                      L"采集 %.1f fps  ->  输出 %.0f fps\n"
                      L"源窗口 %.1f ms (%.1f fps)   源帧累积 %u\n"
                      L"%ls"
                      L"等完成 %.1f  等栅栏 %.1f  渲染 %.1f  采集 %.2f ms\n"
                      L"本窗 无帧 %llu / 掉帧 %llu\n"
                      L"热键 Ctrl+Alt: F 插帧  S 监控  1-4 倍率  0 复位  Q 退出",
                last_frames, g_capture_wgc ? L"WGC" : L"DDA",
                capture.zero_copy() ? L"(零拷贝)" : L"",
                renderer.ifnet_active() ? L" IFRNet" : L"", g_lag, src_disp,
                src_disp * last_frames, capture.source_frame_ms(), capture.source_fps(),
                capture.last_accumulated_frames(), perf, disp_copy, disp_fence, disp_render,
                disp_grab, (unsigned long long)disp_nf,
                (unsigned long long)disp_to);
      t = buf;
    }
    stats.SetText(t);
  };

  double fps_t0 = NowSeconds();
  uint32_t fps_count = 0;

  // ---- [focus-pause] 失焦保护的开关/状态/日志计数 ----
  // XMX_FOCUS_PAUSE 默认开；XMX_FOCUS_PAUSE_MS 默认 500；XMX_FOCUS_TEST=1 强制当作失焦（测试钩子）。
  const bool focus_pause_enabled = EnvFlag("XMX_FOCUS_PAUSE", true);
  const double focus_pause_ms = std::max(0.0, static_cast<double>(EnvInt("XMX_FOCUS_PAUSE_MS", 500)));
  const bool focus_test_force = EnvFlag("XMX_FOCUS_TEST", false);
  bool focus_paused = false;
  double focus_lost_since = 0.0;   // 本轮连续失焦起点（回前台立即清零）
  double focus_pause_t0 = 0.0;     // 本轮暂停起点
  uint32_t focus_pause_count = 0, focus_resume_count = 0;
  INT64 lastSrcGapTs = 0;          // [srcgap] 上一张源帧的 SystemRelativeTime（100ns）
  uint64_t lastFgSignals = 0, lastFgAttempts = 0;
  double lastFocusLogT = 0.0;
  // 清掉失焦/暂停期间积累的帧时序、统计窗、低帧节拍、guard/退避状态（暂停进入 & 回前台恢复时调用）。
  // 其余累计计数（暂停/恢复次数、guard 切换总数、退避事件总数）保留作诊断。
  auto focus_reset_runtime = [&](double tNow, bool keep_gpu_backoff = false) {
    renderer.ResetHistory();
    prev_hold_tex = -1;
    // [re9-degrade] present-stall 软复位保留 GPU 饱和退避（level2 / 2x 探测失败 streak）：
    //   不发散回 2.5s 起步。普通失焦/回前台/重建仍走 gov.Reset()。
    if (keep_gpu_backoff && gov.ResetSoftKeepBackoff(tNow)) {
      Logf("[lowfps] 软复位保留 GPU 饱和退避: level=%d 探测失败=%d 剩余=%.1fs（不清回 2.5s）",
           gov.backoff_level, gov.backoff_probe_fails, gov.BackoffLeft(tNow));
    } else {
      gov.Reset();
    }
    lowfps_guard_on = false;
    guard_win_pairs = 0;
    lowfps_win_span_n = 0;
    lowfps_win_span_sum = 0.0;
    for (auto& h : lowfps_hist) h = 0;
    lowfps_win_n = lowfps_win_frames = lowfps_drive_n = 0;
    lowfps_win_dt_sum = 0.0;
    lowfps_last_dt = 0.0;
    lowfps_last_acc = 0.0;
    last_rendered_src_ts = 0;
    last_rendered_slot = -1;
    ema_pair_ms = 0.0;
    last_pair_wall = 0.0;
    last_capture = 0.0;
    ema_dt = 1.0 / double(display_hz);
    fps_t0 = tNow;
    fps_count = 0;
    stat_t0 = 0.0;
    stat_g = 0;
    lat_sum = lat_max = 0.0;
    lat_n = 0;
    grab_gap_sum = grab_gap_max = grab_gap_min = 0.0;
    grab_gap_n = 0;
    lastDrainDropped = capture.drain_dropped();
    lastDrainEvents = capture.drain_events();
    lastSrcGapTs = 0;
    capture.reset_source_stats();
    sumFence = sumCopy = sumRender = sumGrab = 0.0;
    sumSleep1 = sumRel = sumSpin = sumZ = sumStat = sumPeek = sum2s = sumIter = 0.0;
    sumEvWait = 0.0;
    nEvWait = 0;
    sumFenceGrab = sumFenceRender = 0.0;
    nFenceGrab = nFenceRender = 0;
    loopCount = 0;
    lastAttempts = capture.grab_attempts();
    lastGrabbed = capture.grab_frames();
    lastRawNew = capture.grab_new_frames();
    lastCopyWait = capture.copy_wait_ms();
    lastTimeouts = capture.grab_timeouts();
    lastNoFrame = capture.grab_no_frame();
    last_seen_mult = g_force_mult;
    last_flow = last_refine = last_render = 0;
    disp_fence = disp_copy = disp_render = disp_grab = 0;
    disp_to = disp_nf = 0;
  };

  // ---- [resize] 窗口尺寸/无边框切换 → 重建 WGC 采集 + 渲染器 + 覆盖层 ----
  // 旧逻辑：0.5s 跟随块只跟 left/top，宽高仍用初始化时的 capture.width()/height()；WGC 帧池也按旧尺寸建
  // → 窗口 1282×759 → 1920×1080 后采集/覆盖层都不跟随。这里做完整重建：
  // renderer.Shutdown → capture.Shutdown → InitWgc（重试）→ 新 cfg 宽高/FillCaptureCfg →
  // renderer.Init → overlay SetWindowPos 到新 wr（位置+尺寸）+ overlay_rect + stats 位置 →
  // 重置主循环状态（pending/rel/pipeK/帧率统计/ema/lat...）+ ResetHistory。
  double lastResizeT = 0.0;   // 上次重建时刻（限频：拖动窗口时别每 0.5s 反复重建）
  // [resize] 同一窗口尺寸已连续重建次数 + 对应窗口尺寸：重建后 capture 尺寸仍与窗口不等
  // （极端情况：WGC item 尺寸口径与 DWM 扩展边框不同）时最多试 2 次，之后等窗口尺寸再变才重试，
  // 否则会每 1.5s 无限重建（NPU 模式一次重建要重编译模型 ~5s）。初始 0x0 → 首次必定触发。
  int lastRebuildWrW = 0;
  int lastRebuildWrH = 0;
  int sameWrRebuilds = 0;
  // 目标窗口当前是否可安全跟随尺寸：最小化/隐藏时 VisibleWindowRect 可能是 (-32000,-32000) 的假矩形，
  // 据此重建会让 WGC Init 拿不到合理尺寸 → 重试失败 → 误回退 DDA 全屏。等窗口恢复可见后再重建。
  auto targetWindowUsable = [&]() -> bool {
    return target_window && IsWindow(target_window) && IsWindowVisible(target_window) &&
           !IsIconic(target_window) && !IsAutoTargetBlacklisted(target_window);
  };
  // [selftest/调试] XMX_TEST_REBUILD_AT=<秒>[,<秒>...]：到点各强制走一次 rebuild_for_resize
  // （WGC 测试窗口拿不到权限 → DDA 下验证 Shutdown→Init 重入；多个时刻可验证重复重建）
  const double tRunStart = NowSeconds();
  std::vector<double> testRebuildAts;
  if (const char* e = std::getenv("XMX_TEST_REBUILD_AT")) {
    for (const char* p = e; *p;) {
      char* end = nullptr;
      const double v = std::strtod(p, &end);
      if (end == p) {
        ++p;
        continue;
      }
      if (v > 0.0) testRebuildAts.push_back(v);
      p = end;
      while (*p == ',' || *p == ' ' || *p == ';') ++p;
    }
  }
  size_t testRebuildIdx = 0;
  // ---- [toggle-fix] XMX_TOGGLE_TEST_AT=<秒,秒,...>：到点把 g_toggle_fg 置 true ----
  // 与 WM_HOTKEY（OverlayProc → g_toggle_fg=true）同一条路径；用于自动化复现/回归
  // （本机 PostMessage 被 UIPI 拒 err 5，SendInput 也不触发 RegisterHotKey；env 未设时无任何作用）。
  std::vector<double> testToggleAts;
  if (const char* e = std::getenv("XMX_TOGGLE_TEST_AT")) {
    for (const char* p = e; *p;) {
      char* end = nullptr;
      const double v = std::strtod(p, &end);
      if (end == p) {
        ++p;
        continue;
      }
      if (v > 0.0) testToggleAts.push_back(v);
      p = end;
      while (*p == ',' || *p == ' ' || *p == ';') ++p;
    }
    std::sort(testToggleAts.begin(), testToggleAts.end());
  }
  size_t testToggleIdx = 0;
  // [pool-fix] WGC 帧池耗尽自愈状态（见主循环 [!grabbed] 分支）：
  //   连续 ≥1s 耗尽 → rebuild_for_resize（重新 InitWgc 发现纹理）；重建后仍耗尽按 1/2/4/8s 退避，
  //   稳定 Grab 成功 10s 后归零。XMX_TEST_POOL_EXHAUST_AT=<秒> 为一次性假耗尽自测钩子。
  double poolExhaustSince = 0.0;
  double poolHealNextT = 0.0;
  double poolHealLastT = 0.0;
  double poolHealBackoff = 1.0;
  int poolHealN = 0;
  double testPoolExhaustAt = -1.0;
  if (const char* e = std::getenv("XMX_TEST_POOL_EXHAUST_AT")) testPoolExhaustAt = std::atof(e);
  // ---- [auto] 自动跟随状态（提前声明：rebuild_for_resize 的 WGC 失败重选路径也要用到）----
  double autoLastTickT = 0.0;
  HWND autoCand = nullptr;          // 正在观察的前景游戏候选
  double autoCandSince = 0.0;
  double autoBadSince = 0.0;        // 当前 target 连续不可用（最小化/隐藏）的起点
  bool autoWaiting = false;         // 无可用目标：暂停抓帧，等新游戏候选（0.5s 巡检）
  constexpr double kAutoHoldSec = 1.0;      // 前景游戏连续稳定多久才切
  constexpr double kAutoBadGraceSec = 2.0;  // 目标最小化/隐藏多久算失效
  // [autotarget-fix 测试钩子] XMX_AUTOTARGET_TEST_WGC_FAIL=1：rebuild_for_resize 里第一次 InitWgc
  // 假装失败（不真的调 WGC）→ 验证失败→拉黑→重选→回上个好目标/等待候选，不 20 连试、不回退 DDA。
  bool testWgcFailArmed = EnvFlag("XMX_AUTOTARGET_TEST_WGC_FAIL", false);
  auto rebuild_for_resize = [&](const char* why) -> bool {
    const double tRebuildStart = NowSeconds();
    lastResizeT = tRebuildStart;
    RECT wr{};
    if (target_window && IsWindow(target_window)) wr = VisibleWindowRect(target_window);
    const int wrW = static_cast<int>(wr.right - wr.left);
    const int wrH = static_cast<int>(wr.bottom - wr.top);
    if (wrW == lastRebuildWrW && wrH == lastRebuildWrH) {
      ++sameWrRebuilds;
    } else {
      lastRebuildWrW = wrW;
      lastRebuildWrH = wrH;
      sameWrRebuilds = 1;
    }
    Logf("[resize] %s: 采集 %ux%u / 窗口 %dx%d（%s）→ 重建采集+渲染器", why, capture.width(),
         capture.height(), wrW, wrH, g_capture_wgc ? "WGC" : "DDA");
    renderer.Shutdown();
    capture.Shutdown();
    bool ok = false;
    bool ddaFallback = false;
    if (g_capture_wgc) {
      // [autotarget-fix] 不再「同 hwnd 20 连试 → 盲回退 DDA」：18:02 现场里 CreateForWindow
      // 0x80070057 对幽灵窗连败 16+ 次（+ 零拷贝发现 12s）→ 19.40s 后切 DDA 且目标仍是幽灵窗
      // → 失焦暂停，F 也救不回。现在：InitWgc 一次失败 → 立刻拉黑该 hwnd（默认 60s）→ 重新选目标
      //（上次好目标 → 前景合法候选 → 最大合法候选）→ 再试；一次重建最多换 3 个目标（round<4）。
      // 全失败 → 暂停等候选（不切 DDA）；黑名单 TTL 过期后 auto_tick 会再试同一窗口。
      // 每次失败 First Shutdown：清掉 InitWgc/InitZeroCopy 留下的半成品（旧会话/帧池/设备）。
      for (int round = 0; round < 4 && target_window; ++round) {
        if (testWgcFailArmed) {
          testWgcFailArmed = false;
          Logf("[auto][test] XMX_AUTOTARGET_TEST_WGC_FAIL：本次 InitWgc 强制失败 hwnd=%p",
               (void*)target_window);
          ok = false;
        } else {
          ok = capture.InitWgc(adapter.Get(), target_window);
        }
        if (ok) {
          g_autoLastGoodTarget = target_window;
          break;
        }
        capture.Shutdown();
        const unsigned chr = capture.last_create_for_window_hr();
        Logf("[auto] WGC InitWgc 失败 → 拉黑 hwnd=%p \"%ls\"（cls=%ls proc=%ls，CreateForWindow hr=0x%08X，TTL %.0fs）",
             (void*)target_window, WindowTitle(target_window).c_str(),
             WindowClass(target_window).c_str(), ProcessName(target_window).c_str(), chr,
             g_autoBadTtlSec);
        MarkAutoTargetBad(target_window);
        // 重新选目标：① 上一个好目标（还在、仍是合法候选、未被拉黑）
        //             ② 当前前景合法候选        ③ 最大合法候选（候选判定已含黑名单）
        HWND alt = nullptr;
        const char* altWhy = "";
        if (g_autoLastGoodTarget && g_autoLastGoodTarget != target_window &&
            IsGameWindowCandidate(g_autoLastGoodTarget)) {
          alt = g_autoLastGoodTarget;
          altWhy = "回上一个好目标";
        }
        if (!alt) {
          HWND fgNow = GetForegroundWindow();
          if (fgNow && fgNow != target_window && IsGameWindowCandidate(fgNow)) {
            alt = fgNow;
            altWhy = "前景合法候选";
          }
        }
        if (!alt) {
          HWND pk = PickGameWindowCandidate(target_window);
          if (pk) {
            alt = pk;
            altWhy = "最大合法候选";
          }
        }
        if (!alt) break;
        Logf("[auto] WGC 失败后重新选目标（%s）: \"%ls\" cls=%ls proc=%ls hwnd=%p", altWhy,
             WindowTitle(alt).c_str(), WindowClass(alt).c_str(), ProcessName(alt).c_str(),
             (void*)alt);
        target_window = alt;
        // 换目标要清「同尺寸重建」防抖，否则同尺寸目标的 retryBlocked 会挡住重建
        lastRebuildWrW = 0;
        lastRebuildWrH = 0;
        sameWrRebuilds = 0;
        autoCand = nullptr;
        autoCandSince = 0.0;
        autoBadSince = 0.0;
      }
      if (!ok) {
        if (g_auto_target) {
          // 所有候选都不可采集 → 暂停抓帧等候选（auto_tick 0.5s 巡检；TTL 过期后自动重试该窗）
          autoWaiting = true;
          autoCand = nullptr;
          autoCandSince = 0.0;
          autoBadSince = 0.0;
          Logf("[auto] WGC 重建失败：已拉黑本次目标（TTL %.0fs），暂无其他合法候选 → 暂停抓帧等待"
               "（不进入 DDA 回退；耗时 %.2f s）",
               g_autoBadTtlSec, NowSeconds() - tRebuildStart);
          stats.SetText(L"xmx-framegen\n等待游戏窗口…\nWGC 目标不可用（已临时拉黑）\n"
                        L"把游戏切到前台会自动重试（Ctrl+Alt+Q 退出）");
          return false;
        }
        Logf("[resize] WGC 重建失败 → 回退桌面复制采集（DDA；仅本次运行，config 的 capture 偏好保持 wgc）");
        capture.Shutdown();
        g_capture_wgc = false;  // 仅本次运行的临时回退；SaveConfig 写 g_capture_pref_wgc
        ddaFallback = true;
      }
    }
    if (!ok) {
      if (!capture.Init(adapter.Get(), output.Get(), static_cast<UINT>(opt.monitor))) {
        Logf("[resize] DDA 重建也失败");
        return false;
      }
      overlay_rect = rect;
      SetWindowPos(hwnd, HWND_TOPMOST, rect.left, rect.top, rect.right - rect.left,
                   rect.bottom - rect.top, SWP_NOACTIVATE);
      Logf("[resize] 覆盖层恢复全屏 %ldx%ld（%s）", rect.right - rect.left,
           rect.bottom - rect.top, ddaFallback ? "WGC 重建失败→DDA" : "DDA");
    } else {
      const RECT wr2 = VisibleWindowRect(target_window);
      overlay_rect = {wr2.left, wr2.top, wr2.left + static_cast<LONG>(capture.width()),
                      wr2.top + static_cast<LONG>(capture.height())};
      SetWindowPos(hwnd, HWND_TOPMOST, overlay_rect.left, overlay_rect.top,
                   static_cast<int>(capture.width()), static_cast<int>(capture.height()),
                   SWP_NOACTIVATE);
      Logf("[resize] 覆盖层调整为 %ux%u @ %ld,%ld", capture.width(), capture.height(),
           overlay_rect.left, overlay_rect.top);
    }
    SetWindowPos(stats.hwnd(), HWND_TOPMOST, overlay_rect.left + 24, overlay_rect.top + 24, 0, 0,
                 SWP_NOSIZE | SWP_NOACTIVATE);
    if (capture.zero_copy()) {
      const int max_lag = capture.texture_count() - 2;
      if (g_lag > max_lag) {
        g_lag = max_lag < 1 ? 1 : max_lag;
        Logf("[resize] 零拷贝: 池纹理 %d 张，lag 降到 %d", capture.texture_count(), g_lag);
      }
    }
    cfg.width = capture.width();
    cfg.height = capture.height();
    FillCaptureCfg(cfg, capture);
    cfg.capture_lag = g_lag;
    if (!renderer.Init(cfg)) {
      Logf("[resize] 渲染器重建失败");
      return false;
    }
    renderer.ResetHistory();
    prev_hold_tex = -1;  // [opt-gpuwork] 池纹理全部换新（capture.Shutdown）→ 旧 pin 作废
    for (auto& pb : pending) pb = false;
    for (auto& t : frame_tex) t = 0;
    for (auto& t : frame_src_ts) t = 0;
    rel_n = 0;
    pipeK = 0;
    fps_count = 0;
    fps_t0 = NowSeconds();
    ema_dt = 1.0 / double(display_hz);
    last_capture = 0.0;
    stat_t0 = 0.0;
    stat_g = 0;
    lastAttempts = lastGrabbed = lastRawNew = lastTimeouts = lastNoFrame = 0;
    lastCopyWait = 0.0;
    sumFence = sumCopy = sumRender = sumGrab = 0.0;
    sumFenceGrab = sumFenceRender = 0.0;
    nFenceGrab = nFenceRender = 0;
    loopCount = 0;
    last_flow = last_refine = last_render = 0;
    disp_fence = disp_copy = disp_render = disp_grab = 0;
    disp_to = disp_nf = 0;
    last_stats = 0.0;
    lat_sum = lat_max = 0.0;
    lat_n = 0;
    lowfps_guard_on = false;
    guard_sw_on = guard_sw_off = 0;
    guard_win_pairs = 0;
    gov.Reset();
    lowfps_win_span_n = 0;
    lowfps_win_span_sum = 0.0;
    for (auto& h : lowfps_hist) h = 0;
    lowfps_win_n = lowfps_win_frames = lowfps_drive_n = 0;
    lowfps_win_dt_sum = 0.0;
    lowfps_last_dt = 0.0;
    lowfps_last_acc = 0.0;
    last_seen_mult = g_force_mult;
    last_rendered_src_ts = 0;
    last_rendered_slot = -1;
    ema_pair_ms = 0.0;
    last_pair_wall = 0.0;
    grab_gap_sum = grab_gap_max = grab_gap_min = 0.0;
    grab_gap_n = 0;
    lastSrcGapTs = 0;  // [focus-pause] 重建后源帧时间戳基准清空（别把重建间隙算成 [srcgap]）
    lastFgSignals = 0;
    lastFgAttempts = 0;
    lastDrainDropped = lastDrainEvents = 0;  // Capture::Shutdown / WgcCapture::Shutdown 已清零 drain 计数
    lastResizeT = NowSeconds();  // 重建完成后才开始计 1.5s 限频窗（NPU 模式重建 ~5s）
    poolExhaustSince = 0.0;  // [pool-fix] 重建后重新计「连续耗尽」时长
    Logf("[resize] 重建完成: %ux%u（耗时 %.2f s）", capture.width(), capture.height(),
         NowSeconds() - tRebuildStart);
    return true;
  };

  // ---- [auto] 自动跟随前景游戏窗口（0.5s 巡检；只在 WGC 模式生效）----
  // 规则：GetForegroundWindow() 连续 ≥1.0s（~2–3 个 0.5s tick，防 alt-tab 抖动）都是「游戏候选」
  //       且与当前 target 不同 → target_window=新 hwnd，走 rebuild_for_resize 同一路径重建
  //       （capture.Shutdown→InitWgc 新窗口→renderer 重建→overlay 到新窗口 rect）。
  //       当前 target 关掉 / 最小化·隐藏 ≥2s → 重新选（稳定前景候选 → 最大游戏候选窗口）。
  // 新游戏可能与旧游戏同尺寸（1922×1119）→ 切换前必须清 lastRebuildWrW/H 与 sameWrRebuilds，
  // 否则「同尺寸最多重建 2 次」的 retryBlocked 会挡住自动切换（同尺寸还不满足 geomMismatch）。
  // 关：XMX_AUTO_TARGET=0 或 config auto=0。
  // （状态变量已提前到 rebuild_for_resize 之前声明——WGC 失败重选路径要设置 autoWaiting。）

  auto auto_switch_to = [&](HWND nw, const char* why) -> bool {
    const HWND old = target_window;
    Logf("[auto] 目标窗口切换: \"%ls\" → \"%ls\"（cls=%ls proc=%ls hwnd=%p；%s）",
         WindowTitle(old).c_str(), WindowTitle(nw).c_str(), WindowClass(nw).c_str(),
         ProcessName(nw).c_str(), (void*)nw, why);
    target_window = nw;
    autoCand = nullptr;
    autoCandSince = 0.0;
    autoBadSince = 0.0;
    autoWaiting = false;
    // 清掉「同尺寸重建」防抖状态 + resize 限频计时：新窗口立刻重建，不被旧窗口的计数挡住。
    lastRebuildWrW = 0;
    lastRebuildWrH = 0;
    sameWrRebuilds = 0;
    lastResizeT = 0.0;
    // 上一目标的帧时序状态（rebuild_for_resize 里还会统一清一遍）
    last_rendered_src_ts = 0;
    last_rendered_slot = -1;
    if (!rebuild_for_resize(why)) {
      Logf("[auto] 目标窗口切换重建失败: hwnd=%p（等下一轮 0.5s 巡检重试）", (void*)nw);
      return false;
    }
    return true;
  };

  auto auto_tick = [&](double now) -> bool {
    if (!g_auto_target || !g_capture_wgc) return false;
    // 当前 target 是否还可用：IsWindow false = 立刻失效；最小化/隐藏 = 连续 2s 算「很久」。
    const bool alive = target_window && IsWindow(target_window);
    const bool usable = targetWindowUsable();
    if (usable) {
      autoBadSince = 0.0;
      if (autoWaiting) {
        autoWaiting = false;
        if (!capture.valid()) {
          // [autotarget-fix] WGC 失败后 capture 已 Shutdown：不能只清标志就继续 Grab（空采集）→
          // 重建同一 target（黑名单 TTL 过期 / 窗口恢复后走这里）。
          Logf("[auto] 目标窗口恢复可用（capture 已关闭）→ 重建 WGC 后继续采集");
          if (!auto_switch_to(target_window, "等待后目标恢复→重建 WGC")) return false;
          return true;
        }
        Logf("[auto] 原目标窗口恢复可用，继续采集");
      }
    } else if (autoBadSince <= 0.0) {
      autoBadSince = now;
    }
    const bool badLong = autoBadSince > 0.0 && now - autoBadSince >= kAutoBadGraceSec;

    // 前景游戏候选：换了一个就重新计时；不是游戏候选（DSH/浏览器/桌面…）就清空观察。
    HWND fg = GetForegroundWindow();
    if (fg && IsGameWindowCandidate(fg)) {
      if (fg != autoCand) {
        autoCand = fg;
        autoCandSince = now;
        if (fg != target_window) {
          Logf("[auto] 前景游戏候选: \"%ls\" cls=%ls proc=%ls hwnd=%p → 稳定 %.1fs 后切换",
               WindowTitle(fg).c_str(), WindowClass(fg).c_str(), ProcessName(fg).c_str(),
               (void*)fg, kAutoHoldSec);
        }
      }
    } else {
      if (fg && fg != target_window) {
        const wchar_t* why = GameWindowCandidateRejectReason(fg);
        if (why) LogAutoCandidateReject(fg, why);
      }
      autoCand = nullptr;
      autoCandSince = 0.0;
    }
    const bool candStable = autoCand && (now - autoCandSince >= kAutoHoldSec);

    // 1) 稳定 ≥1s 的新前景游戏 → 切换。
    if (candStable && autoCand != target_window) {
      if (auto_switch_to(autoCand, "前景游戏窗口")) return true;
    }
    // 2) 当前 target 失效（关掉 / 最小化很久）→ 重新选：前景游戏候选优先，否则最大的游戏候选。
    if (!alive || badLong) {
      HWND alt = (fg && IsGameWindowCandidate(fg)) ? fg : PickGameWindowCandidate(target_window);
      if (alt && alt != target_window) {
        if (auto_switch_to(alt, alive ? "原目标最小化很久→重新选" : "原目标已关闭→重新选"))
          return true;
      }
      if (!autoWaiting) {
        autoWaiting = true;
        Logf("[auto] 目标窗口失效（%s），暂无新的游戏候选 → 暂停抓帧，等待游戏窗口出现（0.5s 巡检）",
             alive ? "最小化/隐藏≥2s" : "已关闭");
        stats.SetText(L"xmx-framegen\n等待游戏窗口…\n把游戏切到前台会自动开始（Ctrl+Alt+Q 退出）");
      }
      return false;
    }
    return false;
  };

  // ---- [focus-pause / present-stall] 暂停/冷却分支共用的轻量巡检 ----
  //   0.5s auto_tick 照常（若用户切到另一个游戏目标 → 自动切换后下一轮恢复）；
  //   在途 present 的 WGC 池纹理只做非阻塞回收（TryRetirePresent 绝不 Sleep/等 worker）。
  auto pause_housekeeping = [&](double tNow) {
    if (g_auto_target && g_capture_wgc && !autoWaiting && tNow - autoLastTickT >= 0.5) {
      autoLastTickT = tNow;
      auto_tick(tNow);
    }
    if (capture.zero_copy() && rel_n > 0) {
      int w = 0;
      for (int i = 0; i < rel_n; ++i) {
        if (renderer.TryRetirePresent(rel_slot[i])) {
          renderer.TryWaitFence(rel_slot[i]);
          capture.ReleaseTexture((int)rel_tex[i]);
        } else {
          rel_tex[w] = rel_tex[i];
          rel_slot[w] = rel_slot[i];
          ++w;
        }
      }
      rel_n = w;
    }
  };
  // 把已 Grab、还没渲染（pending[]）的 WGC 池纹理归还帧池（未提交过 present，无需等 fence）。
  auto release_pending_frames = [&]() -> int {
    int n = 0;
    for (uint32_t s = 0; s < Capture::kSlots; ++s) {
      if (!pending[s]) continue;
      if (capture.zero_copy()) capture.ReleaseTexture((int)frame_tex[s]);
      pending[s] = false;
      frame_tex[s] = 0;
      frame_src_ts[s] = 0;
      ++n;
    }
    return n;
  };

  // ---- [present-stall] 呈现阻塞看门狗（失焦之外的另一条根因路径）----
  // 现场：前台=游戏也会偶发「呈现 285–925ms / worker阻塞 100–925ms / 渲染掉到 8–30fps」，
  //   用户按 F 关→开即恢复（= 停抓/停渲/present 一小段 + ResetHistory/gov.Reset）。
  //   自动复现这条恢复路径：先「toggle 式」软复位（停 500ms）；若 8s 内再次 stall → 升级为
  //   rebuild_for_resize（Shutdown/Init 重建 swapchain + present worker 队列）。
  //   XMX_PRESENT_STALL_WATCHDOG=0 关闭；XMX_PRESENT_STALL_MS 默认 100；XMX_PRESENT_STALL_COOLDOWN_MS 默认 500。
  const bool stall_wd_on = EnvFlag("XMX_PRESENT_STALL_WATCHDOG", true);
  const double stall_block_ms = EnvDouble("XMX_PRESENT_STALL_MS", 100.0);
  const double stall_cooldown_ms = EnvDouble("XMX_PRESENT_STALL_COOLDOWN_MS", 500.0);
  // [lowfps-stability 2026-12-19] 低帧下 watchdog 误触发修复。
  //   现场（鸣潮 38–45fps，15:38:39 起）：游戏自己卡一下（[srcgap] 233–992ms）→ 1s 窗只有 2 对
  //   (1.9fps<20) / 单对「呈现」159.7ms>100 → 软复位 19 次 + rebuild 12 次；每次软复位都清
  //   gov/EMA → 低帧状态反复重来，输出 30–67 再也回不到 110+。纯低帧不是 present stall：
  //   源帧率本身 <50 时「绝对 20fps/100ms」阈值必然误伤。
  //   修：(a) 源帧大空档 [srcgap]>150ms 后 grace 内 watchdog 全域静默，并重整 1s/2s 窗；
  //        (b) 低帧（源 EMA<stall_lowfps_fps / frac_on / guard_on / backoff）时：关掉绝对
  //            「渲染 fps<20」窗判据；单对 present / worker 阻塞阈值 = max(100, 150, 4×源帧 ms)
  //            × max(1,frames/2)（32fps、frames=3 → max(150,125)*1.5=225ms；60fps→100ms 不变）。
  //            150ms 下限来自日志：41–47fps、frames=2 时正常对本身可达 103–125ms。
  //   XMX_STALL_WD_LOWFPS=0 回旧判据（A/B）；XMX_STALL_WD_LOWFPS_FPS 默认 50；
  //   XMX_STALL_WD_GAP_GRACE_MS 默认 2500。
  const bool stall_lowfps_adapt = EnvFlag("XMX_STALL_WD_LOWFPS", true);
  const double stall_lowfps_fps = EnvDouble("XMX_STALL_WD_LOWFPS_FPS", 50.0);
  const double stall_gap_grace_ms = EnvDouble("XMX_STALL_WD_GAP_GRACE_MS", 2500.0);
  double stall_srcgap_until = 0.0;  // 最近一次 [srcgap]>150ms 后的 watchdog 静默截止（NowSeconds 时基）
  uint32_t stall_suppressed = 0;    // 被低帧自适应放过的「本会触发」次数（诊断）
  uint32_t stall_suppressed_reported = 0;
  double stall_suppress_log_t = 0.0;
  int stall_streak = 0;
  int stall_soft_n = 0, stall_rebuild_n = 0;
  double stall_last_soft_t = 0.0;
  double stall_cooldown_until = 0.0;
  double stall_win_ignore_until = NowSeconds() + 4.0;  // 启动/复位后的 1s-fps 判据静默期
  double stall_grace_until = NowSeconds() + 4.0;       // 启动/复位/回前台后的「逐对呈现>阈值」静默期
  double stall_win_t0 = 0.0;                          // 1s 窗渲染 fps 的窗起点
  uint32_t stall_win_n = 0;
  bool stall_reset_due = false;
  // 测试钩子 XMX_PRESENT_STALL_TEST_AT=<秒>[,<秒>...]：到点强制标记一次 stall 复位
  //   （用于离线/现场验证 软复位 → 8s 内再次 → rebuild 的升级链，不需要真的把 present 堵住）。
  std::vector<double> testStallAts;
  if (const char* e = std::getenv("XMX_PRESENT_STALL_TEST_AT")) {
    for (const char* p = e; *p;) {
      char* end = nullptr;
      const double v = std::strtod(p, &end);
      if (end == p) { ++p; continue; }
      if (v > 0.0) testStallAts.push_back(v);
      p = end;
      while (*p == ',' || *p == ' ' || *p == ';') ++p;
    }
  }
  size_t testStallIdx = 0;

  // [lowfps-stability] 当前是否低帧（watchdog 阈值自适应）。只读当前状态，无副作用。
  auto stall_lowfps_now = [&]() -> bool {
    if (!stall_lowfps_adapt) return false;
    const double sf = capture.source_fps();
    return (sf > 0.0 && sf < stall_lowfps_fps) || gov.frac_on || gov.guard_on ||
           gov.backoff_level > 0;
  };
  // 低帧下「单对呈现 / worker 阻塞」阈值的放宽版：基线 100ms 是 60fps×2 帧/对的预算；
  // 源帧间隔大（4×src_ms）或每对帧数多（frames/2）时按比例给预算。非低帧 → 原阈值。
  auto stall_block_eff_ms = [&](uint32_t frames_used) -> double {
    if (!stall_lowfps_now()) return stall_block_ms;
    const double src_ms = capture.source_frame_ms() > 1.0 ? capture.source_frame_ms() : 0.0;
    // 低帧下至少 150ms（日志：41–47fps、frames=2 时正常对 103–125ms → 原 100ms 必误触发）。
    const double by_src = std::max({stall_block_ms, 150.0, src_ms * 4.0});
    return by_src * std::max(1.0, double(frames_used) / 2.0);
  };

  MSG msg{};
  bool running = true;
  // [re9-degrade v11.3] GPU 饱和退避（level2）= 真·原生直出：overlay 隐藏、停 Grab/RenderPair/present。
  bool nativeBypassActive = false;
  // 短探测判据：2x 探测对 pair_wall 超过它 → 立刻 ProbeFailNow 回原生直通（好段 pair 4–6ms，坏段 35–55ms）。
  const double re9ShortProbeMs = EnvDouble("XMX_RE9_SHORT_PROBE_MS", 25.0);
  // [startup-fast 2026-12-21] 启动卡顿修：默认开；env 仅供 A/B（不设=默认）：
  //   XMX_STARTUP_FAST=0 关；XMX_STARTUP_FAST_S=30 启动期判定窗（秒）；
  //   XMX_STARTUP_GAP_SKIP_S=5 启动开头多久内的离群 srcgap 不算源暂停（不进入 6s grace）。
  const bool startup_fast_on = EnvFlag("XMX_STARTUP_FAST", true);
  const double startup_fast_window_s = std::max(0.0, EnvDouble("XMX_STARTUP_FAST_S", 30.0));
  const double startup_gap_skip_s = std::max(0.0, EnvDouble("XMX_STARTUP_GAP_SKIP_S", 5.0));
  int startup_slow_pairs = 0;  // [startup-fast] 启动期 depth1 连续慢对计数（逐对快探）
  // [startup-fast 2026-12-21] depth1 → depth3 切换 + depth3 的阈值放宽（原来只在「2x 短探测失败」里做，
  //   抽成 lambda 供启动快路共用）：depth3 下每窗 drain drop ~14%（>12% 旧轻级阈值）是流水线多持有
  //   2 帧的正常代价 → 放宽轻级判据，否则 level0 会被「win drain drop / pair acquire」轻级又钉回 level1。
  //   depth3 下 [perf] 三 pass 合计 ~14–15ms 是 2 对在途的正常值（已实测 out 107fps），旧的 14ms
  //   「win GPU 步骤慢」严重判据会把 2.6x 稳态每 ~15s 误打进 level2 原生直通。
  auto switch_npu_depth3 = [&]() -> bool {
    if (renderer.npu_async_depth() >= 3) return false;
    renderer.set_npu_async_depth(3);
    gov.cfg.bo_win_drop_frac = 2.0;
    gov.cfg.bo_pair_acq_ms = 1e9;
    gov.cfg.bo_win_mild_lag = 1e9;
    gov.cfg.bo_win_steps_ms = 25.0;
    return true;
  };
  // ---- [srcpause-fix 2026-12-20] 源暂停（菜单/加载）恢复 ----
  //   现场（RE9 菜单，log 200125–200196）：开菜单那一对 pair wall=407.9ms 但 acq=400.7ms（等图）、
  //   presblk=0.0 → 旧逻辑按 pair wall 触发 level1 → present-stall 软复位 → 窗级 'out<期望' → level2
  //   原生直通 → hold 2.5→5→10→20s 指数升级（关菜单后等 ~20s 才探测回 2x）= 用户「卡死失效」。
  //   现在：acq 异常大（>acq_ms 且 ≥frac×pair）→ 视为源暂停，而非 GPU 压力：清 backoff_level /
  //   probe_fails / guard / frac / cadence + 窗口/EMA/history（= 失焦暂停式 restart），跳过 pair 级
  //   触发与短探测失败；恢复后给短宽限（默认 1.5s，暂停后首对 NPU 冷启动不判压力）。
  //   [srcgap] 离群大空档（>max(gap_ms,4×稳态源 EMA)）且当前正常/非原生直通 → 同样走暂停恢复；
  //   退避期间我们自己的停抓空档（level>0 / nativeBypass）不触发（不清 streak）。
  //   真低帧 42fps（acq 15–30ms、pair 40–60ms → acq 占比 ≤50%）两项都不满足 → 原退避路径不变。
  //   v2（live 23:30:35 实测）：开菜单那一下是 pair 725.1ms / acq 17.2ms（acq 不主导），acq 规则接不住 →
  //   仍 level1→level2→hold 升级。所以再加「单对极端 stall（pair > 200ms）」也算暂停；并且宽限默认放到
  //   6s：菜单态里 [srcgap] 离群 150–300ms 每隔一会儿来一次 → 每次都再触发暂停恢复并续宽限，
  //   整个菜单 episode（3–5s 或更久）都被保护、不退避；关菜单后源变平稳 → 宽限到期前 cadence 已回 ~100。
  //   env：XMX_SRCPAUSE_RECOVER=0 关；XMX_SRCPAUSE_GRACE_MS=6000；XMX_SRCPAUSE_COOLDOWN_MS=1000；
  //        XMX_SRCPAUSE_GAP_MS=150；XMX_SRCPAUSE_STALL_MS=200（acq 阈值/占比见 XMX_SRCPAUSE_ACQ_MS/FRAC）。
  const bool srcpause_on = gov.cfg.srcpause_recover;
  const double srcpause_grace_ms = std::max(0.0, EnvDouble("XMX_SRCPAUSE_GRACE_MS", 6000.0));
  const double srcpause_cooldown_ms = std::max(0.0, EnvDouble("XMX_SRCPAUSE_COOLDOWN_MS", 1000.0));
  const double srcpause_gap_ms = std::max(1.0, EnvDouble("XMX_SRCPAUSE_GAP_MS", 150.0));
  double srcpause_grace_until = 0.0;     // 恢复后短宽限截止：不判 pair/window 退避
  double srcpause_cooldown_until = 0.0;  // 同一次暂停尾部（孤立 srcgap）不重复恢复
  uint32_t srcpause_count = 0;           // 累计源暂停恢复次数
  double src_ema_steady_ms = 0.0;        // 上一次 grab 后的源 EMA（判 srcgap 是否离群）
  // 暂停恢复：先记下当时退避态（日志），再 focus_reset_runtime（gov.Reset + 窗口/EMA/history 全清）+
  //   stall watchdog grace（同一次暂停不触发 present-stall 软复位）。
  auto srcpause_recover = [&](double tNow, const char* why) {
    const int lvlBefore = gov.backoff_level;
    const int failsBefore = gov.backoff_probe_fails;
    ++srcpause_count;
    focus_reset_runtime(tNow, /*keep_gpu_backoff=*/false);  // gov.Reset() + 清窗口/EMA/history
    srcpause_grace_until = tNow + srcpause_grace_ms / 1000.0;
    srcpause_cooldown_until = tNow + srcpause_cooldown_ms / 1000.0;
    stall_srcgap_until = tNow + stall_gap_grace_ms / 1000.0;
    stall_streak = 0;
    stall_win_t0 = 0.0;
    stall_win_n = 0;
    stall_win_ignore_until = tNow + 2.0;
    stall_grace_until = tNow + 1.5;
    src_ema_steady_ms = 0.0;
    Logf("[srcpause] 源暂停恢复 #%u (%s): level %d→%d 探测失败 %d→%d；清窗口/EMA/history；宽限 %.0fms",
         srcpause_count, why, lvlBefore, gov.backoff_level, failsBefore,
         gov.backoff_probe_fails, srcpause_grace_ms);
  };
  // [batch-a-4] 重建失败/GPU stall → 不再直接 break（=进程退出）：主循环顶部门做指数退避重试，
  // 期间消息泵照常（Ctrl+Alt+Q 仍有效）；连续 12 次失败才放弃退出（保留最后兜底）。
  bool rebuild_due = false;
  int rebuild_fails = 0;
  double t_rebuild_retry = 0.0;
  while (running) {
    const double tIter0 = NowSeconds();
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      if (msg.message == WM_QUIT) {
        running = false;
        break;
      }
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
    if (!running) break;
    sumPeek += NowSeconds() - tIter0;
    // [batch-a-4] 重建重试门：先只泵消息/等待，跳过采集与渲染，避免用半死的 renderer/capture
    // [autotarget-fix] WGC 失败 → autoWaiting（capture 已 Shutdown，等候选 / 黑名单过期）：
    //   调用方仍会 set rebuild_due=true；此时不要走「重建重试」指数退避（会反复 rebuild 空目标，
    //   12 次后退出）。清掉它，交给下面 autoWaiting 分支的 auto_tick 处理。
    if (rebuild_due && g_auto_target && autoWaiting) {
      rebuild_due = false;
      rebuild_fails = 0;
    }
    if (rebuild_due) {
      const double tn = NowSeconds();
      if (tn >= t_rebuild_retry) {
        if (rebuild_for_resize("重建重试")) {
          Logf("[resize] 重建重试成功（此前失败 %d 次）", rebuild_fails);
          rebuild_due = false;
          rebuild_fails = 0;
        } else if (++rebuild_fails >= 12) {
          Logf("[resize] 重建连续失败 %d 次 → 退出", rebuild_fails);
          break;
        } else {
          const double bo = rebuild_fails >= 6 ? 8.0 : double(1 << rebuild_fails);
          t_rebuild_retry = tn + bo;
          Logf("[resize] 重建重试失败（第 %d 次）→ %.0fs 后再试", rebuild_fails, bo);
        }
      }
      Sleep(30);
      continue;
    }
    // [toggle-fix] 测试用定时 toggle（与 WM_HOTKEY → g_toggle_fg=true 完全同一条路径）
    if (testToggleIdx < testToggleAts.size() &&
        NowSeconds() - tRunStart >= testToggleAts[testToggleIdx]) {
      ++testToggleIdx;
      Logf("[toggle-test] 到点 #%zu (%.2fs) → g_toggle_fg=true", testToggleIdx,
           NowSeconds() - tRunStart);
      g_toggle_fg = true;
    }

    if (opt.auto_toggle) {
      static double lastAuto = 0;
      const double tn = NowSeconds();
      if (tn - lastAuto > 2.0) { lastAuto = tn; g_toggle_fg = true; }
    }

    if (g_toggle_stats) {
      g_toggle_stats = false;
      stats.SetVisible(!stats.visible());
      SaveConfig();
    }
    if (g_toggle_fg) {
      g_toggle_fg = false;
      g_fg_on = !g_fg_on;
      renderer.ResetHistory();
      prev_hold_tex = -1;  // [opt-gpuwork] 重开后的第一对走旧拷贝路径（have_prev_=false → 1x 不读 uPrev）
      // 关闭期间不采集，重开时重置间隔统计，否则 EMA 会把停顿算进帧间隔
      last_capture = 0.0;
      ema_dt = 1.0 / double(display_hz);
      fps_t0 = NowSeconds();
      fps_count = 0;
      // [toggle-fix / task-54] 关闭/开启前：把「已 Grab、还没渲染」的槽的 WGC 池纹理归还帧池。
      //   旧代码只 `pending[]=false` → frame_tex[] 里的那张帧再没人 ReleaseTexture → 每次 toggle
      //   泄漏 1 张。WGC 帧池 10 张：稳态 3 张（rel 2 + pending 1）+ 7 次关闭 = 10 → 耗尽后
      //   GrabTexture 永远 false → 主循环 Sleep(1) 空转、2s 日志永不触发（只在成功渲染里打）、
      //   CPU 静止、overlay 停在旧帧（7:50 事故：该 session 之前已有 6 次关闭，84160-84165 再 3 次
      //   关闭 → 第 7 次关闭刚好耗尽；kill+重启 = 新 WGC 会话 → 立刻恢复）。
      int pending_freed = 0;
      for (uint32_t s = 0; s < Capture::kSlots; ++s) {
        if (!pending[s]) continue;
        if (capture.zero_copy()) capture.ReleaseTexture(static_cast<int>(frame_tex[s]));
        ++pending_freed;
        pending[s] = false;
        frame_tex[s] = 0;
        frame_src_ts[s] = 0;
      }
      if (pending_freed > 0)
        Logf("[toggle] 归还待渲染 WGC 帧 %d 张（held=%d/%d）", pending_freed, capture.held_count(),
             capture.texture_count());
      lowfps_guard_on = false;
      gov.Reset();
      lowfps_win_span_n = 0;
      lowfps_win_span_sum = 0.0;
      for (auto& h : lowfps_hist) h = 0;
      lowfps_win_n = lowfps_win_frames = lowfps_drive_n = 0;
      lowfps_win_dt_sum = 0.0;
      last_rendered_src_ts = 0;
      last_rendered_slot = -1;
      // [onex-1x] toggle 时强制下一轮重新判定原生直通（若 1x 仍被选中，须再次隐藏 overlay）。
      nativeBypassActive = false;
      ShowWindow(hwnd, (g_fg_on && !g_hide_overlay) ? SW_SHOWNOACTIVATE : SW_HIDE);
      Logf("[main] 插帧 %s", g_fg_on ? "开启" : "关闭（覆盖层已隐藏，走原生画面）");
      SaveConfig();
      update_stats(1.0 / ema_dt);
    }

    if (!g_fg_on) {
      const double tNow = NowSeconds();
      if (tNow - last_stats > 0.5) {
        last_stats = tNow;
        update_stats(0.0);
      }
      Sleep(10);
      continue;
    }

    // [auto] 目标失效且暂无新游戏候选：暂停抓帧/渲染，每 0.5s 巡检等游戏窗口（不空转烧 CPU）。
    // auto_tick 里找到候选 → auto_switch_to → rebuild_for_resize（blocking）→ autoWaiting=false。
    if (autoWaiting) {
      const double tWaitNow = NowSeconds();
      if (tWaitNow - autoLastTickT >= 0.5) {
        autoLastTickT = tWaitNow;
        auto_tick(tWaitNow);
      }
      if (autoWaiting) {
        Sleep(10);
        continue;
      }
    }

    // 正常播放期间也要定时刷新监视面板（之前只在切开关时刷新，面板一直是空的）
    {
      const double tStat0 = NowSeconds();
      const double tNow = tStat0;
      if (tNow - last_stats > 0.5) {
        last_stats = tNow;
        // 面板用「最近 0.5 秒实际完成的帧数」算采集帧率，避免 ema_dt 在抓帧成簇时失真
        const uint64_t g = capture.grab_frames();
        double fps = 0.0;
        if (stat_t0 > 0.0 && tNow > stat_t0) fps = double(g - stat_g) / (tNow - stat_t0);
        stat_t0 = tNow;
        stat_g = g;
        if (fps > 0.0) update_stats(fps);
      }
      sumStat += NowSeconds() - tStat0;
    }

    // ================= [focus-pause] 失焦保护 =================
    // 现场证据：切到别的窗口后，绝区零自身降到 20–30fps；同时被遮挡的 FIFO present 会阻塞在
    //   vkQueuePresentKHR（worker阻塞 0.9s / 等图 0.56s）→ 主循环 acquire 死等 → 整条 GPU/NPU
    //   流水线被拖住 → 采集读数掉到 6–8fps。这里在「连续失焦 ≥ XMX_FOCUS_PAUSE_MS（默认 500ms）」
    //   后停止 Grab/RenderPair/present（不再制造会阻塞的 present），回前台立即恢复并清低帧状态。
    //   只读 GetForegroundWindow（+ IsChild/GetAncestor 兼容 borderless/child），绝不抢焦点。
    //   XMX_FOCUS_PAUSE=0 关闭（旧行为）；XMX_FOCUS_TEST=1 强制当作失焦（测试钩子）。
    {
      const double tFoc = NowSeconds();
      const HWND fgW = GetForegroundWindow();
      const bool fgStrict = IsTargetForegroundNow(target_window);
      const bool fgOwn = fgW && IsOurWindow(fgW);  // 覆盖层/面板自己拿到焦点：不算失焦
      const bool fgMatchNow = focus_test_force ? false : (fgStrict || fgOwn);
      if (!focus_pause_enabled) {
        focus_lost_since = 0.0;
      } else if (fgMatchNow) {
        focus_lost_since = 0.0;
        if (focus_paused) {
          focus_paused = false;
          ++focus_resume_count;
          // [v11.4] 回前台也保留 GPU 饱和退避：否则 alt-tab 回来会在 GPU-bound 场景里重新硬插 2x
          //   → 20fps/48ms per pair 约 2s（用户「卡住了」）；保留 level2 则直接回原生直通（至多一次短探测）。
          focus_reset_runtime(tFoc, /*keep_gpu_backoff=*/true);
          stall_win_t0 = 0.0;
          stall_win_n = 0;
          stall_win_ignore_until = tFoc + 2.0;
          stall_grace_until = tFoc + 1.5;
          lastFocusLogT = 0.0;
          Logf("[focus] 回前台 → 恢复渲染/present（暂停 %.2fs；pause=%u resume=%u；已清 cadence/guard/EMA）",
               tFoc - focus_pause_t0, focus_pause_count, focus_resume_count);
          update_stats(0.0);
        }
      } else {
        if (focus_lost_since <= 0.0) focus_lost_since = tFoc;
        if (!focus_paused && (tFoc - focus_lost_since) * 1000.0 >= focus_pause_ms) {
          focus_paused = true;
          focus_pause_t0 = tFoc;
          ++focus_pause_count;
          // 尚未渲染的 Grab 帧（pending[]）直接归还 WGC 池：它们没有提交过 present，无需等 fence。
          const int pendingFreed = release_pending_frames();
          focus_reset_runtime(tFoc, /*keep_gpu_backoff=*/true);
          stall_reset_due = false;
          stall_win_t0 = 0.0;
          stall_win_n = 0;
          lastFocusLogT = tFoc;
          Logf("[focus] 失焦 ≥%.0fms → 暂停 Grab/RenderPair/present（fg=%s hwnd_match=%d forced=%d；"
               "归还待渲染帧 %d，在途 rel=%d；不 present → 不再堵 FIFO）",
               focus_pause_ms, ProcLabelForLog(fgW).c_str(), fgStrict ? 1 : 0,
               focus_test_force ? 1 : 0, pendingFreed, rel_n);
          stats.SetText(L"xmx-framegen  失焦暂停\n游戏窗口不在前台 → 已停止抓帧/渲染/present\n"
                        L"（回前台立即恢复；Ctrl+Alt+Q 退出）");
        }
      }
      if (focus_paused) {
        // 暂停分支：不 Grab / 不 RenderPair / 不 present；消息泵在循环顶部照常泵（热键有效）。
        pause_housekeeping(tFoc);
        // 暂停窗也每 2s 打一行 [fg]（evt = FrameArrived 事件数；grabpoll = Grab 轮询数 → 暂停时 0）
        if (tFoc - lastFocusLogT >= 2.0) {
          lastFocusLogT = tFoc;
          const uint64_t sigNow = capture.frame_signals_total();
          const uint64_t attNow = capture.grab_attempts();
          Logf("[fg] fg=%s/%s hwnd_match=%d iconic=%d visible=%d paused=1 forced=%d | evt=%llu grabpoll=%llu | 暂停 %.1fs",
               fgStrict ? "game" : "other", ProcLabelForLog(fgW).c_str(), fgStrict ? 1 : 0,
               IsIconic(target_window) ? 1 : 0,
               IsWindowVisible(target_window) ? 1 : 0, focus_test_force ? 1 : 0,
               (unsigned long long)(sigNow >= lastFgSignals ? sigNow - lastFgSignals : sigNow),
               (unsigned long long)(attNow >= lastFgAttempts ? attNow - lastFgAttempts : attNow),
               tFoc - focus_pause_t0);
          lastFgSignals = sigNow;
          lastFgAttempts = attNow;
        }
        Sleep(10);
        continue;
      }
    }

    // ================= [re9-degrade v11.3 + onex-1x] 原生直出 =================
    // v11.2 的 level2 是「1x 经 overlay 重呈」：实测 52–58fps、p90 19–25ms，源 56–60 → 掉 5–10%
    // 且间隔抖动，用户体感「掉到 1x 很卡」反而比原生差。现在 level2 直接隐藏 overlay、停
    // Grab/RenderPair/present，让游戏自己上屏（= F 关闭的「走原生画面」路径，但不改 g_fg_on/config）。
    // hold 到期 → 恢复 overlay 做「短探测」：给一对 2x，pair_wall>25ms 立刻 ProbeFailNow 回原生
    // （hold 继续 2.5→5→10→20s 指数升级）；整窗判据仍作兜底。
    //
    // [onex-1x 2026-12-21] 同一个坑还在「手动 1x」「XMX_FPS_GUARD_FORCE=1」路径上：guard=on 的
    // auto=1 分支虽然算出 frames=1，但 main 仍走旧单帧 overlay 路径（WGC grab → 全屏
    // interp.frag(use_flow=0, uCur) → 独立 swapchain FIFO → DWM 再合成）。installed 217474–218120
    // 现场（RE9, GPU-bound, guard_force=1）：源窗口 42.6–60 摆，out 53.5 vs 源 49.9；drain 只丢
    // 11 帧/3 次、present 0.2ms、worker阻塞<2ms → 不是 present 卡住、也没丢帧，而是 overlay 全屏
    // 重呈 + DWM 合成的 GPU 税把游戏源帧率从原生 60 拖到 ~50，再叠加 1x 的转发延迟/错相 = 卡+闪。
    // 1x 的语义就是「不插帧/直通」：与 level2 共用原生直出状态机（隐藏 overlay、停 Grab/RenderPair/
    // present，让游戏自己上屏）。仅覆盖持续性选择（手动 1x / guard_force）；真·低帧 guard(<12fps)
    // 仍走旧 overlay 路径（它的退出依赖源 EMA 回升，停抓时测不到）。
    const bool onexNativeBypass = (g_force_mult == 1) || (pacing.guard_force == 1);
    const bool backoffBypass = g_fg_on && gov.backoff_level == 2;
    const bool wantNativeBypass =
        OnexWantNativeBypass(g_fg_on, g_force_mult, pacing.guard_force, gov.backoff_level);
    if (wantNativeBypass) {
      const double tn = NowSeconds();
      if (!nativeBypassActive) {
        nativeBypassActive = true;
        const int pendingFreed = release_pending_frames();
        // 在途 NPU 对（CB1 已提交、尚未 Finish/present）在直通期间不会被收尾 → 进入时直接丢弃。
        // 不丢的话，退出直通后的首个 TryRetirePresent 可能撞上 NpuSlotPending 槽自旋 1s → 误重建
        // （lag=1 时首个 r 恰好躲开 pending 槽，lag=2/buffered 即中招）。
        renderer.AbortNpuPendingForBypass();
        renderer.ResetHistory();
        prev_hold_tex = -1;
        ShowWindow(hwnd, SW_HIDE);
        // [startup-fast 2026-12-21] 进原生直通前残留的 present-stall 复位/冷却标记必须清掉：
        //   它们会在 hold 到期 BeginProbe(level1) 之后才被处理 → focus_reset_runtime(keep=true) →
        //   ResetSoftKeepBackoff 把「还没渲染任何一对 2x 的探测」记成探测失败（probe_fails++ →
        //   hold 5/10/20s）。live 213134–213291 的 2.5→5→10→20s「假失败」链就是这么来的
        //   （stall_reset_due 来自 depth1 慢窗的 2s 窗；stall_cooldown_until 是软复位留下的 0.5s）。
        //   进入 level2 已经是更强的处置，旧标记作废；否则 depth 1→3 之前会白等 37.5s。
        stall_reset_due = false;
        stall_cooldown_until = 0.0;
        Logf("[native-bypass] 进入原生直通：%s%s%s → 隐藏 overlay，停 Grab/RenderPair/present（归还 pending %d，在途 rel=%d，hold 剩 %.1fs）",
             backoffBypass ? "level2 退避" : "",
             onexNativeBypass ? (g_force_mult == 1 ? " 手动1x" : " guard1x") : "",
             (onexNativeBypass && pacing.guard_force == 1) ? "(XMX_FPS_GUARD_FORCE=1)" : "",
             pendingFreed, rel_n, gov.BackoffLeft(tn));
      }
      bool stillBypass = true;
      if (backoffBypass && tn >= gov.backoff_until) {
        // hold 到期：进入 2x 短探测。若 onex 仍要求 1x → 继续直通（backoff 状态推进到 level1）。
        focus_reset_runtime(tn, /*keep_gpu_backoff=*/true);
        gov.BeginProbe(tn);
        stall_win_t0 = 0.0;
        stall_win_n = 0;
        stall_win_ignore_until = tn + 2.0;
        stall_grace_until = tn + 1.5;
        lastFocusLogT = 0.0;
        Logf("[re9-degrade] 原生直通结束 → 2x 短探测（pair>%.0f ms 立刻退回；hold 探测失败=%d）",
             re9ShortProbeMs, gov.backoff_probe_fails);
        stillBypass = onexNativeBypass;
        if (!stillBypass) {
          nativeBypassActive = false;
          if (!g_hide_overlay) ShowWindow(hwnd, SW_SHOWNOACTIVATE);
          // 继续走本轮正常采集/渲染
        }
      }
      if (stillBypass) {
        pause_housekeeping(tn);  // 只回收在途 present 的 WGC 纹理（/auto_tick）；无渲染不产生新 rel
        if (tn - last_stats > 0.5) {
          last_stats = tn;
          update_stats(0.0);
        }
        Sleep(1);
        continue;
      }
    } else if (nativeBypassActive) {
      // 1x 选择被改回倍率 / 退避被外部 Reset / 失焦 / toggle 清掉 → 把 overlay 恢复回来
      const double tn = NowSeconds();
      nativeBypassActive = false;
      focus_reset_runtime(tn, /*keep_gpu_backoff=*/true);
      stall_reset_due = false;
      stall_win_t0 = 0.0;
      stall_win_n = 0;
      stall_win_ignore_until = tn + 2.0;
      stall_grace_until = tn + 1.5;
      if (g_fg_on && !g_hide_overlay) ShowWindow(hwnd, SW_SHOWNOACTIVATE);
      Logf("[native-bypass] 原生直通退出（backoff_level=%d mult=%d guard_force=%d）",
           gov.backoff_level, g_force_mult, pacing.guard_force);
    }

    // ================= [present-stall] 呈现阻塞看门狗 =================
    // 触发判据（在看门狗变量注释处）：单对「呈现」>100ms / worker阻塞>100ms / 1s 窗渲染 <20fps。
    // 处置：先「toggle 式」软复位（停 Grab/RenderPair/present 500ms + 清 history/gov/EMA）；
    //   8s 内再次 stall → rebuild_for_resize("present-stall watchdog") 重建 swapchain + present worker。
    if (stall_wd_on && testStallIdx < testStallAts.size() &&
        NowSeconds() - tRunStart >= testStallAts[testStallIdx]) {
      ++testStallIdx;
      Logf("[present-stall] 测试钩子 #%zu (%.2fs) → 强制标记复位", testStallIdx,
           NowSeconds() - tRunStart);
      stall_reset_due = true;
    }
    if (stall_wd_on && stall_reset_due) {
      stall_reset_due = false;
      const double tSt = NowSeconds();
      stall_streak = 0;
      stall_win_t0 = 0.0;
      stall_win_n = 0;
      const double sinceSoft = stall_last_soft_t > 0.0 ? tSt - stall_last_soft_t : 1e9;
      if (sinceSoft < 8.0) {
        ++stall_rebuild_n;
        stall_last_soft_t = 0.0;
        Logf("[present-stall] 软复位后 %.1fs 内再次阻塞 → rebuild（重建 swapchain + present worker；第 %d 次）",
             sinceSoft, stall_rebuild_n);
        if (!rebuild_for_resize("present-stall watchdog")) {
          rebuild_due = true;
          rebuild_fails = 0;
          t_rebuild_retry = NowSeconds() + 1.0;
        } else {
          // stall 重建不占「同尺寸最多自动重建 2 次」的 resize 预算
          sameWrRebuilds = 0;
          lastRebuildWrW = 0;
          lastRebuildWrH = 0;
          stall_win_ignore_until = NowSeconds() + 4.0;
          stall_grace_until = NowSeconds() + 2.0;
          Logf("[present-stall] rebuild 完成 → 恢复（第 %d 次）", stall_rebuild_n);
        }
      } else {
        ++stall_soft_n;
        stall_last_soft_t = tSt;
        const int pendingFreed = release_pending_frames();
        focus_reset_runtime(tSt, /*keep_gpu_backoff=*/true);
        stall_cooldown_until = tSt + stall_cooldown_ms / 1000.0;
        stall_win_ignore_until = stall_cooldown_until + 2.0;
        stall_grace_until = stall_cooldown_until + 1.5;
        Logf("[present-stall] 触发 → toggle 式软复位（停 Grab/RenderPair/present %.0fms；"
             "归还待渲染帧 %d，在途 rel=%d；清 history/gov/EMA；第 %d 次）",
             stall_cooldown_ms, pendingFreed, rel_n, stall_soft_n);
        stats.SetText(L"xmx-framegen  呈现阻塞 → 自动软复位\n已暂停抓帧/渲染/present，避免 FIFO 堵死\n");
      }
      continue;
    }
    if (stall_cooldown_until > 0.0) {
      const double tSt = NowSeconds();
      if (tSt < stall_cooldown_until) {
        pause_housekeeping(tSt);
        Sleep(10);
        continue;
      }
      stall_cooldown_until = 0.0;
      focus_reset_runtime(tSt, /*keep_gpu_backoff=*/true);
      Logf("[present-stall] 软复位冷却结束（%.0fms）→ 恢复抓帧/渲染/present", stall_cooldown_ms);
      update_stats(0.0);
    }

    // [selftest] XMX_TEST_REBUILD_AT=<秒>[,<秒>...]：到点强制走一次 rebuild_for_resize
    // （DDA 下验证 Shutdown→Init 重入；多次可验证重复重建）
    if (testRebuildIdx < testRebuildAts.size() &&
        NowSeconds() - tRunStart >= testRebuildAts[testRebuildIdx]) {
      ++testRebuildIdx;
      char why[64];
      snprintf(why, sizeof(why), "selftest(env)#%zu", testRebuildIdx);
      if (!rebuild_for_resize(why)) {  // [batch-a-4] 原 break=退出；改退避重试
        rebuild_due = true;
        rebuild_fails = 0;
        t_rebuild_retry = NowSeconds() + 1.0;
      }
    }

    // [resize] WGC 在 Grab 里检测到帧纹理尺寸变化（wgc_capture size_changed_）→ 与窗口尺寸变化同一重建
    if (g_capture_wgc && targetWindowUsable() && capture.size_changed()) {
      const RECT wrNow = VisibleWindowRect(target_window);
      const int wwNow = static_cast<int>(wrNow.right - wrNow.left);
      const int whNow = static_cast<int>(wrNow.bottom - wrNow.top);
      const bool retryBlocked =
          (wwNow == lastRebuildWrW && whNow == lastRebuildWrH && sameWrRebuilds >= 2);
      if (retryBlocked) {
        static bool warned = false;
        if (!warned) {
          warned = true;
          Logf("[resize] WGC 帧尺寸已变但同一窗口尺寸 %dx%d 连续重建 %d 次仍失败 → 不再自动重建",
               wwNow, whNow, sameWrRebuilds);
        }
      } else if (NowSeconds() - lastResizeT > 0.5) {
        if (!rebuild_for_resize("WGC 帧尺寸变化")) {  // [batch-a-4] 原 break=退出；改退避重试
          rebuild_due = true;
          rebuild_fails = 0;
          t_rebuild_retry = NowSeconds() + 1.0;
        }
      }
    }

    // 零拷贝：非阻塞检查已提交渲染是否完成，完成即归还 WGC 帧（帧池缓冲尽快还给 WGC）
    const double tRel0 = NowSeconds();
    if (capture.zero_copy() && rel_n > 0) {
      int w = 0;
      for (int i = 0; i < rel_n; ++i) {
        // [opt-gpuwork] prev 直采：prev_hold_tex 还要被下一对（uPrev）读 → 先不释放，留在 rel 里。
        if (prev_direct_on && (int)rel_tex[i] == prev_hold_tex) {
          rel_tex[w] = rel_tex[i];
          rel_slot[w] = rel_slot[i];
          ++w;
          continue;
        }
        // 零拷贝：present CB（interp.frag 的 uCur）也读 WGC 池纹理，
        // 必须等 present fence 完成才能 ReleaseTexture（原来只等了 compute fence）。
        if (renderer.TryRetirePresent(rel_slot[i])) {
          renderer.TryWaitFence(rel_slot[i]);
          capture.ReleaseTexture((int)rel_tex[i]);
        } else {
          rel_tex[w] = rel_tex[i];
          rel_slot[w] = rel_slot[i];
          ++w;
        }
      }
      rel_n = w;
    }
    sumRel += NowSeconds() - tRel0;

    // [autotarget-fix] 本轮 rebuild 失败 → autoWaiting（capture 已 Shutdown）。必须立刻回到循环顶的
    // autoWaiting 分支；否则会继续拿空 capture 调 Grab → 打出「采集失效，尝试重建」→
    // capture.Recreate()（DDA 路径，device_ 为空）失败 → 「重建失败，退出」。
    if (autoWaiting) continue;

    // ---- 异步流水线：抓一帧 → 渲染 g_lag 帧之前抓的那一帧 ----
    // 槽位按「抓到第几帧」推进（pipeK 只在抓帧成功时 +1），
    // 这样拷贝/排队延迟（几十 ms）能被 g_lag 帧的滞后完全藏掉。
    const uint32_t c = pipeK % Capture::kSlots;

    // 先等槽 c 上一次的渲染完成（避免覆盖 Vulkan 还在读的纹理），再抓新帧。
    // compute fence 与 vsync 解耦后，绝大多数迭代 TryWaitFence 直接通过，不再阻塞。
    const double tf0 = NowSeconds();
    const bool cWasPending = !renderer.TryWaitFence(c);
    if (cWasPending && !renderer.WaitFence(c)) {
      // [batch-a-4] compute fence 3s 未完成（GPU hang/device lost）→ 本轮未 Grab、状态未动，直接跳过重试
      static double lastStallC = 0.0;
      if (NowSeconds() - lastStallC > 2.0) {
        lastStallC = NowSeconds();
        Logf("[main] 槽 c compute fence 3s 未完成 → GPU stall，调度重建");
      }
      rebuild_due = true;
      rebuild_fails = 0;
      t_rebuild_retry = NowSeconds() + 0.5;
      continue;
    }
    if (cWasPending) {
      sumFenceGrab += NowSeconds() - tf0;   // 抓前等槽 c（9~10 对之前提交的 compute fence）
      ++nFenceGrab;
    }
    sumFence += NowSeconds() - tf0;

    const double tg0 = NowSeconds();
    uint32_t new_tex = c;
    const bool grabbed = capture.Grab(c, &new_tex);
    sumGrab += NowSeconds() - tg0;
    if (grabbed) {
      pending[c] = true;
      frame_tex[c] = new_tex;
      // [opt-p0] 源帧时间戳按槽快照：WGC=SystemRelativeTime，DDA=LastPresentTime（0=无）。
      // 这个 src_ts 随 pair 进 NpuPendingPair.src_ts → Finish 直接报给 main；不再事后反查
      // frame_tex[fslot]/src_time_[idx]（纹理下标可能被复用/覆盖 → 旧 [lat] 口径不自洽）。
      const INT64 src_ts = capture.last_grab_src_time();
      frame_src_ts[c] = src_ts;
      if (src_ts > 0) {
        // [focus-pause] 源帧间隔 >150ms 才打一行（dt = 本张源帧时间戳 − 上一张；含运行秒/墙钟/前台）
        if (lastSrcGapTs > 0 && src_ts > lastSrcGapTs) {
          const double sdt_ms = double(src_ts - lastSrcGapTs) / 10000.0;
          if (sdt_ms > 150.0) {
            SYSTEMTIME st{};
            GetLocalTime(&st);
            Logf("[srcgap] t=%.2fs wall=%02u:%02u:%02u.%03u dt=%.1fms fg=%s match=%d forced=%d",
                 NowSeconds() - tRunStart, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                 sdt_ms, ProcLabelForLog(GetForegroundWindow()).c_str(),
                 IsTargetForegroundNow(target_window) ? 1 : 0, focus_test_force ? 1 : 0);
            // [lowfps-stability] 源帧大空档 → watchdog 全域静默 grace，并丢掉含空档的 fps 统计窗
            //   （空档里本来就没有可渲染的源帧，拿「1s 渲了几对」判 stall 必然误伤）。
            stall_srcgap_until = NowSeconds() + stall_gap_grace_ms / 1000.0;
            stall_streak = 0;
            stall_win_t0 = 0.0;
            stall_win_n = 0;
            // [srcpause-fix] 离群大空档（如 52fps → 菜单停 275ms）也算源暂停：清退避 streak/窗口/EMA。
            //   稳态低帧（4fps 每帧 250ms：4×EMA=1000ms → 不算）不触发；正在退避/原生直通时（我们自己
            //   停抓造成的空档）也不触发——不能清掉 GPU 饱和退避的探测失败 streak。
            const double tGapNow = NowSeconds();
            const bool gapOutlier = gov.IsSourceGapPause(sdt_ms, src_ema_steady_ms, srcpause_gap_ms);
            // [startup-fast 2026-12-21] 启动首个 srcgap（WGC/渲染器初始化造成，live 200ms @t=0.02s）不是
            //   源暂停：旧逻辑 srcpause_recover → 6s 宽限把窗级背压判定整段屏蔽 → 前 6s depth1 20fps 白等。
            //   启动开头 startup_gap_skip_s（默认 5s）内的离群空档只走下面的 stall_srcgap_until 静默，
            //   不进入 srcpause grace；之后的菜单/加载 srcgap 行为不变。
            const bool startup_gap = startup_fast_on && (tGapNow - tRunStart) < startup_gap_skip_s;
            if (srcpause_on && gapOutlier && !startup_gap && gov.backoff_level == 0 &&
                !nativeBypassActive &&
                tGapNow >= srcpause_cooldown_until) {
              char why[96];
              snprintf(why, sizeof(why), "srcgap %.1fms（稳态源 EMA %.1fms）", sdt_ms,
                       src_ema_steady_ms);
              srcpause_recover(tGapNow, why);
            }
          }
        }
        lastSrcGapTs = src_ts;
        // [grab] gap = 源帧时间戳 → Grab 完成（direct backlog 探针）
        const double gap = (QpcNow100ns() - double(src_ts)) / 10000.0;
        if (gap > -1000.0 && gap < 60000.0) {
          if (grab_gap_n == 0 || gap < grab_gap_min) grab_gap_min = gap;
          grab_gap_sum += gap;
          if (gap > grab_gap_max) grab_gap_max = gap;
          ++grab_gap_n;
        }
      }
      ++pipeK;
      const double grabNow = NowSeconds();
      if (last_capture > 0.0) {
        const double dt = grabNow - last_capture;
        if (dt > 0.002 && dt < 0.2) ema_dt = ema_dt * 0.8 + dt * 0.2;
      }
      last_capture = grabNow;
      // [srcpause-fix] 记录本次 grab 之后的源 EMA：下一次 [srcgap] 用它判断「离群」还是「稳态低帧」。
      src_ema_steady_ms = capture.source_frame_ms();
    }

    // 渲染 g_lag 帧之前采集的那一帧（滞后越小延迟越低）
    const uint32_t r = (pipeK + Capture::kSlots - static_cast<uint32_t>(g_lag)) % Capture::kSlots;
    const double tf1 = NowSeconds();
    // [opt-pacing] 只有真的要渲这一对（pending[r]）时才等槽 r 的 compute fence。
    //   没新帧时 r 仍是「刚渲完的槽」：此时等它的 fence 会被 FIFO present 拖 ~40ms
    //   （单帧直通 path 在 drain 下只剩 ~21fps 的根因；v7 mult=1 靠每轮都有新帧侥幸避开）。
    //   不渲时槽 r 不会被复用；等下一轮 pending[r] 时再 TryWaitFence/WaitFence 回收。
    bool rWasPending = false;
    if (pending[r]) {
      rWasPending = !renderer.TryWaitFence(r);
      if (rWasPending && !renderer.WaitFence(r)) {
        // [batch-a-4] 槽 r fence 3s 未完成：纹理留在 pending[r]，rebuild 的 ResetRuntimeState 会统一清账
        static double lastStallR = 0.0;
        if (NowSeconds() - lastStallR > 2.0) {
          lastStallR = NowSeconds();
          Logf("[main] 槽 r compute fence 3s 未完成 → GPU stall，调度重建");
        }
        rebuild_due = true;
        rebuild_fails = 0;
        t_rebuild_retry = NowSeconds() + 0.5;
        continue;
      }
      if (rWasPending) {
        sumFenceRender += NowSeconds() - tf1;  // 渲前等槽 r
        ++nFenceRender;
      }
    }
    sumFence += NowSeconds() - tf1;
    bool copyOk = false;
    if (pending[r]) {
      const double tc0 = NowSeconds();
      copyOk = capture.WaitCopy(capture.zero_copy() ? frame_tex[r] : r);
      sumCopy += NowSeconds() - tc0;
    }
    bool lowfps_drive = false;   // [lowfps-fix] 本对 frames/t 是否走 cadence（分数节拍 / 封顶 i/n）
    double lowfps_dt_ms = 0.0;   // 本对用于 n/t 的 dt = 真源到达间隔 EMA（不再用 drain 跨度！）
    double lowfps_span_ms = 0.0; // 本对渲染帧的时间戳跨度（诊断/退避判定；**不喂 cadence**）
    if (pending[r] && copyOk) {
      // [lowfps-fix] 本对渲染帧的时间戳跨度（drain 跨度）：只做诊断；**不再喂 cadence**。
      //   旧 task-50 拿它当 dt → 掉队/丢帧时跨度变大 → 加帧 → present 更堵 → 更慢（正反馈）。
      double real_dt_ms = 0.0;
      {
        const int prev_slot = (static_cast<int>(r) + Capture::kSlots - 1) % Capture::kSlots;
        const INT64 cur_ts = frame_src_ts[r];
        if (cur_ts > 0 && last_rendered_src_ts > 0 && last_rendered_slot == prev_slot) {
          const double dt_ms = double(cur_ts - last_rendered_src_ts) / 10000.0;
          if (dt_ms >= 8.0 && dt_ms <= 100.0) real_dt_ms = dt_ms;
        }
      }
      lowfps_span_ms = real_dt_ms;
      // [lowfps-fix] 真源到达间隔（wgc_capture 对每张帧、含被 drain 丢掉的中间帧都 UpdateSourceTime
      //   的 EMA）；无效时退回抓帧间隔 EMA（DDA / 刚启动）。
      const double ema_src_ms = capture.source_frame_ms() > 1.0
                                    ? capture.source_frame_ms()
                                    : ema_dt * 1000.0;
      const double disp_ms = 1000.0 / static_cast<double>(display_hz);
      double src_fps_true = capture.source_fps();
      if (pacing.test_ema_fps > 0.0) src_fps_true = pacing.test_ema_fps;  // 测试专用
      if (g_force_mult != last_seen_mult) {  // 热键/托盘改倍率 → 清分数节拍余数/governor
        last_seen_mult = g_force_mult;
        gov.Reset();
      }

      // [lowfps-fix] guard：真源 EMA 滞回（<12 持续 2s → 1x 直通；≥18 持续 2s → 恢复），默认开。
      gov.UpdateGuard(NowSeconds(), src_fps_true);
      if (gov.guard_just_on) {
        ++guard_sw_on;
        Logf("[guard] 低帧保护 开启：真源 EMA %.1f fps < %.1f 持续 %.1fs → 直通 1x（不插帧/NPU）",
             src_fps_true, gov.cfg.guard_lo, gov.cfg.guard_hold_s);
      }
      if (gov.guard_just_off) {
        ++guard_sw_off;
        Logf("[guard] 低帧保护 关闭：真源 EMA %.1f fps >= %.1f 持续 %.1fs → 恢复插帧",
             src_fps_true, gov.cfg.guard_hi, gov.cfg.guard_hold_s);
      }

      // 倍率：手动 3/4（强制）> 低帧自适应分数节拍（默认开）> 旧逻辑（XMX_LOWFPS_AUTO=0 回旧）。
      //   - 手动 --mult 3/4 强制仍生效（不被低帧节拍改）；mult=1 保持 1x 直通；
      //   - 手动 mult=2 / auto(mult=0) 都走 governor（60fps 仍 2；低帧 cap 分档 + 压力退避）。
      frames = 2;
      if (g_force_mult >= 3) {
        frames = static_cast<uint32_t>(std::clamp(g_force_mult, 3, 4));
      } else if (g_force_mult == 1) {
        frames = 1;
      } else if (pacing.lowfps_auto) {
        // [lowfps-fix] cadence dt = 真源到达间隔 EMA（测试可 XMX_LOWFPS_TEST_DT_MS 强制）。
        lowfps_dt_ms = ema_src_ms;
        if (pacing.test_dt_ms > 0.0) lowfps_dt_ms = pacing.test_dt_ms;
        if (real_dt_ms > 0.0 || src_fps_true > 1.0 || pacing.test_dt_ms > 0.0) {
          const LowfpsDecision dec = gov.Decide(NowSeconds(), lowfps_dt_ms, src_fps_true, disp_ms);
          frames = dec.frames;
          lowfps_drive = dec.drive;
          lowfps_last_cap = dec.cap;
          if (g_force_mult == 2 && dec.drive && frames < 2) frames = 2;  // 手动 2x：cadence 至少 2x
        } else {
          frames = 2;  // DDA / 源率不可信：固定 2x（旧行为）
        }
      } else if (g_force_mult > 0) {
        frames = static_cast<uint32_t>(std::clamp(g_force_mult, 1, 4));
      } else {
        // ---- 旧逻辑（XMX_LOWFPS_AUTO=0 回旧）：自适应（显示刷新率 / 真源帧率，四舍五入 1~4x）----
        const double sfps = src_fps_true;
        // DDA 没有源帧时间戳：没有可信源帧率时固定回到 2x（用户主场景）；要 3x/4x 用 --mult。
        if (sfps > 1.0) {
          frames = static_cast<uint32_t>(std::clamp(
              static_cast<int>(std::lround(double(display_hz) / sfps)), 1, 4));
        } else {
          frames = 2;
        }
      }
      // guard 优先（auto 路径 Decide 已给 1x；old/force 路径在这里套 1x 直通）
      if (gov.guard_on && frames > 1) {
        frames = 1;
        lowfps_drive = false;
        gov.cad.Reset();  // guard 直通期间不累计分数余数
      }
      lowfps_guard_on = gov.guard_on;
      last_frames = frames;

      // [view-motion] t_mode=3（等速）：t = 1 - D/对间隔；对间隔用「RenderPair 调用间隔 EMA」
      //   而不是本对 dt —— 同一 t 让 prev→synth 与 synth→cur 两步速度相等（dt=33/50 时不再
      //   先慢后猛跳）。无 drain 稳态 T̄≈dt≈16.7 → t=.5（与 v8 行为重合）。
      {
        const double nowp = NowSeconds();
        if (last_pair_wall > 0.0) {
          const double pd = (nowp - last_pair_wall) * 1000.0;
          if (pd > 4.0 && pd < 200.0) {
            ema_pair_ms = ema_pair_ms <= 0.0 ? pd : ema_pair_ms * 0.8 + pd * 0.2;
          }
        }
        last_pair_wall = nowp;
      }
      if (lowfps_drive) {
        // [lowfps-cadence] 分数节拍：t_base=0、t_step = D / 本对实际 dt → t_i = i*D/dt，
        //   合成帧正好落在显示槽 i 上（真实帧 t=1）。要覆盖 t_mode=3 的 2x 特例（1−D/T̄）：
        //   新节拍下 n 填满 dt/D 个显示槽、prev→synth 间隔就是 1 个 D（不再是 T̄−D），
        //   所以 2 帧也按 i*D/dt；60fps@120Hz 时 D/dt=0.5，与旧 t 完全相同。
        //   若被 kMaxPresentFrames 截顶（15–19fps，raw>6）：dt 填不满 n 个槽 → 改用 t_step=1/n
        //   （t_i=i/n 把整个源间隔均分，避免最后一步从 i*D/dt 猛跳到 1）。
        // [flicker-fix] XMX_LOWFPS_T_PAIR=1：t 用「对周期 EMA」ema_pair_ms（实际交付节拍 25.4ms）
        //   而不是源到达 EMA（22.9ms）。live v11.9：t_step=D/dt_ema=0.367 但实际对周期 25.42ms
        //   → 显示槽 i 的相位应为 i·8.333/25.42=0.328；用 EMA 让 t 系统性偏大 ~11%（0.364 vs 0.328）。
        //   默认 0 = 旧行为（不动 n）。
        const bool t_pair_ok = pacing.lowfps_t_pair && ema_pair_ms > 4.0;
        const double lowfps_t_dt = (lowfps_cad.last_capped && frames >= 2)
                                       ? double(frames) * disp_ms
                                       : (t_pair_ok ? ema_pair_ms : lowfps_dt_ms);
        renderer.set_t_mode(0);
        renderer.set_timing(static_cast<float>(lowfps_t_dt), 1000.0f / static_cast<float>(display_hz));
      } else {
        renderer.set_t_mode(pacing.t_mode);
        const double src_ms_used = (frames > 1 && real_dt_ms > 0.0) ? real_dt_ms : ema_src_ms;
        const double timing_ms =
            (pacing.t_mode == 3 && ema_pair_ms > 1.0) ? ema_pair_ms : src_ms_used;
        renderer.set_timing(static_cast<float>(timing_ms), 1000.0f / static_cast<float>(display_hz));
      }
      if (pacing.lowfps_trace && lowfps_drive) {
        // 验证用：dt → frames → t 序列（与 RecordPresentCommands 同式，t_base=0）
        const bool t_pair_ok = pacing.lowfps_t_pair && ema_pair_ms > 4.0;
        const double lowfps_t_dt = (lowfps_cad.last_capped && frames >= 2)
                                       ? double(frames) * disp_ms
                                       : (t_pair_ok ? ema_pair_ms : lowfps_dt_ms);
        const float dtf = static_cast<float>(lowfps_t_dt);
        const float Df = 1000.0f / static_cast<float>(display_hz);
        char tb[160];
        int tl = 0;
        for (uint32_t ti = 1; ti <= frames - 1 && tl < (int)sizeof(tb) - 16; ++ti)
          tl += snprintf(tb + tl, sizeof(tb) - tl, "%s%.4f", ti > 1 ? "," : "", LowfpsTAt(ti, dtf, Df));
        if (frames <= 1) tb[0] = '\0';
        Logf("[lowfps-trace] dt=%.2f -> frames=%u (acc=%.3f, raw=%u, D=%.3f Hz=%d) t=[%s] tnow=%.4f",
             lowfps_dt_ms, frames, lowfps_cad.acc, lowfps_cad.last_raw_frames, Df, display_hz, tb,
             NowSeconds());
      }

      bool gpu_stall = false;
      if (capture.zero_copy()) {
        // 零拷贝：先等该槽上一次 present 用完 desc_set_[r]（uCur），再改描述符绑定；
        // 否则会在 present CB 还在飞的时候 vkUpdateDescriptorSets / 复用 WGC 池纹理。
        const double tSpin0 = NowSeconds();
        bool retired = false;
        while (!(retired = renderer.TryRetirePresent(r))) {
          if (NowSeconds() - tSpin0 > 1.0) break;  // [batch-a-4] 上限 1s：GPU hang 不再卡死消息泵
          Sleep(0);
        }
        sumSpin += NowSeconds() - tSpin0;
        if (!retired) {
          // [batch-a-4] 未 retire 不能改绑定（present CB 可能还在读 desc）→ 跳过本对，调度重建
          gpu_stall = true;
          static double lastStallSpin = 0.0;
          if (NowSeconds() - lastStallSpin > 2.0) {
            lastStallSpin = NowSeconds();
            Logf("[main] 槽 r present 1s 未 retire → GPU stall，跳过本对并调度重建");
          }
          rebuild_due = true;
          rebuild_fails = 0;
          t_rebuild_retry = NowSeconds() + 0.5;
        } else {
          renderer.SetSlotTexture(r, frame_tex[r]);
          // [opt-gpuwork] prev 直采：uPrev 直接绑上一对渲染帧的池纹理（不拷贝）→ RecordPrevCopy 短路。
          if (prev_direct_on && prev_hold_tex >= 0) renderer.SetSlotPrevTexture(r, (uint32_t)prev_hold_tex);
        }
      }
      bool renderOk = false;
      if (!g_diag && !gpu_stall) {
        const double tr0 = NowSeconds();
        // [opt-p0] 把本对（槽 r）在 Grab 时快照的源帧时间戳随 RenderPair 带进 NpuPendingPair.src_ts
        renderOk = renderer.RenderPair(frames, r, frame_src_ts[r]);
        sumRender += NowSeconds() - tr0;
        if (!renderOk && !gpu_stall) {
          Logf("[main] 渲染失败，重建渲染器");
          renderer.Shutdown();
          cfg.width = capture.width();
          cfg.height = capture.height();
  FillCaptureCfg(cfg, capture);
          if (!renderer.Init(cfg)) {
            // [batch-a-4] 原「退出」= break 退进程；改为交给顶部门做完整重建（含采集重开）
            Logf("[main] 渲染器重建失败 → 调度重建重试");
            rebuild_due = true;
            t_rebuild_retry = NowSeconds() + 1.0;
          }
          prev_hold_tex = -1;  // [opt-gpuwork] 新渲染器无 prev 绑定 → 回旧拷贝路径
        } else {
          // [lat] 修口径：用「本次 RenderPair 真正 Finish 的那一对」在 Start 时快照的源帧时间戳
          // （NpuPendingPair.src_ts → FinishOneNpuPair 设 last_npu_finished_src_ts_）。
          // 不用 Finish 后的 frame_tex[fslot] 去反查池纹理时间戳（下标可被复用/覆盖）。
          // WGC=SystemRelativeTime；DDA=LastPresentTime（同基 QPC 100ns，仅作对照/冒烟）。
          // 非 async/无 Finish 时 last_npu_finished_src_ts()==0 → 不记样本（同旧行为）。
          const INT64 st = renderer.last_npu_finished_src_ts();
          if (st > 0) {
            const double lat = (QpcNow100ns() - double(st)) / 10000.0;
            if (lat > 0.0 && lat < 1000.0) {
              lat_sum += lat;
              if (lat > lat_max) lat_max = lat;
              ++lat_n;
            }
          }
          // [opt-pacing] 记录本次渲染的槽/源帧 ts：下一对算真实源间隔并校验 prev 槽连续
          last_rendered_src_ts = frame_src_ts[r];
          last_rendered_slot = static_cast<int>(r);
          if (gov.guard_on) ++guard_win_pairs;
          // [lowfps-fix] 压力退避（pair 级）：本对 frames>=3 且 presblk / 整对墙钟 / acquire 超阈
          //   → 立刻退 frames=2（level1）或 1x（level2），2.5s 迟滞。60fps(frames=2) 永不触发。
          {
            const double tPairNow = NowSeconds();
            const double pair_wall_ms = (tPairNow - tr0) * 1000.0;
            const double acq_ms = double(renderer.last_acquire_ms());
            // [srcpause-fix] 源暂停：acq 等图极大且占 pair 墙钟绝对多数（RE9 菜单 400.7/407.9ms）→
            //   不是 GPU 压力。清退避 streak/窗口/EMA，且本对不参与 pair 级触发/短探测失败判定。
            const bool srcpaused_pair =
                srcpause_on && tPairNow >= srcpause_cooldown_until &&
                (gov.IsSourcePausePair(pair_wall_ms, acq_ms) ||
                 gov.IsSourceStallPair(pair_wall_ms));
            if (srcpaused_pair) {
              char why[96];
              snprintf(why, sizeof(why), "%s: pair %.1f ms acq %.1f ms",
                       gov.IsSourcePausePair(pair_wall_ms, acq_ms) ? "acq-pause" : "extreme-stall",
                       pair_wall_ms, acq_ms);
              srcpause_recover(tPairNow, why);
            }
            // [srcpause-fix] 恢复后短宽限（默认 1.5s）：暂停后首对 NPU 冷启动/排空不算 GPU 压力。
            if (!srcpaused_pair && tPairNow >= srcpause_grace_until) {
            const int bo_why = gov.ObservePair(tPairNow, frames, pair_wall_ms,
                                               double(renderer.last_presblk_ms()), acq_ms);
            if (bo_why) {
              ++lowfps_backoff_events;
              Logf("[lowfps] 压力退避 触发(对级): %s | frames=%u pair=%.1f ms presblk=%.1f acq=%.1f ms → level=%d%s（%.1fs 迟滞）",
                   LowfpsBackoffReasonName(bo_why), frames, pair_wall_ms,
                   double(renderer.last_presblk_ms()), double(renderer.last_acquire_ms()),
                   gov.backoff_level, gov.backoff_level == 2 ? " (1x 直通)" : " (frames=2)",
                   gov.cfg.backoff_hold_s);
            }
            // [re9-degrade v11.3] 短探测：只给「一对」2x 的机会；pair wall 一慢（>25ms）立即认输，
            //   下一个循环顶部进入原生直通。原来要等 2s 窗判定 → 28–44fps 的 2s 掉档。
            if (gov.backoff_level == 1 && gov.backoff_probe && frames >= 2 &&
                renderer.npu_async_depth() == 1 && pair_wall_ms > re9ShortProbeMs) {
              if (gov.ProbeFailNow(NowSeconds())) {
                ++lowfps_backoff_events;
                Logf("[re9-degrade] 2x 短探测失败(depth1): pair %.1f ms > %.0f → level=2，hold %.1fs，探测失败=%d",
                     pair_wall_ms, re9ShortProbeMs, gov.BackoffLeft(NowSeconds()),
                     gov.backoff_probe_fails);
                // [re9-degrade v11.5] depth1 探测失败 = 我们的小提交在 GPU 99% 场景被排到游戏帧后面
                //   （CB1wait 30–44ms）。实测改 depth=3（Start 后不立即等 CB1，先让 2 对在途，
                //   等最老一对时其 CB1 已跑完）→ CB1wait 1.2–3.5ms、epoch 11ms、out 99–100fps。
                //   所以下一次 hold 到期用 depth3 再探测一次（成功留 depth3、失败才回原生）。
                if (switch_npu_depth3()) {
                  // [startup-fast 2026-12-21] 既然切了 depth3，立刻用它再探一次，**不再等 5/10/20s hold**：
                  //   原来 ProbeFailNow 先进入 level2 等到 20s 才用 depth3 探测（live 213285→213291 20s 空等）。
                  //   BeginProbe 把 level2 直接拉回 level1(2x 探测，上限 2.5s) → 下一对就是 depth3 2x；
                  //   探测窗安然度过 → level0 正常 cadence。若 depth3 也失败 → 照常指数 hold。
                  gov.BeginProbe(NowSeconds());
                  Logf("[re9-degrade] depth 1→3 立即再探测（不等 hold）：level1 2x probe，上限 %.1fs（CB1wait 40ms→1–3ms 实测）",
                       gov.BackoffLeft(NowSeconds()));
                }
              }
            }
            // [startup-fast 2026-12-21] 启动期逐对快探：冷启动 depth1 头几对 pair wall 就已 >「短探测」
            //   阈值（25ms；再按真源间隔放宽到 max(25, 1.5×源帧间隔) 防 30fps 轻载误切）→ 连续 2 对
            //   就直接 depth 1→3，不用等 2s 窗判定（窗级快路仍兜底）。轻载 pair 4–6ms 永不触发。
            if (startup_fast_on && (tPairNow - tRunStart) < startup_fast_window_s &&
                gov.backoff_level == 0 && renderer.npu_async_depth() == 1 && frames >= 2) {
              const double src_ms = 1000.0 / std::max(1.0, capture.source_fps());
              const double slow_ms = std::max(re9ShortProbeMs, 1.5 * src_ms);
              if (pair_wall_ms > slow_ms) {
                ++startup_slow_pairs;
                if (startup_slow_pairs >= 2 && switch_npu_depth3()) {
                  gov.Reset();
                  stall_reset_due = false;
                  // 切换后把本窗统计清零 → 下一窗全是 depth3 的干净数据（不让 depth1 慢对混进来误判）。
                  fps_t0 = tPairNow;
                  fps_count = 0;
                  guard_win_pairs = 0;
                  for (auto& h : lowfps_hist) h = 0;
                  lowfps_win_n = lowfps_win_frames = lowfps_drive_n = 0;
                  lowfps_win_dt_sum = 0.0;
                  lowfps_win_span_n = 0;
                  lowfps_win_span_sum = 0.0;
                  stall_win_t0 = tPairNow;
                  stall_win_n = 0;
                  Logf("[startup-fast] 启动期 depth1 连续 %d 对 pair > %.0f ms（本对 %.1f ms）→ 直接 depth 1→3 + 回 cadence | 源EMA %.1f fps",
                       startup_slow_pairs, slow_ms, pair_wall_ms, capture.source_fps());
                }
              } else {
                startup_slow_pairs = 0;
              }
            }
            }  // [srcpause-fix] if (!srcpaused_pair && tPairNow >= srcpause_grace_until)
          }
          // [present-stall] 逐对看门狗：单对「呈现」墙钟 >100ms → 标记复位；
          //   另外统计 1s 窗的渲染 fps，<20 → 也标记复位（复位后 2–4s 静默期不判，避开启动/重建）。
          //   [lowfps-stability] srcgap grace 内全部静默；低帧时单对阈值按 stall_block_eff_ms() 放宽，
          //   绝对「渲染 fps<20」窗判据关闭（32–40fps 源上它必然反复误触发 → 软复位/rebuild 循环）。
          if (stall_wd_on) {
            const double tW = NowSeconds();
            if (LowfpsStallWatchdogSuppressed(tW, stall_srcgap_until, srcpause_grace_until)) {
              // 源帧大空档后的 grace：重新开窗，不判 stall。
              stall_streak = 0;
              stall_win_t0 = tW;
              stall_win_n = 0;
            } else if (tW >= stall_grace_until) {
              const bool lowfps_wd = stall_lowfps_now();
              const double blockEff = stall_block_eff_ms(frames);
              const double presNow = double(renderer.last_present_ms());
              if (presNow > blockEff) {
                ++stall_streak;
                if (!stall_reset_due) {
                  Logf("[present-stall] 本对呈现 %.1f ms > %.0f ms（连续 %d；等图 %.1f / 单帧 %.1f ms；源EMA %.1f fps frames=%u lowfps=%d）→ 标记复位",
                       presNow, blockEff, stall_streak, double(renderer.last_acquire_ms()),
                       double(renderer.last_gpu_ms()), capture.source_fps(), frames,
                       lowfps_wd ? 1 : 0);
                  stall_reset_due = true;
                }
              } else {
                stall_streak = 0;
                if (presNow > stall_block_ms) {
                  // 旧阈值会触发，被低帧自适应阈值放过（诊断证据；限频 2s）。
                  ++stall_suppressed;
                  if (tW - stall_suppress_log_t > 2.0) {
                    stall_suppress_log_t = tW;
                    Logf("[present-stall] 低帧抑制: 本对呈现 %.1f ms > %.0f 但 ≤ 放宽阈值 %.0f ms（源EMA %.1f fps frames=%u frac=%d）→ 不触发",
                         presNow, stall_block_ms, blockEff, capture.source_fps(), frames,
                         gov.frac_on ? 1 : 0);
                  }
                }
              }
              if (stall_win_t0 <= 0.0) stall_win_t0 = tW;
              ++stall_win_n;
              const double wdt = tW - stall_win_t0;
              if (wdt >= 1.0) {
                const double wfps = double(stall_win_n) / wdt;
                if (wfps < 20.0 && !stall_reset_due) {
                  if (lowfps_wd) {
                    // 低帧：绝对 20fps 判据不适用（渲染的是 pair，源本身只有 30–40fps）。
                    ++stall_suppressed;
                    if (tW - stall_suppress_log_t > 2.0) {
                      stall_suppress_log_t = tW;
                      Logf("[present-stall] 低帧抑制: 1s 窗渲染 %.1f fps < 20 但源EMA %.1f fps（frac=%d guard=%d）→ 不计 stall",
                           wfps, capture.source_fps(), gov.frac_on ? 1 : 0, gov.guard_on ? 1 : 0);
                    }
                  } else if (tW > stall_win_ignore_until) {
                    Logf("[present-stall] 1s 窗渲染 %.1f fps < 20（n=%u）→ 标记复位", wfps, stall_win_n);
                    stall_reset_due = true;
                  }
                }
                stall_win_t0 = tW;
                stall_win_n = 0;
              }
            } else {
              // 静默期（刚恢复/刚重建）：重新开 1s 窗，不计 stall。
              stall_streak = 0;
              stall_win_t0 = tW;
              stall_win_n = 0;
            }
          }
        }
      }
      pending[r] = false;
      // [opt-gpuwork] prev 直采：本对（r）用 prev_hold_tex 当 uPrev → 旧 pin 的释放改为
      // 由本对 present fence 门控（rel_slot=i→r），随后把 pin 推进到本对纹理。
      if (prev_direct_on && capture.zero_copy() && renderOk) {
        if (prev_hold_tex >= 0) {
          for (int i = 0; i < rel_n; ++i)
            if ((int)rel_tex[i] == prev_hold_tex) rel_slot[i] = r;
        }
        prev_hold_tex = (int)frame_tex[r];
      }
      if (capture.zero_copy()) {
        if (rel_n >= 8) {  // 满了（正常不会走到；GPU 饱和时 rel 可涨到 8）
          // [rel-fix] 不能回收还在被下一对 uPrev 引用的 pin；先找**已经能立即 retire** 的非 pin 条目：
          //   TryRetirePresent 真·非阻塞（present fence 已完成 / 无在用 present）。
          //   旧逻辑无条件 WaitFence+`while(!TryRetirePresent) Sleep(0)`：rel 一满就每对白等 ~20ms
          //   （loop other 900–1500ms/2s → 30–45fps 正反馈）。只有**全部在途**才退回阻塞兜底。
          int k = -1;
          for (int i = 0; i < rel_n; ++i) {
            if (prev_direct_on && (int)rel_tex[i] == prev_hold_tex) continue;  // pin 不能动
            if (renderer.TryRetirePresent(rel_slot[i])) {
              k = i;
              break;
            }
          }
          double wait_ms = 0.0;
          if (k < 0) {  // 所有条目都还在途 → 退回旧阻塞兜底（极罕见）
            k = 0;
            if (prev_direct_on) {
              while (k < rel_n && (int)rel_tex[k] == prev_hold_tex) ++k;
              if (k >= rel_n) k = 0;
            }
            const double tw0 = NowSeconds();
            renderer.WaitFence(rel_slot[k]);  // [batch-a-4] WaitFence 已有 3s 上限
            while (!renderer.TryRetirePresent(rel_slot[k])) {
              if (NowSeconds() - tw0 > 3.5) {
                // [batch-a-4] present fence 等不到（设备级 stall）→ 照常归还 + 调度重建：
                // 宁可有错帧，不卡死消息泵；本对纹理仍走下方 push，池账目不漏
                rebuild_due = true;
                t_rebuild_retry = NowSeconds() + 0.5;
                break;
              }
              Sleep(0);
            }
            wait_ms = (NowSeconds() - tw0) * 1000.0;
          }
          renderer.TryWaitFence(rel_slot[k]);
          capture.ReleaseTexture((int)rel_tex[k]);
          for (int i = k + 1; i < rel_n; ++i) {
            rel_tex[i - 1] = rel_tex[i];
            rel_slot[i - 1] = rel_slot[i];
          }
          --rel_n;
          static double lastRelWarn = 0.0;
          const double trw = NowSeconds();
          if (trw - lastRelWarn > 2.0) {
            lastRelWarn = trw;
            Logf("[rel] rel_n=8 强制回收 entry=%d 等待 %.1f ms（%s）", k, wait_ms,
                 wait_ms > 0.0 ? "阻塞兜底" : "非阻塞");
          }
        }
        rel_tex[rel_n] = frame_tex[r];
        rel_slot[rel_n] = r;
        ++rel_n;
      }
      // [re9-degrade] 1x 保持期间 NPU 会被闲置：实测 idle 5–10s 后首次推理 492–510ms
      //   （日志 184645：NPU infer 497.29ms / CB1wait 12.34ms，CB1wait 正常）→ 2x 探测首对
      //   510ms → present-stall 软复位。每 1.5s 做一次零输入 keep-alive 推理把 NPU 保持热。
      if (renderOk && frames == 1 && gov.backoff_level == 2 && renderer.ifnet_rife_npu()) {
        static double lastNpuKeepAliveT = 0.0;
        static int npuKeepAliveN = 0, npuKeepAliveSlowN = 0;
        const double tk = NowSeconds();
        if (lastNpuKeepAliveT <= 0.0 || tk - lastNpuKeepAliveT >= 1.5) {
          lastNpuKeepAliveT = tk;
          const double tk0 = NowSeconds();
          const bool kok = renderer.NpuKeepAlive();
          const double kms = (NowSeconds() - tk0) * 1000.0;
          ++npuKeepAliveN;
          if (kms > 50.0) ++npuKeepAliveSlowN;
          if (npuKeepAliveN <= 3 || kms > 50.0 || !kok)
            Logf("[re9-degrade] NPU keep-alive #%d %s %.2f ms（1x 保持中，累计慢=%d）",
                 npuKeepAliveN, kok ? "ok" : "FAIL", kms, npuKeepAliveSlowN);
        }
      }
      ++fps_count;
      // [lowfps-cadence] 本窗 frames 分布（含所有成功渲染的对；guard 1x 也计入 → 直方图有 1x 桶）
      if (!g_diag && frames >= 1 && frames <= Renderer::kMaxPresentFrames) {
        ++lowfps_hist[frames];
        ++lowfps_win_n;
        lowfps_win_frames += frames;
        if (lowfps_drive) {
          ++lowfps_drive_n;
          lowfps_win_dt_sum += lowfps_dt_ms;
          lowfps_last_dt = lowfps_dt_ms;
          lowfps_last_acc = lowfps_cad.acc;
          lowfps_last_frames = frames;
        }
      }
      // [lowfps-fix] 本窗渲染帧跨度（诊断：span vs 真源间隔；不参与 cadence）
      if (lowfps_span_ms > 0.0) {
        lowfps_win_span_sum += lowfps_span_ms;
        ++lowfps_win_span_n;
      }
      const double now = NowSeconds();
      const double t2s0 = now;
      if (now - fps_t0 >= 2.0) {
        const bool verbose = LogVerbose();
        const double win_sec = now - fps_t0;
        const double fps = fps_count / win_sec;
        // [lowfps-fix] 本窗 drain 丢帧（窗口级退避判定；[grab] 行之后 lastDrainDropped 才更新）
        const uint64_t winDropped = capture.drain_dropped() - lastDrainDropped;
        double src_fps_win = capture.source_fps();
        if (pacing.test_ema_fps > 0.0) src_fps_win = pacing.test_ema_fps;
        // [lowfps-cadence] 本窗帧数分布 / 平均倍率 / 输出 fps：分数节拍下 frames 逐对变化
        // （50fps→2/3、25fps→4/5），不能再拿最后一对的 frames 当整窗倍率。
        uint32_t hmin = 0, hmax = 0;
        for (uint32_t k = 1; k <= Renderer::kMaxPresentFrames; ++k) {
          if (lowfps_hist[k]) {
            if (!hmin) hmin = k;
            hmax = k;
          }
        }
        const double avg_out_frames =
            lowfps_win_n > 0 ? double(lowfps_win_frames) / double(lowfps_win_n) : double(frames);
        const double out_fps = lowfps_win_n > 0 ? double(lowfps_win_frames) / win_sec : fps * frames;
        // ---- 默认摘要（6 行/2s）：[main] 渲染、[perf]、[lat]、[grab]、[pace]、[lowfps] ----
        // XMX_LOG_VERBOSE=1 恢复逐项明细：[capture]/[ddastat]/[capture2]、[grab]/[pace] 全量、
        // [guard]、[fence]/[loop2]、[ifnet-npu]/[npu-async] 分段。
        if (hmin > 0 && hmin != hmax) {
          // 混合倍率窗（分数节拍）：平均倍率 + 实际输出帧数/秒
          Logf("[main] 渲染 %.1f fps -> 输出 平均 %.2fx (%.0f fps), 等帧+拿图 %.1f/呈现 %.1f/栅栏 %.1f ms, 单帧 %.2f ms | 源窗口 %.1f ms (%.1f fps)",
               fps, avg_out_frames, out_fps, renderer.last_acquire_ms(),
               renderer.last_present_ms(), renderer.last_wait_ms(), renderer.last_gpu_ms(),
               capture.source_frame_ms(), capture.source_fps());
        } else {
          Logf("[main] 渲染 %.1f fps -> 输出 %ux (%.0f fps), 等帧+拿图 %.1f/呈现 %.1f/栅栏 %.1f ms, 单帧 %.2f ms | 源窗口 %.1f ms (%.1f fps)",
               fps, frames, out_fps, renderer.last_acquire_ms(), renderer.last_present_ms(),
               renderer.last_wait_ms(), renderer.last_gpu_ms(), capture.source_frame_ms(),
               capture.source_fps());
        }
        // [focus-pause] 2s 窗的「前台/遮挡」证据行：hwnd_match 严格按 GetForegroundWindow()==target/
        // 子窗口链判定；fg 前缀 game/ 还是 other/ 便于 grep；evt=FrameArrived 事件数、grabpoll=Grab 轮询数。
        {
          const HWND fgNow = GetForegroundWindow();
          const bool fgStrictNow = IsTargetForegroundNow(target_window);
          const uint64_t sigNow = capture.frame_signals_total();
          const uint64_t attNow = capture.grab_attempts();
          Logf("[fg] fg=%s/%s hwnd_match=%d iconic=%d visible=%d paused=%d forced=%d | evt=%llu grabpoll=%llu",
               fgStrictNow ? "game" : "other", ProcLabelForLog(fgNow).c_str(), fgStrictNow ? 1 : 0,
               IsIconic(target_window) ? 1 : 0, IsWindowVisible(target_window) ? 1 : 0,
               focus_paused ? 1 : 0, focus_test_force ? 1 : 0,
               (unsigned long long)(sigNow >= lastFgSignals ? sigNow - lastFgSignals : sigNow),
               (unsigned long long)(attNow >= lastFgAttempts ? attNow - lastFgAttempts : attNow));
          lastFgSignals = sigNow;
          lastFgAttempts = attNow;
          lastFocusLogT = NowSeconds();
        }
        {
          const uint64_t a = capture.grab_attempts();
          const uint64_t g = capture.grab_frames();
          const double cw = capture.copy_wait_ms();
          const uint64_t raw = capture.grab_new_frames();
          const uint64_t to = capture.grab_timeouts();
          const uint64_t nf = capture.grab_no_frame();
          if (verbose) {
            Logf("[capture] 轮询 %llu 次 / 新帧 %llu / 源帧累积 %u / 等 %s %.1f ms / 源窗口 %.1f ms (%.1f fps)",
                 (unsigned long long)(a - lastAttempts), (unsigned long long)(g - lastGrabbed),
                 capture.last_accumulated_frames(), g_capture_wgc ? "D3D12 fence" : "D3D11 拷贝",
                 cw - lastCopyWait, capture.source_frame_ms(), capture.source_fps());
            if (!g_capture_wgc) {
              Logf("[ddastat] DDA 新画面 %llu 次/2s（被消费 %llu 次）/ 累计平均 AccumulatedFrames %.2f",
                   (unsigned long long)(raw - lastRawNew), (unsigned long long)(g - lastGrabbed),
                   capture.accum_frames_avg());
              Logf("[capture2] timeout %llu 次 / 无新帧(no-frame) %llu 次",
                   (unsigned long long)(to - lastTimeouts),
                   (unsigned long long)(nf - lastNoFrame));
            }
          }
          disp_to = to - lastTimeouts;
          disp_nf = nf - lastNoFrame;
          lastAttempts = a;
          lastGrabbed = g;
          lastCopyWait = cw;
          lastRawNew = raw;
          lastTimeouts = to;
          lastNoFrame = nf;
        }
        // [perf] NPU 路径的真实含义：npuin（GPU 采样+桥）| prevcopy（prev 拷贝）| epoch（CPU 墙钟）。
        // 默认把 NPU 每窗统计（infer / CB1wait / presblk）并进同一行；verbose 另行分段。
        float fms = 0, rms = 0, pms = 0;
        const bool have_pt = renderer.pass_times(&fms, &rms, &pms);
        Renderer::NpuStats ns;
        const bool have_ns = renderer.take_npu_stats(&ns);
        if (have_pt) {
          last_flow = fms;
          last_refine = rms;
          last_render = pms;
          if (renderer.ifnet_npu()) {
            if (have_ns) {
              Logf("[perf] npuin %.2f | prevcopy %.2f | epoch %.2f ms | 合计 %.2f ms | NPU infer %.2f (max %.2f) / CB1wait %.2f / presblk %.2f (n=%u, defer=%d)",
                   fms, rms, pms, fms + rms + pms, ns.infer_ms, ns.infer_max_ms, ns.cb1_wait_ms,
                   ns.presblk_ms, ns.n, ns.defer ? 1 : 0);
            } else {
              Logf("[perf] npuin %.2f | prevcopy %.2f | epoch %.2f ms | 合计 %.2f ms", fms, rms, pms,
                   fms + rms + pms);
            }
          } else {
            Logf("[perf] 光流 %.2f ms | XMX %.2f ms | 合成 %.2f ms | 合计 %.2f ms", fms, rms, pms,
                 fms + rms + pms);
          }
        }
        if (lat_n > 0) {
          Logf("[lat] 源帧→present 平均 %.2f ms / 最大 %.2f ms (n=%u；WGC SystemRelativeTime / DDA LastPresentTime → RenderPair 返回)",
               lat_sum / lat_n, lat_max, lat_n);
          lat_sum = 0.0;
          lat_max = 0.0;
          lat_n = 0;
        }
        // [opt-p0] [grab] gap（源帧时间戳→Grab 完成；WGC=SystemRelativeTime，DDA=LastPresentTime）
        // + 有界 drain 丢帧计数。gap 大 = WGC 帧池 backlog；drain 生效后应掉到 ≈0–1 个源帧间隔。
        {
          const uint64_t dropped = capture.drain_dropped();
          const uint64_t events = capture.drain_events();
          if (grab_gap_n > 0 || dropped != lastDrainDropped || events != lastDrainEvents) {
            if (verbose) {
              Logf("[grab] gap avg %.2f ms / max %.2f ms / min %.2f ms (n=%u) | drain 窗内丢 %llu 帧/%llu 次 | 累计丢 %llu 帧 / 累计 %llu 次 / 单次最多 %u / 额外轮询 %llu / 触顶 %llu",
                   grab_gap_n ? grab_gap_sum / double(grab_gap_n) : 0.0, grab_gap_max, grab_gap_min,
                   grab_gap_n, (unsigned long long)(dropped - lastDrainDropped),
                   (unsigned long long)(events - lastDrainEvents), (unsigned long long)dropped,
                   (unsigned long long)events, capture.drain_max_dropped(),
                   (unsigned long long)capture.drain_polls(),
                   (unsigned long long)capture.drain_capped());
            } else {
              Logf("[grab] gap avg %.2f / max %.2f ms (n=%u) | drain 窗内丢 %llu 帧/%llu 次 | 累计丢 %llu 帧/%llu 次",
                   grab_gap_n ? grab_gap_sum / double(grab_gap_n) : 0.0, grab_gap_max, grab_gap_n,
                   (unsigned long long)(dropped - lastDrainDropped),
                   (unsigned long long)(events - lastDrainEvents), (unsigned long long)dropped,
                   (unsigned long long)events);
            }
            grab_gap_sum = grab_gap_max = grab_gap_min = 0.0;
            grab_gap_n = 0;
            lastDrainDropped = dropped;
            lastDrainEvents = events;
          }
        }
        // [opt7] main-loop 归因（每 2s 窗各段合计）；默认只把 other 并入 [pace] 一行。
        double loopOtherMs = 0.0;
        if (loopCount > 0) {
          const double n = double(loopCount);
          disp_fence = float(sumFence * 1000.0 / n);
          disp_copy = float(sumCopy * 1000.0 / n);
          disp_render = float(sumRender * 1000.0 / n);
          disp_grab = float(sumGrab * 1000.0 / n);
          const double totMs = sumIter * 1000.0;
          const double accMs = (sumFence + sumCopy + sumRender + sumGrab + sumSleep1 + sumRel +
                                sumSpin + sumZ + sumStat + sumPeek + sum2s) * 1000.0;
          loopOtherMs = totMs - accMs;
          WgcCapture::Prof wprof{};
          capture.take_wgc_prof(&wprof);
          if (verbose) {
            Logf("[fence] 抓前(等槽c) %.1f ms x%u 次 / 渲前(等槽r) %.1f ms x%u 次",
                 sumFenceGrab * 1000.0, nFenceGrab, sumFenceRender * 1000.0, nFenceRender);
            Logf("[loop2] 迭代 %u 次，%.0fms/2s = render %.0f + grab %.0f + sleep1 %.0f + rel %.0f + spin %.0f + z %.0f + stat %.0f + peek %.0f + copy %.0f + fence %.0f + 2s %.0f + other %.0f",
                 loopCount, totMs, sumRender * 1000.0, sumGrab * 1000.0, sumSleep1 * 1000.0,
                 sumRel * 1000.0, sumSpin * 1000.0, sumZ * 1000.0, sumStat * 1000.0,
                 sumPeek * 1000.0, sumCopy * 1000.0, sumFence * 1000.0, sum2s * 1000.0,
                 loopOtherMs);
            // [cap-eff] 每对(平均)归因：grab/copy/fence/sleep1 + WGC 逐段（try/drain/surface/…）
            const double pn = fps_count > 0 ? double(fps_count) : 1.0;
            Logf("[loop2-pair] 每对 %.1f 对: iter %.2f | render %.2f grab %.2f copy %.2f fence %.2f sleep1 %.2f peek %.2f rel %.2f spin %.2f | evwait %u 次 %.1f ms | wgc try %.2f drain %.2f surf %.2f desc %.2f lookup %.2f qsignal %.2f wait %.2f (阻塞 %.2f, %llu/%llu 次) polls %llu sigs %llu qsignals %llu",
                 double(fps_count), sumIter * 1000.0 / pn, sumRender * 1000.0 / pn,
                 sumGrab * 1000.0 / pn, sumCopy * 1000.0 / pn, sumFence * 1000.0 / pn,
                 sumSleep1 * 1000.0 / pn, sumPeek * 1000.0 / pn, sumRel * 1000.0 / pn,
                 sumSpin * 1000.0 / pn, nEvWait, sumEvWait * 1000.0,
                 wprof.try_ms * 1000.0 / pn, wprof.drain_ms * 1000.0 / pn,
                 wprof.surf_ms * 1000.0 / pn, wprof.desc_ms * 1000.0 / pn,
                 wprof.lookup_ms * 1000.0 / pn, wprof.signal_ms * 1000.0 / pn,
                 wprof.wait_ms * 1000.0 / pn, wprof.wait_block_ms * 1000.0 / pn,
                 (unsigned long long)wprof.wait_blocked, (unsigned long long)wprof.wait_calls,
                 (unsigned long long)wprof.polls, (unsigned long long)wprof.signals,
                 (unsigned long long)wprof.qsignals);
          }
          sumSleep1 = sumRel = sumSpin = sumZ = sumStat = sumPeek = sum2s = sumIter = 0.0;
          sumEvWait = 0.0;
          nEvWait = 0;
          sumFence = sumCopy = sumRender = sumGrab = 0.0;
          sumFenceGrab = sumFenceRender = 0.0;
          nFenceGrab = nFenceRender = 0;
          loopCount = 0;
        }
        // [opt-p0] [pace] present 间隔直方图（每次 vkQueuePresentKHR 的 QPC 起始时刻差）+ 调用阻塞。
        // 默认 1 行摘要（含 loop other）；verbose 保留全量直方图/样本数。
        {
          Renderer::PresentPaceStats ps;
          if (renderer.take_present_pace(&ps)) {
            if (verbose) {
              Logf("[pace] present 间隔 ms: <4:%u 4-10:%u 10-20:%u 20-40:%u >40:%u | avg %.2f / p50 %.2f / p90 %.2f / max %.2f | >12ms %u/%u | >20ms %u/%u | 调用阻塞[主线程] avg %.2f / max %.2f ms (n=%u) | worker阻塞 avg %.2f / max %.2f ms (n=%u) | 等锁 avg %.2f / max %.2f ms (n=%u) | 等图 avg %.2f / max %.2f ms (n=%u)",
                   ps.hist[0], ps.hist[1], ps.hist[2], ps.hist[3], ps.hist[4], ps.avg_ms, ps.p50_ms,
                   ps.p90_ms, ps.max_ms, ps.over12, ps.n, ps.over20, ps.n, ps.blk_avg_ms, ps.blk_max_ms, ps.blk_n,
                   ps.wblk_avg_ms, ps.wblk_max_ms, ps.wblk_n, ps.qwait_avg_ms, ps.qwait_max_ms,
                   ps.qwait_n,
                   ps.acq_avg_ms, ps.acq_max_ms, ps.acq_n);
            } else {
              Logf("[pace] present 间隔 p50 %.2f / p90 %.2f / max %.2f ms | >12ms %u/%u | >20ms %u/%u | 阻塞[主线程] avg %.2f / max %.2f (n=%u) | worker阻塞 avg %.2f / max %.2f (n=%u) | 等锁 avg %.2f / max %.2f (n=%u) | 等图 avg %.2f / max %.2f | loop other %.0f ms",
                   ps.p50_ms, ps.p90_ms, ps.max_ms, ps.over12, ps.n, ps.over20, ps.n, ps.blk_avg_ms,
                   ps.blk_max_ms, ps.blk_n, ps.wblk_avg_ms, ps.wblk_max_ms, ps.wblk_n,
                   ps.qwait_avg_ms, ps.qwait_max_ms, ps.qwait_n, ps.acq_avg_ms, ps.acq_max_ms,
                   loopOtherMs);
            }
            if (ps.swwait_n > 0) {
              Logf("[present-queue] 等交换链锁 avg %.2f / max %.2f ms (n=%u) | 等锁[queue_mu_] avg %.2f ms (n=%u) | 等图 %.2f ms",
                   ps.swwait_avg_ms, ps.swwait_max_ms, ps.swwait_n, ps.qwait_avg_ms, ps.qwait_n,
                   ps.acq_avg_ms);
            }
            if (ps.p2x_n > 0) {
              Logf("[pace2x] n=%u gap %.2f ms | 主动等 avg %.2f ms | 晚(>1ms) %u (avg %.2f ms)",
                   ps.p2x_n, ps.p2x_gap_ms, ps.p2x_sleep_avg_ms, ps.p2x_late, ps.p2x_late_avg_ms);
            }
            // [present-stall] worker 的 vkQueuePresentKHR 阻塞 max > 阈值 → 标记复位
            //   [lowfps-stability] srcgap grace 内不判；低帧时阈值按源帧间隔/frames 放宽。
            if (stall_wd_on && !stall_reset_due && now >= stall_srcgap_until &&
                now >= srcpause_grace_until) {
              const double wblkEff = stall_block_eff_ms(frames);
              if (ps.wblk_max_ms > wblkEff) {
                Logf("[present-stall] worker阻塞 max %.1f ms > %.0f ms（avg %.1f, n=%u；源EMA %.1f fps frames=%u lowfps=%d）→ 标记复位",
                     ps.wblk_max_ms, wblkEff, ps.wblk_avg_ms, ps.wblk_n, capture.source_fps(),
                     frames, stall_lowfps_now() ? 1 : 0);
                stall_reset_due = true;
              } else if (ps.wblk_max_ms > stall_block_ms) {
                ++stall_suppressed;
                if (now - stall_suppress_log_t > 2.0) {
                  stall_suppress_log_t = now;
                  Logf("[present-stall] 低帧抑制: worker阻塞 max %.1f ms > %.0f 但 ≤ 放宽阈值 %.0f ms → 不触发",
                       ps.wblk_max_ms, stall_block_ms, wblkEff);
                }
              }
            }
          }
        }
        // [present-stall] 2s 窗渲染 fps <20 → 也标记复位（1s 窗判据在逐对看门狗里）
        //   [lowfps-stability] 低帧（源 EMA<50 / frac_on / guard / backoff）时绝对 20fps 判据关闭；
        //   srcgap grace 内不判。
        if (stall_wd_on && fps < 20.0 && now > stall_win_ignore_until && !stall_reset_due &&
            now >= stall_srcgap_until && now >= srcpause_grace_until) {
          if (stall_lowfps_now()) {
            ++stall_suppressed;
            if (now - stall_suppress_log_t > 2.0) {
              stall_suppress_log_t = now;
              Logf("[present-stall] 低帧抑制: 2s 窗渲染 %.1f fps < 20 但源EMA %.1f fps（frac=%d guard=%d）→ 不计 stall",
                   fps, capture.source_fps(), gov.frac_on ? 1 : 0, gov.guard_on ? 1 : 0);
            }
          } else {
            Logf("[present-stall] 2s 窗渲染 %.1f fps < 20 → 标记复位", fps);
            stall_reset_due = true;
          }
        }
        if (stall_suppressed != stall_suppressed_reported) {
          Logf("[present-stall] 累计低帧抑制 %u 次（自上次 +%u）→ 未触发软复位/rebuild",
               stall_suppressed, stall_suppressed - stall_suppressed_reported);
          stall_suppressed_reported = stall_suppressed;
        }
        // [lowfps-cadence] 分数节拍窗摘要（默认 1 行/2s；XMX_LOWFPS_AUTO=0 时不打）：
        //   本窗帧数分布 / 平均倍率 / 实际输出 fps / 均 dt / 末对 dt→frames(acc) / 源 EMA。
        if (pacing.lowfps_auto) {
          char hb[192];
          int hl = 0;
          hb[0] = '\0';
          for (uint32_t k = 1; k <= Renderer::kMaxPresentFrames; ++k) {
            if (lowfps_hist[k] && hl < static_cast<int>(sizeof(hb)) - 24)
              hl += snprintf(hb + hl, sizeof(hb) - hl, "%s%u×%u", hl > 0 ? " " : "", k,
                             lowfps_hist[k]);
          }
          if (hl == 0) snprintf(hb, sizeof(hb), "-");
          // [lowfps-fix] 追加：cap / 退避状态（level/原因/剩余/累计）/ guard / 真源 span 均 / drain 丢帧。
          const double span_avg = lowfps_win_span_n ? lowfps_win_span_sum / lowfps_win_span_n : 0.0;
          if (lowfps_drive_n > 0) {
            Logf("[lowfps] auto=1 本窗 %s | 平均 %.2fx → 输出 %.0f fps | 分数节拍 %u/%u 对 | 均 dt %.1f ms | 末对 dt %.1f → frames=%u (acc=%.2f) | 源EMA %.1f | cap=%u 退避=%d(%s,剩%.1fs,累计%u) guard=%s | 真源span均 %.1f ms drop %llu",
                 hb, avg_out_frames, out_fps, lowfps_drive_n, lowfps_win_n,
                 lowfps_win_dt_sum / double(lowfps_drive_n), lowfps_last_dt, lowfps_last_frames,
                 lowfps_last_acc, capture.source_fps(), lowfps_last_cap, gov.backoff_level,
                 LowfpsBackoffReasonName(gov.backoff_reason), gov.BackoffLeft(now),
                 lowfps_backoff_events, gov.guard_on ? "on" : "off", span_avg,
                 (unsigned long long)winDropped);
            Logf("[lowfps-frac] frac_on=%d enter<%.1f exit>=%.1f fixed2_min=%.1f | srcEMA %.1f | acc %.3f | 末对 ratio_eff %.4f frames=%u",
                 gov.frac_on ? 1 : 0, gov.cfg.frac_enter_fps, gov.cfg.frac_exit_fps,
                 gov.cfg.frac_fixed2_min_fps, capture.source_fps(), lowfps_cad.acc,
                 lowfps_cad.last_ratio, lowfps_last_frames);
          } else {
            Logf("[lowfps] auto=1 本窗 %s | 平均 %.2fx → 输出 %.0f fps | 分数节拍 0/%u 对（--mult 1/3/4、guard/退避 1x 或 dt 不可信）| 源EMA %.1f | cap=%u 退避=%d(%s,剩%.1fs,累计%u) guard=%s | 真源span均 %.1f ms drop %llu",
                 hb, avg_out_frames, out_fps, lowfps_win_n, capture.source_fps(), lowfps_last_cap,
                 gov.backoff_level, LowfpsBackoffReasonName(gov.backoff_reason),
                 gov.BackoffLeft(now), lowfps_backoff_events, gov.guard_on ? "on" : "off", span_avg,
                 (unsigned long long)winDropped);
          }
        }
        // [lowfps-fix] 窗口级掉队检测 → 压力退避（2.5s 迟滞）：
        //   严重（输出 fps<0.75×期望 / pair 均间隔>1.5×真源 / GPU步骤>14ms / presblk>22ms）→ 1x 直通；
        //   轻（drain 丢帧率>12% / presblk>12 / pair 均>1.25×真源）→ frames=2。
        if (pacing.lowfps_auto && pacing.lowfps_backoff) {
          LowfpsWindow lw;
          lw.pairs = lowfps_win_n;
          lw.frames = lowfps_win_frames;
          lw.dropped = static_cast<uint32_t>(winDropped);
          lw.win_sec = win_sec;
          lw.src_fps = src_fps_win;
          lw.display_hz = static_cast<double>(display_hz);
          lw.presblk_ms = have_ns ? ns.presblk_ms : 0.0;
          lw.steps_ms = have_pt ? double(fms + rms + pms) : 0.0;
          lw.out_fps = out_fps;
          // [srcpause-fix] 源暂停恢复后的短宽限内不做窗级压力判定（窗口已在恢复时清零/重新计时）。
          const int bo_why =
              (now >= srcpause_grace_until) ? gov.ObserveWindow(now, lw) : 0;
          if (bo_why) {
            ++lowfps_backoff_events;
            // [startup-fast 2026-12-21] 启动期 depth1 第一个严重掉队窗 → 不走「1x 原生直通 hold 2.5s →
            //   2x 短探测失败 → 5/10/20s hold」，直接 depth 1→3（CB1wait 40ms→1–3ms 实测）并回正常
            //   cadence 立刻生效。只在（a）启动窗内（默认 30s）（b）严重原因（out/pair lag/steps/presblk）
            //   （c）depth1 时才走；轻载/正常窗不触发 → 保留 depth1 低延迟路径。
            const bool severe_win = LowfpsWindowReasonIsSevere(bo_why);
            if (startup_fast_on && severe_win && gov.backoff_level == 2 &&
                gov.backoff_probe_fails == 0 && (now - tRunStart) < startup_fast_window_s &&
                switch_npu_depth3()) {
              gov.Reset();
              stall_reset_due = false;  // 同一个慢窗刚被 watchdog 标记的复位也作废（否则 0.5s 软复位）
              Logf("[startup-fast] 启动期 depth1 首窗严重掉队: %s → 直接 depth 1→3 + 回 cadence（免 1x hold 循环）| out %.0f fps | pair均 %.1f ms | 真源 %.1f fps | steps %.1f ms | drop %llu/%u",
                   LowfpsBackoffReasonName(bo_why), out_fps,
                   win_sec * 1000.0 / double(std::max<uint32_t>(lowfps_win_n, 1)), src_fps_win,
                   lw.steps_ms, (unsigned long long)winDropped, lowfps_win_n);
            } else {
              Logf("[lowfps] 压力退避 触发(窗级): %s → level=%d%s | out %.0f fps | pair均 %.1f ms | 真源 %.1f fps | presblk %.1f | steps %.1f ms | drop %llu/%u | 期望输出 %.0f fps | 保持 %.1fs 探测失败 %d",
                   LowfpsBackoffReasonName(bo_why), gov.backoff_level,
                   gov.backoff_level == 2 ? " (1x 直通)" : " (frames=2)", out_fps,
                   win_sec * 1000.0 / double(std::max<uint32_t>(lowfps_win_n, 1)), src_fps_win,
                   lw.presblk_ms, lw.steps_ms, (unsigned long long)winDropped, lowfps_win_n,
                   std::min(double(display_hz), src_fps_win * double(gov.CapForSource(src_fps_win))),
                   gov.BackoffLeft(now), gov.backoff_probe_fails);
            }
          }
        }
        if (verbose) {
          // [lowfps-fix] 低帧保护：状态 / 本窗直通对数 / 累计切换次数（阈值用 governor 当前值）
          Logf("[guard] 低帧保护=%s 状态=%s | 本窗直通 %u/%u 对 | 真源 EMA %.1f fps (lo=%.1f hi=%.1f, 持续=%.1fs) | 切换 on=%u off=%u",
               gov.cfg.guard_enabled ? "on" : "off", gov.guard_on ? "触发" : "正常", guard_win_pairs,
               fps_count, src_fps_win, gov.cfg.guard_lo, gov.cfg.guard_hi, gov.cfg.guard_hold_s,
               guard_sw_on, guard_sw_off);
          // NPU 分段（等价于旧版每 30 对的 [ifnet-npu] / [npu-async] 两行，这里每 2s 一窗）
          if (have_ns) {
            Logf("[ifnet-npu] 推理 avg %.2f ms (n=%u, max %.2f) | CB1 wait avg %.2f ms（提交→wait %.1f ms, depth=%d）",
                 ns.infer_ms, ns.n, ns.infer_max_ms, ns.cb1_wait_ms, ns.cb1_age_ms, ns.depth);
            Logf("[npu-async] epoch %.2f = CB1wait %.2f + copy %.2f + start %.2f + inferwait %.2f + outcopy %.2f + 其它(CB2录/acquire/present录/submit) %.2f | 并行 presblk %.2f | defer=%d",
                 ns.epoch_ms, ns.cb1_wait_ms, ns.copy_ms, ns.start_ms, ns.inferwait_ms, ns.outcopy_ms,
                 ns.other_ms, ns.presblk_ms, ns.defer ? 1 : 0);
          }
        }
        fps_t0 = now;
        fps_count = 0;
        guard_win_pairs = 0;
        for (auto& h : lowfps_hist) h = 0;
        lowfps_win_n = lowfps_win_frames = lowfps_drive_n = 0;
        lowfps_win_dt_sum = 0.0;
        lowfps_win_span_n = 0;
        lowfps_win_span_sum = 0.0;
      }
      sum2s += NowSeconds() - t2s0;
    } else if (pending[r]) {
      pending[r] = false;  // 拷贝失败，丢这一帧
      if (capture.zero_copy()) capture.ReleaseTexture((int)frame_tex[r]);
    }

    if (!grabbed) {
      if (!capture.valid()) {
        Logf("[main] 采集失效，尝试重建");
        if (!capture.Recreate()) {
          Logf("[main] 重建失败，退出");
          break;
        }
        renderer.Shutdown();
        cfg.width = capture.width();
        cfg.height = capture.height();
  FillCaptureCfg(cfg, capture);
        if (!renderer.Init(cfg)) break;
        prev_hold_tex = -1;  // [opt-gpuwork] 新渲染器无 prev 绑定 → 回旧拷贝路径
      } else {
        const double tSl0 = NowSeconds();
        // [cap-eff] 事件驱动 WGC：FrameArrived handler 只 SetEvent → 这里等 event + 窗口消息；
        // 帧到即醒（不用等 Sleep(1) 的 1–1.5ms 定时器）。超时 wgc_wait_ms 仅作兜底（默认 1ms）。
        // XMX_WGC_EVENT=0 → frame_event()==nullptr → 原 Sleep(1) 轮询不变。
        HANDLE fev = capture.frame_event();
        if (fev) {
          DWORD wer = MsgWaitForMultipleObjectsEx(1, &fev, (DWORD)(wgc_wait_ms < 0 ? 0 : wgc_wait_ms),
                                                  QS_ALLINPUT, MWMO_INPUTAVAILABLE);
          (void)wer;
          sumEvWait += NowSeconds() - tSl0;
          ++nEvWait;
        } else {
          Sleep(1);
        }
        sumSleep1 += NowSeconds() - tSl0;
      }
    }
    // [pool-fix] WGC 帧池耗尽自愈（每轮检查，抓没抓到都算）：held 满池（或测试假耗尽）连续 ≥1s
    //   → rebuild_for_resize（Shutdown→InitWgc 重新发现纹理）；重建后仍耗尽按 1/2/4/8s 退避再试；
    //   重建失败走 rebuild_due 的既有退避门。旧代码只在 !grabbed 里每 2s 打一行告警 → 永远卡死。
    //   测试钩子 XMX_TEST_POOL_EXHAUST_AT=<秒>：到点后进入「假耗尽」（一次性；Grab 照常成功），
    //   用来验证 1s→重建→恢复 这条链路。
    if (capture.zero_copy()) {
      const double tw = NowSeconds();
      const bool realExhaust = capture.held_count() >= capture.texture_count();
      const bool fakeExhaust = testPoolExhaustAt > 0.0 && tw - tRunStart >= testPoolExhaustAt;
      if (realExhaust || fakeExhaust) {
        if (poolExhaustSince <= 0.0) poolExhaustSince = tw;
        static double lastPoolWarn = 0.0;
        if (tw - lastPoolWarn > 2.0) {
          lastPoolWarn = tw;
          Logf("[grab] WGC 帧池耗尽 held=%d/%d（持续 %.2fs%s）→ 满 1s 触发重建自愈（已自愈 %d 次，退避 %.0fs）",
               capture.held_count(), capture.texture_count(), tw - poolExhaustSince,
               fakeExhaust ? "，XMX_TEST_POOL_EXHAUST_AT 模拟" : "", poolHealN, poolHealBackoff);
        }
        if (tw - poolExhaustSince >= 1.0 && tw >= poolHealNextT) {
          if (fakeExhaust) testPoolExhaustAt = -1.0;  // 一次性假耗尽：重建一次后恢复正常
          ++poolHealN;
          poolHealLastT = tw;
          Logf("[grab] WGC 帧池耗尽持续 %.2fs → rebuild_for_resize(\"WGC 帧池耗尽\")（第 %d 次自愈，退避 %.0fs）",
               tw - poolExhaustSince, poolHealN, poolHealBackoff);
          poolExhaustSince = 0.0;
          const bool ok = rebuild_for_resize("WGC 帧池耗尽");
          poolHealNextT = NowSeconds() + poolHealBackoff;
          poolHealBackoff = std::min(8.0, poolHealBackoff * 2.0);
          if (!ok) {
            rebuild_due = true;
            rebuild_fails = 0;
            t_rebuild_retry = NowSeconds() + 0.5;
          }
          continue;
        }
      } else {
        poolExhaustSince = 0.0;
        if (poolHealN > 0 && tw - poolHealLastT > 10.0) {  // 稳定 10s → 退避归零
          poolHealN = 0;
          poolHealBackoff = 1.0;
          poolHealNextT = 0.0;
        }
      }
    }
    ++loopCount;

    // 每 0.5 秒重新置顶一次即可，不必每帧调用（减少窗口管理器开销）
    static double lastZOrder = 0.0;
    const double zNow = NowSeconds();
    const double tZ0 = zNow;
    if (zNow - lastZOrder > 0.5) {
      lastZOrder = zNow;
      // [auto] 自动跟随前景游戏窗口：每 0.5s 看一次前景；稳定 ≥1.0s 且与当前 target 不同 → 切换+重建。
      // auto_switch_to 里会清 lastRebuildWrW/H/sameWrRebuilds/lastResizeT（同尺寸也能重建），
      // 并在 rebuild_for_resize 内重置全部帧时序状态；本 tick 不再做 geom 判断，避免同 tick 打架。
      bool autoSwitched = false;
      if (g_auto_target && g_capture_wgc && !autoWaiting && zNow - autoLastTickT >= 0.5) {
        autoLastTickT = zNow;
        autoSwitched = auto_tick(zNow);
      }
      // WGC：覆盖层跟随目标窗口的位置（移动）与尺寸（[resize] 无边框切换/缩放 → 重建）
      if (!autoSwitched && !autoWaiting && g_capture_wgc && target_window &&
          IsWindow(target_window)) {
        const RECT wr = VisibleWindowRect(target_window);
        RECT cur{};
        GetWindowRect(hwnd, &cur);
        const int ww = static_cast<int>(wr.right - wr.left);
        const int wh = static_cast<int>(wr.bottom - wr.top);
        // 最小化/隐藏时只看位置（把 overlay 跟到最小化矩形），不按假尺寸重建
        const bool usable = targetWindowUsable() && ww > 0 && wh > 0;
        // 窗口可见尺寸 vs 采集尺寸不一致（无边框切换/缩放）→ rebuild_for_resize。
        // （WGC 帧尺寸变化由主循环开头的 capture.size_changed() 检查处理，这里不再重复判断。）
        const bool geomMismatch = usable && (ww != static_cast<int>(capture.width()) ||
                                             wh != static_cast<int>(capture.height()));
        const bool retryBlocked =
            usable && ww == lastRebuildWrW && wh == lastRebuildWrH && sameWrRebuilds >= 2;
        if (geomMismatch && !retryBlocked) {
          // 拖动窗口时尺寸连续变化 → 限频（至少隔 1.5s，重建完成后重新计时）再重建
          if (zNow - lastResizeT > 1.5) {
            if (!rebuild_for_resize("窗口尺寸变化")) {  // [batch-a-4] 原 break=退出；改退避重试
              rebuild_due = true;
              rebuild_fails = 0;
              t_rebuild_retry = NowSeconds() + 1.0;
            }
          }
        } else if (wr.left != cur.left || wr.top != cur.top) {
          SetWindowPos(hwnd, HWND_TOPMOST, wr.left, wr.top, static_cast<int>(capture.width()),
                       static_cast<int>(capture.height()), SWP_NOACTIVATE);
        }
      }
      // 先压覆盖层，再把监控面板抬到它上面，否则面板会被全屏画面整个盖住
      SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
      if (stats.visible()) {
        SetWindowPos(stats.hwnd(), HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOOWNERZORDER);
      }
    }
    sumZ += NowSeconds() - tZ0;
    sumIter += NowSeconds() - tIter0;
  }

  SaveConfig();
  Shell_NotifyIconW(NIM_DELETE, &g_nid);
  stats.Destroy();
  renderer.Shutdown();
  if (once) CloseHandle(once);
  DestroyWindow(hwnd);
  return 0;
}

// GUI 子系统入口：双击时不会闪控制台
int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int) {
  int argc = 0;
  LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  const int rc = RunApp(argc, argv);
  if (argv) LocalFree(argv);
  return rc;
}
