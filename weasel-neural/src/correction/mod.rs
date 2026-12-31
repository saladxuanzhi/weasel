//! Bounded one-edit correction. Only the cheap segmentation gate runs on keydown.
mod edit;
mod syllable;
mod typo;
use edit::Edit;
use std::{
    collections::{HashMap, HashSet},
    sync::OnceLock,
};

fn needs(keys: &str) -> bool {
    if !(4..=24).contains(&keys.len()) || !keys.bytes().all(|b| b.is_ascii_lowercase()) {
        return false;
    }
    let vowels = keys.bytes().filter(|c| b"aeiouv".contains(c)).count();
    if vowels == 0 || keys.len() > 6 * (vowels + 1) + 1 {
        return false;
    }
    static TABLE: OnceLock<HashSet<&str>> = OnceLock::new();
    let table = TABLE.get_or_init(|| syllable::SYLLABLES.iter().copied().collect());
    let mut ok = [false; 25];
    ok[0] = true;
    for end in 1..=keys.len() {
        ok[end] = (end.saturating_sub(6)..end)
            .any(|start| ok[start] && table.contains(&keys[start..end]));
    }
    !ok[keys.len()] || include_str!("missing.txt").lines().any(|s| s == keys)
}

type Match = (&'static str, &'static str, f64);
fn shortlist(keys: &str) -> Vec<Match> {
    if !needs(keys) {
        return vec![];
    }
    static WORDS: OnceLock<HashMap<String, Match>> = OnceLock::new();
    let words = WORDS.get_or_init(|| {
        include_str!("common.tsv")
            .lines()
            .filter_map(|line| {
                let mut f = line.split('\t');
                let py = f.next()?;
                let text = f.next()?;
                let weight = f.next()?.parse::<f64>().ok()?;
                Some((py.replace(' ', ""), (py, text, weight.ln())))
            })
            .collect()
    });
    let mut found = Vec::new();
    for (op, s) in edit::variants(keys) {
        if op.touches_last_letter(s.len()) {
            continue;
        }
        let Some(&(py, text, freq)) = words.get(&s) else {
            continue;
        };
        if py.rsplit(' ').next().unwrap_or("").len() < 2 {
            continue;
        }
        let cost = match op {
            Edit::Transpose { .. } => 0.2,
            Edit::Substitute { index, from }
                if typo::adjacent(from, s.as_bytes()[index] as char) =>
            {
                0.5
            }
            Edit::Substitute { .. } => 2.4,
            Edit::Delete { index, removed }
                if keys.as_bytes().get(index + 1) == Some(&(removed as u8)) =>
            {
                0.3
            }
            Edit::Delete { .. } => 1.3,
            Edit::Insert { .. } => 1.1,
        };
        found.push((py, text, 0.45 * freq - cost));
    }
    found.sort_by(|a, b| b.2.total_cmp(&a.2));
    let mut seen = HashSet::new();
    found.retain(|x| seen.insert(x.1));
    found.truncate(8);
    found
}

use super::{parse_c_str, parse_optional_c_str, P2cHandle, TrigramHandle};
use std::ffi::{c_char, c_int, CString};

#[repr(C)]
pub struct CorrectionCandidate {
    text: *mut c_char,
    corrected_keys: *mut c_char,
    score: f64,
}

/// # Safety
/// Non-null strings must be NUL terminated.
#[no_mangle]
pub unsafe extern "C" fn p2c_needs_correction(raw: *const c_char) -> c_int {
    parse_c_str(raw, "correction").is_ok_and(needs) as c_int
}

/// # Safety
/// Live model handles, UTF-8 C strings and writable out pointer required.
/// The trigram handle and preceding context may be null.
#[no_mangle]
pub unsafe extern "C" fn p2c_correct(
    handle: *const P2cHandle,
    tri: *const TrigramHandle,
    context: *const c_char,
    raw: *const c_char,
    max: c_int,
    out: *mut *mut CorrectionCandidate,
) -> c_int {
    if out.is_null() {
        return -1;
    }
    *out = std::ptr::null_mut();
    let (Some(model), Ok(keys), Ok(before)) = (
        handle.as_ref(),
        parse_c_str(raw, "correction"),
        parse_optional_c_str(context, "context"),
    ) else {
        return -1;
    };
    let mut hits = shortlist(keys);
    hits.retain(|x| model.0.knows(x.1));
    if hits.is_empty() || max <= 0 {
        return 0;
    }
    if hits.len() > 1 {
        let texts: Vec<_> = hits.iter().map(|x| x.1).collect();
        let Ok(scores) = model.0.score_p2c(keys, &texts) else {
            return -1;
        };
        let prior = tri
            .as_ref()
            .filter(|_| !before.is_empty())
            .map(|t| t.0.score_candidates(before, &texts));
        for (i, item) in hits.iter_mut().enumerate() {
            let len = item.1.chars().count() as f64;
            item.2 += (scores[i] + prior.as_ref().map_or(0., |p| 0.25 * p[i])) / len;
        }
        hits.sort_by(|a, b| b.2.total_cmp(&a.2));
    }
    let items: Box<[_]> = hits
        .into_iter()
        .take(max as usize)
        .map(|(py, text, score)| CorrectionCandidate {
            text: CString::new(text).unwrap().into_raw(),
            corrected_keys: CString::new(py.replace(' ', "'")).unwrap().into_raw(),
            score,
        })
        .collect();
    let n = items.len();
    *out = Box::into_raw(items).cast();
    n as c_int
}

/// # Safety
/// Use the pointer and count returned by p2c_correct exactly once.
#[no_mangle]
pub unsafe extern "C" fn p2c_correction_free(items: *mut CorrectionCandidate, n: c_int) {
    if !items.is_null() && n > 0 {
        let slice = Box::from_raw(std::ptr::slice_from_raw_parts_mut(items, n as usize));
        for item in slice.iter() {
            drop(CString::from_raw(item.text));
            drop(CString::from_raw(item.corrected_keys));
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn typo_families() {
        for (raw, py) in [
            ("migntian", "ming tian"),
            ("nihoama", "ni hao ma"),
            ("nihooma", "ni hao ma"),
            ("nihso", "ni hao"),
            ("keyyi", "ke yi"),
            ("weti", "wen ti"),
            ("meiganxi", "mei guan xi"),
            ("shangbsn", "shang ban"),
        ] {
            let items = shortlist(raw);
            assert!(items.iter().any(|x| x.0 == py), "{raw} {items:?}");
        }
    }
    #[test]
    fn bypass() {
        for raw in [
            "wmjtxwqkh",
            "jttqhh",
            "wmd",
            "zgrm",
            "nihao",
            "mihao",
            "ni'hao",
            "中文",
            "Test",
            "mingtian",
            "nihaoma",
        ] {
            assert!(!needs(raw), "{raw}");
        }
    }
}
