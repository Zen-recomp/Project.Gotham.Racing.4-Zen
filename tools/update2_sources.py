#!/usr/bin/env python3
"""Makes the sources for the game with title update 2 from the sources for the disc.
usage: update2_sources.py <pgr4 folder> <new folder beside it>
The same functions are in other places there: pgr4/update2.map. Only files that change are written."""
import os
import re
import sys

ADDRESS = re.compile(r"(0x|sub_|D3D_FN\(|PGR4_HOOK\()(82[0-9A-Fa-f]{6})(?![0-9A-Fa-f])")
# The number of pieces of a step is in another register there.
REGISTERS = [("pgr4/frame_time.toml", 'name = "Pgr4TimeWalk"\nregisters = ["r11"]', 'name = "Pgr4TimeWalk"\nregisters = ["r29"]')]


def main(source, out):
    places = dict(line.split() for line in open(os.path.join(source, "update2.map"), encoding="utf-8") if line[0] != "#")

    def move(match):
        place = match[2].upper()
        if place not in places:
            sys.exit(f"ERROR: {name}: no place for {place} in update2.map")
        return match[1] + places[place]

    made = set()
    for folder, subfolders, files in os.walk(source):
        here = os.path.relpath(folder, source)
        if here == ".":
            subfolders[:] = ["src"]
        for file in files:
            if here == "." and not file.endswith((".toml", ".txt", ".json")):
                continue
            name = os.path.normpath(os.path.join(here, file)).replace(os.sep, "/")
            with open(os.path.join(folder, file), encoding="utf-8", newline="") as f:
                text = f.read().replace("\r\n", "\n")
            text = ADDRESS.sub(move, text)
            for where, old, new in REGISTERS:
                if where == "pgr4/" + name:
                    if old not in text:
                        sys.exit(f"ERROR: {name} has changed: {old!r} is missing")
                    text = text.replace(old, new)
            target = os.path.join(out, name)
            made.add(os.path.normpath(target))
            if os.path.exists(target):
                with open(target, encoding="utf-8", newline="") as f:
                    if f.read() == text:
                        continue
            os.makedirs(os.path.dirname(target), exist_ok=True)
            with open(target, "w", encoding="utf-8", newline="") as f:
                f.write(text)
    for file in os.listdir(os.path.join(out, "src")):
        path = os.path.normpath(os.path.join(out, "src", file))
        if path not in made:
            os.remove(path)


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main(sys.argv[1], sys.argv[2])
