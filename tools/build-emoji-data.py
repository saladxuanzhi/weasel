"""Generate the local Weasel panel resource with PyYAML and pypinyin."""
from collections import defaultdict
from functools import lru_cache
from pathlib import Path
import yaml
from pypinyin import lazy_pinyin

root = Path(__file__).resolve().parents[1]
qing = root.parent / 'qingjian'
panel = qing / 'crates/qingjian-core/data/panel'
rime = root.parent / 'Rime-config'
rows = {}
aliases = defaultdict(set)


def lines(path):
    for line in path.read_text(encoding='utf-8-sig').splitlines():
        if line and not line.startswith('#'):
            yield line.split('\t')


def key(text):
    return text.replace('\ufe0f', '')


@lru_cache(None)
def romanize(word):
    syllables = lazy_pinyin(word, errors='ignore')
    return {''.join(syllables), ''.join(s[0] for s in syllables)} - {''}


kaomoji_sections = {
    '开心': ('开心', '大笑', '耶'),
    '问候': ('你好', '再见', '谢谢', '加油'),
    '卖萌': ('害羞', '喜欢', '抱抱', '猫咪'),
    '忧伤': ('哭', '委屈'),
    '生气': ('生气',),
    '惊讶': ('惊讶', '害怕', '疑惑'),
    '无语': ('无语', '摊手', '困'),
}
moods = {name: category for category, names in kaomoji_sections.items() for name in names}

for group, section, text, name in lines(panel / 'catalog.tsv'):
    tab = 'symbol' if group == '符号' else 'kaomoji' if section == '颜文字' else 'emoji'
    if text:
        if tab == 'kaomoji':
            aliases[key(text)].add(section)
            section = moods.get(name, '其他')
        rows.setdefault((tab, section, text), name or section)
        aliases[key(text)].update((name, section))

kaomoji = {text for tab, _, text in rows if tab == 'kaomoji'}
for section, name, *faces in lines(root / 'tools/kaomoji.tsv'):
    for face in faces:
        if face and face not in kaomoji:
            rows['kaomoji', section, face] = name
            kaomoji.add(face)
        if face:
            aliases[key(face)].update(('颜文字', section, name))

known_emoji = {key(text) for tab, _, text in rows if tab == 'emoji'}
for path in [panel / 'keywords.tsv', qing / 'assets/emoji/emoji-zh.tsv',
             rime / 'opencc/emoji.txt']:
    for word, values in lines(path):
        for text in values.split():
            if text != word:
                aliases[key(text)].add(word)
                if (path.name == 'emoji.txt' and key(text) not in known_emoji
                        and any(0x1F300 <= ord(c) <= 0x1FAFF for c in text)):
                    rows['emoji', '更多表情', text] = word
                    known_emoji.add(key(text))

for gesture in '👍👎👏🙏👋👌✌🤝💪🤞🤟🙌🫶':
    for tone, label in zip('🏻🏼🏽🏾🏿', ['浅肤色', '中浅肤色', '中等肤色', '中深肤色', '深肤色']):
        text = gesture + tone
        rows['emoji', '人物', text] = gesture + label
        aliases[text].update(aliases[gesture] | {label, '肤色'})

symbols = yaml.load((rime / 'symbols_v.yaml').read_text(encoding='utf-8'),
                    Loader=yaml.BaseLoader)['symbols']
known = {text for _, _, text in rows}
for code, values in symbols.items():
    if isinstance(values, list):
        for text in values:
            if isinstance(text, str) and text.strip():
                if text not in known:
                    rows['symbol', '更多符号', text] = text
                    known.add(text)
                aliases[key(text)].add(code)

dest = root / 'WeaselServer/emoji_catalog.tsv'
with dest.open('w', encoding='utf-8', newline='\n') as output:
    for (tab, section, text), name in sorted(rows.items(), key=lambda row: row[0][0]):
        words = aliases[key(text)] - {''}
        codes = set().union(*(romanize(w) for w in words))
        fields = [tab, section, text, name, ' '.join(sorted(words)),
                  ' '.join(sorted(codes)), ' '.join(sorted(romanize(name)))]
        assert not any('\t' in field or '\n' in field for field in fields)
        output.write('\t'.join(fields) + '\n')
print(len(rows), 'entries')
