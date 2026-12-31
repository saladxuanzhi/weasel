#pragma once
#include <windows.h>
#include <memory>
#include <string>
namespace weasel {
class WeaselEmojiPanel {
 public:
  struct Options {
    bool enabled = true, close = true;
    int columns = 6, tab = 0, limit = 36;
    std::string hotkey = "Control+Shift+E";
    std::wstring history;
  };
  WeaselEmojiPanel();
  ~WeaselEmojiPanel();
  bool Create();
  void Configure(Options options);
  void Focus(DWORD session, bool active);
  void Anchor(DWORD session, RECT rect);
  bool Open(DWORD session, bool dark, const std::wstring& seed = {});
  void Close(DWORD session = 0);
  bool IsHotkey(int code, int mask);
  bool Route(DWORD session, int code, int mask, std::wstring& commit);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl;
};
}  // namespace weasel
