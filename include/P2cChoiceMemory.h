#pragma once
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace weasel {

// 记忆用户曾选中的 `✦` 生成候选，按拼音串索引并原子持久化到 TSV 文件。
class P2cChoiceMemory {
 public:
  struct Entry {
    std::string text;
    int count = 0;
    std::int64_t day = 0;
  };

  static constexpr size_t kMaxTextBytes = 128;

  explicit P2cChoiceMemory(size_t max_entries = 2000)
      : m_max_entries(max_entries) {}

  // 从 UTF-8 路径加载记录；即使文件尚不存在也会记住路径，供后续 Record 写入。
  bool Load(const std::string& utf8_path) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_path = utf8_path.empty() ? std::filesystem::path()
                               : std::filesystem::u8path(utf8_path);
    return _LoadLocked();
  }

  // 从宽字符路径加载记录（用于 Windows Unicode 路径）。
  bool Load(const std::wstring& path) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_path = path.empty() ? std::filesystem::path()
                          : std::filesystem::path(path);
    return _LoadLocked();
  }

  // 记录一次用户选择：递增计数、刷新 UTC 天数，超限时折半淘汰，并原子写盘。
  void Record(const std::string& keys, const std::string& text) {
    if (!_IsValidField(keys) || !_IsValidField(text) ||
        text.size() > kMaxTextBytes) {
      return;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    const std::time_t now = std::time(nullptr);
    const std::int64_t today =
        now > 0 ? static_cast<std::int64_t>(now) / 86400 : 0;

    auto& vec = m_entries[keys];
    bool updated = false;
    for (auto& entry : vec) {
      if (entry.text == text) {
        if (entry.count < INT_MAX)
          ++entry.count;
        entry.day = today;
        updated = true;
        break;
      }
    }
    if (!updated) {
      vec.push_back(Entry{text, 1, today});
      ++m_total_entries;
    }

    _EvictIfNeededLocked();
    if (!m_path.empty())
      _SaveLocked();
  }

  // 返回某个拼音串下权重最高（同分取最近一天）的候选文本及计数。
  bool Best(const std::string& keys,
            std::string* text,
            int* count = nullptr) const {
    if (keys.empty())
      return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_entries.find(keys);
    if (it == m_entries.end() || it->second.empty())
      return false;

    const Entry* best = &it->second.front();
    for (size_t i = 1; i < it->second.size(); ++i) {
      const Entry& e = it->second[i];
      if (e.count > best->count ||
          (e.count == best->count && e.day > best->day)) {
        best = &e;
      }
    }
    if (text)
      *text = best->text;
    if (count)
      *count = best->count;
    return true;
  }

  // A bounded prefix lookup for previously selected English spellings.
  bool Completion(const std::string& prefix, std::string* out) const {
    if (prefix.size() < 3)
      return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    const Entry* best = nullptr;
    int remaining = 64;
    for (auto it = m_entries.lower_bound(prefix); it != m_entries.end() &&
         it->first.compare(0, prefix.size(), prefix) == 0 && remaining-- > 0; ++it) {
      for (const auto& entry : it->second) {
        if (entry.text.find_first_not_of(
                "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ ") != std::string::npos)
          continue;
        if (!best || entry.count > best->count ||
            (entry.count == best->count && entry.day > best->day))
          best = &entry;
      }
    }
    if (best)
      *out = best->text;
    return best != nullptr;
  }

  // 删除指定 (keys, text) 记忆并更新磁盘文件。
  bool Forget(const std::string& keys, const std::string& text) {
    if (keys.empty() || text.empty())
      return false;
    std::lock_guard<std::mutex> lock(m_mutex);
    auto it = m_entries.find(keys);
    if (it == m_entries.end())
      return false;

    auto& vec = it->second;
    for (size_t i = 0; i < vec.size(); ++i) {
      if (vec[i].text == text) {
        vec.erase(vec.begin() + static_cast<std::ptrdiff_t>(i));
        --m_total_entries;
        if (vec.empty())
          m_entries.erase(it);
        if (!m_path.empty())
          _SaveLocked();
        return true;
      }
    }
    return false;
  }

  // 清空全部记忆并同步到磁盘。
  void Clear() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_entries.clear();
    m_total_entries = 0;
    if (!m_path.empty())
      _SaveLocked();
  }

  size_t size() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_total_entries;
  }

  size_t max_entries() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_max_entries;
  }

  void set_max_entries(size_t max_entries) {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_max_entries = max_entries;
    _EvictIfNeededLocked();
  }

 private:
  static bool _IsValidField(const std::string& value) {
    if (value.empty())
      return false;
    for (char c : value) {
      if (c == '\t' || c == '\r' || c == '\n' || c == '\0')
        return false;
    }
    return true;
  }

  static bool _ParseInt64(const std::string& s, std::int64_t* out) {
    if (s.empty())
      return false;
    char* end = nullptr;
    errno = 0;
    long long val = std::strtoll(s.c_str(), &end, 10);
    if (errno != 0 || end != s.c_str() + s.size())
      return false;
    *out = static_cast<std::int64_t>(val);
    return true;
  }

  bool _LoadLocked() {
    m_entries.clear();
    m_total_entries = 0;
    if (m_path.empty())
      return false;

    std::ifstream in(m_path, std::ios::binary);
    if (!in.is_open())
      return false;

    std::string line;
    while (std::getline(in, line)) {
      if (!line.empty() && line.back() == '\r')
        line.pop_back();
      if (line.empty())
        continue;

      const size_t t1 = line.find('\t');
      if (t1 == std::string::npos)
        continue;
      const size_t t2 = line.find('\t', t1 + 1);
      if (t2 == std::string::npos)
        continue;
      const size_t t3 = line.find('\t', t2 + 1);
      if (t3 == std::string::npos || line.find('\t', t3 + 1) != std::string::npos)
        continue;

      std::string keys = line.substr(0, t1);
      std::string text = line.substr(t1 + 1, t2 - t1 - 1);
      std::string count_str = line.substr(t2 + 1, t3 - t2 - 1);
      std::string day_str = line.substr(t3 + 1);

      if (!_IsValidField(keys) || !_IsValidField(text) ||
          text.size() > kMaxTextBytes) {
        continue;
      }

      std::int64_t count_val = 0;
      std::int64_t day_val = 0;
      if (!_ParseInt64(count_str, &count_val) ||
          !_ParseInt64(day_str, &day_val) || count_val <= 0 ||
          count_val > INT_MAX || day_val < 0) {
        continue;
      }

      auto& vec = m_entries[keys];
      bool merged = false;
      for (auto& entry : vec) {
        if (entry.text == text) {
          const std::int64_t sum =
              static_cast<std::int64_t>(entry.count) + count_val;
          entry.count = sum > INT_MAX ? INT_MAX : static_cast<int>(sum);
          if (day_val > entry.day)
            entry.day = day_val;
          merged = true;
          break;
        }
      }
      if (!merged) {
        vec.push_back(Entry{std::move(text), static_cast<int>(count_val), day_val});
        ++m_total_entries;
      }
    }

    _EvictIfNeededLocked();
    return true;
  }

  void _EvictIfNeededLocked() {
    while (m_total_entries > m_max_entries && m_total_entries > 0) {
      size_t total = 0;
      for (auto it = m_entries.begin(); it != m_entries.end();) {
        auto& vec = it->second;
        size_t write = 0;
        for (size_t i = 0; i < vec.size(); ++i) {
          vec[i].count /= 2;
          if (vec[i].count > 0) {
            if (write != i)
              vec[write] = std::move(vec[i]);
            ++write;
          }
        }
        vec.resize(write);
        if (vec.empty()) {
          it = m_entries.erase(it);
        } else {
          total += vec.size();
          ++it;
        }
      }
      m_total_entries = total;
    }
  }

  bool _SaveLocked() const {
    if (m_path.empty())
      return false;

    std::error_code ec;
    if (m_path.has_parent_path())
      std::filesystem::create_directories(m_path.parent_path(), ec);

    std::filesystem::path tmp = m_path;
    tmp += ".tmp";

    {
      std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
      if (!out.is_open())
        return false;

      for (const auto& pair : m_entries) {
        for (const auto& entry : pair.second) {
          out << pair.first << '\t' << entry.text << '\t' << entry.count
              << '\t' << entry.day << '\n';
        }
      }
      out.flush();
      if (out.fail()) {
        out.close();
        std::filesystem::remove(tmp, ec);
        return false;
      }
    }

    std::filesystem::rename(tmp, m_path, ec);
    if (ec) {
      std::error_code rm_ec;
      std::filesystem::remove(tmp, rm_ec);
      return false;
    }
    return true;
  }

  mutable std::mutex m_mutex;
  std::filesystem::path m_path;
  size_t m_max_entries = 2000;
  size_t m_total_entries = 0;
  std::map<std::string, std::vector<Entry>> m_entries;
};

}  // namespace weasel
