"""Test xiso with small made-up images, good and damaged.  usage: python3 -I test_xiso.py <xiso program>"""
import os
import struct
import subprocess
import sys
import tempfile

SECTOR = 2048
MAGIC = b"MICROSOFT*XBOX*MEDIA"


def entry(name, start, size, attr=0x80, left=0, right=0):
    e = struct.pack("<HHIIBB", left, right, start, size, attr, len(name)) + name
    return e + b"\xff" * (-len(e) % 4)


def image(root, extra=(), size=60, root_size=None):
    """root: bytes of the top folder's table (sector 40); extra: (sector, bytes)"""
    data = bytearray(size * SECTOR)
    head = MAGIC + struct.pack("<II", 40, SECTOR if root_size is None else root_size)
    data[32 * SECTOR:32 * SECTOR + len(head)] = head
    data[33 * SECTOR - 20:33 * SECTOR] = MAGIC
    for sector, content in [(40, root + b"\xff" * (SECTOR - len(root))), *extra]:
        data[sector * SECTOR:sector * SECTOR + len(content)] = content
    return bytes(data)


XEX = b"XEX2" + bytes(range(256)) * 10
first = len(entry(b"default.xex", 0, 0)) // 4
second = first + len(entry(b"Sub", 0, 0)) // 4
good_root = (entry(b"default.xex", 44, len(XEX), right=first) + entry(b"Sub", 42, SECTOR, 0x10, right=second)
             + entry(b"empty.bin", 0, 0))
sub = (42, entry(b"a.txt", 46, 5) + b"\xff" * 100)
files = [sub, (44, XEX), (46, b"hello")]
good = image(good_root, files)


def one(*args, **kw):
    return image(entry(*args, **kw), [(44, XEX)])


bad = {
    "cut short": good[:44 * SECTOR + 100],
    "no image": b"\0" * 100 * SECTOR,
    "empty file": b"",
    "second mark missing": good[:33 * SECTOR - 20] + b"\0" * 20 + good[33 * SECTOR:],
    "file outside": one(b"default.xex", 0xFFFFFFF0, 100),
    "file too long": one(b"default.xex", 44, 0xFFFFFFFF),
    "loop in the tree": one(b"default.xex", 44, 10, right=first) [:40 * SECTOR] + (
        entry(b"default.xex", 44, 10, right=first) + entry(b"b", 44, 1, right=first)).ljust(SECTOR, b"\xff") + good[41 * SECTOR:],
    "tree outside": one(b"default.xex", 44, 10, right=0xFFF0),
    "folder in itself": image(entry(b"default.xex", 44, 10, right=first) + entry(b"Sub", 40, SECTOR, 0x10), files),
    "table outside": image(good_root, files, root_size=15 << 20),
    "table huge": image(good_root, files, root_size=0xFFFFFFFF),
    "path in name": one(b"../default.xex", 44, 10),
    "dots": image(entry(b"default.xex", 44, 10, right=first) + entry(b"..", 42, SECTOR, 0x10), files),
    "same name": image(entry(b"default.xex", 44, 10, right=first) + entry(b"DEFAULT.xex", 44, 10), files),
    "no name": one(b"", 44, 10),
    "no default.xex": one(b"other.xex", 44, 10),
}


def run(data, *more, keep=None):
    with tempfile.TemporaryDirectory() as d:
        iso, out = os.path.join(d, "t.iso"), os.path.join(d, "out")
        with open(iso, "wb") as f:
            f.write(data)
        if keep:
            os.mkdir(out)
            open(os.path.join(out, keep), "w").close()
        p = subprocess.run([sys.argv[1], iso, out, *more], capture_output=True, text=True, timeout=60)
        found = {}
        for folder, _, names in os.walk(out):
            for n in names:
                path = os.path.join(folder, n)
                with open(path, "rb") as f:
                    found[os.path.relpath(path, out).replace("\\", "/")] = f.read()
        return p.returncode, p.stdout.strip(), found


code, text, found = run(good)
assert code == 0 and found == {"default.xex": XEX, "Sub/a.txt": b"hello", "empty.bin": b""}, (code, text, found.keys())
shifted = run(b"\0" * 0x2080000 + good)
assert shifted[0] == 0 and shifted[2] == found, shifted[:2]
code, text, found = run(good, "default.xex")
assert code == 0 and found == {"default.xex": XEX}, (code, text)
code, text, found = run(good, keep="mine.txt")
assert code == 1 and list(found) == ["mine.txt"], (code, text)
for name, data in bad.items():
    code, text, found = run(data)
    assert code == 1 and text.startswith("error ") and not found, (name, code, text)
    print(f"{name:22} {text}")
print("ok:", len(bad) + 4, "cases")
