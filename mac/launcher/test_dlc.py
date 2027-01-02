"""Test dlc with small made-up packages.  usage: python3 -I test_dlc.py <dlc program> [<folder with real packages>]
With a folder: every package below it is also read by this script itself, and added to a temporary folder."""
import hashlib
import os
import struct
import subprocess
import sys
import tempfile

GAME = 0x4D5307F9


def package(name="Pack", magic=b"LIVE", kind=2, title=GAME, content=b"x" * 0x3000, key=1, volume=0, cut=0, language=0):
    h = bytearray(0xB000)
    h[0:4] = magic
    h[0x32C:0x340] = hashlib.sha1(bytes([key])).digest()
    struct.pack_into(">II", h, 0x340, 0xAD0E, kind)
    struct.pack_into(">Q", h, 0x34C, len(content))
    struct.pack_into(">I", h, 0x360, title)
    struct.pack_into(">I", h, 0x3A9, volume)
    text = name.encode("utf-16-be")
    h[0x411 + 0x100 * language:0x411 + 0x100 * language + len(text)] = text
    data = bytes(h) + content
    return data[:len(data) - cut]


def file_name(key=1, title=GAME):
    return hashlib.sha1(bytes([key])).hexdigest().upper() + "%02X" % (title >> 24)


def run(*args):
    p = subprocess.run([sys.argv[1], *args], capture_output=True, timeout=600)
    lines = [line.split("\t") for line in p.stdout.decode("utf-8").replace("\r", "").splitlines()]
    return p.returncode, lines


def words(lines, *kinds):
    return [line for line in lines if line[0] in kinds]


def write(folder, path, data):
    path = os.path.join(folder, path)
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "wb") as f:
        f.write(data)
    return path


def made_up():
    with tempfile.TemporaryDirectory() as d:
        source, dlc = os.path.join(d, "it's mine"), os.path.join(d, "data", "DLC")
        assert run("list", dlc) == (0, []), "no folder yet"
        write(source, "A/4D5307F9/00000002/one", package("First Pack", key=1))
        write(source, "B/deep/er/two", package("Zweites Päckchen \U0001F525", magic=b"PIRS", key=2))
        write(source, "B/two again", package("Zweites Päckchen \U0001F525", magic=b"PIRS", key=2))
        write(source, "C/three", package("Tab\tand\nline", magic=b"CON ", key=3, language=3))
        write(source, "C/no name", package("", key=4))
        write(source, "C/full name", package("N" * 128, key=5))
        write(source, "D/avatar", package("Shirt", kind=0x9000, key=6))
        write(source, "D/elsewhere", package("Other", title=0x12345678, key=7))
        write(source, "D/TU_1", package("Title Update", kind=0xB0000, key=13))
        write(source, "D/short", package("Short", key=8, cut=1))
        write(source, "D/huge", package("Huge", key=9)[:0x34C] + b"\xff" * 8 + package("Huge", key=9)[0x354:])
        write(source, "D/parts", package("Parts", key=10, volume=1))
        write(source, "D/.hidden", package("Hidden", key=11))
        write(source, "D/header only", package("Tiny", key=12)[:0x500])
        write(source, "D/empty", b"")
        write(source, "D/text.txt", b"LIVE is a word")
        code, lines = run("add", dlc, source)
        assert code == 0, lines
        names = {"First Pack", "Zweites Päckchen \U0001F525", "Tab and line", "no name", "N" * 128}
        assert {x[1] for x in words(lines, "added")} == names and len(words(lines, "added")) == 5, lines
        assert {tuple(x[1:]) for x in words(lines, "refused")} == {
            ("short", "the file is not complete"), ("huge", "the file is not complete"),
            ("parts", "this kind of package is not supported")}, lines
        assert words(lines, "other") == [["other", "1"]] and words(lines, "foreign") == [["foreign", "1"]], lines
        assert words(lines, "update") == [["update", "TU_1"]], lines
        size = 0xB000 + 0x3000
        assert words(lines, "total") == [["total", str(5 * size)]] and words(lines, "copied")[-1] == ["copied", str(5 * size)], lines
        assert sorted(os.listdir(dlc)) == sorted(file_name(k) for k in (1, 2, 3, 4, 5)), os.listdir(dlc)
        code, lines = run("list", dlc)
        assert code == 0 and all(x[:3] == ["pack", str(size), "ok"] for x in lines), lines
        assert {x[4] for x in lines} == names - {"no name"} | {file_name(4)}, lines
        # Again: nothing is copied twice, also when the picked folder holds the DLC folder itself.
        code, lines = run("add", dlc, source, d)
        assert code == 0 and len(words(lines, "already")) == 5 and not words(lines, "added"), lines
        # A copy that is damaged is replaced; a package the player put there by hand is found below a folder too.
        write(dlc, file_name(1), package("First Pack", key=1, cut=9))
        write(dlc, "by hand/x", package("By Hand", key=20))
        write(dlc, "." + file_name(9) + ".part", b"LIVE left over")
        write(dlc, ".mine.part", b"stays")
        code, lines = run("list", dlc)
        assert ["pack", str(size - 9), "incomplete", file_name(1), "First Pack"] in lines, lines
        assert ["pack", str(size), "ok", "by hand/x", "By Hand"] in lines, lines
        code, lines = run("add", dlc, os.path.join(source, "A"), write(source, "E/same", package("By Hand", key=20)))
        assert words(lines, "added") == [["added", "First Pack"]] and words(lines, "already") == [["already", "By Hand"]], lines
        with open(os.path.join(dlc, file_name(1)), "rb") as f:
            assert f.read() == package("First Pack", key=1)
        code, lines = run("add", dlc, os.path.join(source, "D/text.txt"), os.path.join(source, "gone"))
        assert code == 0 and [x[0] for x in lines] == ["refused", "refused"], lines
        code, lines = run("add", write(d, "a file", b"x"), os.path.join(source, "A"))
        assert code == 1 and lines[-1][0] == "error", (code, lines)
        assert run()[0] == 2 and run("add", dlc)[0] == 2
        assert [n for n in os.listdir(dlc) if n.startswith(".")] == [".mine.part"]
    print("ok: made-up packages")


def block_package(files, kind=0xB0000, title=GAME):
    """A title update with one table for each 170 blocks, the way the console stores it. files: {name: data}"""
    blocks, entries, follow = [b""], b"", {}
    for name, data in files.items():
        first, count = len(blocks), (len(data) + 0xFFF) // 0x1000
        for i in range(count):
            follow[first + i] = first + i + 1 if i + 1 < count else 0xFFFFFF
            blocks.append(data[i * 0x1000:(i + 1) * 0x1000].ljust(0x1000, b"\0"))
        entry = bytearray(64)
        entry[:len(name)] = name.encode()
        entry[0x28] = len(name) | 0x40
        entry[0x29:0x2C] = entry[0x2C:0x2F] = count.to_bytes(3, "little")
        entry[0x2F:0x32] = first.to_bytes(3, "little")
        struct.pack_into(">HI", entry, 0x32, 0xFFFF, len(data))
        entries += entry
    blocks[0], follow[0] = entries.ljust(0x1000, b"\0"), 0xFFFFFF
    body = b""
    for start in range(0, len(blocks), 170):
        part = range(start, min(start + 170, len(blocks)))
        if start == 170:
            body += bytes(0x1000)  # the table of the tables
        body += b"".join(bytes(20) + b"\x80" + follow[n].to_bytes(3, "big") for n in part).ljust(0x1000, b"\0")
        body += b"".join(blocks[n] for n in part)
    head = bytearray(package("Title Update", kind=kind, title=title, content=b"")[:0xB000])
    struct.pack_into(">Q", head, 0x34C, len(body))
    head[0x37B] = 1
    struct.pack_into("<H", head, 0x37C, 1)
    head[0x37E:0x381] = bytes(3)
    return bytes(head) + body


def updates():
    one, two = os.urandom(700001), os.urandom(900001)
    wanted = f"default.xexp={hashlib.sha256(one).hexdigest()},Data.bin={hashlib.sha256(two).hexdigest()}"
    with tempfile.TemporaryDirectory() as d:
        def check(good, name, *args):
            out = os.path.join(d, "out " + name)
            code, lines = run("update", out, wanted, *args)
            assert (code == 0) == good, (name, code, lines)
            assert sorted(os.listdir(out) if os.path.isdir(out) else []) == (["Data.bin", "default.xexp"] if good else []), name
            if good:
                with open(os.path.join(out, "default.xexp"), "rb") as f, open(os.path.join(out, "Data.bin"), "rb") as g:
                    assert f.read() == one and g.read() == two, name
        whole = block_package({"default.xexp": one, "Data.bin": two, "other.xexp": b"x" * 5000})
        check(True, "package", write(d, "a/tu", whole))
        check(True, "folder", os.path.join(d, "a"))
        write(d, "b/Default.XEXP", one)
        check(False, "one of two", os.path.join(d, "b/Default.XEXP"))
        write(d, "b/data.BIN", two)
        check(True, "loose files", os.path.join(d, "b/Default.XEXP"))
        check(False, "cut", write(d, "c/tu", whole[:-0x3000]))
        check(False, "another", write(d, "d/tu", block_package({"default.xexp": two, "Data.bin": one})))
        check(False, "another game", write(d, "e/tu", block_package({"default.xexp": one, "Data.bin": two}, title=0x12345678)))
        check(False, "no update", write(d, "f/tu", package("Pack")))
        check(False, "not there", os.path.join(d, "gone"))
        check(True, "the good one of many", os.path.join(d, "c"), os.path.join(d, "d"), os.path.join(d, "a"))
    print("ok: title updates")


def digest(path):
    with open(path, "rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest() if hasattr(hashlib, "file_digest") else hashlib.sha256(f.read()).hexdigest()


def real(folder):
    want, other = {}, 0
    for place, _, names in os.walk(folder):
        for name in names:
            path = os.path.join(place, name)
            with open(path, "rb") as f:
                h = f.read(0xB000)
            if h[:4] not in (b"LIVE", b"PIRS", b"CON ") or struct.unpack_from(">I", h, 0x360)[0] != GAME:
                continue
            if struct.unpack_from(">I", h, 0x344)[0] != 2:
                other += 1
                continue
            want[name] = (h[0x411:0x511].decode("utf-16-be").split("\0")[0], os.path.getsize(path), path)
    with tempfile.TemporaryDirectory() as d:
        code, lines = run("add", d, folder)
        assert code == 0 and not words(lines, "refused", "foreign"), lines
        assert sorted(x[1] for x in words(lines, "added")) == sorted(w[0] for w in want.values()), lines
        assert words(lines, "other") == ([["other", str(other)]] if other else []), lines
        code, lines = run("list", d)
        assert {(x[3], x[4], int(x[1]), x[2]) for x in lines} == {(k, w[0], w[1], "ok") for k, w in want.items()}, lines
        for name, w in want.items():
            assert digest(os.path.join(d, name)) == digest(w[2]), name
        for x in lines:
            print(f"  {int(x[1]) / 1e6:8.1f} MB  {x[4]}")
    print(f"ok: {len(want)} real packages, {other} others left out")


made_up()
updates()
if len(sys.argv) > 2:
    real(sys.argv[2])
