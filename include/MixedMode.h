#pragma once
#include <filesystem>
#include <fstream>
#include <iterator>
#include <regex>
#include <string>

namespace weasel {
namespace mixed {
enum Mode { Chinese = 0, Balanced = 1, English = 2 };
inline constexpr const char* names[] = {"chinese_first", "balanced",
                                        "english_first"};
inline int Parse(const std::string& value) {
  for (int i = 0; i < 3; ++i)
    if (value == names[i])
      return i;
  return -1;
}

// Edit only the scalar in a block-style Rime patch. Refuse ambiguous layouts
// instead of serializing the entire YAML file and losing comments/other keys.
inline bool ModeScalar(std::string& data, int& current, int replacement = -1) {
  const std::regex linePattern(
      R"re(^( *)(["']?)([^:"']+)\2:[ \t]*(["']?)([^#"' \t]*)\4[ \t]*(#.*)?$)re");
  const auto newline = data.find("\r\n") == std::string::npos ? "\n" : "\r\n";
  const size_t bom = data.compare(0, 3, "\xef\xbb\xbf") == 0 ? 3 : 0;
  size_t start = std::string::npos, length = 0, insert = 0;
  int indent = 0, nested = 0;
  bool in = false, patch = false, group = false, hasGroup = false;
  for (size_t i = bom; i < data.size();) {
    auto end = data.find('\n', i);
    auto line = data.substr(i, end - i);
    const size_t offset = i;
    i = end == std::string::npos ? data.size() : end + 1;
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    auto first = line.find_first_not_of(' ');
    if (first == std::string::npos || line[first] == '#')
      continue;
    if (line.size() > 4096)
      return false;
    std::smatch m;
    bool parsed = std::regex_match(line, m, linePattern);
    if (first == 0) {
      in = false;
      if (parsed && m[3] == "patch") {
        if (patch || m[5] != "" || m[4] != "")
          return false;
        patch = in = true;
        insert = i;
      } else if (line.find("patch") != std::string::npos ||
                 line.front() == '{' || line == "...")
        return false;
      continue;
    }
    if (!in)
      continue;
    if (!indent)
      indent = int(first);
    if (int(first) < indent)
      return false;
    if (int(first) == indent)
      group = false;
    if (!parsed) {
      if (line.find("mixed_input") != std::string::npos ||
          (group && line.find("mode") != std::string::npos))
        return false;
      continue;
    }
    if (int(first) == indent && m[3] == "mixed_input") {
      if (hasGroup || m[5] != "" || m[4] != "")
        return false;
      group = hasGroup = true;
      insert = i;
      continue;
    }
    if (group && !nested)
      nested = int(first);
    if ((int(first) == indent && m[3] == "mixed_input/mode") ||
        (group && int(first) == nested && m[3] == "mode")) {
      if (start != std::string::npos)
        return false;
      start = offset + m.position(5);
      length = m.length(5);
      int mode = Parse(m[5].str());
      if (mode < 0)
        return false;
      current = mode;
    }
  }
  if (replacement < 0)
    return true;
  if (replacement > 2)
    return false;
  if (start != std::string::npos)
    data.replace(start, length, names[replacement]);
  else {
    if (!patch)
      insert = data.size();
    std::string add;
    if (insert > bom && data[insert - 1] != '\n')
      add += newline;
    if (!patch)
      add += std::string("patch:") + newline;
    add += std::string(
        hasGroup ? (nested ? nested : indent + 2) : (indent ? indent : 2), ' ');
    add += hasGroup ? "mode: " : "mixed_input/mode: ";
    data.insert(insert, add + names[replacement] + newline);
  }
  return true;
}

inline bool FileMode(const std::filesystem::path& path,
                     int& mode,
                     int replacement = -1) {
  std::error_code ec;
  std::string data;
  if (std::filesystem::exists(path, ec)) {
    std::ifstream in(path, std::ios::binary);
    if (!in || std::filesystem::file_size(path, ec) > 4 * 1024 * 1024 || ec)
      return false;
    data.assign(std::istreambuf_iterator<char>(in), {});
    if (in.bad() || data.find('\0') != std::string::npos)
      return false;
  } else if (ec)
    return false;
  if (!ModeScalar(data, mode, replacement))
    return false;
  if (replacement < 0)
    return true;
  auto temp = path;
  temp += ".mixed.tmp";
  std::ofstream out(temp, std::ios::binary | std::ios::trunc);
  out.write(data.data(), data.size());
  out.close();
  if (out)
    std::filesystem::rename(temp, path, ec);
  if (!out || ec) {
    std::filesystem::remove(temp, ec);
    return false;
  }
  mode = replacement;
  return true;
}
}  // namespace mixed
}  // namespace weasel
