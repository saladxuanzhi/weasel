//! 词级三元语言模型（青简 `.qjm` 容器的 `Kind::TrigramModel`，亦兼容裸 `ZYNGRAM1` `.ngram` 文件，
//! ARPA 回退，量化后整文件 mmap 映射）。
//!
//! 对外打分结果均以自然对数 `ln P`（`log10 P * LN_10`）表示，越大（越接近 0）越好。

mod model;
mod search;
mod state;

pub use model::TrigramModel;

#[cfg(test)]
pub(crate) mod tests {
    use std::path::PathBuf;

    use super::TrigramModel;
    use crate::format::Metadata;

    struct TempFile(PathBuf);

    impl TempFile {
        fn new(name: &str, bytes: &[u8]) -> Self {
            let path = std::env::temp_dir().join(format!(
                "weasel-trigram-{}-{name}.ngram",
                std::process::id()
            ));
            std::fs::write(&path, bytes).unwrap();
            Self(path)
        }

        fn path(&self) -> &std::path::Path {
            &self.0
        }
    }

    impl Drop for TempFile {
        fn drop(&mut self) {
            let _ = std::fs::remove_file(&self.0);
        }
    }

    /// 拼装合成 `ZYNGRAM1` 二进制缓冲区：词表按字节序排好。
    pub(crate) fn build_ngram_bytes(
        words: &[&str],
        unigrams: &[(f64, f64)],
        bigrams: &[(&str, &str, f64, f64)],
        trigrams: &[(&str, &str, &str, f64)],
    ) -> Vec<u8> {
        let mut sorted: Vec<(&str, (f64, f64))> = words
            .iter()
            .copied()
            .zip(unigrams.iter().copied())
            .collect();
        sorted.sort_by(|a, b| a.0.as_bytes().cmp(b.0.as_bytes()));
        let id = |w: &str| sorted.iter().position(|(t, _)| *t == w).unwrap() as u32;
        let q = |v: f64| (v * 2048.0).round() as i16;
        let mut bi: Vec<(u32, u32, i16, i16)> = bigrams
            .iter()
            .map(|&(v, w, p, b)| (id(v), id(w), q(p), q(b)))
            .collect();
        bi.sort();
        let bi_index = |v: u32, w: u32| {
            bi.iter()
                .position(|&(a, b, _, _)| (a, b) == (v, w))
                .unwrap() as u32
        };
        let mut tri: Vec<(u32, u32, i16)> = trigrams
            .iter()
            .map(|&(u, v, w, p)| (bi_index(id(u), id(v)), id(w), q(p)))
            .collect();
        tri.sort();

        let mut out: Vec<u8> = Vec::new();
        let align = |out: &mut Vec<u8>| out.resize(out.len().div_ceil(8) * 8, 0);
        out.extend_from_slice(b"ZYNGRAM1");
        for n in [sorted.len(), bi.len(), tri.len(), 0] {
            out.extend_from_slice(&(n as u32).to_le_bytes());
        }
        let n1 = sorted.len() as u32;
        let starts = |keys: &[u32], count: u32| -> Vec<u32> {
            (0..=count)
                .map(|k| keys.iter().filter(|&&key| key < k).count() as u32)
                .collect()
        };
        let mut offset = 0u32;
        let mut offsets = vec![0u32];
        for (w, _) in &sorted {
            offset += w.len() as u32;
            offsets.push(offset);
        }
        let sections: Vec<Vec<u8>> = vec![
            offsets.iter().flat_map(|v| v.to_le_bytes()).collect(),
            sorted
                .iter()
                .flat_map(|(w, _)| w.as_bytes().to_vec())
                .collect(),
            sorted
                .iter()
                .flat_map(|(_, (p, _))| q(*p).to_le_bytes())
                .collect(),
            sorted
                .iter()
                .flat_map(|(_, (_, b))| q(*b).to_le_bytes())
                .collect(),
            starts(&bi.iter().map(|b| b.0).collect::<Vec<_>>(), n1)
                .iter()
                .flat_map(|v| v.to_le_bytes())
                .collect(),
            bi.iter().flat_map(|b| b.1.to_le_bytes()).collect(),
            bi.iter().flat_map(|b| b.2.to_le_bytes()).collect(),
            bi.iter().flat_map(|b| b.3.to_le_bytes()).collect(),
            starts(
                &tri.iter().map(|t| t.0).collect::<Vec<_>>(),
                bi.len() as u32,
            )
            .iter()
            .flat_map(|v| v.to_le_bytes())
            .collect(),
            tri.iter().flat_map(|t| t.1.to_le_bytes()).collect(),
            tri.iter().flat_map(|t| t.2.to_le_bytes()).collect(),
        ];
        for section in sections {
            align(&mut out);
            out.extend_from_slice(&section);
        }
        out
    }

    fn sample_model(name: &str) -> (TempFile, TrigramModel) {
        let bytes = build_ngram_bytes(
            &["<unk>", "灾害", "在", "还", "这次", "是", "这", "次"],
            &[
                (-6.0, 0.0),
                (-4.0, -0.5),
                (-2.0, -0.3),
                (-2.5, -0.3),
                (-3.5, -0.2),
                (-1.8, -0.4),
                (-3.0, -0.1),
                (-3.2, -0.1),
            ],
            &[
                ("这次", "灾害", -1.0, -0.2),
                ("在", "还", -2.0, 0.0),
                ("灾害", "是", -0.8, 0.0),
            ],
            &[("这次", "灾害", "是", -0.3)],
        );
        let file = TempFile::new(name, &bytes);
        let model = TrigramModel::open(file.path()).unwrap();
        (file, model)
    }

    #[test]
    fn open_and_backoff_work() {
        let (_file, model) = sample_model("backoff");
        let ln = |log10: f64| log10 * std::f64::consts::LN_10;
        let close = |a: f64, b: f64| (a - b).abs() < 1e-3;

        // 三元命中
        assert!(close(
            model.log_prob_trigram(Some("这次"), Some("灾害"), "是").unwrap(),
            ln(-0.3)
        ));
        // 二元命中、无前前词
        assert!(close(
            model.log_prob(Some("这次"), "灾害").unwrap(),
            ln(-1.0)
        ));
        // 二元未命中：前词回退权重 + 一元
        assert!(close(
            model.log_prob(Some("还"), "是").unwrap(),
            ln(-0.3 + -1.8)
        ));
        // (还, 是) 不成二元：三元历史不存在，不加回退权重直接退到 P(灾害 | 是) -> b1(是) + p1(灾害)
        assert!(close(
            model.log_prob_trigram(Some("还"), Some("是"), "灾害").unwrap(),
            ln(-0.4 + -4.0)
        ));
        assert_eq!(model.word("没有这个词"), None);
    }

    #[test]
    fn segment_tail_and_last_word_work() {
        let (_file, model) = sample_model("segment");
        // "这次" (-3.5) > "这"+"次" (-6.2)，因此切成 ["这次"]
        assert_eq!(model.segment_tail("这次"), vec!["这次"]);
        assert_eq!(model.last_word("这次"), Some("这次".to_owned()));

        // 取末尾汉字段并保留最后至多 2 词
        assert_eq!(
            model.segment_tail("abc 在还这次灾害"),
            vec!["这次", "灾害"]
        );
        assert_eq!(model.last_word("abc 在还这次灾害"), Some("灾害".to_owned()));

        // 末尾非汉字返回空
        assert!(model.segment_tail("这次，").is_empty());
        assert_eq!(model.last_word("这次。"), None);
        assert!(model.segment_tail("").is_empty());

        // 超过 24 字截断为末尾 24 个汉字
        let long_ctx = "是".repeat(30) + "这次灾害";
        assert_eq!(model.segment_tail(&long_ctx), vec!["这次", "灾害"]);
    }

    #[test]
    fn score_candidates_uses_context_and_backoff() {
        let (_file, model) = sample_model("score_candidates");
        let ln = |log10: f64| log10 * std::f64::consts::LN_10;

        // 2 词上文触发三元 ("这次", "灾害", "是") = -0.3 * ln(10)
        let tri = model.score_candidates("这次灾害", &["是", "在还"]);
        assert!((tri[0] - ln(-0.3)).abs() < 1e-3, "{tri:?}");
        assert!(tri[0] > tri[1], "{tri:?}");

        // 1 词上文触发二元 ("这次", "灾害") = -1.0 * ln(10)
        let bi = model.score_candidates("这次", &["灾害", "在还"]);
        assert!((bi[0] - ln(-1.0)).abs() < 1e-3, "{bi:?}");
        assert!(bi[0] > bi[1], "{bi:?}");

        // 含未登录字的候选退回 <unk> 而不崩溃
        let oov = model.score_candidates("这次", &["𠮷"]);
        assert!((oov[0] - ln(-0.2 + -6.0)).abs() < 1e-3, "{oov:?}");
    }

    #[test]
    fn bos_and_qjm_round_trip_work() {
        let bytes = build_ngram_bytes(
            &["<unk>", "<s>", "我", "想", "去"],
            &[
                (-6.0, 0.0),
                (-16.0, -0.2),
                (-2.0, -0.3),
                (-2.5, -0.3),
                (-3.0, -0.2),
            ],
            &[("<s>", "我", -0.6, -0.1), ("我", "想", -0.9, -0.1)],
            &[("<s>", "我", "想", -0.4)],
        );
        let raw = TempFile::new("bos-raw", &bytes);
        let source = TrigramModel::open(raw.path()).unwrap();

        let packed_path = std::env::temp_dir().join(format!(
            "weasel-trigram-{}-roundtrip.qjm",
            std::process::id()
        ));
        let metadata = Metadata {
            name: "测试三元".to_owned(),
            license: "Apache-2.0".to_owned(),
            ..Metadata::default()
        };
        source.write_qjm(&packed_path, &metadata).unwrap();
        let packed = TrigramModel::open(&packed_path).unwrap();
        let _ = std::fs::remove_file(&packed_path);

        assert_eq!(packed.metadata().unwrap().name, "测试三元");
        assert_eq!(
            packed.score_candidates("", &["我想", "我去"]),
            source.score_candidates("", &["我想", "我去"])
        );
        let scores = packed.score_candidates("", &["我想", "去"]);
        assert!(scores[0] < 0.0 && scores[1] < 0.0);
    }

    #[test]
    fn rejects_invalid_file() {
        let bad = TempFile::new("bad", b"not a valid ngram file");
        assert!(TrigramModel::open(bad.path()).is_err());
    }
}
