#pragma once
#include <algorithm>
#include <ctime>
#include <set>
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

 public:
  std::vector<Emoji> entries;
  std::vector<std::wstring> sections[4];
  void Load(const std::wstring& data) {
    std::wistringstream input(data);
    std::wstring line;
    while (std::getline(input, line)) {
      if (!line.empty() && line.back() == L'\r')
        line.pop_back();
      std::wistringstream fields(line);
      Emoji item;
      std::wstring group;
      if (!std::getline(fields, group, L'\t') ||
          !std::getline(fields, item.section, L'\t') ||
          !std::getline(fields, item.text, L'\t') ||
          !std::getline(fields, item.name, L'\t') ||
          !std::getline(fields, item.words, L'\t') || item.text.empty())
        continue;
      std::getline(fields, item.codes, L'\t');
      std::getline(fields, item.nameCodes);
      item.nameCodes = L" " + item.nameCodes + L" ";
      item.tab = group == L"emoji" ? 1 : group == L"kaomoji" ? 2 : 3;
      auto& cats = sections[item.tab];
      if (std::find(cats.begin(), cats.end(), item.section) == cats.end())
        cats.push_back(item.section);
      item.codes = L" " + item.codes + L" ";
      entries.push_back(std::move(item));
    }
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
    std::set<std::wstring> seen;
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
