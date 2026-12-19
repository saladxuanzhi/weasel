//! 知意输入法的选词模型（candle + safetensors 版）：给候选打分与按音节出字。
//!
//! 支持 L12、Feather 和 Flash，按包里的 `config.json` /
//! `unified_vocab.json` 区分。目录里需要有 `tokenizer.json`、`unified_vocab.json`、`config.json`
//! 与 `model.safetensors`。

mod bpe;
mod cpu_fast;
mod candle_forward;
mod encoder;
mod forward;
mod head;
mod input;
mod mask;
mod readings;
mod weights;

use std::collections::HashMap;
use std::path::Path;
use std::sync::Arc;

use serde::Deserialize;

use crate::NeuralError;
use bpe::Bpe;
use candle_forward::CandleForward;
use forward::Forward;
use input::Sequence;
use readings::Readings;

/// `unified_vocab.json` 里用得上的部分。
#[derive(Deserialize)]
struct UnifiedVocab {
    units: Vec<String>,
    letters: String,

    /// composition 头的字表（`char_logits` 的列）；旧模型包没有。
    #[serde(default)]
    chars: Vec<String>,

    /// 字 → 拼音读音，限定整句头每个音节比较的字。
    #[serde(default)]
    readings: HashMap<String, Vec<String>>,

    /// 紧凑格式（feather 起）：候选前不放 `<mask>`，候选第一个 token 就是标记位置，候选不带 `▁`；
    /// 整句序列不放候选，上文前加 `context_prefix`。
    #[serde(default)]
    choice_compact: bool,

    #[serde(default)]
    context_prefix: String,

    /// 整句序列里「前缀 + 上文」最多这么多个 token。
    #[serde(default)]
    max_context_tokens: usize,
}

/// 序列拼法，见 [`UnifiedVocab`] 同名字段。
struct Format {
    compact: bool,

    context_prefix: String,

    compose_context_tokens: usize,
}

impl Format {
    /// 整句字分布在词图里的权重，`None` 用缺省。
    fn emission_weight(&self) -> Option<f64> {
        self.compact.then_some(0.4)
    }
}

/// 加载好的选词模型。
pub struct ChoiceScorer {
    forward: Box<dyn Forward>,
    tokenizer: Bpe,
    /// 拼音单元名（`f:zhong` / `p:g`）→ 单元号。
    units: HashMap<String, u32>,
    /// 英文字母表，单元号是 `units.len()` + 下标。
    letters: Vec<char>,

    /// composition 头的字 → 列号。
    chars: Arc<HashMap<char, u32>>,

    readings: Readings,

    format: Format,
}

impl ChoiceScorer {
    /// 带记忆表的模型走 CPU int8，早期模型使用 Candle Q8_0。
    pub fn load(dir: &Path) -> Result<Self, NeuralError> {
        let config: serde_json::Value = read_json(&dir.join("config.json"))?;
        let flash = config["name"].as_str().is_some_and(|name|
            name.to_ascii_lowercase().contains("flash"));
        if flash && !config["ngram"].is_object() {
            return Err(NeuralError::Corrupt("Flash requires ngram configuration"));
        }
        if !config["ngram"].is_null() {
            return Self::with_forward(dir, Box::new(cpu_fast::CpuForward::load(dir)?));
        }
        Self::with_forward(dir, Box::new(CandleForward::load(dir)?))
    }

    fn with_forward(dir: &Path, forward: Box<dyn Forward>) -> Result<Self, NeuralError> {
        let vocab: UnifiedVocab = read_json(&dir.join("unified_vocab.json"))?;
        let tokenizer = Bpe::load(&dir.join("tokenizer.json"))?;
        let chars: HashMap<char, u32> = vocab
            .chars
            .iter()
            .enumerate()
            .filter_map(|(i, text)| Some((text.chars().next()?, i as u32)))
            .collect();
        Ok(Self {
            forward,
            tokenizer,
            units: vocab
                .units
                .iter()
                .enumerate()
                .map(|(i, name)| (name.clone(), i as u32))
                .collect(),
            letters: vocab.letters.chars().collect(),
            readings: Readings::new(&vocab.readings, &chars),
            chars: Arc::new(chars),
            format: Format {
                compact: vocab.choice_compact,
                context_prefix: vocab.context_prefix,
                compose_context_tokens: vocab.max_context_tokens,
            },
        })
    }

    /// 给 `candidates` 各打一个分（越大越合适）：`context` 是光标前的文字，`typed` 是敲的拼音或字母的单元
    /// （[`Self::align`] / [`Self::letter_units`]）。
    pub fn score(
        &self,
        context: &str,
        typed: &[u32],
        candidates: &[&str],
    ) -> Result<Vec<f32>, NeuralError> {
        let sequence = self.sequence(context, typed, candidates)?;
        self.forward.logits(&sequence)
    }

    /// 直接按 token 序列打分（测试向量用）。
    pub fn score_ids(
        &self,
        ids: &[u32],
        units: &[u32],
        markers: &[u32],
    ) -> Result<Vec<f32>, NeuralError> {
        self.forward.logits(&Sequence {
            ids: ids.to_vec(),
            units: units.to_vec(),
            markers: markers.to_vec(),
        })
    }

    /// 直接按 token 序列出字（测试向量用）：每个槽位一行原始 logits；`markers` 为空就是整句序列。
    pub fn char_logits_ids(
        &self,
        ids: &[u32],
        units: &[u32],
        markers: &[u32],
    ) -> Result<Option<Vec<Vec<f32>>>, NeuralError> {
        self.forward.char_logits(&Sequence {
            ids: ids.to_vec(),
            units: units.to_vec(),
            markers: markers.to_vec(),
        })
    }

    /// composition 头的字表：字 → [`Self::compose`] 每行里的列号。
    /// 整句字分布在词图里的权重：zhen-feather 是 0.4，1.4V2-Long-L12 用缺省（`None`）。
    pub fn emission_weight(&self) -> Option<f64> {
        self.format.emission_weight()
    }

    pub fn char_index(&self) -> Arc<HashMap<char, u32>> {
        Arc::clone(&self.chars)
    }

    /// 按音节出字：每个音节一行、各字的 log 概率（列号见 [`Self::char_index`]）。只在这个音节读得出的字里做
    /// log softmax，读不出的字是负无穷；模型包没有读音表时对整张字表做。
    /// 模型没有 composition 头、有音节对不上输入单元时返回 `Ok(None)`。
    pub fn compose(
        &self,
        context: &str,
        syllables: &[(&str, bool)],
    ) -> Result<Option<Vec<Vec<f32>>>, NeuralError> {
        if self.chars.is_empty() || syllables.is_empty() {
            return Ok(None);
        }
        let mut typed = Vec::with_capacity(syllables.len());
        for (text, complete) in syllables {
            let name = format!("{}:{text}", if *complete { 'f' } else { 'p' });
            let Some(&unit) = self.units.get(&name) else {
                return Ok(None);
            };
            typed.push(unit);
        }
        let sequence = if self.format.compact || self.forward.uses_compose_prefix() {
            self.compose_sequence(context, &typed)
        } else {
            // 旧格式的选词头要至少一个候选标记，给一个空候选占位；composition 头只看拼音槽位
            self.sequence(context, &typed, &[""])?
        };
        let Some(rows) = self.forward.char_logits(&sequence)? else {
            return Ok(None);
        };
        if rows.len() != syllables.len() {
            return Ok(None);
        }
        Ok(Some(
            rows.iter()
                .zip(syllables)
                .map(
                    |(row, (text, complete))| match self.readings.allowed(text, *complete) {
                        Some(allowed) => masked_log_softmax(row, &allowed),
                        None => log_softmax(row),
                    },
                )
                .collect(),
        ))
    }

    fn encode(&self, text: &str) -> Vec<u32> {
        self.tokenizer.encode(text)
    }
}

fn log_softmax(logits: &[f32]) -> Vec<f32> {
    let max = logits.iter().copied().fold(f32::NEG_INFINITY, f32::max);
    let sum: f32 = logits.iter().map(|&l| (l - max).exp()).sum();
    let log_sum = sum.ln();
    logits.iter().map(|&l| l - max - log_sum).collect()
}

/// 只在 `allowed` 这些列里做 log softmax，其余列为负无穷。
fn masked_log_softmax(logits: &[f32], allowed: &[u32]) -> Vec<f32> {
    let picked: Vec<f32> = allowed
        .iter()
        .filter_map(|&c| logits.get(c as usize).copied())
        .collect();
    let normalized = log_softmax(&picked);
    let mut out = vec![f32::NEG_INFINITY; logits.len()];
    for (&column, value) in allowed.iter().zip(normalized) {
        if let Some(slot) = out.get_mut(column as usize) {
            *slot = value;
        }
    }
    out
}

fn read_json<T: for<'de> Deserialize<'de>>(path: &Path) -> Result<T, NeuralError> {
    let text = std::fs::read_to_string(path).map_err(|source| NeuralError::Io {
        path: path.to_owned(),
        source,
    })?;
    serde_json::from_str(&text).map_err(|source| NeuralError::Json {
        path: path.to_owned(),
        source,
    })
}

#[cfg(test)]
mod tests {
    use std::collections::HashMap;
    use std::path::Path;
    use std::sync::Arc;

    use candle_core::Device;

    use super::bpe::Bpe;
    use super::forward::Forward;
    use super::input::{Sequence, CLS, MASK, SEP};
    use super::mask::Masks;
    use super::readings::Readings;
    use super::{ChoiceScorer, Format};
    use crate::NeuralError;

    fn sample_bpe() -> Bpe {
        let json = r#"{
            "added_tokens": [
                {"id": 1, "content": "<eos>", "lstrip": false},
                {"id": 2, "content": "<bos>", "lstrip": false},
                {"id": 4, "content": "<mask>", "lstrip": true}
            ],
            "model": {
                "unk_token": "<unk>",
                "vocab": {
                    "<unk>": 0,
                    "▁": 10,
                    "今": 11,
                    "天": 12,
                    "今天": 13,
                    "▁今天": 14,
                    "a": 15,
                    "b": 16,
                    "ab": 17,
                    "<0xF0>": 20,
                    "<0x9F>": 21,
                    "<0x98>": 22,
                    "<0x80>": 23
                },
                "merges": [
                    ["今", "天"],
                    ["▁", "今天"],
                    ["a", "b"]
                ]
            }
        }"#;
        Bpe::from_str(json, Path::new("tokenizer.json")).unwrap()
    }

    struct MockForward;

    impl Forward for MockForward {
        fn logits(&self, sequence: &Sequence) -> Result<Vec<f32>, NeuralError> {
            Ok(sequence
                .markers
                .iter()
                .enumerate()
                .map(|(i, _)| -(i as f32))
                .collect())
        }

        fn char_logits(&self, sequence: &Sequence) -> Result<Option<Vec<Vec<f32>>>, NeuralError> {
            let slots = sequence.units.iter().filter(|&&u| u != 0).count();
            Ok(Some(vec![vec![1.0, 2.0, 3.0]; slots]))
        }
    }

    fn make_scorer(compact: bool) -> ChoiceScorer {
        let mut units = HashMap::new();
        units.insert("f:zhong".to_owned(), 1);
        units.insert("p:g".to_owned(), 2);
        units.insert("f:guo".to_owned(), 3);
        units.insert("p:z".to_owned(), 4);
        let mut chars = HashMap::new();
        chars.insert('中', 0);
        chars.insert('钟', 1);
        chars.insert('国', 2);
        let mut readings_map = HashMap::new();
        readings_map.insert("中".to_owned(), vec!["zhong".to_owned()]);
        readings_map.insert("钟".to_owned(), vec!["zhong".to_owned()]);
        readings_map.insert("国".to_owned(), vec!["guo".to_owned()]);
        let readings = Readings::new(&readings_map, &chars);
        ChoiceScorer {
            forward: Box::new(MockForward),
            tokenizer: sample_bpe(),
            units,
            letters: "abcdefghijklmnopqrstuvwxyz".chars().collect(),
            chars: Arc::new(chars),
            readings,
            format: Format {
                compact,
                context_prefix: "ctx:".to_owned(),
                compose_context_tokens: 16,
            },
        }
    }

    #[test]
    fn bpe_handles_merges_added_tokens_and_byte_fallback() {
        let bpe = sample_bpe();
        // "今天" with prepend -> "▁今天" -> merges ("今","天") then ("▁","今天") = [14]
        assert_eq!(bpe.encode("今天"), vec![14]);
        // bare skips prepending ▁ -> merges ("今","天") = [13]
        assert_eq!(bpe.encode_bare("今天"), vec![13]);
        // lstrip on <mask> consumes leading space; "ab" merges to 17 (with prepended ▁ -> [10, 17])
        assert_eq!(bpe.encode(" <mask>ab"), vec![4, 10, 17]);
        // emoji 😀 (U+1F600 = F0 9F 98 80) falls back to byte tokens
        assert_eq!(bpe.encode_bare("😀"), vec![20, 21, 22, 23]);
        // unknown ASCII without byte token collapses to single <unk>
        assert_eq!(bpe.encode_bare("xyz"), vec![0]);
    }

    #[test]
    fn masks_enforce_prefix_and_sliding_window() {
        let masks = Masks::new(80, Some(5), &Device::Cpu).unwrap();
        let global = masks.global.unwrap().to_vec2::<f32>().unwrap();
        // prefix queries (i < 5) cannot attend to j >= 5
        assert_eq!(global[0][4], 0.0);
        assert!(global[0][5] < -1e8);
        // non-prefix queries (i >= 5) can attend to everything in global
        assert_eq!(global[5][0], 0.0);
        assert_eq!(global[5][79], 0.0);

        let sliding = masks.sliding.to_vec2::<f32>().unwrap();
        // sliding window is |i - j| <= 64
        assert_eq!(sliding[79][15], 0.0);
        assert!(sliding[79][14] < -1e8);

        let no_prefix = Masks::new(8, None, &Device::Cpu).unwrap();
        assert!(no_prefix.global.is_none());
    }

    #[test]
    fn readings_filter_complete_and_prefix_syllables() {
        let mut chars = HashMap::new();
        chars.insert('中', 0);
        chars.insert('钟', 1);
        chars.insert('重', 2);
        chars.insert('国', 3);
        let mut raw = HashMap::new();
        raw.insert("中".to_owned(), vec!["zhong".to_owned()]);
        raw.insert("钟".to_owned(), vec!["zhong".to_owned()]);
        raw.insert("重".to_owned(), vec!["zhong".to_owned(), "chong".to_owned()]);
        raw.insert("国".to_owned(), vec!["guo".to_owned()]);
        let readings = Readings::new(&raw, &chars);

        assert_eq!(readings.allowed("zhong", true), Some(vec![0, 1, 2]));
        assert_eq!(readings.allowed("zh", false), Some(vec![0, 1, 2]));
        assert_eq!(readings.allowed("g", false), Some(vec![3]));
        assert_eq!(readings.allowed("zzz", true), None);
    }

    #[test]
    fn align_letter_units_and_sequence_construction() {
        let legacy = make_scorer(false);
        assert_eq!(
            legacy.align("zhongg", &["zhong".to_owned(), "guo".to_owned()]),
            Some(vec![1, 2])
        );
        assert_eq!(
            legacy.align("zhongguo", &["zhong".to_owned(), "guo".to_owned()]),
            Some(vec![1, 3])
        );
        // leftover keys fail alignment
        assert_eq!(
            legacy.align("zhongguox", &["zhong".to_owned(), "guo".to_owned()]),
            None
        );
        assert_eq!(
            legacy.align_tokens("zhongguo", &["zhong".to_owned(), "guo".to_owned()]),
            Some(vec![1, 3])
        );
        assert_eq!(
            legacy.align_tokens("zg", &["z".to_owned(), "g".to_owned()]),
            Some(vec![4, 2])
        );
        // typo and partial span must be rejected rather than falling back to letter_units
        assert_eq!(
            legacy.align_tokens("wuxinguanshagn", &["wu".to_owned(), "xin".to_owned(), "guan".to_owned(), "shagn".to_owned()]),
            None
        );
        assert_eq!(
            legacy.align_tokens("zhongguo", &["zhong".to_owned()]),
            None
        );
        assert_eq!(legacy.letter_units("Ab"), vec![4, 5]);

        let typed = legacy.align("zhongg", &["zhong".to_owned(), "guo".to_owned()]).unwrap();
        let seq = legacy.sequence("今天", &typed, &["今天", "ab"]).unwrap();
        // Legacy format: <cls> 14 <sep> <mask> <mask> <sep> <mask> ... <mask> ... <sep>
        assert_eq!(seq.ids[0], CLS);
        assert_eq!(seq.ids[1], 14);
        assert_eq!(seq.ids[2], SEP);
        assert_eq!(seq.ids[3], MASK);
        assert_eq!(seq.ids[4], MASK);
        assert_eq!(seq.ids[5], SEP);
        assert_eq!(seq.units[3..5], [1, 2]);
        assert_eq!(seq.markers, vec![6, 8]);
        assert_eq!(seq.ids[6], MASK);
        assert_eq!(seq.ids[8], MASK);
        assert_eq!(*seq.ids.last().unwrap(), SEP);

        let compact = make_scorer(true);
        let cseq = compact.sequence("今天", &typed, &["今天", "ab"]).unwrap();
        // Compact format: no <mask> before candidates, bare encoding
        assert_eq!(cseq.markers, vec![6, 7]);
        assert_eq!(cseq.ids[6], 13);
        assert_eq!(cseq.ids[7], 17);
        assert_eq!(cseq.ids[8], SEP);
        assert!(compact.sequence("今天", &typed, &[""]).is_err());

        let scores = compact.score("今天", &typed, &["今天", "ab"]).unwrap();
        assert_eq!(scores, vec![0.0, -1.0]);

        let comp = compact
            .compose("今天", &[("zhong", true), ("g", false)])
            .unwrap()
            .unwrap();
        assert_eq!(comp.len(), 2);
        // "zhong" only allows columns 0, 1 ('中', '钟'); column 2 ('国') is -inf
        assert!(comp[0][0].is_finite() && comp[0][1].is_finite());
        assert_eq!(comp[0][2], f32::NEG_INFINITY);
        // "g" only allows column 2 ('国')
        assert_eq!(comp[1][0], f32::NEG_INFINITY);
        assert_eq!(comp[1][1], f32::NEG_INFINITY);
        assert!((comp[1][2] - 0.0).abs() < 1e-6);
    }
}
