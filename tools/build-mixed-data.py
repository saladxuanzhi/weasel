"""Build local mixed-input vocabulary from Rime Ice. No user history is read."""
from pathlib import Path

root = Path(__file__).resolve().parents[1]
rime = root.parent / "Rime-config"
out = root / "weasel-neural/src/mixed"
out.mkdir(exist_ok=True)
words = {}
for name in ("en", "en_ext"):
    for line in (rime / f"en_dicts/{name}.dict.yaml").read_text(encoding="utf8").splitlines():
        fields = line.split("\t")
        if len(fields) < 2 or line.startswith("#"):
            continue
        text, code = fields[:2]
        if code.isascii() and code.isalpha() and 3 <= len(code) <= 32 and text.isascii() and text.isalpha():
            words.setdefault(code.lower(), text)
chars = {}
for line in (rime / "cn_dicts/8105.dict.yaml").read_text(encoding="utf8").splitlines():
    fields = line.split("\t")
    if len(fields) == 3 and len(fields[0]) == 1 and fields[2].isdigit():
        text, code, weight = fields
        if code.isascii() and code.isalpha():
            chars[code] = max(chars.get(code, (0, "")), (int(weight), text))
for name, entries in [("english", words), ("han", {k: v[1] for k, v in chars.items()})]:
    with (out / (name + ".tsv")).open("w", encoding="utf8", newline="\n") as file:
        for key, text in sorted(entries.items()):
            file.write(f"{key}\t{text}\n")
    print(name, len(entries))
