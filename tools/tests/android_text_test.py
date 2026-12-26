#!/usr/bin/env python3
"""The Android app's texts in the player's language (Say.java): every text of its Java has a phrase in res/raw/phrases.txt or
phrases_game.txt, or is known to be for the log and reports alone; and every phrase has its four translations, with the same
changing parts. No Android SDK needed."""
import pathlib
import re
import sys

APP = pathlib.Path(__file__).resolve().parents[2] / "tools/player-kit/android/app/src/main"
RAW = APP / "res/raw"
LANGUAGES = ["German", "French", "Spanish", "Italian"]
STRING = r'"((?:[^"\\\n]|\\.)*)"'


def code(text):
    """Java without its comments and characters."""
    return re.sub(r'("(?:[^"\\\n]|\\.)*")|\'(?:[^\'\\\n]|\\.)*\'|//[^\n]*|/\*.*?\*/', lambda m: m[1] or "", text, flags=re.S)


def plain(text):
    return text.replace("\\n", "\n").replace('\\"', '"').replace("\\\\", "\\")


def texts(source):
    """The strings of a source, those joined by + as one."""
    for m in re.finditer(STRING + r'(?:\s*\+\s*' + STRING + ")*", code(source)):
        yield plain("".join(re.findall(STRING, m[0])))


def is_text(text):
    return bool(re.search(r"[A-Za-z]{2}", text) and " " in text.strip()) or bool(re.fullmatch(r"[A-Z][a-z]+…?", text))


def main():
    failures = []
    phrases = {}
    for name in ("phrases.txt", "phrases_game.txt"):
        for number, line in enumerate((RAW / name).read_text(encoding="utf-8").split("\n"), 1):
            if not line or line.startswith("#"):
                continue
            row = line.split("\t")
            if len(row) != 5 or not all(row):
                failures.append(f"{name}:{number}: not five texts: {line[:80]}")
                continue
            if row[0] in phrases:
                failures.append(f"{name}:{number}: a second phrase for: {row[0]}")
            phrases[row[0]] = row
            parts = sorted(re.findall(r"\{\d\}", row[0]))
            for language, text in zip(LANGUAGES, row[1:]):
                if sorted(re.findall(r"\{\d\}", text)) != parts or text.count("\\n") != row[0].count("\\n"):
                    failures.append(f"{name}:{number}: the {language} hasn't the same parts: {text}")
    known = [plain(p) for p in phrases]
    unseen = [plain(l) for l in (pathlib.Path(__file__).with_name("android_text_unseen.txt")).read_text(encoding="utf-8").split("\n") if l and not l.startswith("# ")]
    used = set()
    for path in sorted(APP.glob("java/**/*.java")):
        if path.name == "Say.java":
            continue
        for text in texts(path.read_text(encoding="utf-8")):
            if not is_text(text):
                continue
            if text in unseen:
                used.add(text)
                continue
            parts = [p for p in text.split("\n") if is_text(p) and p not in unseen]
            used.update(p for p in text.split("\n") if p in unseen)
            if not any(text in k for k in known) and not all(any(p in k for k in known) for p in parts):
                sentences = [s for p in parts for s in re.split(r'(?<=[.!?]) (?=[A-Z"])', p.strip())]
                if not all(any(s in k for k in known) for s in sentences):
                    failures.append(f"{path.name}: no phrase for: {text!r}")
    failures += [f"android_text_unseen.txt: no longer in the app: {t!r}" for t in unseen if t not in used]
    for failure in failures:
        print("FAIL", failure)
    print(f"{len(phrases)} phrases, {len(failures)} failures")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
