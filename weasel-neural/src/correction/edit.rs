// Adapted from qingjian-core/correction/edit.rs (GPL-3.0).
/// 一处编辑：把用户敲的串变成纠正后的串。下标是**纠正后**串里的位置（纯 ASCII 小写，字节即字符）。
#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Edit {
    /// 原串这一位敲的是 `from`，纠正后换成了别的字母。
    Substitute { index: usize, from: char },

    /// 原串在这一位多敲了 `removed`，纠正后没有它（`index` 是它在纠正后串里本该在的位置）。
    Delete { index: usize, removed: char },

    /// 原串漏了一个字母，纠正后在 `index` 处多出一个。
    Insert { index: usize },

    /// 原串这一位与下一位敲反了（原来是 `first``second`，纠正后是 `second``first`）。
    Transpose {
        index: usize,
        first: char,
        second: char,
    },
}

impl Edit {
    /// 这处编辑是不是改在刚敲的最后一个键上：换掉最后一个字母、或在末尾补一个字母（`corrected_len` 是纠正后串的长度）。
    /// 用户多半还没敲完，这种编辑凑出的完整拼音说明不了什么。
    pub fn touches_last_letter(&self, corrected_len: usize) -> bool {
        match *self {
            Self::Substitute { index, .. } | Self::Insert { index } => index + 1 == corrected_len,
            Self::Delete { .. } | Self::Transpose { .. } => false,
        }
    }
}
/// `input` 的全部一处编辑变体：先换位，再替换、删除、插入。`input` 必须是纯小写字母。
pub fn variants(input: &str) -> Vec<(Edit, String)> {
    let bytes = input.as_bytes();
    let n = bytes.len();
    let mut out = Vec::with_capacity(n * 55);
    for i in 0..n.saturating_sub(1) {
        if bytes[i] != bytes[i + 1] {
            let mut v = bytes.to_vec();
            v.swap(i, i + 1);
            out.push((
                Edit::Transpose {
                    index: i,
                    first: bytes[i] as char,
                    second: bytes[i + 1] as char,
                },
                String::from_utf8(v).expect("ascii"),
            ));
        }
    }
    for i in 0..n {
        for letter in b'a'..=b'z' {
            if letter == bytes[i] {
                continue;
            }
            let mut v = bytes.to_vec();
            v[i] = letter;
            out.push((
                Edit::Substitute {
                    index: i,
                    from: bytes[i] as char,
                },
                String::from_utf8(v).expect("ascii"),
            ));
        }
    }
    for i in 0..n {
        let mut v = bytes.to_vec();
        v.remove(i);
        out.push((
            Edit::Delete {
                index: i,
                removed: bytes[i] as char,
            },
            String::from_utf8(v).expect("ascii"),
        ));
    }
    for i in 0..=n {
        for letter in b'a'..=b'z' {
            let mut v = bytes.to_vec();
            v.insert(i, letter);
            out.push((
                Edit::Insert { index: i },
                String::from_utf8(v).expect("ascii"),
            ));
        }
    }
    out
}
