"""Rewrite ReXGlue-generated lwarx/ldarx/stwcx./stdcx. code to use rex_resv (ABA-safe).

Run after `rexglue codegen`. Idempotent. usage: py -I patch_reservations.py <generated dir> <rex_resv.h path>
"""
import hashlib
import json
import os
import pathlib
import re
import sys

if os.environ.get("PGR4_NO_RESV") == "1":
    print("PGR4_NO_RESV=1: leaving ReXGlue's plain-CAS reservations (experiment)")
    sys.exit(0)

gen_dir = pathlib.Path(sys.argv[1])
header = pathlib.Path(sys.argv[2]).resolve().as_posix()

# With reserved_as_local the reservation is a local variable, otherwise a field of ctx.
LOAD = re.compile(r"((?:ctx\.)?)\breserved\.u(32|64) = \*\(u\2\*\)REX_RAW_ADDR\(ea\);")
STORE = re.compile(
    r"reinterpret_cast<std::atomic<u(32|64)>\*>\(REX_RAW_ADDR\(ea\)\)->compare_exchange_strong\("
    r"((?:ctx\.)?reserved)\.u\1, (__builtin_bswap\1\([^)]*\)), std::memory_order_acq_rel, std::memory_order_acquire\);")

total_l = total_s = left = 0
for pch in gen_dir.rglob("*_pch.h"):
    text = pch.read_text(encoding="utf-8")
    inc = f'#include "{header}"'
    if inc not in text:
        pch.write_text(text + f"\n// ABA-safe reservations (pgr4)\n{inc}\n", encoding="utf-8")

for f in gen_dir.rglob("*.cpp"):
    text = f.read_text(encoding="utf-8")
    text, nl = LOAD.subn(lambda m: f"{m[1]}reserved.u{m[2]} = rex_resv::Load<u{m[2]}>(ea, REX_RAW_ADDR(ea));", text)
    text, ns = STORE.subn(
        lambda m: f"rex_resv::Store<u{m[1]}>(ea, REX_RAW_ADDR(ea), {m[2]}.u{m[1]}, {m[3]});", text)
    left += len(re.findall(r"compare_exchange_strong\((?:ctx\.)?reserved|\breserved\.u\d+ = \*", text))
    if nl or ns:
        f.write_text(text, encoding="utf-8")
        total_l += nl
        total_s += ns
print(f"reserved loads patched: {total_l}, conditional stores patched: {total_s}")
if left:
    sys.exit(f"{left} reservations were not patched: the generated code has changed, fix LOAD and STORE")

# Codegen writes every file again. Give those with the same contents as last time their old date, so
# make compiles only what changed.
record = gen_dir / "contents.json"
before = json.loads(record.read_text()) if record.exists() else {}
now, changed = {}, 0
for f in sorted(gen_dir.rglob("*.cpp")) + sorted(gen_dir.rglob("*.h")):
    name, digest = f.relative_to(gen_dir).as_posix(), hashlib.sha256(f.read_bytes()).hexdigest()
    old = before.get(name)
    if old and old[0] == digest:
        os.utime(f, ns=(old[1], old[1]))
    else:
        changed += 1
    now[name] = [digest, f.stat().st_mtime_ns]
record.write_text(json.dumps(now))
print(f"files changed: {changed} of {len(now)}")
