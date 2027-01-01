// Real-model replay. Fixed synthetic inputs, no user history required.
#include "RerankFilter.h"
#include "p2c.h"
#include <algorithm>
#include <chrono>
#include <iostream>
#include <numeric>

struct Example {
  const char *context, *keys, *syllables, *expected;
  std::vector<const char*> words;
};

int main(int argc, char** argv) {
  if (argc != 3) {
    std::cerr << "real_rerank ZHIYI_DIR TRIGRAM_FILE\n";
    return 2;
  }
  auto* z = zhiyi_load(argv[1]);
  auto* t = trigram_load(argv[2]);
  if (!z || !t) {
    std::cerr << p2c_last_error() << "\n";
    return 2;
  }
  std::vector<const char*> zai = {"在","再","载","灾","宰","栽"};
  std::vector<const char*> zuo = {"做","作","坐","左","座","昨"};
  std::vector<const char*> de = {"的","得","地"};
  std::vector<const char*> fuhao = {"符号","富豪","负号","副号","扶好","付好"};
  const std::vector<Example> cases = {
      {"输入","fuhao","fu,hao","符号",fuhao},
      {"表情","fuhao","fu,hao","符号",fuhao},
      {"标点","fuhao","fu,hao","符号",fuhao},
      {"亿万","fuhao","fu,hao","富豪",fuhao},
      {"我现在","zai","zai","在",zai},
      {"我们明天","zai","zai","再",zai},
      {"请找个地方","zuo","zuo","坐",zuo},
      {"这件事我已经","zuo","zuo","做",zuo},
      {"他跑","de","de","得",de},
      {"这是我","de","de","的",de},
      {"我们要保障公民的","quanli","quan,li","权利",{"全力","权力","圈里","劝离","泉里","全利","权利"}},
      {"今天天气很好，我们去公园","sanbu","san,bu","散步",{"散步","散布","三部"}},
      {"我们下次有机会","zai","zai","再",zai},
      {"请在沙发上","zuo","zuo","坐",zuo},
      {"他是一名法","guan","guan","官",{"关","管","官","观","馆","惯"}},
      {"请把门","guan","guan","关",{"关","管","官","观","馆","惯"}},
      {"认真","de","de","地",de},
      {"这个问题我不想","zai","zai","再",zai},
      {"你怎么又","zai","zai","在",zai},
      {"我的名字是","li","li","李",{"里","力","离","理","利","立","丽","例","礼","李","历","梨","粒","莉","狸","厉"}},
  };
  int hits = 0;
  bool contextual_pair = true;
  for (const auto& c : cases) {
    int n = static_cast<int>(c.words.size());
    std::vector<const char*> syl(n, c.syllables);
    std::vector<double> neural(n), lm(n), scores(n);
    auto start = std::chrono::steady_clock::now();
    if (zhiyi_score_candidates(z, c.context, c.keys, c.words.data(), syl.data(),
                               n, neural.data()) ||
        trigram_score_candidates(t, c.context, c.words.data(), n, lm.data())) {
      std::cerr << p2c_last_error() << "\n";
      return 2;
    }
    size_t count = std::string(c.syllables).find(',') == std::string::npos ? 1 : 2;
    if (count == 2) {
      std::vector<double> baseline(n);
      if (zhiyi_score_candidates(z, "", c.keys, c.words.data(), syl.data(),
                                 n, baseline.data()))
        return 2;
      for (int i = 0; i < n; ++i)
        neural[i] -= baseline[i];
    }
    for (int i = 0; i < n; ++i)
      scores[i] = weasel::ContextScore(neural[i], 0.6 * lm[i], i, count, true, false);
    auto best = std::max_element(scores.begin(), scores.end()) - scores.begin();
    bool hit = std::string(c.words[best]) == c.expected;
    if (std::string(c.keys) == "fuhao")
      contextual_pair &= hit;
    if (std::string(c.keys) == "quanli") {
      // A six-item first page followed by the expected homophone.
      std::vector<std::string> words(c.words.begin(), c.words.end());
      auto eligible = weasel::SelectRerankCandidates(words, count);
      std::vector<size_t> sorted(eligible.size());
      std::iota(sorted.begin(), sorted.end(), 0);
      std::stable_sort(sorted.begin(), sorted.end(), [&](size_t i, size_t j) {
        return scores[eligible[i]] > scores[eligible[j]];
      });
      auto mapping = weasel::VisibleOrder(6, eligible, sorted);
      bool promoted = hit && mapping.size() == 7 && mapping.front() == 6;
      std::sort(mapping.begin(), mapping.end());
      contextual_pair &= promoted && mapping == std::vector<size_t>{0,1,2,3,4,5,6};
    }
    hits += hit;
    if (std::string(c.keys) == "zai" && (std::string(c.context) == "我现在" ||
                           std::string(c.context) == "我们下次有机会"))
      contextual_pair &= hit;
    auto ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - start).count();
    std::cout << c.context << " + " << c.keys << " → " << c.words[best]
              << " (" << c.expected << ") " << ms << "ms\n";
  }
  zhiyi_free(z);
  trigram_free(t);
  std::cout << "Top-1 " << hits << "/" << cases.size() << "\n";
  // The two fixed contexts must not collapse to the same default character.
  return contextual_pair ? 0 : 1;
}
