#!/usr/bin/env python3
"""Find text that points at the internals of the game client WoWee reimplements.

The GitHub line of this repository describes what WoWee does in its own words.
It does not cite the client's code addresses, the names a disassembler gives its
functions and globals, the client's own class and source-file names, decompiler
variables, or wording such as "as 12340 does". This script is the check for
that: run it before a commit goes to the GitHub line, and on every commit
ported there from the main line.

    tools/original_reference_check.py              # the whole tracked tree
    tools/original_reference_check.py --since REV  # only lines added since REV
    tools/original_reference_check.py --list       # also print allowed hits

What stays, and why, is listed in tools/original_reference_allow.txt: real
constants that happen to look like addresses (colour words, bit masks, file
magics), the protocol build number where packets and authentication need it,
and Warden's scan tables, whose addresses are the values the scans compare.
Exit status is 1 when anything is found that is not allowed.
"""
import argparse
import re
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
ALLOW_FILE = ROOT / "tools" / "original_reference_allow.txt"

TEXT_SUFFIXES = {
    ".c", ".cc", ".cpp", ".h", ".hpp", ".inl", ".mm", ".m", ".swift", ".java", ".kt",
    ".glsl", ".glsli", ".vert", ".frag", ".comp", ".rgen", ".rchit", ".rmiss", ".rahit",
    ".py", ".sh", ".ps1", ".bat", ".cmd", ".cmake", ".txt", ".md", ".yml", ".yaml",
    ".json", ".toml", ".ini", ".cfg", ".xml", ".lua", ".toc", ".html", ".css", ".js",
    ".gradle", ".pro", ".in", "",
}

HEX = r"\b(?:0x00[4-9a-eA-E][0-9a-fA-F]{5}|0x[4-9a-eA-E][0-9a-fA-F]{5})\b"
COMMENT_START = re.compile(r"//|/\*|^\s*\*|(?:^|\s)#|(?:^|\s)--")


def address_is_constant(tok):
    """Whether a token shaped like an address reads as a constant instead.

    Eight digits (0x00NNNNNN): a single bit or a mask of whole nibbles. Six digits
    are mostly flags, colours and test data, so they count as an address only in
    the code's image (0x401000 up to 0xe00000) and only when they do not look
    like a round flag (three trailing zero digits) or a grey (one byte three
    times)."""
    v = int(tok, 16)
    h = tok[2:].lower()
    if v & (v - 1) == 0 or set(h) <= set("0f"):
        return True
    if len(h) == 6:
        if not 0x401000 <= v < 0xE00000:
            return True
        if h.endswith("000") or h[0:2] == h[2:4] == h[4:6]:
            return True
    return False


def address_hit(m):
    tok = m.group(0)
    if address_is_constant(tok):
        return False
    if len(tok) == 8:  # six digits: only in a comment
        c = COMMENT_START.search(m.string)
        return bool(c and c.start() < m.start())
    return True


CLIENT_SOURCE_FILES = (
    r"BattlefieldInfo|DressUpModelFrame|TabardModelFrame|CommentatorFrame|AccountData|"
    r"WorldFrame|MailInfo|MerchantFrame|LFGInfo|UIMacros|UIMacroOptions|ObjectEffect|"
    r"TradeSkillFrame|ClassTrainerFrame|PlayerName|DBCache|ScriptEvents|WorldText|"
    r"ContainerFrame|QuestFrame|WorldMap|SimpleTop|CursorItem|Common[ \\\\]Lightning|MapWeather|"
    r"CharacterModelBase|PortraitButton|NamePlateFrame|Minimap|MinimapFrame|LoadingScreen|"
    r"SpellVisuals|SoundInterface2\\w*|MapLowDetail|ChatFrame|Missile|"
    r"[A-Za-z]+_C"
)

# (category, compiled pattern, optional filter on the match)
CHECKS = [
    ("code address", re.compile(HEX), address_hit),
    ("address range", re.compile(r"\b0x00[0-9a-fA-F]{2,5}x{2,}\b"), None),
    ("disassembler name", re.compile(r"\b(?:thunk_)?(?:FUN|DAT|LAB|PTR|SUB)_[0-9a-fA-F]{6,8}\b"), None),
    ("decompiler file", re.compile(r"\b[0-9a-fA-F]{8}\.c\b"), None),
    ("decompiler variable",
     re.compile(r"\b(?:param_\d+|local_[0-9a-f]+|[a-z]{1,4}Var\d+|[a-z]Stack_[0-9a-f]+|extraout_\w+|unaff_\w+|in_EAX)\b"), None),
    ("tool or binary", re.compile(r"\b[Gg]hidra\b|\b[Dd]ecompil\w*|\b[Dd]isassembl\w*|\b[Ww]o[Ww]\.exe\b|\bIDA Pro\b|\bobjdump\b"), None),
    ("client class name", re.compile(r"\bCG(?!Float|Point|Rect|Size|Color|Image|Context|Path|Affine)[A-Z]\w+|\bCSimple\w+|\bCWorld\b|\bCWorld(?:Map)?::\w+|\bCMovement\b|\bCM2[A-Z]\w*|\bCMaterial\w+|\bCMap(?:Chunk|LowDetail)?\b|\bC(?:RibbonEmitter|Missile|Lightning|WaveManager|Effect|CharacterComponent|ClientEnvironment\w*|Instance_\w+|DetailDoodad\w*)\b|\b[A-Z][a-z]\w*_C\b(?!\.)"), None),
    ("client source file", re.compile(r"\b(?:" + CLIENT_SOURCE_FILES + r")\.(?:cpp|h)\b"), None),
    ("vtable slot", re.compile(r"\b(?:vtable|vfunc)\b[^.;\n]{0,12}\+(?:0x[0-9a-fA-F]+|\d+)"), None),
    ("client function name", re.compile(r"\b(?:Frame)?Script_[A-Z]\w+|\b(?:FUN|DAT)_[0-9a-fA-F]*x+\b"), None),
    ("client as reference",
     re.compile(r"\b[Tt]he (?:original|reference) client\b|\b[Aa]s 12340\b|\b12340(?:'s| does| has| keeps| says| raises| sends)\b|\bin 12340\b|\bthe 12340 (?:client|binary)\b"),
     None),
]


def load_allow():
    """Lines of `path-glob <TAB or spaces> regex  # reason`; regex `*` allows the whole file."""
    rules = []
    if not ALLOW_FILE.exists():
        return rules
    for raw in ALLOW_FILE.read_text(encoding="utf-8").splitlines():
        line = raw.split("  #", 1)[0].strip()
        if not line or line.startswith("#"):
            continue
        parts = line.split(None, 1)
        glob = parts[0]
        rx = parts[1] if len(parts) > 1 else "*"
        rules.append((glob, None if rx == "*" else re.compile(rx)))
    return rules


def allowed(rules, path, line):
    p = Path(path)
    for glob, rx in rules:
        if p.match(glob) or path == glob:
            if rx is None or rx.search(line):
                return True
    return False


def tracked_files():
    out = subprocess.run(["git", "-C", str(ROOT), "ls-files", "-z"], capture_output=True, check=True).stdout
    for name in out.decode("utf-8", "replace").split("\0"):
        if not name or name.startswith("extern/"):
            continue
        if Path(name).suffix.lower() in TEXT_SUFFIXES or Path(name).name in ("CMakeLists.txt", "Makefile"):
            yield name


def lines_of(path):
    try:
        text = (ROOT / path).read_bytes()
    except OSError:
        return []
    if b"\0" in text[:4096]:
        return []
    return text.decode("utf-8", "replace").splitlines()


def added_lines(since):
    """{path: [(lineno, text)]} for lines added since `since`, extern/ left out."""
    diff = subprocess.run(["git", "-C", str(ROOT), "diff", "-U0", "--no-color", "--ignore-submodules", since, "--"],
                          capture_output=True, check=True).stdout.decode("utf-8", "replace")
    result, path, ln = {}, None, 0
    for d in diff.splitlines():
        if d.startswith("+++ "):
            path = d[6:] if d.startswith("+++ b/") else None
            if path and path.startswith("extern/"):
                path = None
        elif d.startswith("@@"):
            ln = int(re.search(r"\+(\d+)", d).group(1))
        elif d.startswith("+") and path:
            result.setdefault(path, []).append((ln, d[1:]))
            ln += 1
    return result


def scan(items, rules):
    hits, kept = [], []
    for path, rows in items:
        for ln, text in rows:
            for cat, rx, keep in CHECKS:
                for m in rx.finditer(text):
                    if keep and not keep(m):
                        continue
                    target = kept if allowed(rules, path, text) else hits
                    target.append((path, ln, cat, m.group(0), text.strip()))
                    break
    return hits, kept


def main():
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--since", help="check only the lines added since this revision")
    ap.add_argument("--list", action="store_true", help="print the allowed hits too")
    args = ap.parse_args()
    rules = load_allow()
    if args.since:
        items = sorted(added_lines(args.since).items())
    else:
        items = ((p, list(enumerate(lines_of(p), 1))) for p in tracked_files())
    hits, kept = scan(items, rules)
    counts = {}
    for _, _, cat, _, _ in hits:
        counts[cat] = counts.get(cat, 0) + 1
    for path, ln, cat, tok, text in hits:
        print(f"{path}:{ln}: [{cat}] {tok}: {text[:160]}")
    if args.list and kept:
        print("\nallowed:")
        for path, ln, cat, tok, text in kept:
            print(f"  {path}:{ln}: [{cat}] {tok}")
    print(f"\n{len(hits)} reference(s) found, {len(kept)} allowed"
          + ("".join(f"\n  {c}: {n}" for c, n in sorted(counts.items())) if counts else ""))
    return 1 if hits else 0


if __name__ == "__main__":
    sys.exit(main())
