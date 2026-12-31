// From qingjian-core/correction/typo (GPL-3.0).
const ROWS: [&str; 3] = ["qwertyuiop", "asdfghjkl", "zxcvbnm"];
/// 两个字母在键盘上是否相邻（同排隔壁，或上下排错位挨着的两个）。
pub fn adjacent(a: char, b: char) -> bool {
    let Some((row_a, col_a)) = position(a) else {
        return false;
    };
    let Some((row_b, col_b)) = position(b) else {
        return false;
    };
    if row_a == row_b {
        return col_a.abs_diff(col_b) == 1;
    }
    if row_a.abs_diff(row_b) != 1 {
        return false;
    }
    // 下一排整体向右错开半个键：上排第 i 个键的下面是下排第 i−1 与第 i 个
    let (upper, lower) = if row_a < row_b {
        (col_a, col_b)
    } else {
        (col_b, col_a)
    };
    lower == upper || lower + 1 == upper
}

fn position(letter: char) -> Option<(usize, usize)> {
    ROWS.iter()
        .enumerate()
        .find_map(|(row, keys)| keys.find(letter).map(|col| (row, col)))
}
