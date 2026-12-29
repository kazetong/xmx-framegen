#pragma once
// 监控面板：一个半透明置顶小窗，用 GDI 画文字。
// 关键：同样设置 WDA_EXCLUDEFROMCAPTURE，否则它会被采集进去、再被插值，形成套娃。
#include "common.h"
#include <string>

class StatsWindow {
 public:
  bool Create(int x, int y, int w, int h) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &StatsWindow::Proc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"XmxFgStats";
    RegisterClassExW(&wc);

    const DWORD ex = WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_LAYERED |
                     WS_EX_TRANSPARENT;
    hwnd_ = CreateWindowExW(ex, wc.lpszClassName, L"stats", WS_POPUP, x, y, w, h, nullptr, nullptr,
                            wc.hInstance, this);
    if (!hwnd_) {
      Logf("[stats] CreateWindowEx 失败 %lu", GetLastError());
      return false;
    }
    SetLayeredWindowAttributes(hwnd_, 0, 215, LWA_ALPHA);
    if (!SetWindowDisplayAffinity(hwnd_, WDA_EXCLUDEFROMCAPTURE)) {
      Logf("[stats] 排除捕获失败 %lu", GetLastError());
    }
    ShowWindow(hwnd_, SW_SHOWNOACTIVATE);
    visible_ = true;
    return true;
  }

  void SetText(const std::wstring& t) {
    if (t == text_) return;
    text_ = t;
    if (hwnd_ && visible_) InvalidateRect(hwnd_, nullptr, FALSE);
  }

  void SetVisible(bool v) {
    if (!hwnd_) return;
    visible_ = v;
    ShowWindow(hwnd_, v ? SW_SHOWNOACTIVATE : SW_HIDE);
    if (v) InvalidateRect(hwnd_, nullptr, FALSE);
  }

  bool visible() const { return visible_; }
  HWND hwnd() const { return hwnd_; }

  void Destroy() {
    if (hwnd_) {
      DestroyWindow(hwnd_);
      hwnd_ = nullptr;
    }
  }

 private:
  static LRESULT CALLBACK Proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    StatsWindow* self = reinterpret_cast<StatsWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (msg == WM_NCCREATE) {
      auto* cs = reinterpret_cast<CREATESTRUCTW*>(lp);
      SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
      return DefWindowProcW(hwnd, msg, wp, lp);
    }
    if (msg == WM_NCHITTEST) return HTTRANSPARENT;      // 不吃鼠标/触摸
    if (msg == WM_POINTERACTIVATE) return PA_NOACTIVATE; // 触摸不要激活它
    if (msg == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (msg == WM_PAINT && self) {
      PAINTSTRUCT ps{};
      HDC dc = BeginPaint(hwnd, &ps);
      RECT rc{};
      GetClientRect(hwnd, &rc);

      HBRUSH bg = CreateSolidBrush(RGB(12, 14, 18));
      FillRect(dc, &rc, bg);
      DeleteObject(bg);

      SetBkMode(dc, TRANSPARENT);
      SetTextColor(dc, RGB(210, 225, 240));
      HFONT font = CreateFontW(-15, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, 0, 0,
                               CLEARTYPE_QUALITY, 0, L"Consolas");
      HGDIOBJ oldFont = SelectObject(dc, font);
      RECT textRc = rc;
      textRc.left += 10;
      textRc.top += 8;
      textRc.right -= 8;
      DrawTextW(dc, self->text_.c_str(), -1, &textRc, DT_LEFT | DT_TOP | DT_NOPREFIX);
      SelectObject(dc, oldFont);
      DeleteObject(font);
      EndPaint(hwnd, &ps);
      return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
  }

  HWND hwnd_ = nullptr;
  bool visible_ = false;
  std::wstring text_;
};
