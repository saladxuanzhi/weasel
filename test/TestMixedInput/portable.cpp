#include <MixedMode.h>
#include <MixedCandidates.h>
#include <MixedLiteral.h>
#include <cassert>
#include <chrono>
#include <iostream>

struct Text {
  std::wstring str;
};
struct Menu {
  std::vector<Text> candies, comments, labels;
};

int main(int argc, char** argv) {
  using namespace weasel::mixed;
  int mode = Balanced;
  std::string sample =
      "\xef\xbb\xbfpatch:\r\n  \"mixed_input/mode\": 'balanced' # note\r\n  "
      "p2c/beam: 5\r\n";
  auto expected = sample;
  expected.replace(expected.find("balanced"), 8, "english_first");
  assert(ModeScalar(sample, mode, English) && sample == expected);
  assert(ModeScalar(sample, mode) && mode == English);
  std::string nested =
      "patch:\n  mixed_input:\n    enabled: true\n  style:\n    mode: dark\n";
  assert(ModeScalar(nested, mode, Chinese));
  assert(ModeScalar(nested, mode) && mode == Chinese &&
         nested.find("mode: dark") != std::string::npos);
  for (std::string bad : {"patch: { mixed_input/mode: balanced }",
                          "patch:\n  mixed_input/mode: balanced\n  "
                          "mixed_input/mode: chinese_first",
                          "patch:\n  mixed_input/mode: unknown"}) {
    auto before = bad;
    assert(!ModeScalar(bad, mode, English) && bad == before);
  }
  if (argc == 2) {
    // Exercise disk writes only on an isolated copy of the supplied file.
    std::ifstream in(argv[1], std::ios::binary);
    assert(in);
    std::string original((std::istreambuf_iterator<char>(in)), {});
    auto copy =
        std::filesystem::temp_directory_path() /
        ("weasel-mode-" +
         std::to_string(
             std::chrono::steady_clock::now().time_since_epoch().count()) +
         ".yaml");
    std::ofstream(copy, std::ios::binary) << original;
    int initial = -1;
    assert(FileMode(copy, initial) && initial >= 0);
    for (int i : std::vector<int>{English, Chinese, Balanced, initial}) {
      assert(FileMode(copy, mode, i));
      int read = -1;
      assert(FileMode(copy, read) && read == i);
    }
    std::ifstream done(copy, std::ios::binary);
    assert(std::string(std::istreambuf_iterator<char>(done), {}) == original);
    done.close();
    std::filesystem::remove(copy);
  }
  Menu menu{{{L"再"}, {L"在"}, {L"Python"}, {L"载"}},
            std::vector<Text>(4),
            std::vector<Text>(4)};
  std::vector<int> indices{8, 0, 1, 2};
  assert(weasel::InsertMixed(menu, indices, {L"Python", L"PyTorch"}, 2));
  assert((indices == std::vector<int>{8, -1, -2, 0, 2}));
  assert(menu.candies[1].str == L"Python" && menu.candies[2].str == L"PyTorch");
  assert(menu.comments.size() == indices.size() &&
         menu.labels.size() == indices.size());
  Literal literal;
  assert(literal.Next("nihao", '.', false) == Literal::Normal);
  assert(literal.Next("nihao", ' ', false) == Literal::Normal);
  assert(literal.Next("main", '.', false) == Literal::Start);
  assert(literal.Next("", 'c', false) == Literal::Pass);
  assert(literal.Next("", ' ', false) == Literal::Pass && !literal.active);
  assert(literal.Next("user", '_', false) == Literal::Start);
  assert(literal.Next("", 0xff1b, false) == Literal::Normal && !literal.active);
  assert(literal.Next("https", ':', false) == Literal::Start);
  assert(literal.Next("", '/', false) == Literal::Pass);
  std::cout << "Mixed policy, mappings and literal boundaries OK\n";
}
