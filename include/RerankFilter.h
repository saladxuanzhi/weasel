#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace weasel {

// Keep the original order as a prior. A single contextual syllable needs
// a smaller margin than a bare syllable with no preceding text.
inline double RankPrior(size_t rank, size_t syllables, bool context,
                        bool learned, bool neural) {
  static constexpr double prior[] = {
      -0.071, -3.443, -4.197, -4.944, -5.683, -6.077, -6.554, -6.611, -6.736};
  double p = rank < 9 ? prior[rank] : prior[8] - 0.15 * (rank - 8);
  double scale = neural && context && syllables == 1 ? 0.12
               : neural && context && syllables == 2 ? 0.65
               : neural && syllables >= 3 ? 0.5 : 1.0;
  return p * scale + (rank == 0 && learned ? 1.5 : 0.0);
}

inline double ContextScore(double neural, double trigram, size_t rank,
                           size_t syllables, bool context, bool learned) {
  const double scale = syllables >= 3 ? 0.5 : syllables == 1 && context ? 1.5 : 1.0;
  return neural + scale * trigram + RankPrior(rank, syllables, context, learned, true);
}

inline std::vector<size_t> VisibleOrder(size_t count,
                                        const std::vector<size_t>& eligible,
                                        const std::vector<size_t>& sorted) {
  std::vector<size_t> order(count);
  for (size_t i = 0; i < count; ++i)
    order[i] = i;
  size_t slot = 0;
  for (size_t k : sorted) {
    if (eligible[k] < count)
      order[eligible[slot++]] = eligible[k];
  }
  if (!sorted.empty() && eligible[sorted.front()] >= count)
    order.insert(order.begin(), eligible[sorted.front()]);
  return order;
}

struct RerankPreedit {
  std::string keys;
  std::vector<std::string> syllables;
};

namespace detail {

inline bool NextUtf8Codepoint(const std::string& s,
                              size_t* pos,
                              uint32_t* cp) {
  if (*pos >= s.size())
    return false;
  const unsigned char b0 = static_cast<unsigned char>(s[*pos]);
  if (b0 < 0x80) {
    *cp = b0;
    *pos += 1;
    return true;
  }
  if ((b0 & 0xE0) == 0xC0) {
    if (*pos + 1 >= s.size())
      return false;
    const unsigned char b1 = static_cast<unsigned char>(s[*pos + 1]);
    if ((b1 & 0xC0) != 0x80)
      return false;
    uint32_t v = ((b0 & 0x1Fu) << 6) | (b1 & 0x3Fu);
    if (v < 0x80)
      return false;
    *cp = v;
    *pos += 2;
    return true;
  }
  if ((b0 & 0xF0) == 0xE0) {
    if (*pos + 2 >= s.size())
      return false;
    const unsigned char b1 = static_cast<unsigned char>(s[*pos + 1]);
    const unsigned char b2 = static_cast<unsigned char>(s[*pos + 2]);
    if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80)
      return false;
    uint32_t v = ((b0 & 0x0Fu) << 12) | ((b1 & 0x3Fu) << 6) | (b2 & 0x3Fu);
    if (v < 0x800 || (v >= 0xD800 && v <= 0xDFFF))
      return false;
    *cp = v;
    *pos += 3;
    return true;
  }
  if ((b0 & 0xF8) == 0xF0) {
    if (*pos + 3 >= s.size())
      return false;
    const unsigned char b1 = static_cast<unsigned char>(s[*pos + 1]);
    const unsigned char b2 = static_cast<unsigned char>(s[*pos + 2]);
    const unsigned char b3 = static_cast<unsigned char>(s[*pos + 3]);
    if ((b1 & 0xC0) != 0x80 || (b2 & 0xC0) != 0x80 || (b3 & 0xC0) != 0x80)
      return false;
    uint32_t v = ((b0 & 0x07u) << 18) | ((b1 & 0x3Fu) << 12) |
                 ((b2 & 0x3Fu) << 6) | (b3 & 0x3Fu);
    if (v < 0x10000 || v > 0x10FFFF)
      return false;
    *cp = v;
    *pos += 4;
    return true;
  }
  return false;
}

}  // namespace detail

inline size_t CountUtf8Codepoints(const std::string& s) {
  size_t cp = 0;
  for (unsigned char ch : s) {
    if ((ch & 0xC0) != 0x80)
      ++cp;
  }
  return cp;
}

inline bool IsPureChineseUtf8(const std::string& s) {
  if (s.empty())
    return false;
  size_t pos = 0;
  while (pos < s.size()) {
    uint32_t cp = 0;
    if (!detail::NextUtf8Codepoint(s, &pos, &cp))
      return false;
    const bool is_cjk = (cp >= 0x3400 && cp <= 0x9FFF) ||
                        (cp >= 0xF900 && cp <= 0xFAFF) ||
                        (cp >= 0x20000 && cp <= 0x323AF);
    if (!is_cjk)
      return false;
  }
  return true;
}

// 解析未确认的 preedit，仅接受纯小写拼音音节（允许空格和单引号分隔，尾部允许软光标）。
// 大写字母、数字、符号或过长未切分英文单词一律跳过，避免误触发英文重排。
inline bool ParseRerankPreedit(const std::string& remaining_preedit,
                               RerankPreedit* out) {
  if (!out)
    return false;
  std::string remaining = remaining_preedit;
  const std::string soft_cursor = "\xe2\x80\xb8";
  if (remaining.size() >= soft_cursor.size() &&
      remaining.compare(remaining.size() - soft_cursor.size(),
                        soft_cursor.size(), soft_cursor) == 0) {
    remaining.resize(remaining.size() - soft_cursor.size());
  }

  RerankPreedit parsed;
  std::string current_syl;
  for (char ch : remaining) {
    if (ch >= 'a' && ch <= 'z') {
      parsed.keys.push_back(ch);
      current_syl.push_back(ch);
    } else if (ch == ' ' || ch == '\'') {
      if (!current_syl.empty()) {
        if (current_syl.size() > 6)
          return false;
        parsed.syllables.push_back(std::move(current_syl));
        current_syl.clear();
      }
    } else {
      return false;
    }
  }
  if (!current_syl.empty()) {
    if (current_syl.size() > 6)
      return false;
    parsed.syllables.push_back(std::move(current_syl));
  }
  if (parsed.syllables.empty() || parsed.keys.empty())
    return false;

  *out = std::move(parsed);
  return true;
}

// 仅选取与首选同字数且完整覆盖全部输入音节的纯中文候选下标；
// 不足 2 条时返回空（不重排，绝不让短片段或非中文候选抢位）。
inline std::vector<size_t> SelectRerankCandidates(
    const std::vector<std::string>& cand_utf8,
    size_t expected_syllables) {
  std::vector<size_t> eligible;
  if (cand_utf8.size() < 2 || expected_syllables == 0)
    return eligible;
  if (!IsPureChineseUtf8(cand_utf8[0]))
    return eligible;
  const size_t first_len = CountUtf8Codepoints(cand_utf8[0]);
  if (first_len != expected_syllables)
    return eligible;

  for (size_t i = 0; i < cand_utf8.size(); ++i) {
    if (IsPureChineseUtf8(cand_utf8[i]) &&
        CountUtf8Codepoints(cand_utf8[i]) == first_len) {
      eligible.push_back(i);
    }
  }
  if (eligible.size() < 2)
    eligible.clear();
  return eligible;
}

// 分段选词（sel_start > 0）时由重排模型完整接管所有纯中文候选（不论长度）；
// 若首位不是纯中文或纯中文候选不足 2 条，则跳过。
inline std::vector<size_t> SelectRerankCandidatesAnyLength(
    const std::vector<std::string>& cand_utf8) {
  std::vector<size_t> eligible;
  if (cand_utf8.size() < 2)
    return eligible;
  if (!IsPureChineseUtf8(cand_utf8[0]))
    return eligible;

  for (size_t i = 0; i < cand_utf8.size(); ++i) {
    if (IsPureChineseUtf8(cand_utf8[i]))
      eligible.push_back(i);
  }
  if (eligible.size() < 2)
    eligible.clear();
  return eligible;
}

}  // namespace weasel
