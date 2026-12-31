//! Bounded mixed-script segmentation. Called only on the generation worker.
use std::collections::{BTreeMap, HashMap};
use std::ffi::{c_char, c_int};
use std::sync::OnceLock;

const TECH: &str = "Python PyTorch PyPI NumPy pandas Django FastAPI OpenCV TensorFlow Java JavaScript TypeScript Rust Ruby Go Kotlin Swift PHP HTML CSS JSON XML YAML SQL MySQL SQLite Redis MongoDB API SDK HTTP HTTPS TCP UDP GPU CPU CUDA NVIDIA Linux Ubuntu Windows macOS Android iOS WSL GitHub GitLab git Docker Kubernetes npm pip node React Vue VSCode ChatGPT OpenAI Claude Codex Weasel Rime AI LLM Transformer GPT SSH VPN USB WiFi PDF Excel Word PowerPoint VS IDE JWT DNS CDN CLI JVM SQLAlchemy Markdown Bash PowerShell bug function code model server client config main test debug build status commit push pull clone install update world hello";
const SENTENCE: i32 = 1;
const COMPLETE: i32 = 2;
const RESTORE: i32 = 4;
const TERMS: i32 = 8;
const SPACE: i32 = 16;
const IDENTIFIERS: i32 = 32;
struct Lexicon {
    en: BTreeMap<&'static str, &'static str>,
    tech: BTreeMap<String, &'static str>,
    zh: HashMap<String, &'static str>,
}
fn lexicon() -> &'static Lexicon {
    static LEX: OnceLock<Lexicon> = OnceLock::new();
    LEX.get_or_init(|| {
        let en = include_str!("english.tsv")
            .lines()
            .filter_map(|line| line.split_once('\t'))
            .collect();
        let mut tech = BTreeMap::new();
        for word in TECH.split_whitespace() {
            tech.entry(word.to_ascii_lowercase()).or_insert(word);
        }
        tech.insert("visualstudio".into(), "Visual Studio");
        tech.insert("vscode".into(), "VS Code");
        let mut zh = HashMap::new();
        for line in include_str!("han.tsv")
            .lines()
            .chain(include_str!("../correction/common.tsv").lines())
        {
            let mut f = line.split('\t');
            if let (Some(code), Some(text)) = (f.next(), f.next()) {
                zh.entry(code.replace(' ', "")).or_insert(text);
            }
        }
        zh.insert("xie".into(), "写");
        Lexicon { en, tech, zh }
    })
}

#[derive(Default, Clone)]
struct Path {
    text: String,
    score: i32,
    english: bool,
    chinese: bool,
    strong: bool,
    last_en: bool,
}
fn push(paths: &mut Vec<Path>, next: Path) {
    if paths
        .iter()
        .any(|p| p.text == next.text && p.score >= next.score)
    {
        return;
    }
    let slot = paths.partition_point(|p| p.score >= next.score);
    if slot < 8 {
        paths.insert(slot, next);
        paths.truncate(8);
    }
}

fn split(raw: &str, keys: &str, flags: i32, min: usize) -> Vec<Path> {
    let lex = lexicon();
    let n = raw.len();
    let mut dp = vec![Vec::new(); n + 1];
    dp[0].push(Path::default());
    for i in 0..n {
        if dp[i].is_empty() {
            continue;
        }
        for end in i + 1..=n.min(i + 32) {
            let k = &keys[i..end];
            let typed = &raw[i..end];
            let term = if flags & TERMS != 0 {
                lex.tech.get(k).copied()
            } else {
                None
            };
            let en = term.or_else(|| lex.en.get(k).copied());
            let han = lex.zh.get(k).copied();
            let explicit = typed.bytes().any(|c| c.is_ascii_uppercase());
            for (word, english) in [(han, false), (en, true)] {
                let Some(word) = word else {
                    continue;
                };
                if english
                    && (k.len() < min && !(explicit && term.is_some())
                        || (k.len() < 4 && term.is_none() && !explicit)
                        || (han.is_some() && !explicit && term.is_none()))
                {
                    continue;
                }
                if !english && explicit {
                    continue;
                }
                let strong = english && (explicit || term.is_some() || k.len() >= 5);
                let value = if english && flags & RESTORE == 0 {
                    typed
                } else {
                    word
                };
                let (before, after) = dp.split_at_mut(end);
                for prev in &before[i] {
                    let mut next = prev.clone();
                    if i > 0
                        && (english || prev.last_en)
                        && (flags & SPACE != 0 || prev.last_en == english)
                    {
                        next.text.push(' ');
                    }
                    next.text.push_str(value);
                    next.english |= english;
                    next.chinese |= !english;
                    next.strong |= strong;
                    next.last_en = english;
                    // Prefer whole words and explicit case boundaries over many tiny fragments.
                    next.score += if english {
                        if explicit {
                            8
                        } else if term.is_some() {
                            2
                        } else {
                            -8
                        }
                    } else if word.chars().count() > 1 {
                        -2
                    } else {
                        -5
                    };
                    if i > 0 && prev.last_en && english {
                        next.score -= 8;
                    }
                    if english && term.is_some() {
                        next.score += k.len() as i32;
                    }
                    push(&mut after[0], next);
                }
            }
        }
    }
    let mut paths = dp.pop().unwrap();
    let pure = paths.iter().any(|p| !p.english);
    paths.retain(|p| p.english && (p.chinese || p.strong) && (!pure || (p.strong && raw != keys)));
    paths
}

// Return the suggested one-based slot. 4 is a weak prefix completion, which
// must yield to a valid spelling correction. Zero means no mixed prediction.
fn predict(
    tri: Option<&super::TrigramHandle>,
    raw: &str,
    context: &str,
    mode: i32,
    flags: i32,
    min: usize,
    max: usize,
) -> (i32, Vec<String>) {
    if raw.len() > 64 || raw.len() < min || !raw.bytes().all(|c| c.is_ascii_alphabetic()) {
        return (0, vec![]);
    }
    let keys = raw.to_ascii_lowercase();
    let lex = lexicon();
    let term = if flags & TERMS != 0 {
        lex.tech.get(&keys).copied()
    } else {
        None
    };
    let exact = term.or_else(|| lex.en.get(keys.as_str()).copied());
    let explicit = keys != raw;
    let english_context = context
        .trim_end()
        .ends_with(|c: char| c.is_ascii_alphabetic());
    let chinese = lex.zh.contains_key(keys.as_str());
    let hint = if context.ends_with("训练") || context.ends_with("深度学习") {
        "pytorch"
    } else if context.ends_with("部署") || context.ends_with("容器") {
        "docker"
    } else if context.ends_with("访问") || context.ends_with("仓库") {
        "github"
    } else if context.ends_with("调用") || context.ends_with("接口") {
        "api"
    } else {
        ""
    };
    let slot = |confident: bool| match mode {
        0 => 3,
        2 => 1,
        _ if confident || english_context => 1,
        _ => 2,
    };
    if let Some(word) = exact {
        let value = if flags & RESTORE != 0 { word } else { raw };
        let confident = explicit || (!chinese && (term.is_some() || keys.len() >= 5));
        return (slot(confident), vec![value.to_string()]);
    }
    let mut results = Vec::new();
    let mut rank = 0;
    if flags & SENTENCE != 0 && keys.len() >= 5 && !chinese {
        let mut paths = split(raw, &keys, flags, min);
        paths.retain(|p| p.strong || english_context || mode == 2);
        // Compare only Han runs. Sending the English portion through the
        // Chinese LM would charge it an unknown-word penalty for each letter.
        if let Some(model) = tri.filter(|_| paths.len() > 1) {
            for path in &mut paths {
                let runs: Vec<_> = path
                    .text
                    .split(|c: char| c.is_ascii())
                    .filter(|s| !s.is_empty())
                    .collect();
                let n: usize = runs.iter().map(|s| s.chars().count()).sum();
                if n > 0 {
                    let mut score = 0.;
                    for (i, run) in runs.iter().enumerate() {
                        let before = if i == 0 && path.text.starts_with(run) {
                            context
                        } else {
                            ""
                        };
                        score += model.0.score_candidates(before, &[run])[0];
                    }
                    path.score += (score / n as f64 * 0.45).round() as i32;
                }
            }
            paths.sort_by_key(|p| std::cmp::Reverse(p.score));
        }
        if let Some(p) = paths.into_iter().next() {
            rank = slot(p.strong);
            results.push(p.text);
        }
    }
    if results.is_empty()
        && explicit
        && flags & IDENTIFIERS != 0
        && raw.bytes().skip(1).any(|b| b.is_ascii_uppercase())
    {
        if results.is_empty() {
            rank = slot(true);
        }
        results.push(raw.to_string());
    }
    if results.is_empty()
        && flags & COMPLETE != 0
        && (!chinese || explicit || english_context || mode == 2)
    {
        let mut words = Vec::new();
        if flags & TERMS != 0 {
            for (k, v) in lex
                .tech
                .range(keys.clone()..)
                .take_while(|(k, _)| k.starts_with(&keys))
            {
                words.push((0, k.as_str(), *v));
            }
        }
        for (&k, &v) in lex
            .en
            .range(keys.as_str()..)
            .take_while(|(k, _)| k.starts_with(&keys))
            .take(128)
        {
            if flags & TERMS == 0 || !lex.tech.contains_key(k) {
                words.push((1, k, v));
            }
        }
        words.sort_by_key(|(priority, k, _)| (*k != hint, *priority, k.len()));
        for (_, k, v) in words.into_iter().take(max) {
            results.push(if flags & RESTORE != 0 {
                v.to_string()
            } else {
                format!("{}{}", raw, &k[raw.len()..])
            });
        }
        if !results.is_empty() {
            rank = if flags & TERMS != 0 && hint.starts_with(&keys) {
                slot(true)
            } else {
                4
            };
        }
    }
    results.truncate(max);
    (rank, results)
}

/// # Safety
/// Arguments are UTF-8 C strings. The output buffer has capacity bytes.
/// A newline separates candidates. No allocation crosses the ABI.
#[no_mangle]
pub unsafe extern "C" fn mixed_predict(
    tri: *const super::TrigramHandle,
    raw: *const c_char,
    context: *const c_char,
    mode: c_int,
    flags: c_int,
    min: c_int,
    max: c_int,
    out: *mut c_char,
    capacity: c_int,
) -> c_int {
    if out.is_null() || capacity <= 0 {
        return 0;
    }
    *out = 0;
    let (Ok(keys), Ok(before)) = (
        super::parse_c_str(raw, "mixed"),
        super::parse_optional_c_str(context, "context"),
    ) else {
        return 0;
    };
    let (slot, items) = predict(
        tri.as_ref(),
        keys,
        before,
        mode,
        flags,
        min.clamp(2, 12) as usize,
        max.clamp(1, 5) as usize,
    );
    let value = items.join("\n");
    if value.len() >= capacity as usize {
        return 0;
    }
    std::ptr::copy_nonoverlapping(value.as_ptr(), out.cast(), value.len());
    *out.add(value.len()) = 0;
    slot
}

#[cfg(test)]
mod tests {
    use super::*;
    fn suggest(
        raw: &str,
        context: &str,
        mode: i32,
        flags: i32,
        min: usize,
        max: usize,
    ) -> (i32, Vec<String>) {
        predict(None, raw, context, mode, flags, min, max)
    }
    #[test]
    fn sentences() {
        for (raw, want) in [
            ("woyongpython", "我用 Python"),
            ("jiangpython", "将 Python"),
            ("jintianxuexiLinux", "今天学习 Linux"),
            ("zhegeAPIyoubug", "这个 API 有 bug"),
            ("bangwoxieyigeSQL", "帮我写一个 SQL"),
            ("wozaishiyongchatgpt", "我在使用 ChatGPT"),
            ("anzhuangdocker", "安装 Docker"),
            ("zhegefunctionyoucuo", "这个 function 有错"),
            ("github", "GitHub"),
            ("visualstudio", "Visual Studio"),
            ("nihaoworld", "你好 world"),
            ("wozaishiyongpythonxiemodel", "我在使用 Python 写 model"),
            ("getUserName", "getUserName"),
        ] {
            let (_, hits) = suggest(raw, "", 1, 63, 3, 5);
            assert_eq!(hits.len(), 1, "{raw}: {hits:?}");
            assert_eq!(
                hits.first().map(String::as_str),
                Some(want),
                "{raw}: {hits:?}"
            );
        }
    }
    #[test]
    fn policies() {
        assert_eq!(
            suggest("pyt", "训练", 1, 63, 3, 1),
            (1, vec!["PyTorch".to_string()])
        );
        assert_eq!(suggest("pyt", "", 1, 63 ^ COMPLETE, 3, 1).0, 0);
        assert_eq!(suggest("woyongpython", "", 1, 63 ^ SENTENCE, 3, 1).0, 0);
        for (mode, before, slot) in [
            (0, "How are ", 3),
            (1, "我今天", 2),
            (1, "How are ", 1),
            (2, "我今天", 1),
        ] {
            assert_eq!(suggest("you", before, mode, 63, 3, 5).0, slot);
        }
        assert_eq!(
            suggest("woyongpython", "", 1, 63 ^ SPACE, 3, 5).1[0],
            "我用Python"
        );
        assert_eq!(suggest("python", "", 1, 63 ^ RESTORE, 3, 5).1[0], "python");
        assert_eq!(suggest("pyt", "", 1, 63, 3, 1).1, vec!["Python"]);
        for keys in [
            "nihao",
            "mingtian",
            "wmd",
            "jttqhh",
            "wmjtxwqkh",
            "wozaishiyong",
            "migntian",
            "keyyi",
            "meiganxi",
            "nihso",
            "weti",
            "nihooma",
        ] {
            let (rank, hits) = suggest(keys, "", 1, 63, 3, 5);
            assert!(rank == 0 || rank == 4, "{keys}: {hits:?}");
        }
    }
}
