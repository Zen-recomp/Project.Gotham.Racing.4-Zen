#!/bin/bash
# Checks a tree before it is published: nothing made from the game, nothing personal, nothing broken.
#   tools/release_check.sh <word list> [<folder, default: this repository>]
# The word list is a private file OUTSIDE the tree: names, user names, machine names and the like that must not appear,
# one per line, in any letter case ("#" starts a comment). Forks: write your own. Exit code 1 = do not publish.
set -euo pipefail
[ $# -ge 1 ] && [ -f "$1" ] || { echo "usage: tools/release_check.sh <word list> [<folder>]" >&2; exit 2; }
TREE="${2:-$(cd "$(dirname "$0")/.." && pwd)}"
PY=python3; if command -v py >/dev/null 2>&1; then PY=py; fi
exec "$PY" -I - "$1" "$TREE" <<'PYTHON'
import os, re, struct, subprocess, sys
from pathlib import Path

words_file, root = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
if root in words_file.parents:
    sys.exit("the word list must be outside the tree")
words = [w.strip().lower() for w in words_file.read_text(encoding="utf-8").splitlines()]
words = [w for w in words if w and not w.startswith("#")]
if not words:
    sys.exit("the word list is empty")
found = []


def bad(where, what):
    found.append(f"{where}: {what}")


def git(*args):
    return subprocess.run(["git", "-C", str(root), *args], capture_output=True, text=True, encoding="utf-8", check=True).stdout


modes = {}
if (root / ".git").exists():
    for line in git("ls-files", "-s").splitlines():
        info, name = line.split("\t", 1)
        modes[name] = info.split()[0]
    files = sorted(modes)
    for name in git("ls-files", "-o", "--exclude-standard").splitlines():
        bad(name, "in the folder but not in git")
    if git("status", "--porcelain", "-uno").strip():
        bad("git", "uncommitted changes")
else:
    files = sorted(p.relative_to(root).as_posix() for p in root.rglob("*") if p.is_file())
known = set(files)

# Patterns are put together from pieces, so that this file does not find itself.
NOREPLY = r"(?:[\w.+-]*@users\.noreply\." + r"github\.com|noreply@anthropic\.com)"
MAIL = re.compile(r"(?<![\w.+-])[\w.+-]{1,64}@[\w-]{1,63}(?:\.[\w-]{1,63})*\.[a-z]{2,}", re.I)
PERSONAL = {
    "home folder": re.compile(r"(?:/Users/|/home/|[A-Z]:[\\/]+Users[\\/]+)(?!Shared\b|example)[A-Za-z0-9_.-]+"),
    "time zone": re.compile(r"\+05" + r":?30\b"),
    "tailnet": re.compile(r"\.ts" + r"\.net\b|tail" + r"scale", re.I),
    "secret": re.compile("|".join([
        r"\bgh[pousr]_[A-Za-z0-9]{20,}", "github" + r"_pat_\w{20,}", r"\bsk-[A-Za-z0-9_-]{20,}", r"\bAKIA[0-9A-Z]{16}\b",
        r"\bxox[abpr]-\w+", "BEGIN [A-Z ]*PRIVATE" + " KEY"])),
    "address": re.compile(r"(?<![\d.])(?:10|192\.168|172\.(?:1[6-9]|2\d|3[01])|100\.(?:6[4-9]|[7-9]\d|1[01]\d|12[0-7]))(?:\.\d{1,3}){2,3}(?![\d.])"),
}
GAME_NAMES = re.compile(
    r"(^|/)(generated|assets|disc|out|work|logs|agents|pgr4_update2|dlc|4D5307F9|rexglue-mac|ffmpeg-mac|__pycache__)/"
    r"|\.(xexp?|x?iso|god|pak|dds|xma|wmv|bik|xui|xzp|pgr4cap|gputrace|metallib|metalar|air|app|dylib|a|o|obj|exe|dll|pch|profraw|"
    r"log|live|ips|dmp|zip|7z|rar|dmg|pem|key|p12)(/|$)"
    r"|(^|/)(vertex_layouts\.txt|pgr4_pipelines\.bin|settings\.ini|Pgr4TitleUpdate\.bin|script_pad\.txt|STATUS\.md|CLAUDE\.md|\.env.*|\.DS_Store"
    r"|pgr4_(recomp|funcs|init|register|config|pch)[\w.]*)$", re.I)
MAGIC = {b"XEX2": "Xbox program", b"XEX1": "Xbox program", b"MZ": "Windows program", b"\xcf\xfa\xed\xfe": "Mac program",
         b"\xca\xfe\xba\xbe": "Mac program", b"\x7fELF": "Linux program", b"DDS ": "texture", b"PGR4HDP1": "texture pack",
         b"MTLB": "Metal library", b"BC\xc0\xde": "LLVM code", b"PK\x03\x04": "archive", b"PGRC": "pipeline cache",
         b"CON ": "Xbox package", b"LIVE": "Xbox package", b"PIRS": "Xbox package"}
BINARY = {".png", ".icns"}  # other binaries: only the two named below
GENERATED = re.compile(r"^\s*(?:ctx\.)?(?:r|f|v|cr)\d+\.(?:[us](?:8|16|32|64)|f64|compare\w*)\b.*;\s*$|REX_FUNC\(\s*(?:sub|fn|__imp__)_[0-9A-F]{8}", re.M)
SHADER = re.compile(r"\bvertex_layouts\b.*[0-9a-f]{16}( [0-9a-f]+:[0-9a-f]{8}){2}|^[0-9a-f]{16}( [0-9a-f]+:[0-9a-f]{8})+$", re.M)
# Swift macros need a plug-in that comes only with Xcode, not with the Command Line Tools.
MACROS = re.compile(r"@(?:State|Observable|Bindable|Entry|Animatable|Model|Previewable|Query)\b|#(?:Preview|Predicate|Expression|expect|require)\b")
SWIFT_SKIP = re.compile(r'//[^\n]*|/\*.*?\*/|"""(?:\\.|.)*?"""|"(?:\\.|[^"\\\n])*"', re.S)
PRIVATE_PLACE = re.compile(r"\bagents/|\bSTATUS\.md\b|\bwork/")


def anchors(text):
    names = set()
    for title in re.findall(r"^ {0,3}(?:> ?)?#{1,6} +(.+?) *$", re.sub(r"```.*?```", "", text, flags=re.S), re.M):
        plain = re.sub(r"[*`]|<[^>]*>|\[([^\]]*)\]\([^)]*\)", lambda m: m[1] or "", title).lower()
        names.add(re.sub(r"[^\w\- ]", "", plain).replace(" ", "-"))
    return names


def check_links(name, text):
    plain = re.sub(r"```.*?```|`[^`\n]*`", "", text, flags=re.S)
    links = re.findall(r"\]\(<?([^)\s>]+)", plain) + re.findall(r'(?:src|href|srcset)="([^"]+)"', plain)
    for link in links:
        if re.match(r"[a-z]+:", link):
            continue
        path, _, part = link.partition("#")
        target = os.path.normpath(os.path.join(os.path.dirname(name), path)).replace("\\", "/") if path else name
        if target not in known and not any(k.startswith(target + "/") for k in known):
            bad(name, f"broken link {link}")
        elif part and target in known and part not in anchors((root / target).read_text(encoding="utf-8")):
            bad(name, f"no heading for {link}")


def check_png(name, data):
    at = 8
    while at + 8 <= len(data):
        size, kind = struct.unpack(">I4s", data[at:at + 8])
        if kind in (b"tEXt", b"iTXt", b"zTXt", b"eXIf", b"tIME"):
            bad(name, f"picture with a {kind.decode()} note")
        at += size + 12


for name in files:
    path = root / name
    if path.is_symlink():
        bad(name, "a link")
        continue
    data = path.read_bytes()
    if GAME_NAMES.search(name):
        bad(name, "this kind of file is never published")
    if len(data) > 20_000_000:
        bad(name, f"{len(data) // 1_000_000} MB, more than 20")
        continue
    for magic, what in MAGIC.items():
        if data.startswith(magic) and (magic != b"MZ" or b"\0" in data):
            bad(name, what)
    raw = data.decode("latin-1")
    low, low_name = raw.lower(), name.lower()
    for number, word in enumerate(words, 1):
        w = word.encode("utf-8").decode("latin-1")
        if w in low or w in low_name:  # the word itself is not printed
            bad(f"{name}:{raw[:low.index(w)].count(chr(10)) + 1}" if w in low else name, f"private word (line {number} of the list, without comments)")
    for what, pattern in PERSONAL.items():
        m = pattern.search(raw)
        if m:
            bad(f"{name}:{raw[:m.start()].count(chr(10)) + 1}", what)
    ext = path.suffix.lower()
    if name == "mac/data/shader_list.bin":
        # Header, then records of fixed size (hashes, options, blend state): no room for shader code.
        ok = len(data) >= 32 and data[:4] == b"PGSL"
        if ok:
            shaders, pipelines, desc = struct.unpack("<3I", data[12:24])
            ok = desc == 96 and len(data) == 32 + 90 * shaders + 104 * pipelines
        if not ok:
            bad(name, "not a plain shader list")
        continue
    if name == "pgo/pgr4.profdata":
        if data[:8] != b"\xfflprofi\x81":
            bad(name, "not an indexed LLVM profile")
        continue
    if ext in BINARY:
        if ext == ".png":
            check_png(name, data)
        continue
    try:
        text = data.decode("utf-8")
    except UnicodeDecodeError:
        text = None
    if text is None or "\0" in text:
        bad(name, "unknown binary file")
        continue
    if not name.startswith("LICENSES/"):  # other people's licences keep their addresses
        for m in MAIL.finditer(text):
            if not re.fullmatch(NOREPLY + r"|.*@example\.(?:com|org|net)", m[0], re.I):  # example.*: reserved names
                bad(f"{name}:{text[:m.start()].count(chr(10)) + 1}", "e-mail address")
    if len(GENERATED.findall(text)) >= 20:
        bad(name, "looks like generated code of the game")
    if SHADER.search(text):
        bad(name, "shader words")
    if ext == ".swift":
        code = SWIFT_SKIP.sub(lambda m: "\n" * m[0].count("\n"), text)
        for m in MACROS.finditer(code):
            bad(f"{name}:{code[:m.start()].count(chr(10)) + 1}", f"{m[0]} needs Xcode")
    if ext == ".md":
        check_links(name, text)
    if name not in (".gitignore", "tools/release_check.sh"):
        m = PRIVATE_PLACE.search(text)
        if m:
            bad(f"{name}:{text[:m.start()].count(chr(10)) + 1}", f"names {m[0]}, which is not published")
    if ext in (".sh", ".command"):
        if "\r" in text:
            bad(name, "Windows line ends")
        if not text.startswith("#!/bin/bash\n"):
            bad(name, "no #!/bin/bash")
        if modes and modes[name] != "100755":
            bad(name, "not executable in git")

# Every quoted #include must be published too, or come from the SDK or the generated code.
places = ["", "pgr4", "pgr4/src", "render", "render/metal", "render/metal/core"]
for name in files:
    if not re.search(r"\.(cpp|h|mm|inc)$", name):
        continue
    for inc in re.findall(r'^\s*#\s*(?:include|import)\s+"([^"]+)"', (root / name).read_text(encoding="utf-8", errors="replace"), re.M):
        tries = [os.path.normpath(os.path.join(p, inc)).replace("\\", "/") for p in [os.path.dirname(name), *places]]
        if not any(t in known for t in tries) and not inc.startswith(("generated/", "pgr4_", "rex/")):
            bad(name, f"includes {inc}, which is missing")
for need in ("README.md", "LICENSE", "WHATS_NEW.md", "quick-install.sh", "Install.command", "mac/Makefile", "mac/setup.sh", "mac/ffmpeg.sh", "mac/update.sh",
             "mac/data/shader_list.bin", "pgo/pgr4.profdata", "pgo/pgr4_update2.proftext", "pgr4/update2.map", "tools/update2_sources.py",
             "mac/launcher/xiso.cpp", "mac/launcher/dlc.cpp"):
    if need not in known:
        bad(need, "missing")

if modes:
    for line in git("log", "--all", "--format=%h%x09%an%x09%ae%x09%ai%x09%cn%x09%ce%x09%ci").splitlines():
        sha, an, ae, ad, cn, ce, cd = line.split("\t")
        for mail in (ae, ce):
            if not re.fullmatch(NOREPLY, mail, re.I) and mail.lower() != "noreply@" + "github.com":
                bad(f"commit {sha}", "personal e-mail address")
        for date in (ad, cd):
            if not date.endswith("+0000"):
                bad(f"commit {sha}", "not in UTC")
    log = git("log", "--all", "--format=%an %cn %B").lower()
    for number, word in enumerate(words, 1):
        if word in log:
            bad("git log", f"private word (line {number} of the list, without comments)")

for line in found:
    print("FOUND", line)
print(f"release_check: {len(files)} files, " + (f"{len(found)} findings, DO NOT PUBLISH" if found else "clean"))
sys.exit(1 if found else 0)
PYTHON
