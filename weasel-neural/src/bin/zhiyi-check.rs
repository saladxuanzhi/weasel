//! Offline scoring smoke test using synthetic contexts only.
use std::{env, path::Path, time::Instant};
use weasel_p2c::zhiyi::ChoiceScorer;

fn main() {
    let path = env::args().nth(1).expect("usage: zhiyi-check MODEL_DIR");
    let start = Instant::now();
    let model = ChoiceScorer::load(Path::new(&path)).expect("load Zhiyi");
    println!("load: {:?}", start.elapsed());
    let cases = [
        ("我现在", "zai", "在 再 载 灾 宰 栽", "在"),
        ("我们明天", "zai", "在 再 载 灾 宰 栽", "再"),
        ("请找个地方", "zuo", "做 作 坐 左 座 昨", "坐"),
        ("这件事我已经", "zuo", "做 作 坐 左 座 昨", "做"),
        ("他跑", "de", "的 得 地", "得"),
        ("这是我", "de", "的 得 地", "的"),
        ("我们要保障公民的", "quan li", "全力 权力 权利", "权利"),
        (
            "今天天气很好，我们去公园",
            "san bu",
            "散步 散布 三部",
            "散步",
        ),
    ];
    let mut hits = 0;
    for (context, pinyin, words, expected) in cases {
        let syllables: Vec<_> = pinyin.split_whitespace().map(String::from).collect();
        let units = model
            .align_tokens(&pinyin.replace(' ', ""), &syllables)
            .expect("align");
        let words: Vec<_> = words.split_whitespace().collect();
        let t = Instant::now();
        let scores = model.score(context, &units, &words).expect("score");
        let cold = t.elapsed();
        let t = Instant::now();
        let cached = model.score(context, &units, &words).expect("repeat");
        let warm = t.elapsed();
        assert_eq!(scores.len(), words.len());
        assert_eq!(scores.len(), cached.len());
        assert!(scores.iter().zip(&cached).all(|(a, b)| (a - b).abs() < 0.1));
        let best = (0..scores.len())
            .max_by(|&a, &b| scores[a].total_cmp(&scores[b]))
            .unwrap();
        hits += usize::from(words[best] == expected);
        println!(
            "{context} + {pinyin} → {} ({expected}) {cold:?} / {warm:?} {scores:.2?}",
            words[best]
        );
    }
    println!("Top-1: {hits}/{}", cases.len());
}
