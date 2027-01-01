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
#include <tuple>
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
constexpr int width = 360, height = 364;
constexpr int margin = 16, tabWidth = 42;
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
  int tab = 0, selected = 0, hover = -1;
  bool hasKaomoji = false;
  int grid = 180, step = 52, viewport = height - grid - 8;
  struct Group {
    std::wstring title;
    int first, count, top, itemsTop;
  };
  std::vector<Group> groups;
  int firstLabel = 0, contentHeight = 0;
  POINT moveOffset{};
  bool moving = false;
  float scale = 1, scroll = 0, grabOffset = 0;
  bool dragging = false, ignoreRelease = false;
  bool keyboardFocus = false;
  bool categories = false, tip = false, wasDown = false;
  ID2D1Factory* factory = nullptr;
  ID2D1HwndRenderTarget* rt = nullptr;
  ID2D1SolidColorBrush* brush = nullptr;
  IDWriteFactory* write = nullptr;
  enum class Typeface { UI, Emoji, Kaomoji };
  using FontKey = std::pair<Typeface, int>;
  std::map<FontKey, IDWriteTextFormat*> fonts;
  using LayoutKey = std::tuple<std::wstring, FontKey, float, float, bool>;
  struct CachedLayout {
    IDWriteTextLayout* text = nullptr;
    D2D1_POINT_2F inkOffset{};
  };
  std::map<LayoutKey, CachedLayout> layouts;
  void clearLayouts() {
    for (auto& entry : layouts)
      release(entry.second.text);
    layouts.clear();
  }
  ~Impl() {
    clearLayouts();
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
    if (hasKaomoji)
      return 3;
    return opts.columns;
  }
  int total() const { return int(visible.size()); }
  float maximum() const { return float(std::max(0, contentHeight - viewport)); }
  int activeGroup() const {
    int index = 0;
    while (index + 1 < int(groups.size()) &&
           groups[index + 1].top <= scroll + .5f)
      ++index;
    return index;
  }
  int labelWidth() const { return tab == 1 ? 38 : tab == 2 ? 50 : 72; }
  int labelCount() const { return (width - 90) / labelWidth(); }
  void followGroup() {
    if (categories) {
      int active = activeGroup();
      firstLabel = std::clamp(firstLabel,
                              std::max(0, active - labelCount() + 1), active);
    }
  }
  const Group& groupFor(int index) const {
    return *std::find_if(groups.begin(), groups.end(),
                         [index](const Group& group) {
                           return index < group.first + group.count;
                         });
  }
  int itemTop(int index) const {
    const auto& group = groupFor(index);
    return group.itemsTop + (index - group.first) / cols() * step;
  }
  void jumpTo(int index) {
    if (index < 0 || index >= int(groups.size()))
      return;
    keyboardFocus = false;
    selected = groups[index].first;
    scroll = float(groups[index].top);
    if (index < firstLabel || index >= firstLabel + labelCount())
      firstLabel = index / labelCount() * labelCount();
    resetHover();
    repaint();
  }
  void repaint() { InvalidateRect(hwnd, nullptr, FALSE); }
  float thumbSize() const {
    return std::max(24.f, float(viewport * viewport) / (viewport + maximum()));
  }
  float thumbTop() const {
    return grid + scroll * (viewport - thumbSize()) / maximum();
  }
  void resetHover() {
    hover = -1;
    tip = false;
    KillTimer(hwnd, 2);
  }
  void stopDrag() {
    if (!dragging && !moving)
      return;
    moving = false;
    dragging = false;
    ignoreRelease = true;
    if (GetCapture() == hwnd)
      ReleaseCapture();
    repaint();
  }
  void movePanel(POINT pt) {
    MONITORINFO monitor{sizeof(monitor)};
    if (!GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST),
                         &monitor))
      return;
    RECT rect;
    if (!GetWindowRect(hwnd, &rect))
      return;
    auto area = monitor.rcWork;
    LONG x =
        std::clamp(pt.x - moveOffset.x, area.left,
                   std::max(area.left, area.right - (rect.right - rect.left)));
    LONG y =
        std::clamp(pt.y - moveOffset.y, area.top,
                   std::max(area.top, area.bottom - (rect.bottom - rect.top)));
    if (x != rect.left || y != rect.top)
      SetWindowPos(hwnd, nullptr, x, y, 0, 0,
                   SWP_NOSIZE | SWP_NOACTIVATE | SWP_NOZORDER);
  }
  void dragTo(float y) {
    const float travel = viewport - thumbSize();
    if (travel <= 0)
      return;
    float fraction = std::clamp((y - grid - grabOffset) / travel, 0.f, 1.f);
    if (scroll != fraction * maximum()) {
      scroll = fraction * maximum();
      followGroup();
      repaint();
    }
  }
  void refresh() {
    stopDrag();
    grid = categories ? 86 : 180;
    viewport = height - grid - 8;
    hasKaomoji = categories && tab == 2;
    step = hasKaomoji ? 36 : 52;
    groups.clear();
    visible.clear();
    contentHeight = firstLabel = 0;
    if (categories) {
      auto append = [&](const std::wstring& title,
                        const std::vector<size_t>& items) {
        if (items.empty())
          return;
        groups.push_back({title, total(), int(items.size()), contentHeight,
                          contentHeight + 38});
        visible.insert(visible.end(), items.begin(), items.end());
        contentHeight +=
            38 + (int(items.size()) + cols() - 1) / cols() * step + 8;
      };
      append(L"最近", catalog.RecentFor(tab));
      for (const auto& category : catalog.sections[tab])
        append(category.title, category.indices);
      // Even a short last section can be aligned with the top of the view.
      if (!groups.empty())
        contentHeight = std::max(contentHeight, groups.back().top + viewport);
    } else {
      visible = catalog.Filter(tab, L"", query);
      hasKaomoji = std::any_of(visible.begin(), visible.end(), [&](size_t i) {
        return catalog.entries[i].tab == 2;
      });
      if (hasKaomoji &&
          std::all_of(visible.begin(), visible.end(),
                      [&](size_t i) { return catalog.entries[i].tab == 2; }))
        step = 36;
      groups.push_back({L"", 0, total(), 0, 0});
      contentHeight = (total() + cols() - 1) / cols() * step;
    }
    keyboardFocus = false;
    selected = 0;
    resetHover();
    scroll = 0;
    repaint();
  }
  void close() {
    stopDrag();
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
    categories = tab != 0 && query.empty();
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
    if (rt &&
        (rt->GetPixelSize().width != UINT(w) ||
         rt->GetPixelSize().height != UINT(h)) &&
        FAILED(rt->Resize(SizeU(w, h)))) {
      release(brush);
      release(rt);
    }
    if (rt)
      rt->SetDpi(96 * scale, 96 * scale);
    SetWindowPos(hwnd, HWND_TOPMOST, x, y, w, h,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    wasDown = GetAsyncKeyState(VK_LBUTTON) < 0;
    SetTimer(hwnd, 1, 16, nullptr);
  }
  void choose(bool mouse) {
    if (selected < 0 || selected >= total() || !pending.empty())
      return;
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
  int verticalSelection(bool down) const {
    const auto& group = groupFor(selected);
    int column = (selected - group.first) % cols();
    int row = selected - column;
    int end = group.first + group.count;
    if (down) {
      if (row + cols() < end)
        return std::min(selected + cols(), end - 1);
      if (end == total())
        return selected;
      return end + std::min(column, groupFor(end).count - 1);
    }
    if (row > group.first)
      return selected - cols();
    if (!row)
      return selected;
    const auto& previous = groupFor(row - 1);
    int lastRow = previous.first + (previous.count - 1) / cols() * cols();
    return std::min(lastRow + column, row - 1);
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
      query.clear();
      categories = tab != 0;
      refresh();
      return;
    }
    int delta = k == ibus::Left    ? -1
                : k == ibus::Right ? 1
                : k == ibus::Up    ? -cols()
                : k == ibus::Down  ? cols()
                                   : 0;
    if (delta && total()) {
      stopDrag();
      if (k == ibus::Up || k == ibus::Down)
        selected = verticalSelection(k == ibus::Down);
      else
        selected = std::clamp(selected + delta, 0, total() - 1);
      int top = itemTop(selected);
      scroll = std::clamp(scroll, float(top + step - viewport), float(top));
      followGroup();
      resetHover();
      keyboardFocus = true;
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
      if (y < 34 && x >= width - 34) {
        close();
        return;
      }
      if (categories && y < grid) {
        if (y < 34)
          return;
        if (x < 40) {
          categories = false;
          refresh();
        } else if (x < 62) {
          jumpTo(firstLabel - 1);
        } else if (x >= width - 28) {
          jumpTo(firstLabel + labelCount());
        } else if (x < 62 + labelCount() * labelWidth()) {
          jumpTo(firstLabel + int((x - 62) / labelWidth()));
        }
        return;
      }
      if (y >= 34 && y < 84 && x >= margin && x < margin + 4 * tabWidth) {
        tab = int((x - margin) / tabWidth);
        query.clear();
        categories = tab != 0;
        refresh();
        return;
      }
      if (!categories && y >= 94 && y < 128) {
        if (x > width - 48) {
          query.clear();
          categories = false;
          refresh();
        }
        return;
      }
      if (y >= 134 && y < grid && query.empty()) {
        if (!tab)
          tab = 1;
        categories = !categories;
        refresh();
        return;
      }
    }
    int index = -1;
    if (y >= grid && y < grid + viewport && x >= margin && x < width - margin) {
      float local = y - grid + scroll;
      for (const auto& group : groups) {
        if (local < group.itemsTop)
          break;
        int offset = int((local - group.itemsTop) / step) * cols() +
                     int((x - margin) * cols() / (width - 2 * margin));
        if (offset < group.count) {
          index = group.first + offset;
          break;
        }
      }
    }
    if (index != hover || (keyboardFocus && index >= 0)) {
      keyboardFocus = false;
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
  // Draw the category strip without depending on color emoji font fallback.
  void categoryIcon(const std::wstring& title, float x, float y, UINT color) {
    brush->SetColor(ColorF(color));
    auto line = [&](float a, float b, float c, float d) {
      rt->DrawLine(D2D1::Point2F(x + a, y + b), D2D1::Point2F(x + c, y + d),
                   brush, 1.15f);
    };
    auto ring = [&](float a, float b, float r) {
      rt->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(x + a, y + b), r, r), brush,
                      1.1f);
    };
    auto dot = [&](float a, float b, float r) {
      rt->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x + a, y + b), r, r), brush);
    };
    if (title == L"最近") {
      ring(0, 0, 7);
      line(0, -5, 0, 0);
      line(0, 0, 4, 2);
    } else if (title == L"常用") {
      // Heart
      for (float side : {-1.f, 1.f}) {
        line(0, -4, side * 3, -6.5f);
        line(side * 3, -6.5f, side * 6, -6);
        line(side * 6, -6, side * 8, -3);
        line(side * 8, -3, side * 7, 0);
        line(side * 7, 0, 0, 7);
      }
    } else if (title == L"笑脸") {
      ring(0, 0, 7.5f);
      dot(-2.5f, -2, 1.2f);
      dot(2.5f, -2, 1.2f);
      line(-4, 1, 4, 1);
      line(-4, 1, -2, 4);
      line(4, 1, 2, 4);
      line(-2, 4, 2, 4);
    } else if (title == L"人物") {
      ring(0, -3.5f, 3.6f);
      rt->DrawRoundedRectangle(
          D2D1::RoundedRect(D2D1::RectF(x - 7, y + 2, x + 7, y + 7), 2.5f,
                            2.5f),
          brush, 1.15f);
    } else if (title == L"动物自然") {
      ring(0, 3, 4);
      dot(-6, -1, 1.7f);
      dot(-2.3f, -5, 1.8f);
      dot(2.3f, -5, 1.8f);
      dot(6, -1, 1.7f);
    } else if (title == L"食物") {
      line(-7, 1, 5, -7);
      line(-7, 1, 7, 7);
      line(5, -7, 7, 7);
      line(2, -5, 4, 5);
      dot(0, 0, 1.3f);
      dot(2, 3, 1);
    } else if (title == L"旅行地点") {
      rt->DrawRoundedRectangle(
          D2D1::RoundedRect(D2D1::RectF(x - 8, y - 1, x + 8, y + 4), 2, 2),
          brush, 1.1f);
      line(-5, -1, -2, -5);
      line(-2, -5, 4, -5);
      line(4, -5, 6, -1);
      line(1, -5, 1, -1);
      dot(-4, 4, 2);
      dot(4, 4, 2);
    } else if (title == L"活动") {
      ring(0, -3, 5);
      line(-1, 2, 1, 2);
      line(0, 2, 0, 6);
      line(0, 6, -4, 8);
      line(2, -6, 3, -4);
    } else if (title == L"物品") {
      ring(0, -3, 5);
      line(-2, 2, -2, 5);
      line(2, 2, 2, 5);
      line(-3, 5, 3, 5);
      line(-2, 7, 2, 7);
    } else if (title == L"标志") {
      line(0, -8, -8, 6);
      line(0, -8, 8, 6);
      line(-8, 6, 8, 6);
      line(0, -3, 0, 1);
      dot(0, 3.5f, .9f);
    } else if (title == L"旗帜") {
      line(-5, 8, -5, -7);
      line(-5, -7, 7, -3);
      line(7, -3, -5, 1);
    } else {
      for (float dx : {-5.f, 0.f, 5.f})
        dot(dx, 0, 1.3f);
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
              props,
              HwndRenderTargetProperties(hwnd, SizeU(r.right, r.bottom),
                                         D2D1_PRESENT_OPTIONS_IMMEDIATELY),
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
                     Typeface face = Typeface::UI, bool centerInk = false) {
      const FontKey fontKey{face, size};
      auto& f = fonts[fontKey];
      if (!f) {
        if (FAILED(write->CreateTextFormat(
                face == Typeface::Emoji     ? L"Segoe UI Emoji"
                : face == Typeface::Kaomoji ? L"Segoe UI"
                                            : L"Microsoft YaHei UI",
                nullptr, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL, float(size), L"zh-CN", &f)))
          return;
        f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
      }
      // Reuse shaped glyphs during hover and scrolling. Bound memory even
      // when the user browses the entire symbol catalog.
      if (layouts.size() >= 384)
        clearLayouts();
      auto& cached = layouts[{value, fontKey, w, h, center}];
      auto& layout = cached.text;
      if (!layout) {
        if (FAILED(write->CreateTextLayout(value.data(), UINT32(value.size()),
                                           f, w, h, &layout)))
          return;
        layout->SetTextAlignment(center ? DWRITE_TEXT_ALIGNMENT_CENTER
                                        : DWRITE_TEXT_ALIGNMENT_LEADING);
        // Keep a common size for all faces except those wider than the card.
        if (face == Typeface::Kaomoji) {
          DWRITE_TEXT_METRICS metrics{};
          if (SUCCEEDED(layout->GetMetrics(&metrics)) &&
              metrics.widthIncludingTrailingWhitespace > w) {
            const float fit =
                size * w / metrics.widthIncludingTrailingWhitespace;
            layout->SetFontSize(fit,
                                DWRITE_TEXT_RANGE{0, UINT32(value.size())});
          }
        }
        // Full-width punctuation often has asymmetric side bearings.
        DWRITE_OVERHANG_METRICS ink{};
        if (center && SUCCEEDED(layout->GetOverhangMetrics(&ink))) {
          cached.inkOffset =
              Point2F((ink.left - ink.right) / 2, (ink.top - ink.bottom) / 2);
        }
      }
      brush->SetColor(ColorF(color));
      auto origin = Point2F(x, y);
      if (centerInk) {
        origin.x += cached.inkOffset.x;
        origin.y += cached.inkOffset.y;
        rt->PushAxisAlignedClip(RectF(x, y, x + w, y + h),
                                D2D1_ANTIALIAS_MODE_ALIASED);
      }
      rt->DrawTextLayout(
          origin, layout, brush,
          D2D1_DRAW_TEXT_OPTIONS(D2D1_DRAW_TEXT_OPTIONS_CLIP |
                                 D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT));
      if (centerInk)
        rt->PopAxisAlignedClip();
    };
    rt->BeginDraw();
    rt->Clear(ColorF(dark ? 0x282828 : 0xeeeeee));
    label(L"表情符号等", margin, 2, 68, 30, 12, fg, false);
    std::wstring hotkey(opts.hotkey.begin(), opts.hotkey.end());
    if (hotkey.find(L"Control+") == 0)
      hotkey.replace(0, 7, L"Ctrl");
    if (!hotkey.empty())
      label(hotkey, 86, 2, 210, 30, 11, muted, false);
    brush->SetColor(ColorF(fg));
    auto line = [&](float x, float y, float u, float v) {
      rt->DrawLine(Point2F(x, y), Point2F(u, v), brush, 1.15f);
    };
    line(338, 11, 347, 20);
    line(347, 11, 338, 20);
    if (categories) {
      line(14, 56, 30, 56);
      line(14, 56, 21, 49);
      line(14, 56, 21, 63);
      if (firstLabel > 0)
        label(L"‹", 40, 34, 22, 44, 19, muted);
      int active = activeGroup();
      for (int slot = 0; slot < labelCount(); ++slot) {
        int index = firstLabel + slot;
        if (index >= int(groups.size()))
          break;
        float left = float(62 + slot * labelWidth());
        const auto& title = groups[index].title;
        if (tab == 1 || title == L"最近")
          categoryIcon(title, left + labelWidth() / 2, 56, fg);
        else
          label(title, left, 34, labelWidth(), 44, 13,
                index == active ? fg : muted);
        if (index == active)
          box(left + labelWidth() / 2 - 9, 76, 18, 3, accent, 1.5f);
      }
      if (firstLabel + labelCount() < int(groups.size()))
        label(L"›", width - 28, 34, 28, 44, 19, fg);
    } else {
      for (int i = 0; i < 4; ++i) {
        float x = margin + (i + .5f) * tabWidth;
        constexpr float y = 57;
        brush->SetColor(ColorF(fg));
        auto ring = [&](float dx, float dy, float radius) {
          rt->DrawEllipse(Ellipse(Point2F(x + dx, y + dy), radius, radius),
                          brush, 1.1f);
        };
        if (i == 0) {
          // Recent items
          ring(0, 0, 7.5f);
          line(x, y - 5, x, y);
          line(x, y, x + 4, y + 2);
        } else if (i == 1) {
          ring(0, 0, 7.5f);
          for (float dx : {-2.6f, 2.6f})
            rt->FillEllipse(Ellipse(Point2F(x + dx, y - 1.6f), 1, 1), brush);
          for (int j = -4; j < 4; ++j)
            line(x + j, y + 4 - j * j * .14f, x + j + 1,
                 y + 4 - (j + 1) * (j + 1) * .14f);
        } else if (i == 2) {
          label(L";-)", x - 18, y - 15, 36, 28, 16, fg);
        } else {
          ring(-6, -6, 1.5f);
          ring(-1, -1, 1.5f);
          line(x - 7, y, x, y - 7);
          line(x + 3, y - 6, x + 8, y - 6);
          line(x + 7, y - 6, x + 6, y - 1);
          line(x + 4, y - 6, x + 3, y - 1);
          line(x - 8, y + 7, x - 4, y + 1);
          line(x - 4, y + 1, x, y + 7);
          line(x, y + 7, x - 8, y + 7);
          line(x + 2, y + 4, x + 8, y + 4);
          line(x + 5, y + 1, x + 5, y + 7);
        }
        if (tab == i)
          box(x - 8, 76, 16, 3, accent, 1.5f);
      }
      box(margin, 94, width - 2 * margin, 34, surface);
      brush->SetColor(ColorF(fg));
      rt->DrawEllipse(Ellipse(Point2F(36, 109), 5, 5), brush, 1.2f);
      line(40, 113, 45, 118);
      label(query.empty() ? L"搜索" : query, 60, 94, 250, 32, 14,
            query.empty() ? muted : fg, false);
      if (!query.empty())
        label(L"×", width - 48, 94, 32, 32, 16, muted);
      box(margin, 126, width - 2 * margin, 2, accent, 1);
      const wchar_t* titles[] = {L"最近使用", L"表情符号", L"颜文字",
                                 L"特殊符号"};
      std::wstring title =
          !query.empty() ? L"搜索结果"
                         : titles[tab == 0 && !catalog.HasRecent() ? 1 : tab];
      label(title, margin, 138, 285, 36, 15, fg, false);
      if (query.empty()) {
        box(320, 144, 24, 24, surface);
        label(L"›", 320, 142, 24, 26, 18, fg);
      }
    }
    if (total() == 0)
      label(L"没有找到匹配项", margin, 200, width - 2 * margin, 40, 14, muted);
    rt->PushAxisAlignedClip(RectF(0, grid, width, grid + viewport),
                            D2D1_ANTIALIAS_MODE_ALIASED);
    int columns = cols();
    float cell = float(width - 2 * margin) / columns;
    int focus = hover >= 0 ? hover : selected;
    for (const auto& group : groups) {
      if (group.top >= scroll + viewport)
        break;
      if (categories && group.itemsTop > scroll)
        label(group.title, margin, grid + group.top - scroll,
              width - 2 * margin, 38, 14, fg, false);
      int firstRow = std::max(0, int((scroll - group.itemsTop) / step));
      for (int offset = firstRow * columns; offset < group.count; ++offset) {
        int i = group.first + offset;
        float x = margin + offset % columns * cell;
        float y = grid + group.itemsTop + offset / columns * step - scroll;
        if (y >= grid + viewport)
          break;
        auto& item = catalog.entries[visible[i]];
        if (item.tab == 2) {
          // Leave six DIPs between cards. A narrow lower edge suggests depth.
          const float cardWidth = cell - 6, cardHeight = step - 6;
          box(x + 3, y + 4.2f, cardWidth, cardHeight,
              dark ? 0x1e1e1e : 0xd3d3d3, 4);
          box(x + 3, y + 3, cardWidth, cardHeight,
              i == hover ? (dark ? 0x303030 : 0xe4e4e4) : surface, 4);
          if (keyboardFocus && i == selected)
            box(x + 4, y + 4, cardWidth - 2, cardHeight - 2, fg, 4, 2);
          label(item.text, x + 7, y + 3, cell - 14, cardHeight, 12, fg, true,
                Typeface::Kaomoji, true);
          continue;
        }
        if (i == hover)
          box(x + 2, y + 2, cell - 4, step - 4, dark ? 0x303030 : 0xe4e4e4);
        else if (categories && tab != 1)
          box(x + 2, y + 2, cell - 4, step - 4, surface);
        if (keyboardFocus && i == selected)
          box(x + 3, y + 3, cell - 6, step - 6, fg, 5, 2);
        int size = item.tab == 1 ? 28 : item.text.size() > 3 ? 14 : 21;
        label(item.text, x, y, cell, step, size, fg, true,
              item.tab == 1 ? Typeface::Emoji : Typeface::UI, item.tab == 3);
      }
    }
    rt->PopAxisAlignedClip();
    if (maximum() > 0) {
      float bar = dragging ? 6.f : 3.f;
      box(width - 6 - bar / 2, thumbTop(), bar, thumbSize(),
          dragging ? accent : muted, bar / 2);
    }
    if (tip && !dragging && !moving && focus >= 0 && focus < total()) {
      const auto& item = catalog.entries[visible[focus]];
      const bool symbol = item.tab == 3;
      const auto& name = symbol ? item.text : item.name;
      float w =
          std::clamp(16.f + (symbol ? 16 : 13) * name.size(), 32.f, 272.f);
      float x = std::clamp(
          margin + ((focus - groupFor(focus).first) % columns + .5f) * cell -
              w / 2,
          6.f, width - w - 6);
      float y = grid + itemTop(focus) - scroll;
      y = y + step + 33 < height ? y + step : y - 31;
      box(x, y + 1, w, 28, dark ? 0x141414 : 0xd2d2d2);
      box(x, y, w, 28, surface);
      label(name, x, y, w, 28, symbol ? 16 : 13, fg, true, Typeface::UI,
            symbol);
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
    if (msg == WM_CAPTURECHANGED || msg == WM_CANCELMODE)
      stopDrag();
    if (open) {
      switch (msg) {
        case WM_TIMER: {
          if (w == 2) {
            KillTimer(hwnd, 2);
            if (dragging || hover < 0)
              return 0;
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
              (!moving && !dragging && down && !wasDown &&
               WindowFromPoint(pt) != hwnd)) {
            close();
            return 0;
          }
          wasDown = down;
          // A non-activating popup can lose mouse messages outside its
          // bounds. Continue tracking the thumb without taking input focus.
          if (moving) {
            movePanel(pt);
            if (!down)
              stopDrag();
          } else if (dragging && (!down || GetCapture() != hwnd ||
                                  WindowFromPoint(pt) != hwnd)) {
            ScreenToClient(hwnd, &pt);
            dragTo(pt.y / scale);
            if (!down)
              stopDrag();
          }
          return 0;
        }
        case WM_MOUSELEAVE:
          if (!dragging && (hover >= 0 || tip)) {
            resetHover();
            repaint();
          }
          return 0;
        case WM_LBUTTONDOWN: {
          ignoreRelease = false;
          float x = GET_X_LPARAM(l) / scale, y = GET_Y_LPARAM(l) / scale;
          if (y < 34 && x < width - 34) {
            resetHover();
            moveOffset = {GET_X_LPARAM(l), GET_Y_LPARAM(l)};
            moving = true;
            wasDown = true;
            SetCapture(hwnd);
            repaint();
            return 0;
          }
          if (x >= width - margin && y >= grid && y < grid + viewport &&
              maximum() > 0) {
            resetHover();
            float offset = y - thumbTop();
            grabOffset =
                offset >= 0 && offset <= thumbSize() ? offset : thumbSize() / 2;
            dragging = true;
            wasDown = true;
            SetCapture(hwnd);
            dragTo(y);
            repaint();
          }
          return 0;
        }
        case WM_MOUSEMOVE:
        case WM_LBUTTONUP: {
          if (moving) {
            POINT cursor;
            if (GetCursorPos(&cursor))
              movePanel(cursor);
            if (msg == WM_LBUTTONUP)
              stopDrag();
            return 0;
          }
          if (msg == WM_LBUTTONUP && ignoreRelease)
            return 0;
          if (dragging) {
            dragTo(GET_Y_LPARAM(l) / scale);
            if (msg == WM_LBUTTONUP)
              stopDrag();
            return 0;
          }
          TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd, 0};
          TrackMouseEvent(&track);
          pointer(GET_X_LPARAM(l) / scale, GET_Y_LPARAM(l) / scale,
                  msg == WM_LBUTTONUP);
          return 0;
        }
        case WM_MOUSEWHEEL:
          if (!moving && !dragging) {
            resetHover();
            scroll =
                std::clamp(scroll - GET_WHEEL_DELTA_WPARAM(w) * step / 120.f,
                           0.f, maximum());
            followGroup();
            repaint();
          }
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
  if (options.hotkey.find("Ctrl+") == 0)
    options.hotkey.replace(0, 5, "Control+");
  if (options.hotkey.find_first_not_of(" \t") == std::string::npos)
    options.hotkey.clear();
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
  if (!impl->config.enabled || impl->config.hotkey.empty() || !impl->hwnd ||
      code < 32 || code > 126 ||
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
