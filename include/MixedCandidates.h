#pragma once
#include <algorithm>
#include <string>
#include <vector>

namespace weasel {
// Keep absolute librime indices even when another model already moved a
// homophone from page two. Negative indices address the mixed result vector.
template <typename Menu>
bool InsertMixed(Menu& menu,
                 std::vector<int>& mapping,
                 const std::vector<std::wstring>& items,
                 int position) {
  if (items.empty() || position < 1)
    return false;
  if (mapping.empty())
    for (size_t i = 0; i < menu.candies.size(); ++i)
      mapping.push_back(static_cast<int>(i));
  size_t count = 0;
  for (size_t i = 0; i < items.size(); ++i) {
    if (items[i].empty())
      continue;
    auto it =
        std::find_if(menu.candies.begin(), menu.candies.end(),
                     [&](const auto& item) { return item.str == items[i]; });
    if (it != menu.candies.end()) {
      size_t old = it - menu.candies.begin();
      if (mapping[old] < 0)
        continue;
      menu.candies.erase(it);
      menu.comments.erase(menu.comments.begin() + old);
      mapping.erase(mapping.begin() + old);
    } else {
      if (menu.candies.size() >= 10)
        continue;
      menu.labels.emplace_back();
      menu.labels.back().str = std::to_wstring(menu.labels.size() % 10);
    }
    size_t at = (std::min)(size_t(position - 1) + count, menu.candies.size());
    menu.candies.emplace(menu.candies.begin() + at)->str = items[i];
    menu.comments.emplace(menu.comments.begin() + at);
    mapping.insert(mapping.begin() + at, -1 - static_cast<int>(i));
    ++count;
  }
  return count != 0;
}
}  // namespace weasel
