//! 给文字切词打分：提供全句束搜索 [`TrigramModel::score_texts`]、上文尾部分词
//! [`TrigramModel::segment_tail`]、末词提取 [`TrigramModel::last_word`] 与候选打分
//! [`TrigramModel::score_candidates`]。所有分值单位均为自然对数 `ln P`（`log10 * LN_10`）。

use super::state::State;
use super::TrigramModel;

/// 上文只看最后一行的最后这么多个字：三元模型看不了更远，多了只是多算。
const CONTEXT_CHARS: usize = 12;

/// `segment_tail` 最多取上文末尾连续汉字这么多个字。
const TAIL_CHARS: usize = 24;

/// 一个词最多几个字。
const MAX_WORD_CHARS: usize = 8;

/// 每个位置留几条部分路径。
const BEAM: usize = 8;

const LN_10: f64 = std::f64::consts::LN_10;

impl TrigramModel {
    /// 取 `context` 末尾连续汉字段（至多 24 字），用一元 `log10 P` 动态规划切成词，
    /// 返回最后 1–2 个词；若末尾没有汉字则返回空向量。
    pub fn segment_tail(&self, context: &str) -> Vec<String> {
        let mut chars: Vec<char> = context
            .chars()
            .rev()
            .take_while(|&c| is_cjk(c))
            .take(TAIL_CHARS)
            .collect();
        if chars.is_empty() {
            return Vec::new();
        }
        chars.reverse();
        let mut words = self.segment_chars_unigram(&chars);
        if words.len() > 2 {
            words.drain(..words.len() - 2);
        }
        words
    }

    /// 返回 `context` 末尾汉字切分出的最后一个词；没有汉字时返回 `None`。
    pub fn last_word(&self, context: &str) -> Option<String> {
        self.segment_tail(context).pop()
    }

    /// 用 `segment_tail` 从 `context` 提取最近 0–2 个前词 `(prev2, prev1)`，
    /// 再将每条候选按一元最大概率切词（单字未登录时回退 `<unk>`），累加条件自然对数概率
    /// `ln P(word | prev2, prev1) = log10 P * LN_10`。
    ///
    /// 当 `context` 尾部分词为空（例如句首）且词表含 `<s>` 时，首词 / 次词按 `<s>` 句首转移插值；
    /// 尾部分词仅有 1 个词时，首词按 `(None, prev1)` 句首二元插值。
    pub fn score_candidates(&self, context: &str, candidates: &[&str]) -> Vec<f64> {
        let tail = self.segment_tail(context);
        let (init_prev2, init_prev1, init_bos) = match tail.as_slice() {
            [] => (None, None, true),
            [w1] => {
                let id1 = self.word(w1);
                (None, id1, id1.is_some())
            }
            [.., w2, w1] => (self.word(w2), self.word(w1), false),
        };

        candidates
            .iter()
            .map(|candidate| {
                let chars: Vec<char> = candidate.chars().collect();
                if chars.is_empty() {
                    return 0.0;
                }
                let words = self.segment_chars_unigram(&chars);
                let mut prev2 = init_prev2;
                let mut prev1 = init_prev1;
                let mut at_bos = init_bos;
                let mut total_log10 = 0.0;

                for word in words {
                    match self.word(&word) {
                        Some(w) => {
                            let step = match (prev2, prev1) {
                                (None, None) if at_bos => self.bos_unigram_log10(w),
                                (None, Some(p)) if at_bos => self.bos_bigram_log10(p, w),
                                (Some(_), None) => self.log10(None, None, w),
                                (u, v) => self.log10(u, v, w),
                            };
                            total_log10 += step;
                            at_bos = at_bos && prev1.is_none();
                            prev2 = prev1;
                            prev1 = Some(w);
                        }
                        None => {
                            let unk = self.unknown();
                            let step = match (prev2, prev1) {
                                (None, None) if at_bos => self.bos_unigram_log10(unk),
                                (None, Some(p)) if at_bos => self.bos_bigram_log10(p, unk),
                                (Some(_), None) => self.log10(None, None, unk),
                                (u, v) => self.log10(u, v, unk),
                            };
                            total_log10 += step;
                            at_bos = false;
                            prev2 = prev1;
                            prev1 = None;
                        }
                    }
                }
                total_log10 * LN_10
            })
            .collect()
    }

    /// 用一元 `log10 P` 做 Viterbi 动态规划把 `chars` 切成词；单字不在词表里按 `<unk>` 算。
    fn segment_chars_unigram(&self, chars: &[char]) -> Vec<String> {
        let n = chars.len();
        if n == 0 {
            return Vec::new();
        }
        let mut dp = vec![f64::NEG_INFINITY; n + 1];
        let mut back = vec![0usize; n + 1];
        dp[0] = 0.0;
        let mut buf = String::new();

        for i in 0..n {
            if dp[i] == f64::NEG_INFINITY {
                continue;
            }
            buf.clear();
            let max_len = MAX_WORD_CHARS.min(n - i);
            for len in 1..=max_len {
                buf.push(chars[i + len - 1]);
                let step = match self.word(&buf) {
                    Some(id) => self.unigram(id),
                    None if len == 1 => self.unigram(self.unknown()),
                    None => continue,
                };
                let score = dp[i] + step;
                if score > dp[i + len] {
                    dp[i + len] = score;
                    back[i + len] = i;
                }
            }
        }

        let mut spans = Vec::new();
        let mut pos = n;
        while pos > 0 {
            let start = back[pos];
            spans.push((start, pos));
            pos = start;
        }
        spans.reverse();
        spans
            .into_iter()
            .map(|(s, e)| chars[s..e].iter().collect())
            .collect()
    }

    /// 每段 `texts` 接在 `context` 后面的 `ln P`（束搜索整句切词）；模型一个字都切不出来时是负无穷。
    pub fn score_texts(&self, context: &str, texts: &[&str]) -> Vec<f64> {
        let line = context.rsplit(['\n', '\r']).next().unwrap_or_default();
        let context: Vec<&str> = graphemes(line);
        let context = &context[context.len().saturating_sub(CONTEXT_CHARS)..];
        let mut top = if context.is_empty() {
            vec![State::START]
        } else {
            self.run(context, 0, vec![State::START])
        };
        keep_best(&mut top);
        let Some(base) = top.first().map(|s| s.log10) else {
            return vec![f64::NEG_INFINITY; texts.len()];
        };
        texts
            .iter()
            .map(|text| {
                let mut chars = context.to_vec();
                chars.extend(graphemes(text));
                let best = self
                    .run(&chars, context.len(), top.clone())
                    .iter()
                    .map(|s| s.log10)
                    .fold(f64::NEG_INFINITY, f64::max);
                if best == f64::NEG_INFINITY {
                    best
                } else {
                    LN_10 * (best - base)
                }
            })
            .collect()
    }

    /// 从 `start` 处的 `states` 起把 `chars[start..]` 切完，返回走到末尾的各条路径。
    /// 每个位置试 1 到 [`MAX_WORD_CHARS`] 个字的词，单字不在词表里就当 `<unk>`。
    fn run(&self, chars: &[&str], start: usize, states: Vec<State>) -> Vec<State> {
        let n = chars.len();
        let mut at: Vec<Vec<State>> = vec![Vec::new(); n + 1];
        at[start] = states;
        let mut text = String::new();
        for i in start..n {
            let mut here = std::mem::take(&mut at[i]);
            if here.is_empty() {
                continue;
            }
            keep_best(&mut here);
            let mut edges: Vec<(usize, u32)> = Vec::new();
            text.clear();
            for len in 1..=MAX_WORD_CHARS.min(n - i) {
                text.push_str(chars[i + len - 1]);
                if let Some(word) = self.word(&text) {
                    edges.push((i + len, word));
                }
            }
            if !edges.iter().any(|&(end, _)| end == i + 1) {
                edges.push((i + 1, self.unknown()));
            }
            for state in &here {
                for &(end, word) in &edges {
                    let step = match (state.previous, state.last) {
                        (None, None) if start == 0 => self.bos_unigram_log10(word),
                        (None, Some(last)) if start == 0 => self.bos_bigram_log10(last, word),
                        (prev, last) => self.log10(prev, last, word),
                    };
                    let log10 = state.log10 + step;
                    let there = &mut at[end];
                    // 最近两个词相同的路径以后的走法一样，只留分高的
                    match there
                        .iter_mut()
                        .find(|o| o.previous == state.last && o.last == Some(word))
                    {
                        Some(existing) if existing.log10 >= log10 => {}
                        Some(existing) => existing.log10 = log10,
                        None => there.push(State {
                            previous: state.last,
                            last: Some(word),
                            log10,
                        }),
                    }
                }
            }
            at[i] = here;
        }
        std::mem::take(&mut at[n])
    }
}

/// 按分降序只留前 [`BEAM`] 条；同分保持先到的在前。
fn keep_best(states: &mut Vec<State>) {
    states.sort_by(|a, b| b.log10.total_cmp(&a.log10));
    states.truncate(BEAM);
}

/// 按字（Unicode 标量）切开。
fn graphemes(text: &str) -> Vec<&str> {
    text.char_indices()
        .map(|(i, c)| &text[i..i + c.len_utf8()])
        .collect()
}

fn is_cjk(c: char) -> bool {
    matches!(
        c,
        '\u{4E00}'..='\u{9FFF}'
            | '\u{3400}'..='\u{4DBF}'
            | '\u{F900}'..='\u{FAFF}'
            | '\u{20000}'..='\u{2FA1F}'
    )
}
