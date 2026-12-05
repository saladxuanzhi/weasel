//! 小狼毫的「含章·通变」P2C 本地整句生成组件。
//!
//! 只做一件事：给一段拼音，让模型直接造出整句候选。不含候选重排（那是第二期），
//! 不依赖青简的 Engine / 词库 / 学习数据。
//!
//! 两层接口：
//! - [`HanZhangP2c`]：给 Rust 侧用的安全封装
//! - 底部的 `extern "C"` 函数：给 weasel（C++）用的 C ABI，见 `include/p2c.h`

mod device;
pub mod error;
pub mod format;
mod hanzhang;
pub mod trigram;
pub mod zhiyi;

pub use error::NeuralError;
pub use hanzhang::{Candidate, CharScorer, P2c};

use std::path::Path;
use std::sync::Arc;

/// 加载好的整句模型。克隆的是同一份权重，可以跨线程共享（内部已是 `Sync`）。
#[derive(Clone)]
pub struct HanZhangP2c {
    scorer: Arc<CharScorer>,
}

/// 一条整句候选。
#[derive(Debug, Clone)]
pub struct Generated {
    pub text: String,
    /// 生成这段汉字的 log 概率之和，越接近 0 越好。同一次调用内可比。
    pub score: f64,
}

impl HanZhangP2c {
    /// 加载 `.qjm` 单文件、三件套目录，或装着其中之一的目录。
    pub fn load(path: impl AsRef<Path>) -> Result<Self, NeuralError> {
        Ok(Self {
            scorer: Arc::new(CharScorer::load(path.as_ref())?),
        })
    }

    /// 拼音键 → 前 `beam` 条整句，按分数降序。
    ///
    /// `keys` 是不带分隔的小写全拼（`jintiantianqihenhao`）；`max_chars` 是生成长度上限，
    /// 给 0 表示按按键长度估算（每个音节平均 2 个字母，留 2 倍余量）。
    pub fn convert(
        &self,
        keys: &str,
        beam: usize,
        max_chars: usize,
    ) -> Result<Vec<Generated>, NeuralError> {
        let decoder = P2c::new(self.scorer.model(), self.scorer.vocab())
            .ok_or_else(|| NeuralError::Corrupt("这个模型不是 P2C 模型（字表里没有 <sep>）"))?;
        let max_chars = if max_chars == 0 {
            // 音节数上限按「全是单字母音节」估：a/o/e 这种极端情况下也不会截断
            keys.len().clamp(1, 64)
        } else {
            max_chars
        };
        let items = decoder.convert(keys, beam, max_chars)?;
        Ok(items
            .into_iter()
            .map(|c| Generated {
                text: c.text,
                score: c.score,
            })
            .collect())
    }

    /// 字表里有没有这些字——没有字表外字的句子才算得准，调用方可以先筛。
    pub fn knows(&self, text: &str) -> bool {
        self.scorer.vocab().knows(text)
    }

    /// 对已有候选句计算 `log P(候选 | 完整拼音)`，只累加候选字符，不计 EOS。
    /// 若任一候选含字表外字则返回 `Err`。
    pub fn score_p2c(&self, keys: &str, texts: &[&str]) -> Result<Vec<f64>, NeuralError> {
        for &text in texts {
            if !self.knows(text) {
                return Err(NeuralError::Corrupt(
                    "candidate contains character outside vocabulary",
                ));
            }
        }
        self.scorer.score_p2c(keys, texts)
    }

    pub fn model_name(&self) -> String {
        self.scorer
            .metadata()
            .map(|m| m.name.clone())
            .unwrap_or_default()
    }
}

// ---------------------------------------------------------------------------
// C ABI：给 weasel 的 C++ 侧用
// ---------------------------------------------------------------------------

use std::ffi::{c_char, c_double, c_int, CStr, CString};

/// 句柄。不透明，C++ 侧只当指针用。
pub struct P2cHandle(HanZhangP2c);

/// 一条候选。`text` 是 UTF-8，由 `p2c_candidates_free` 释放。
#[repr(C)]
pub struct P2cCandidate {
    pub text: *mut c_char,
    pub score: c_double,
}

thread_local! {
    static LAST_ERROR: std::cell::RefCell<CString> =
        std::cell::RefCell::new(CString::new("").unwrap());
}

fn set_error(msg: impl Into<String>) {
    let msg = msg.into().replace('\0', " ");
    LAST_ERROR.with(|e| *e.borrow_mut() = CString::new(msg).unwrap_or_default());
}

/// 最近一次失败的原因（UTF-8，空串表示没有错误）。指针在下次出错前有效。
#[no_mangle]
pub extern "C" fn p2c_last_error() -> *const c_char {
    LAST_ERROR.with(|e| e.borrow().as_ptr())
}

/// 加载模型。`model_path` 是 UTF-8 的窄字符串（Windows 上请先转成 UTF-8 再传，
/// 不要传 ACP 编码）。成功返回句柄，失败返回 NULL 并可用 [`p2c_last_error`] 取原因。
///
/// 这一步要读 45 MB 权重并建图，实测数百毫秒到数秒，**不要放在按键路径上**。
    /// # Safety
    /// `model_path` 必须是 `'\0'` 结尾的合法 UTF-8 C 字符串指针（或 NULL，返回 NULL）。
#[no_mangle]
pub unsafe extern "C" fn p2c_load(model_path: *const c_char) -> *mut P2cHandle {
    if model_path.is_null() {
        set_error("p2c_load: model_path 是空指针");
        return std::ptr::null_mut();
    }
    let path = match CStr::from_ptr(model_path).to_str() {
        Ok(s) => s,
        Err(_) => {
            set_error("p2c_load: 路径不是合法 UTF-8");
            return std::ptr::null_mut();
        }
    };
    match HanZhangP2c::load(path) {
        Ok(model) => Box::into_raw(Box::new(P2cHandle(model))),
        Err(e) => {
            set_error(format!("p2c_load({path}): {e}"));
            std::ptr::null_mut()
        }
    }
}

/// 释放 [`p2c_load`] 返回的句柄。传 NULL 是安全的。
    /// # Safety
    /// `handle` 必须是 [`p2c_load`] 返回且尚未释放的句柄，或 NULL。
    /// 释放后不得再使用。
#[no_mangle]
pub unsafe extern "C" fn p2c_free(handle: *mut P2cHandle) {
    if !handle.is_null() {
        drop(Box::from_raw(handle));
    }
}

/// 拼音 → 整句候选。
///
/// `keys` 是 UTF-8 的不带分隔小写全拼；`beam` 建议 5；`max_chars` 给 0 表示自动。
/// 成功时把候选数组写进 `*out`、返回条数（≥0），调用方用
/// [`p2c_candidates_free`] 释放。失败返回 -1，`*out` 不动。
    /// # Safety
    /// - `handle` 必须是 [`p2c_load`] 返回的有效句柄
    /// - `keys` 必须是 `'\0'` 结尾的合法 UTF-8 C 字符串
    /// - `out` 必须是可写的 `*mut *mut P2cCandidate`，且函数成功时其原值会被覆盖
#[no_mangle]
pub unsafe extern "C" fn p2c_convert(
    handle: *mut P2cHandle,
    keys: *const c_char,
    beam: c_int,
    max_chars: c_int,
    out: *mut *mut P2cCandidate,
) -> c_int {
    if handle.is_null() || keys.is_null() || out.is_null() {
        set_error("p2c_convert: 空指针");
        return -1;
    }
    let model = &(*handle).0;
    let keys = match CStr::from_ptr(keys).to_str() {
        Ok(s) => s,
        Err(_) => {
            set_error("p2c_convert: 拼音不是合法 UTF-8");
            return -1;
        }
    };
    let beam = beam.max(1) as usize;
    let max_chars = max_chars.max(0) as usize;
    let items = match model.convert(keys, beam, max_chars) {
        Ok(v) => v,
        Err(e) => {
            set_error(format!("p2c_convert({keys}): {e}"));
            return -1;
        }
    };
    let mut boxed: Vec<P2cCandidate> = items
        .into_iter()
        .map(|g| P2cCandidate {
            text: CString::new(g.text).unwrap_or_default().into_raw(),
            score: g.score,
        })
        .collect();
    let n = boxed.len() as c_int;
    boxed.shrink_to_fit();
    *out = boxed.as_mut_ptr();
    std::mem::forget(boxed);
    n
}

/// 释放 [`p2c_convert`] 写出的候选数组（连同每条候选的 `text`）。
    /// # Safety
    /// `candidates` 必须是 [`p2c_convert`] 写出、尚未释放的数组，`n` 必须等于当时返回的条数。
    /// 同一个数组不能释放两次。
#[no_mangle]
pub unsafe extern "C" fn p2c_candidates_free(candidates: *mut P2cCandidate, n: c_int) {
    if candidates.is_null() || n <= 0 {
        return;
    }
    let v = Vec::from_raw_parts(candidates, n as usize, n as usize);
    for c in v {
        if !c.text.is_null() {
            drop(CString::from_raw(c.text));
        }
    }
}

/// 字表里有没有这些字。0 = 没有（或出错），1 = 有。用于筛掉算不准的候选。
    /// # Safety
    /// `handle` 必须是有效句柄（或 NULL），`text` 必须是 `'\0'` 结尾的合法 UTF-8 C 字符串（或 NULL）。
#[no_mangle]
pub unsafe extern "C" fn p2c_knows(handle: *mut P2cHandle, text: *const c_char) -> c_int {
    if handle.is_null() || text.is_null() {
        return 0;
    }
    let model = &(*handle).0;
    match CStr::from_ptr(text).to_str() {
        Ok(s) => c_int::from(model.knows(s)),
        Err(_) => 0,
    }
}

/// 对一组已有候选句打 `log P(候选 | 完整拼音)`（P2C 教师强制打分），结果写入 `out_scores[0..count]`。
/// 若任一候选含字表外字符或发生其他错误，返回 -1 并写入 [`p2c_last_error`]；成功返回 0。
///
/// # Safety
/// - `handle` 必须是 [`p2c_load`] 返回的有效句柄
/// - `keys` 必须是 `'\0'` 结尾的合法 UTF-8 C 字符串
/// - `count > 0` 时，`texts` 必须指向至少 `count` 个非空 UTF-8 C 字符串，`out_scores` 必须可写至少 `count` 个 `c_double`
#[no_mangle]
pub unsafe extern "C" fn p2c_score(
    handle: *mut P2cHandle,
    keys: *const c_char,
    texts: *const *const c_char,
    count: c_int,
    out_scores: *mut c_double,
) -> c_int {
    if handle.is_null()
        || count < 0
        || (count > 0 && (texts.is_null() || out_scores.is_null()))
    {
        set_error("p2c_score: 空指针或 count < 0");
        return -1;
    }
    let Ok(keys_str) = parse_c_str(keys, "p2c_score(keys)") else {
        return -1;
    };
    let n = count as usize;
    if n == 0 {
        return 0;
    }
    let Ok(text_refs) = parse_c_str_array(texts, n, "p2c_score(texts)") else {
        return -1;
    };
    let model = &(*handle).0;
    match model.score_p2c(keys_str, &text_refs) {
        Ok(scores) => {
            std::slice::from_raw_parts_mut(out_scores, n).copy_from_slice(&scores);
            0
        }
        Err(e) => {
            set_error(format!("p2c_score({keys_str}): {e}"));
            -1
        }
    }
}

// ---------------------------------------------------------------------------
// 2A：词级三元语言模型 C ABI
// ---------------------------------------------------------------------------

/// 三元模型句柄。不透明，C++ 侧只当指针用。
pub struct TrigramHandle(trigram::TrigramModel);

/// 加载三元语言模型（支持 `.qjm` 与原始 `ZYNGRAM1` `.ngram`）。失败返回 NULL 并记录 [`p2c_last_error`]。
///
/// # Safety
/// `model_path` 必须是 `'\0'` 结尾的合法 UTF-8 C 字符串指针（或 NULL，返回 NULL）。
#[no_mangle]
pub unsafe extern "C" fn trigram_load(model_path: *const c_char) -> *mut TrigramHandle {
    let Ok(path) = parse_c_str(model_path, "trigram_load") else {
        return std::ptr::null_mut();
    };
    match trigram::TrigramModel::open(Path::new(path)) {
        Ok(model) => Box::into_raw(Box::new(TrigramHandle(model))),
        Err(e) => {
            set_error(format!("trigram_load({path}): {e}"));
            std::ptr::null_mut()
        }
    }
}

/// 释放 [`trigram_load`] 返回的句柄。传 NULL 安全。
///
/// # Safety
/// `handle` 必须是 [`trigram_load`] 返回且尚未释放的句柄，或 NULL。
#[no_mangle]
pub unsafe extern "C" fn trigram_free(handle: *mut TrigramHandle) {
    if !handle.is_null() {
        drop(Box::from_raw(handle));
    }
}

/// 使用三元语言模型给一组候选打分，写入 `out_scores[0..count]`（自然对数 `ln P(候选 | 上文)`）。
/// `context_before` 可为 NULL 或空串（表示无上文）。成功返回 0，失败返回 -1。
///
/// # Safety
/// - `handle` 必须是 [`trigram_load`] 返回的有效句柄
/// - `context_before` 为非空时必须是合法 UTF-8 C 字符串
/// - `count > 0` 时，`candidates` 必须指向至少 `count` 个合法 UTF-8 C 字符串，`out_scores` 可写至少 `count` 个 `c_double`
#[no_mangle]
pub unsafe extern "C" fn trigram_score_candidates(
    handle: *mut TrigramHandle,
    context_before: *const c_char,
    candidates: *const *const c_char,
    count: c_int,
    out_scores: *mut c_double,
) -> c_int {
    if handle.is_null()
        || count < 0
        || (count > 0 && (candidates.is_null() || out_scores.is_null()))
    {
        set_error("trigram_score_candidates: 空指针或 count < 0");
        return -1;
    }
    let Ok(context) = parse_optional_c_str(context_before, "trigram_score_candidates(context)")
    else {
        return -1;
    };
    let n = count as usize;
    if n == 0 {
        return 0;
    }
    let Ok(cand_refs) = parse_c_str_array(candidates, n, "trigram_score_candidates(candidates)")
    else {
        return -1;
    };
    let model = &(*handle).0;
    let scores = model.score_candidates(context, &cand_refs);
    std::slice::from_raw_parts_mut(out_scores, n).copy_from_slice(&scores);
    0
}

/// 提取 `context_before` 末尾汉字切分出的最后一个词写入 `out_buf`（含 `'\0'`）。
/// 返回写入的 UTF-8 字节数（不含 `'\0'`）：无末词时写入空串并返回 0；出错或缓冲区不足返回 -1。
///
/// # Safety
/// - `handle` 必须是 [`trigram_load`] 返回的有效句柄
/// - `context_before` 为非空时必须是合法 UTF-8 C 字符串
/// - `out_buf` 必须指向可写至少 `out_cap` 字节的缓冲区（`out_cap > 0`）
#[no_mangle]
pub unsafe extern "C" fn trigram_last_word(
    handle: *mut TrigramHandle,
    context_before: *const c_char,
    out_buf: *mut c_char,
    out_cap: c_int,
) -> c_int {
    if handle.is_null() || out_buf.is_null() || out_cap <= 0 {
        set_error("trigram_last_word: 空指针或 out_cap <= 0");
        return -1;
    }
    let Ok(context) = parse_optional_c_str(context_before, "trigram_last_word(context)") else {
        return -1;
    };
    let model = &(*handle).0;
    match model.last_word(context) {
        None => {
            *out_buf = 0;
            0
        }
        Some(word) => {
            let bytes = word.as_bytes();
            if bytes.len() + 1 > out_cap as usize {
                *out_buf = 0;
                set_error("trigram_last_word: 输出缓冲区不足");
                return -1;
            }
            std::ptr::copy_nonoverlapping(bytes.as_ptr(), out_buf.cast::<u8>(), bytes.len());
            *out_buf.add(bytes.len()) = 0;
            bytes.len() as c_int
        }
    }
}

// ---------------------------------------------------------------------------
// 2B：知意选词重排模型 C ABI
// ---------------------------------------------------------------------------

/// 知意选词模型句柄。不透明，C++ 侧只当指针用。
pub struct ZhiyiHandle(zhiyi::ChoiceScorer);

/// 加载知意选词模型目录（含 `tokenizer.json`、`unified_vocab.json`、`config.json`、`model.safetensors`）。
/// 失败返回 NULL 并记录 [`p2c_last_error`]。
///
/// # Safety
/// `model_dir` 必须是 `'\0'` 结尾的合法 UTF-8 C 字符串指针（或 NULL，返回 NULL）。
#[no_mangle]
pub unsafe extern "C" fn zhiyi_load(model_dir: *const c_char) -> *mut ZhiyiHandle {
    let Ok(dir) = parse_c_str(model_dir, "zhiyi_load") else {
        return std::ptr::null_mut();
    };
    match zhiyi::ChoiceScorer::load(Path::new(dir)) {
        Ok(scorer) => Box::into_raw(Box::new(ZhiyiHandle(scorer))),
        Err(e) => {
            set_error(format!("zhiyi_load({dir}): {e}"));
            std::ptr::null_mut()
        }
    }
}

/// 释放 [`zhiyi_load`] 返回的句柄。传 NULL 安全。
///
/// # Safety
/// `handle` 必须是 [`zhiyi_load`] 返回且尚未释放的句柄，或 NULL。
#[no_mangle]
pub unsafe extern "C" fn zhiyi_free(handle: *mut ZhiyiHandle) {
    if !handle.is_null() {
        drop(Box::from_raw(handle));
    }
}

/// 用知意选词模型给一组候选打分，写入 `out_scores[0..count]`（越大越合适）。
/// `syllables_csv` 可为 NULL；非空时为长度 `count` 的指针数组，其中 `syllables_csv[i]` 可为 NULL 或空串
/// （此时退回 `letter_units(keys)`），或逗号分隔音节（如 `"zhong,guo"`）。
/// 成功返回 0，失败返回 -1 并记录 [`p2c_last_error`]。
///
/// # Safety
/// - `handle` 必须是 [`zhiyi_load`] 返回的有效句柄
/// - `keys` 必须是合法 UTF-8 C 字符串，`context_before` 为非空时必须是合法 UTF-8 C 字符串
/// - `count > 0` 时，`candidates` 必须指向至少 `count` 个合法 UTF-8 C 字符串，`out_scores` 可写至少 `count` 个 `c_double`
/// - `syllables_csv` 为非空且 `count > 0` 时，必须指向 `count` 个指针（每个可为 NULL 或合法 UTF-8 C 字符串）
#[no_mangle]
pub unsafe extern "C" fn zhiyi_score_candidates(
    handle: *mut ZhiyiHandle,
    context_before: *const c_char,
    keys: *const c_char,
    candidates: *const *const c_char,
    syllables_csv: *const *const c_char,
    count: c_int,
    out_scores: *mut c_double,
) -> c_int {
    if handle.is_null()
        || count < 0
        || (count > 0 && (candidates.is_null() || out_scores.is_null()))
    {
        set_error("zhiyi_score_candidates: 空指针或 count < 0");
        return -1;
    }
    let Ok(context) = parse_optional_c_str(context_before, "zhiyi_score_candidates(context)")
    else {
        return -1;
    };
    let Ok(keys_str) = parse_c_str(keys, "zhiyi_score_candidates(keys)") else {
        return -1;
    };
    let n = count as usize;
    if n == 0 {
        return 0;
    }
    let Ok(cand_refs) = parse_c_str_array(candidates, n, "zhiyi_score_candidates(candidates)")
    else {
        return -1;
    };

    let scorer = &(*handle).0;
    let letter_fallback = scorer.letter_units(keys_str);

    // 解析每个候选的音节序列；同一组 typed 合并一次前向。
    let mut per_item_typed: Vec<Vec<u32>> = Vec::with_capacity(n);
    for i in 0..n {
        let csv = if syllables_csv.is_null() {
            ""
        } else {
            let ptr = *syllables_csv.add(i);
            match parse_optional_c_str(ptr, "zhiyi_score_candidates(syllables_csv)") {
                Ok(s) => s,
                Err(()) => return -1,
            }
        };
        if csv.is_empty() {
            per_item_typed.push(letter_fallback.clone());
        } else {
            let syls: Vec<String> = csv
                .split(',')
                .filter(|s| !s.is_empty())
                .map(str::to_owned)
                .collect();
            let aligned = if syls.is_empty() {
                letter_fallback.clone()
            } else {
                scorer
                    .align(keys_str, &syls)
                    .unwrap_or_else(|| letter_fallback.clone())
            };
            per_item_typed.push(aligned);
        }
    }

    let out_slice = std::slice::from_raw_parts_mut(out_scores, n);
    // 常见情况：所有候选共用同一组 typed（例如全走 letter_units 或共享同一组 syllables_csv），一次前向完成。
    if per_item_typed.windows(2).all(|w| w[0] == w[1]) {
        match scorer.score(context, &per_item_typed[0], &cand_refs) {
            Ok(scores) => {
                for (dst, src) in out_slice.iter_mut().zip(scores) {
                    *dst = f64::from(src);
                }
                return 0;
            }
            Err(e) => {
                set_error(format!("zhiyi_score_candidates({keys_str}): {e}"));
                return -1;
            }
        }
    }

    // 不同候选对齐结果不同：按 typed 分组打分再回填原位置。
    let mut groups: Vec<(Vec<u32>, Vec<usize>)> = Vec::new();
    for (idx, typed) in per_item_typed.into_iter().enumerate() {
        if let Some((_, indices)) = groups.iter_mut().find(|(t, _)| *t == typed) {
            indices.push(idx);
        } else {
            groups.push((typed, vec![idx]));
        }
    }
    for (typed, indices) in groups {
        let group_cands: Vec<&str> = indices.iter().map(|&i| cand_refs[i]).collect();
        match scorer.score(context, &typed, &group_cands) {
            Ok(scores) => {
                for (idx, score) in indices.into_iter().zip(scores) {
                    out_slice[idx] = f64::from(score);
                }
            }
            Err(e) => {
                set_error(format!("zhiyi_score_candidates({keys_str}): {e}"));
                return -1;
            }
        }
    }
    0
}

unsafe fn parse_c_str<'a>(ptr: *const c_char, ctx: &str) -> Result<&'a str, ()> {
    if ptr.is_null() {
        set_error(format!("{ctx}: 空指针"));
        return Err(());
    }
    CStr::from_ptr(ptr).to_str().map_err(|_| {
        set_error(format!("{ctx}: 不是合法 UTF-8"));
    })
}

unsafe fn parse_optional_c_str<'a>(ptr: *const c_char, ctx: &str) -> Result<&'a str, ()> {
    if ptr.is_null() {
        return Ok("");
    }
    CStr::from_ptr(ptr).to_str().map_err(|_| {
        set_error(format!("{ctx}: 不是合法 UTF-8"));
    })
}

unsafe fn parse_c_str_array<'a>(
    ptrs: *const *const c_char,
    count: usize,
    ctx: &str,
) -> Result<Vec<&'a str>, ()> {
    let mut out = Vec::with_capacity(count);
    for i in 0..count {
        out.push(parse_c_str(*ptrs.add(i), ctx)?);
    }
    Ok(out)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::ptr;

    #[test]
    fn p2c_score_rejects_null_and_negative_count() {
        let keys = CString::new("nihao").unwrap();
        let cand = CString::new("你好").unwrap();
        let cands = [cand.as_ptr()];
        let mut score = 0.0_f64;

        unsafe {
            assert_eq!(
                p2c_score(ptr::null_mut(), keys.as_ptr(), cands.as_ptr(), 1, &mut score),
                -1
            );
            assert_eq!(
                p2c_score(
                    ptr::NonNull::<P2cHandle>::dangling().as_ptr(),
                    ptr::null(),
                    cands.as_ptr(),
                    1,
                    &mut score
                ),
                -1
            );
            assert_eq!(
                p2c_score(
                    ptr::NonNull::<P2cHandle>::dangling().as_ptr(),
                    keys.as_ptr(),
                    cands.as_ptr(),
                    -1,
                    &mut score
                ),
                -1
            );
            assert_eq!(
                p2c_score(
                    ptr::NonNull::<P2cHandle>::dangling().as_ptr(),
                    keys.as_ptr(),
                    ptr::null(),
                    1,
                    &mut score
                ),
                -1
            );
            assert_eq!(
                p2c_score(
                    ptr::NonNull::<P2cHandle>::dangling().as_ptr(),
                    keys.as_ptr(),
                    cands.as_ptr(),
                    1,
                    ptr::null_mut()
                ),
                -1
            );
        }
    }

    #[test]
    fn p2c_score_scores_valid_and_rejects_oov() {
        use candle_core::{Device, Tensor};
        use std::collections::HashMap;

        let dir = std::env::temp_dir().join(format!("weasel-lib-p2c-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();

        let (vocab_size, n_embd, context) = (8usize, 32usize, 16usize);
        std::fs::write(
            dir.join("config.json"),
            format!(
                r#"{{"vocab_size":{vocab_size},"n_layer":1,"n_embd":{n_embd},"n_head":1,"context":{context}}}"#
            ),
        )
        .unwrap();
        std::fs::write(
            dir.join("vocab.json"),
            r#"{"tokens":["<pad>","<unk>","<eos>","<sep>","n","i","你","好"]}"#,
        )
        .unwrap();

        let mut tensors = HashMap::new();
        let dev = Device::Cpu;
        tensors.insert(
            "tok_emb.weight".to_owned(),
            Tensor::zeros((vocab_size, n_embd), candle_core::DType::F32, &dev).unwrap(),
        );
        tensors.insert(
            "pos_emb.weight".to_owned(),
            Tensor::zeros((context, n_embd), candle_core::DType::F32, &dev).unwrap(),
        );
        for (name, shape) in [
            ("blocks.0.ln1.weight", vec![n_embd]),
            ("blocks.0.ln1.bias", vec![n_embd]),
            ("blocks.0.attn.qkv.weight", vec![3 * n_embd, n_embd]),
            ("blocks.0.attn.qkv.bias", vec![3 * n_embd]),
            ("blocks.0.attn.proj.weight", vec![n_embd, n_embd]),
            ("blocks.0.attn.proj.bias", vec![n_embd]),
            ("blocks.0.ln2.weight", vec![n_embd]),
            ("blocks.0.ln2.bias", vec![n_embd]),
            ("blocks.0.mlp.fc.weight", vec![4 * n_embd, n_embd]),
            ("blocks.0.mlp.fc.bias", vec![4 * n_embd]),
            ("blocks.0.mlp.proj.weight", vec![n_embd, 4 * n_embd]),
            ("blocks.0.mlp.proj.bias", vec![n_embd]),
            ("ln_f.weight", vec![n_embd]),
            ("ln_f.bias", vec![n_embd]),
        ] {
            tensors.insert(
                name.to_owned(),
                Tensor::zeros(shape, candle_core::DType::F32, &dev).unwrap(),
            );
        }
        candle_core::safetensors::save(&tensors, dir.join("model.safetensors")).unwrap();

        let model = HanZhangP2c::load(&dir).unwrap();
        assert_eq!(model.score_p2c("ni", &[]).unwrap().len(), 0);
        let rust_scores = model.score_p2c("ni", &["你", "你好"]).unwrap();
        assert_eq!(rust_scores.len(), 2);
        assert!(rust_scores.iter().all(|s| s.is_finite() && *s <= 0.0));
        // OOV character rejected
        assert!(model.score_p2c("ni", &["外"]).is_err());

        let c_dir = CString::new(dir.to_str().unwrap()).unwrap();
        unsafe {
            let handle = p2c_load(c_dir.as_ptr());
            assert!(!handle.is_null());

            let keys = CString::new("ni").unwrap();
            let t1 = CString::new("你").unwrap();
            let t2 = CString::new("你好").unwrap();
            let texts = [t1.as_ptr(), t2.as_ptr()];
            let mut out = [0.0_f64; 2];
            assert_eq!(
                p2c_score(handle, keys.as_ptr(), texts.as_ptr(), 2, out.as_mut_ptr()),
                0
            );
            assert!((out[0] - rust_scores[0]).abs() < 1e-6);
            assert!((out[1] - rust_scores[1]).abs() < 1e-6);

            let oov = CString::new("外").unwrap();
            let oov_texts = [oov.as_ptr()];
            let mut oov_out = [0.0_f64; 1];
            assert_eq!(
                p2c_score(handle, keys.as_ptr(), oov_texts.as_ptr(), 1, oov_out.as_mut_ptr()),
                -1
            );

            p2c_free(handle);
        }
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn trigram_c_abi_null_checks_and_scoring() {
        unsafe {
            assert!(trigram_load(ptr::null()).is_null());
            trigram_free(ptr::null_mut());
            assert_eq!(
                trigram_score_candidates(ptr::null_mut(), ptr::null(), ptr::null(), 0, ptr::null_mut()),
                -1
            );
            assert_eq!(
                trigram_last_word(ptr::null_mut(), ptr::null(), ptr::null_mut(), 0),
                -1
            );
        }

        let bytes = trigram::tests::build_ngram_bytes(
            &["<unk>", "灾害", "在", "还", "这次", "是"],
            &[
                (-6.0, 0.0),
                (-4.0, -0.5),
                (-2.0, -0.3),
                (-2.5, -0.3),
                (-3.5, -0.2),
                (-1.8, -0.4),
            ],
            &[
                ("这次", "灾害", -1.0, -0.2),
                ("在", "还", -2.0, 0.0),
                ("灾害", "是", -0.8, 0.0),
            ],
            &[("这次", "灾害", "是", -0.3)],
        );
        let path = std::env::temp_dir().join(format!(
            "weasel-lib-trigram-{}.ngram",
            std::process::id()
        ));
        std::fs::write(&path, &bytes).unwrap();
        let c_path = CString::new(path.to_str().unwrap()).unwrap();

        unsafe {
            let handle = trigram_load(c_path.as_ptr());
            let _ = std::fs::remove_file(&path);
            assert!(!handle.is_null());

            let ctx = CString::new("这次灾害").unwrap();
            let c1 = CString::new("是").unwrap();
            let c2 = CString::new("在还").unwrap();
            let cands = [c1.as_ptr(), c2.as_ptr()];
            let mut scores = [0.0_f64; 2];

            assert_eq!(
                trigram_score_candidates(handle, ctx.as_ptr(), cands.as_ptr(), 2, scores.as_mut_ptr()),
                0
            );
            assert!((scores[0] - (-0.3 * std::f64::consts::LN_10)).abs() < 1e-3);
            assert!(scores[0] > scores[1]);

            // NULL context_before and count=0 succeed safely
            assert_eq!(
                trigram_score_candidates(handle, ptr::null(), ptr::null(), 0, ptr::null_mut()),
                0
            );

            // last_word extraction + buffer capacity checks
            let mut buf = [0 as c_char; 32];
            let len = trigram_last_word(handle, ctx.as_ptr(), buf.as_mut_ptr(), buf.len() as c_int);
            assert_eq!(len, "灾害".len() as c_int);
            assert_eq!(CStr::from_ptr(buf.as_ptr()).to_str().unwrap(), "灾害");

            let empty_ctx = CString::new("这次，").unwrap();
            assert_eq!(
                trigram_last_word(handle, empty_ctx.as_ptr(), buf.as_mut_ptr(), buf.len() as c_int),
                0
            );
            assert_eq!(CStr::from_ptr(buf.as_ptr()).to_str().unwrap(), "");

            // buffer too small returns -1
            let mut small = [0 as c_char; 2];
            assert_eq!(
                trigram_last_word(handle, ctx.as_ptr(), small.as_mut_ptr(), small.len() as c_int),
                -1
            );

            trigram_free(handle);
        }
    }

    #[test]
    fn zhiyi_c_abi_null_checks() {
        let keys = CString::new("nihao").unwrap();
        let cand = CString::new("你好").unwrap();
        let cands = [cand.as_ptr()];
        let mut score = 0.0_f64;

        unsafe {
            assert!(zhiyi_load(ptr::null()).is_null());
            zhiyi_free(ptr::null_mut());
            assert_eq!(
                zhiyi_score_candidates(
                    ptr::null_mut(),
                    ptr::null(),
                    keys.as_ptr(),
                    cands.as_ptr(),
                    ptr::null(),
                    1,
                    &mut score
                ),
                -1
            );
            assert_eq!(
                zhiyi_score_candidates(
                    ptr::NonNull::<ZhiyiHandle>::dangling().as_ptr(),
                    ptr::null(),
                    ptr::null(),
                    cands.as_ptr(),
                    ptr::null(),
                    1,
                    &mut score
                ),
                -1
            );
            assert_eq!(
                zhiyi_score_candidates(
                    ptr::NonNull::<ZhiyiHandle>::dangling().as_ptr(),
                    ptr::null(),
                    keys.as_ptr(),
                    cands.as_ptr(),
                    ptr::null(),
                    -1,
                    &mut score
                ),
                -1
            );
            assert_eq!(
                zhiyi_score_candidates(
                    ptr::NonNull::<ZhiyiHandle>::dangling().as_ptr(),
                    ptr::null(),
                    keys.as_ptr(),
                    ptr::null(),
                    ptr::null(),
                    1,
                    &mut score
                ),
                -1
            );
        }
    }
}
