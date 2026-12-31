"""Extract frequent full spellings from Rime Ice's base dictionary."""
from pathlib import Path

root = Path(__file__).resolve().parents[1]
source = root.parent / 'Rime-config/cn_dicts/base.dict.yaml'
words = {}
for line in source.read_text(encoding="utf-8").splitlines():
    fields = line.split('\t')
    if len(fields) != 3 or not fields[2].isdigit():
        continue
    text, pinyin, weight = fields
    keys = pinyin.replace(' ', '')
    if (not keys.isascii() or not keys.isalpha() or not keys.islower()
            or len(text) != len(pinyin.split()) or not 2 <= len(text) <= 8
            or not all('一' <= c <= '鿿' for c in text)):
        continue
    words[keys] = max(words.get(keys, (0, '', '')), (int(weight), text, pinyin))
top = sorted(words.values(), reverse=True)[:40000]
dest = root / 'weasel-neural/src/correction/common.tsv'
with dest.open('w', encoding='utf-8', newline='\n') as out:
    for weight, text, pinyin in top:
        out.write(f'{pinyin}\t{text}\t{weight}\n')

# A dropped medial can leave perfectly valid syllables (guan -> gan).
# Only flag rare strings absent from the source dictionary.
missing = set()
for weight, text, pinyin in top:
    if weight < 100000 or len(text) < 3:
        continue
    keys = pinyin.replace(' ', '')
    for i, c in enumerate(keys):
        if c == 'u' and i and keys[i-1] in 'gkh' and keys[i+1:i+2] == 'a':
            raw = keys[:i] + keys[i+1:]
            if raw not in words:
                missing.add(raw)
dest.with_name('missing.txt').write_text(''.join(k + '\n' for k in sorted(missing)), encoding='utf-8')
