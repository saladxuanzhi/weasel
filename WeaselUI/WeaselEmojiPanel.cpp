#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <WeaselEmojiPanel.h>
#include <KeyEvent.h>
#include "EmojiCatalog.h"
#include <d2d1.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <shellscalingapi.h>
#include <windowsx.h>
#include <mutex>
#include <map>
#include <cmath>
#include <cctype>
#include <iterator>
#include <filesystem>
#include <fstream>
#include <resource.h>

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shcore.lib")

namespace weasel {
namespace {
using namespace D2D1;
constexpr UINT showPanel = WM_APP + 80, hidePanel = WM_APP + 81,
               panelKey = WM_APP + 82, saved = WM_APP + 83;
constexpr int width = 454, height = 388, grid = 218, step = 62;
std::wstring decode(const char* data, int bytes) {
  int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, data, bytes,
                              nullptr, 0);
  std::wstring result(n, 0);
  if (n)
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, data, bytes,
                        result.data(), n);
  return result;
}
void save(const std::wstring& path, const std::wstring& data) {
  if (path.empty())
    return;
  int n = WideCharToMultiByte(CP_UTF8, 0, data.data(), int(data.size()),
                              nullptr, 0, nullptr, nullptr);
  if (!n)
    return;
  std::string bytes(n, 0);
  WideCharToMultiByte(CP_UTF8, 0, data.data(), int(data.size()), bytes.data(),
                      n, nullptr, nullptr);
  auto tmp = path + L".tmp";
  std::ofstream out(std::filesystem::path(tmp), std::ios::binary);
  out.write(bytes.data(), n);
  out.close();
  if (out)
    MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
}
bool sendUnicode(const std::wstring& text) {
  std::vector<INPUT> input;
  for (wchar_t c : text) {
    INPUT k{};
    k.type = INPUT_KEYBOARD;
    k.ki.wScan = c;
    k.ki.dwFlags = KEYEVENTF_UNICODE;
    input.push_back(k);
    k.ki.dwFlags |= KEYEVENTF_KEYUP;
    input.push_back(k);
  }
  return SendInput(UINT(input.size()), input.data(), sizeof(INPUT)) ==
         input.size();
}
template <class T>
void release(T*& p) {
  if (p)
    p->Release();
  p = nullptr;
}
}  // namespace

struct WeaselEmojiPanel::Impl {
  // Only the small routing state crosses from the IPC workers to the UI thread.
  std::recursive_mutex mutex;
  Options config, opts;
  HWND hwnd = nullptr, target = nullptr;
  RECT anchor{};
  DWORD anchorSession = 0, owner = 0, focusSession = 0;
  HWND focusWindow = nullptr;
  bool open = false, dark = false;
  std::wstring query, pending;
  unsigned epoch = 0;
  ULONGLONG pendingUntil = 0;
  size_t pendingIndex = 0;

  EmojiCatalog catalog;
  std::vector<size_t> visible;
  int tab = 0, section = -1, selected = 0, hover = -1;
  float scale = 1, scroll = 0, goal = 0;
  bool categories = false, tip = false, wasDown = false;
  ID2D1Factory* factory = nullptr;
  ID2D1HwndRenderTarget* rt = nullptr;
  ID2D1SolidColorBrush* brush = nullptr;
  IDWriteFactory* write = nullptr;
  std::map<int, IDWriteTextFormat*> fonts;
  ~Impl() {
    if (hwnd)
      DestroyWindow(hwnd);
    for (auto& f : fonts)
      release(f.second);
    release(brush);
    release(rt);
    release(write);
    release(factory);
  }
  void load() {
    if (!catalog.entries.empty())
      return;
    auto resource = FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_EMOJI_CATALOG),
                                  MAKEINTRESOURCEW(10));
    if (!resource)
      return;
    auto data = LockResource(LoadResource(nullptr, resource));
    if (!data)
      return;
    catalog.Load(decode(static_cast<const char*>(data),
                        SizeofResource(nullptr, resource)));
    std::ifstream in(std::filesystem::path(opts.history), std::ios::binary);
    std::string bytes((std::istreambuf_iterator<char>(in)), {});
    if (!bytes.empty())
      catalog.ReadRecent(decode(bytes.data(), int(bytes.size())), opts.limit);
  }
  int cols() const {
    if (categories)
      return 3;
    if (tab == 2 && query.empty())
      return 3;
    if (!visible.empty() && catalog.entries[visible.front()].tab == 2)
      return 3;
    return opts.columns;
  }
  int total() const {
    return categories ? int(catalog.sections[tab].size()) + 1
                      : int(visible.size());
  }
  float maximum() const {
    return float(std::max(
        0, (total() + cols() - 1) / cols() * step - (height - grid - 8)));
  }
  void repaint() { InvalidateRect(hwnd, nullptr, FALSE); }
  void refresh() {
    visible = catalog.Filter(
        tab, section < 0 ? L"" : catalog.sections[tab][section], query);
    selected = 0;
    hover = -1;
    tip = false;
    scroll = goal = 0;
    repaint();
  }
  void close() {
    open = false;
    pending.clear();
    ++epoch;
    KillTimer(hwnd, 1);
    KillTimer(hwnd, 2);
    ShowWindow(hwnd, SW_HIDE);
  }
  void show() {
    load();
    if (catalog.entries.empty()) {
      close();
      return;
    }
    tab = opts.tab;
    section = -1;
    categories = false;
    refresh();
    POINT pt{anchor.left, anchor.bottom};
    if (!owner || anchorSession != owner || anchor.bottom <= anchor.top)
      GetCursorPos(&pt);
    auto mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info{sizeof(info)};
    GetMonitorInfoW(mon, &info);
    auto area = info.rcWork;
    UINT dx = 96, dy = 96;
    GetDpiForMonitor(mon, MDT_EFFECTIVE_DPI, &dx, &dy);
    scale = std::min({dx / 96.f, float(area.right - area.left) / width,
                      float(area.bottom - area.top) / height});
    if (scale <= 0) {
      close();
      return;
    }
    int w = int(width * scale), h = int(height * scale);
    LONG x = std::clamp(pt.x, area.left, area.right - w);
    LONG y = pt.y + int(6 * scale);
    if (y + h > area.bottom)
      y = pt.y - h - int(32 * scale);
    y = std::clamp(y, area.top, area.bottom - h);
    release(brush);
    release(rt);
    SetWindowPos(hwnd, HWND_TOPMOST, x, y, w, h,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    wasDown = GetAsyncKeyState(VK_LBUTTON) < 0;
    SetTimer(hwnd, 1, 16, nullptr);
  }
  void choose(bool mouse) {
    if (selected < 0 || selected >= total() || !pending.empty())
      return;
    if (categories) {
      section = selected - 1;
      categories = false;
      refresh();
      return;
    }
    if (!target || GetForegroundWindow() != target) {
      close();
      return;
    }
    auto i = visible[selected];
    auto& value = catalog.entries[i].text;
    if (!owner) {
      if (sendUnicode(value)) {
        PostMessageW(hwnd, saved, i, 0);
        if (opts.close)
          close();
      }
      return;
    }
    pending = value;
    pendingIndex = i;
    pendingUntil = GetTickCount64() + 1000;
    if (mouse) {
      INPUT input[2]{};
      for (auto& k : input) {
        k.type = INPUT_KEYBOARD;
        k.ki.wVk = VK_SELECT;
      }
      input[1].ki.dwFlags = KEYEVENTF_KEYUP;
      if (SendInput(2, input, sizeof(INPUT)) != 2)
        pending.clear();
    }
  }
  void paste() {
    if (!OpenClipboard(hwnd))
      return;
    auto handle = GetClipboardData(CF_UNICODETEXT);
    if (handle) {
      auto text = static_cast<const wchar_t*>(GlobalLock(handle));
      if (text) {
        auto end = std::min<size_t>(64, GlobalSize(handle) / sizeof(wchar_t));
        for (size_t i = 0; i < end && text[i] >= 32 && query.size() < 64; ++i)
          query += text[i];
        GlobalUnlock(handle);
      }
    }
    CloseClipboard();
  }
  void key(int k) {
    if (k == ibus::Escape) {
      close();
      return;
    }
    if (k == ibus::Return || k == ibus::KP_Enter || k == ' ') {
      choose(false);
      return;
    }
    if (k == ibus::Tab) {
      tab = (tab + 1) % 4;
      section = -1;
      query.clear();
      categories = false;
      refresh();
      return;
    }
    int delta = k == ibus::Left    ? -1
                : k == ibus::Right ? 1
                : k == ibus::Up    ? -cols()
                : k == ibus::Down  ? cols()
                                   : 0;
    if (delta) {
      selected = std::clamp(selected + delta, 0, std::max(0, total() - 1));
      int top = selected / cols() * step;
      goal = scroll = std::clamp(
          scroll, float(top + step - (height - grid - 8)), float(top));
      hover = -1;
      tip = true;
      repaint();
      return;
    }
    if (k == ibus::BackSpace) {
      if (!query.empty()) {
        auto last = query.back();
        query.pop_back();
        if (last >= 0xdc00 && last <= 0xdfff && !query.empty())
          query.pop_back();
      }
    } else if (k == 22)
      paste();
    else if (k >= 32 && k < 127 && query.size() < 64)
      query += wchar_t(std::tolower(k));
    categories = false;
    refresh();
  }
  void pointer(float x, float y, bool click) {
    if (click) {
      if (y < 44 && x > 402) {
        close();
        return;
      }
      if (y >= 45 && y < 106 && x >= 22 && x < 246) {
        tab = int((x - 22) / 56);
        section = -1;
        query.clear();
        categories = false;
        refresh();
        return;
      }
      if (y >= 117 && y < 162) {
        if (x > 390) {
          query.clear();
          categories = false;
          refresh();
        }
        return;
      }
      if (y >= 168 && y < grid && query.empty()) {
        if (!tab)
          tab = 1;
        categories = !categories;
        refresh();
        return;
      }
    }
    int index = -1;
    if (y >= grid && x >= 20 && x < width - 20) {
      index = int((y - grid + scroll) / step) * cols() +
              int((x - 20) * cols() / (width - 40));
      if (index >= total())
        index = -1;
    }
    if (index != hover) {
      hover = index;
      tip = false;
      KillTimer(hwnd, 2);
      if (index >= 0)
        SetTimer(hwnd, 2, 350, nullptr);
      repaint();
    }
    if (click && index >= 0) {
      selected = index;
      choose(true);
    }
  }
  void draw() {
    if (!factory &&
        FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &factory)))
      return;
    if (!write && FAILED(DWriteCreateFactory(
                      DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                      reinterpret_cast<IUnknown**>(&write))))
      return;
    if (!rt) {
      RECT r;
      GetClientRect(hwnd, &r);
      auto props = RenderTargetProperties();
      props.dpiX = props.dpiY = 96 * scale;
      if (FAILED(factory->CreateHwndRenderTarget(
              props, HwndRenderTargetProperties(hwnd, SizeU(r.right, r.bottom)),
              &rt)))
        return;
      if (FAILED(rt->CreateSolidColorBrush(ColorF(0), &brush))) {
        release(rt);
        return;
      }
    }
    UINT fg = dark ? 0xf6f6f6 : 0x202020, surface = dark ? 0x383838 : 0xfafafa;
    UINT accent = dark ? 0x60cdff : 0x0067c0,
         muted = dark ? 0xbdbdbd : 0x666666;
    auto box = [&](float x, float y, float w, float h, UINT color,
                   float radius = 5, float stroke = 0) {
      brush->SetColor(ColorF(color));
      auto r = RoundedRect(RectF(x, y, x + w, y + h), radius, radius);
      if (stroke)
        rt->DrawRoundedRectangle(r, brush, stroke);
      else
        rt->FillRoundedRectangle(r, brush);
    };
    auto label = [&](const std::wstring& value, float x, float y, float w,
                     float h, int size, UINT color, bool center = true,
                     bool emoji = false) {
      auto& f = fonts[emoji ? -size : size];
      if (!f) {
        if (FAILED(write->CreateTextFormat(
                emoji ? L"Segoe UI Emoji" : L"Microsoft YaHei UI", nullptr,
                DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL, float(size), L"zh-CN", &f)))
          return;
        f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
      }
      f->SetTextAlignment(center ? DWRITE_TEXT_ALIGNMENT_CENTER
                                 : DWRITE_TEXT_ALIGNMENT_LEADING);
      brush->SetColor(ColorF(color));
      rt->DrawText(
          value.data(), UINT32(value.size()), f, RectF(x, y, x + w, y + h),
          brush,
          D2D1_DRAW_TEXT_OPTIONS(D2D1_DRAW_TEXT_OPTIONS_CLIP |
                                 D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT));
    };
    rt->BeginDraw();
    rt->Clear(ColorF(dark ? 0x282828 : 0xeeeeee));
    label(L"表情符号等", 20, 7, 84, 34, 15, fg, false);
    std::wstring hotkey(opts.hotkey.begin(), opts.hotkey.end());
    label(hotkey, 108, 8, 230, 32, 13, muted, false);
    label(L"×", 404, 1, 42, 40, 23, fg);
    const wchar_t* tabs[] = {L"♡", L"☺", L";-)", L"% Δ"};
    for (int i = 0; i < 4; ++i) {
      float x = 22.f + i * 56;
      label(tabs[i], x, 46, 54, 46, i < 2 ? 24 : 18, fg);
      if (tab == i)
        box(x + 16, 95, 22, 4, accent, 2);
    }
    box(22, 119, 410, 42, surface);
    brush->SetColor(ColorF(fg));
    rt->DrawEllipse(Ellipse(Point2F(52, 137), 7, 7), brush, 1.5f);
    rt->DrawLine(Point2F(57, 142), Point2F(63, 148), brush, 1.5f);
    label(query.empty() ? L"搜索" : query, 79, 119, 310, 40, 17,
          query.empty() ? muted : fg, false);
    if (!query.empty())
      label(L"×", 390, 119, 40, 40, 18, muted);
    box(23, 158, 408, 3, accent, 1);
    const wchar_t* titles[] = {L"最近使用", L"表情符号", L"颜文字",
                               L"特殊符号"};
    std::wstring title =
        !query.empty() ? L"搜索结果"
        : categories   ? L"选择分类"
        : section >= 0 ? catalog.sections[tab][section]
                       : titles[tab == 0 && !catalog.HasRecent() ? 1 : tab];
    label(title, 22, 171, 364, 42, 18, fg, false);
    if (query.empty()) {
      box(401, 178, 30, 30, surface);
      label(categories ? L"‹" : L"›", 401, 176, 30, 32, 23, fg);
    }
    if (total() == 0)
      label(L"没有找到匹配项", 20, 240, 414, 44, 16, muted);
    rt->PushAxisAlignedClip(RectF(0, grid, width, height),
                            D2D1_ANTIALIAS_MODE_ALIASED);
    int columns = cols();
    float cell = float(width - 40) / columns;
    int focus = hover >= 0 ? hover : selected;
    for (int i = int(scroll / step) * columns; i < total(); ++i) {
      float x = 20 + i % columns * cell, y = grid + i / columns * step - scroll;
      if (y >= height)
        break;
      if (i == focus) {
        box(x + 2, y + 2, cell - 4, step - 4, surface);
        box(x + 3, y + 3, cell - 6, step - 6, fg, 5, 2);
      }
      if (categories)
        label(i ? catalog.sections[tab][i - 1] : L"全部", x, y, cell, step, 16,
              fg);
      else {
        auto& item = catalog.entries[visible[i]];
        int size = item.tab == 1 ? 34
                   : item.tab == 2
                       ? std::clamp(int(cell / (item.text.size() + 1)), 10, 18)
                   : item.text.size() > 3 ? 14
                                          : 24;
        label(item.text, x, y, cell, step, size, fg, true, item.tab == 1);
      }
    }
    rt->PopAxisAlignedClip();
    if (maximum() > 0) {
      float span = height - grid - 12,
            thumb = std::max(26.f, span * span / (maximum() + span));
      box(width - 8, grid + scroll / maximum() * (span - thumb), 3, thumb,
          muted, 2);
    }
    if (tip && !categories && focus >= 0 && focus < total()) {
      auto& name = catalog.entries[visible[focus]].name;
      float w = std::min(290.f, 24.f + 16 * name.size());
      float x = std::clamp(20 + (focus % columns + .5f) * cell - w / 2, 6.f,
                           width - w - 6);
      float y = grid + focus / columns * step - scroll;
      y = y + step + 46 < height ? y + step : y - 41;
      box(x, y + 2, w, 38, dark ? 0x141414 : 0xd2d2d2);
      box(x, y, w, 38, surface);
      label(name, x, y, w, 38, 15, fg);
    }
    if (FAILED(rt->EndDraw())) {
      release(brush);
      release(rt);
    }
  }
  static LRESULT CALLBACK proc(HWND window, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_NCCREATE) {
      auto self = static_cast<Impl*>(
          reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams);
      self->hwnd = window;
      SetWindowLongPtrW(window, GWLP_USERDATA,
                        reinterpret_cast<LONG_PTR>(self));
    }
    auto self =
        reinterpret_cast<Impl*>(GetWindowLongPtrW(window, GWLP_USERDATA));
    if (!self)
      return DefWindowProcW(window, msg, w, l);
    return self->message(msg, w, l);
  }
  LRESULT message(UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_MOUSEACTIVATE)
      return MA_NOACTIVATE;
    if (msg == WM_ERASEBKGND)
      return 1;
    std::unique_lock lock(mutex);
    if (msg == WM_PAINT) {
      PAINTSTRUCT ps;
      BeginPaint(hwnd, &ps);
      if (open)
        draw();
      EndPaint(hwnd, &ps);
      return 0;
    }
    if (msg == saved) {
      if (opts.limit > 0 && w < catalog.entries.size()) {
        auto history = opts.history;
        auto contents = catalog.Record(w, opts.limit);
        lock.unlock();
        save(history, contents);
      }
      return 0;
    }
    if (msg == hidePanel) {
      if (!open)
        close();
      return 0;
    }
    if (msg == showPanel) {
      if (open && epoch == w)
        show();
      return 0;
    }
    if (msg == panelKey) {
      if (open && epoch == w)
        key(int(l));
      return 0;
    }
    if (msg == WM_CLOSE) {
      close();
      return 0;
    }
    if (open) {
      switch (msg) {
        case WM_TIMER: {
          if (w == 2) {
            KillTimer(hwnd, 2);
            tip = true;
            repaint();
            return 0;
          }
          if (!pending.empty() && GetTickCount64() > pendingUntil)
            pending.clear();
          POINT pt;
          GetCursorPos(&pt);
          bool down = GetAsyncKeyState(VK_LBUTTON) < 0;
          if ((!owner && GetAsyncKeyState(VK_ESCAPE) < 0) ||
              GetForegroundWindow() != target ||
              (down && !wasDown && WindowFromPoint(pt) != hwnd)) {
            close();
            return 0;
          }
          wasDown = down;
          if (scroll != goal) {
            scroll = std::abs(goal - scroll) < 1
                         ? goal
                         : scroll + (goal - scroll) * .32f;
            repaint();
          }
          return 0;
        }
        case WM_MOUSELEAVE:
          hover = -1;
          tip = false;
          KillTimer(hwnd, 2);
          repaint();
          return 0;
        case WM_MOUSEMOVE: {
          TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd, 0};
          TrackMouseEvent(&track);
          pointer(GET_X_LPARAM(l) / scale, GET_Y_LPARAM(l) / scale, false);
          return 0;
        }
        case WM_LBUTTONUP:
          pointer(GET_X_LPARAM(l) / scale, GET_Y_LPARAM(l) / scale, true);
          return 0;
        case WM_MOUSEWHEEL:
          goal = std::clamp(goal - GET_WHEEL_DELTA_WPARAM(w) * step / 120.f,
                            0.f, maximum());
          hover = -1;
          tip = false;
          KillTimer(hwnd, 2);
          return 0;
      }
    }
    return DefWindowProcW(hwnd, msg, w, l);
  }
};
WeaselEmojiPanel::WeaselEmojiPanel() : impl(std::make_unique<Impl>()) {}
WeaselEmojiPanel::~WeaselEmojiPanel() = default;
bool WeaselEmojiPanel::Create() {
  WNDCLASSW wc{};
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpfnWndProc = Impl::proc;
  wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
  wc.lpszClassName = L"WeaselEmojiPanelWindow";
  wc.style = CS_DROPSHADOW;
  if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
    return false;
  HWND window =
      CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
                      wc.lpszClassName, L"表情符号等", WS_POPUP, 0, 0, 0, 0,
                      nullptr, nullptr, wc.hInstance, impl.get());
  if (!window)
    return false;
  DWORD round = 2;
  DwmSetWindowAttribute(window, 33, &round, sizeof(round));
  return true;
}
void WeaselEmojiPanel::Configure(Options options) {
  Close();
  std::lock_guard lock(impl->mutex);
  if (impl->config.limit != options.limit ||
      impl->config.history != options.history)
    impl->catalog = EmojiCatalog{};
  impl->config = std::move(options);
}
void WeaselEmojiPanel::Focus(DWORD session, bool active) {
  auto& p = *impl;
  std::lock_guard lock(p.mutex);
  if (active) {
    p.focusSession = session;
    p.focusWindow = GetForegroundWindow();
    if (p.open && !p.owner && p.target == p.focusWindow)
      p.owner = session;
  } else {
    if (!session || session == p.focusSession) {
      p.focusSession = 0;
      p.focusWindow = nullptr;
    }
    if (!session || session == p.anchorSession)
      p.anchorSession = 0;
    Close(session);
  }
}
void WeaselEmojiPanel::Anchor(DWORD session, RECT rect) {
  std::lock_guard lock(impl->mutex);
  impl->anchorSession = session;
  impl->anchor = rect;
}
bool WeaselEmojiPanel::IsHotkey(int code, int mask) {
  std::lock_guard lock(impl->mutex);
  if (!impl->config.enabled || !impl->hwnd || code < 32 || code > 126 ||
      (mask & ibus::RELEASE_MASK))
    return false;
  std::string hotkey;
  if (mask & ibus::CONTROL_MASK)
    hotkey += "Control+";
  if (mask & ibus::ALT_MASK)
    hotkey += "Alt+";
  if (mask & ibus::SHIFT_MASK)
    hotkey += "Shift+";
  if (hotkey.empty())
    return false;
  hotkey += char(std::toupper(code));
  return hotkey == impl->config.hotkey;
}
bool WeaselEmojiPanel::Open(DWORD session,
                            bool dark,
                            const std::wstring& seed) {
  auto& p = *impl;
  std::lock_guard lock(p.mutex);
  if (!p.config.enabled || !p.hwnd)
    return false;
  p.target = GetForegroundWindow();
  if (!p.target || !FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_EMOJI_CATALOG),
                                  MAKEINTRESOURCEW(10)))
    return false;
  p.opts = p.config;
  p.owner = !session && p.focusWindow == p.target ? p.focusSession : session;
  p.dark = dark;
  p.query = seed.substr(0, 64);
  p.pending.clear();
  p.open = !!PostMessageW(p.hwnd, showPanel, ++p.epoch, 0);
  return p.open;
}
void WeaselEmojiPanel::Close(DWORD session) {
  auto& p = *impl;
  std::lock_guard lock(p.mutex);
  if (p.open && (!session || session == p.owner)) {
    p.open = false;
    p.pending.clear();
    ++p.epoch;
    PostMessageW(p.hwnd, hidePanel, 0, 0);
  }
}
bool WeaselEmojiPanel::Route(DWORD session,
                             int code,
                             int mask,
                             std::wstring& commit) {
  auto& p = *impl;
  std::unique_lock lock(p.mutex);
  if (!p.open)
    return false;
  if ((p.owner && p.owner != session) || GetForegroundWindow() != p.target) {
    lock.unlock();
    Close();
    return false;
  }
  if (mask & ibus::RELEASE_MASK)
    return true;
  if (code == ibus::Select && !p.pending.empty()) {
    if (GetTickCount64() > p.pendingUntil) {
      p.pending.clear();
      return true;
    }
  } else {
    if ((mask & ibus::CONTROL_MASK) && (code == 'v' || code == 'V'))
      code = 22;
    else if ((mask & (ibus::CONTROL_MASK | ibus::ALT_MASK)) ||
             !((code >= 32 && code < 127) || code == ibus::BackSpace ||
               code == ibus::Tab || code == ibus::Escape ||
               code == ibus::Return || code == ibus::KP_Enter ||
               code == ibus::Left || code == ibus::Right || code == ibus::Up ||
               code == ibus::Down)) {
      if (code >= ibus::Shift_L && code <= ibus::Alt_R)
        return true;
      lock.unlock();
      Close();
      return false;
    }
    if (!p.owner)
      p.owner = session;
    // A mouse selection is delivered only by its VK_SELECT notification.
    if (!p.pending.empty())
      return true;
    auto generation = p.epoch;
    lock.unlock();
    DWORD_PTR result;
    if (!SendMessageTimeoutW(p.hwnd, panelKey, generation, code,
                             SMTO_ABORTIFHUNG | SMTO_BLOCK, 500, &result)) {
      Close(session);
      return false;
    }
    lock.lock();
    if (!p.open || generation != p.epoch || p.owner != session ||
        p.pending.empty())
      return true;
  }
  if (GetForegroundWindow() == p.target) {
    commit.swap(p.pending);
    PostMessageW(p.hwnd, saved, p.pendingIndex, 0);
    if (p.opts.close) {
      lock.unlock();
      Close(session);
    }
  }
  return true;
}
}  // namespace weasel
