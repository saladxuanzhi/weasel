#pragma once
#include <string>
#include <string_view>

namespace weasel {
namespace mixed {
// Keep only the state of the current ASCII token, never its contents.
struct Literal {
  bool active = false;
  bool dash = false;

  enum Action { Normal, Start, Pass };
  Action Next(std::string_view raw, int key, bool english_first) {
    if (active) {
      if (raw.empty() && ((key >= 33 && key <= 126) || key == 0xff08))
        return Pass;
      active = false;
      if (raw.empty() && key == ' ')
        return Pass;
    }
    const bool option = dash && raw.empty() && key == '-';
    dash = raw.empty() && key == '-' && !option;
    if (option) {
      active = true;
      return Pass;
    }
    if (raw.empty() || raw.size() > 64 ||
        raw.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ") !=
            std::string_view::npos)
      return Normal;
    const bool command = raw == "git" || raw == "pip" || raw == "npm" ||
                         raw == "ssh" || raw == "curl" || raw == "cargo" ||
                         raw == "sudo";
    const bool protocol = raw == "http" || raw == "https" || raw == "ftp";
    const bool filename = raw == "main" || raw == "index" || raw == "www" ||
                          raw == "localhost" || raw == "github" ||
                          raw == "README" || raw == "config" || raw == "app" ||
                          raw == "test" || raw == "example";
    const bool camel = raw.find_first_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ", 1) !=
                       std::string_view::npos;
    if ((key == ':' && (protocol || raw.size() == 1)) || key == '@' ||
        key == '_' || key == '\\' ||
        (key == '.' && (filename || camel || english_first)) ||
        (key == ' ' && command) || (key == '+' && (raw == "C" || raw == "c"))) {
      active = true;
      return Start;
    }
    return Normal;
  }
};
}  // namespace mixed
}  // namespace weasel
