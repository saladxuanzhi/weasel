// Run from repository root with the bundled UTF-8 resource.
#include "../../WeaselUI/EmojiCatalog.h"
#include <cassert>
#include <codecvt>
#include <fstream>
#include <iostream>
#include <locale>

int main() {
  std::ifstream in("WeaselServer/emoji_catalog.tsv", std::ios::binary);
  assert(in);
  std::string bytes((std::istreambuf_iterator<char>(in)), {});
  std::wstring_convert<std::codecvt_utf8_utf16<wchar_t>> utf;
  weasel::EmojiCatalog catalog;
  catalog.Load(utf.from_bytes(bytes));
  auto check = [&](const char* query, const char* wanted) {
    auto result = catalog.Filter(0, L"", utf.from_bytes(query));
    assert(!result.empty());
    auto text = utf.from_bytes(wanted);
    auto found = std::find_if(result.begin(), result.end(), [&](size_t i) {
      return catalog.entries[i].text == text;
    });
    assert(found != result.end() && found - result.begin() < 6);
    return *found;
  };
  check("嘻嘻", "😁");
  check("xixi", "😁");
  check("xx", "😁");
  check("眼袋", "🫩");
  auto phoenix = check("fenghuang", "🐦‍🔥");
  auto hand = check("👍🏽", "👍🏽");
  auto face = check("左右摇头", "🙂‍↔️");
  assert(!catalog.Filter(2, L"", L"").empty());
  assert(!catalog.Filter(3, L"箭头", L"").empty());
  catalog.Record(phoenix, 2);
  catalog.Record(face, 2);
  catalog.Record(hand, 2);
  auto history = catalog.Record(face, 2);
  weasel::EmojiCatalog restarted;
  restarted.Load(utf.from_bytes(bytes));
  restarted.ReadRecent(history, 2);
  auto items = restarted.Filter(0, L"", L"");
  assert(items.size() == 2);
  assert(restarted.entries[items[0]].text == catalog.entries[face].text);
  assert(restarted.entries[items[1]].text == catalog.entries[hand].text);
  std::cout << catalog.entries.size() << " entries, search and recent history OK\n";
}
