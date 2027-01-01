#pragma once
#include <algorithm>
#include <ctime>
#include <initializer_list>
#include <string_view>
#include <unordered_set>
#include <sstream>
#include <vector>
#include <string>

namespace weasel {
struct Emoji {
  int tab;
  std::wstring section, text, name, words, codes, nameCodes;
};
class EmojiCatalog {
  struct Recent {
    size_t index;
    int count;
    long long when;
  };
  std::vector<Recent> recent;
  std::vector<size_t> byTab[4];

 public:
  std::vector<Emoji> entries;
  struct Section {
    std::wstring title;
    std::vector<size_t> indices;
  };
  std::vector<Section> sections[4];
  std::vector<size_t> RecentFor(int tab) const {
    std::vector<size_t> result;
    for (const auto& item : recent)
      if (entries[item.index].tab == tab)
        result.push_back(item.index);
    return result;
  }
  void Load(const std::wstring& data) {
    std::unordered_set<std::wstring_view> seen[4];
    std::wstring_view remaining(data);
    while (!remaining.empty()) {
      auto end = remaining.find(L'\n');
      auto line = remaining.substr(0, end);
      remaining.remove_prefix(end == remaining.npos ? remaining.size()
                                                    : end + 1);
      if (!line.empty() && line.back() == L'\r')
        line.remove_suffix(1);
      auto field = [&]() {
        auto tab = line.find(L'\t');
        auto value = line.substr(0, tab);
        line.remove_prefix(tab == line.npos ? line.size() : tab + 1);
        return value;
      };
      auto group = field();
      Emoji item;
      item.section = field();
      auto text = field();
      if (text.empty())
        continue;
      item.text = text;
      item.name = field();
      if (line.empty())
        continue;
      item.words = field();
      item.codes = field();
      item.nameCodes = line;
      item.nameCodes = L" " + item.nameCodes + L" ";
      item.tab = group == L"emoji" ? 1 : group == L"kaomoji" ? 2 : 3;
      auto& cats = sections[item.tab];
      auto category = std::find_if(
          cats.begin(), cats.end(),
          [&](const Section& c) { return c.title == item.section; });
      if (category == cats.end()) {
        cats.push_back({item.section, {}});
        category = cats.end() - 1;
      }
      category->indices.push_back(entries.size());
      item.codes = L" " + item.codes + L" ";
      if (seen[item.tab].insert(text).second)
        byTab[item.tab].push_back(entries.size());
      entries.push_back(std::move(item));
    }
    // Keep search result order independent of the navigation shortcuts.
    auto prioritize = [&](int tab, std::initializer_list<const wchar_t*> names) {
      auto& list = sections[tab];
      auto next = list.begin();
      for (auto name : names) {
        auto it = std::find_if(next, list.end(), [&](const Section& section) {
          return section.title == name;
        });
        if (it != list.end()) {
          std::rotate(next, it, it + 1);
          ++next;
        }
      }
    };
    prioritize(2, {L"开心", L"问候", L"卖萌", L"忧伤", L"生气"});
    prioritize(3, {L"中文标点", L"货币单位", L"拉丁字母", L"英文标点", L"数学", L"箭头"});
  }
  void ReadRecent(const std::wstring& data, int limit) {
    std::wistringstream in(data);
    std::wstring line;
    while ((int)recent.size() < limit && std::getline(in, line)) {
      std::wistringstream fields(line);
      std::wstring text;
      int count;
      long long when;
      if (!std::getline(fields, text, L'\t') || !(fields >> count >> when) ||
          count <= 0)
        continue;
      auto it = std::find_if(entries.begin(), entries.end(),
                             [&](auto& e) { return e.text == text; });
      if (it != entries.end())
        recent.push_back({size_t(it - entries.begin()), count, when});
    }
  }
  std::vector<size_t> Filter(int tab,
                             const std::wstring& section,
                             const std::wstring& query) const {
    std::vector<size_t> matches, aliases, other;
    if (query.empty() && tab == 0) {
      for (auto& r : recent)
        matches.push_back(r.index);
      if (!matches.empty())
        return matches;
      tab = 1;
    }
    if (query.empty() && section.empty() && tab >= 1 && tab <= 3)
      return byTab[tab];
    std::unordered_set<std::wstring_view> seen;
    auto prefix = L" " + query, exact = prefix + L" ";
    for (size_t i = 0; i < entries.size(); ++i) {
      auto& item = entries[i];
      if (query.empty()) {
        if (item.tab == tab && (section.empty() || section == item.section) &&
            seen.insert(item.text).second)
          matches.push_back(i);
      } else {
        bool best = item.name == query || item.text == query ||
                    item.nameCodes.find(exact) != std::wstring::npos;
        bool alias = item.codes.find(exact) != std::wstring::npos;
        if (!best && item.words.find(query) == std::wstring::npos &&
            item.codes.find(prefix) == std::wstring::npos)
          continue;
        if (seen.insert(item.text).second)
          (best ? matches : alias ? aliases : other).push_back(i);
      }
    }
    matches.insert(matches.end(), aliases.begin(), aliases.end());
    matches.insert(matches.end(), other.begin(), other.end());
    return matches;
  }
  bool HasRecent() const { return !recent.empty(); }
  std::wstring Record(size_t index, int limit) {
    int count = 1;
    auto it = std::find_if(recent.begin(), recent.end(), [&](auto& r) {
      return entries[r.index].text == entries[index].text;
    });
    if (it != recent.end()) {
      count = std::min(it->count, 999999) + 1;
      recent.erase(it);
    }
    recent.insert(recent.begin(), {index, count, std::time(nullptr)});
    if ((int)recent.size() > limit)
      recent.resize(limit);
    std::wostringstream out;
    for (auto& r : recent)
      out << entries[r.index].text << L'\t' << r.count << L'\t' << r.when
          << L'\n';
    return out.str();
  }
};
}  // namespace weasel
