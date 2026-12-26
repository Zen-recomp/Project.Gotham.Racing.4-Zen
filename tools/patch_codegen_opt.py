"""Safe post-codegen optimizations for ReXGlue-generated PGR4 C++ code.

Run after `rexglue codegen` and before `patch_reservations.py`. Idempotent.
Usage: py -I patch_codegen_opt.py <generated dir>

Independently switchable optimizations (all default ON = 1):
  -DPGR4_OPT_STACK=0        : keep `volatile` on REX_STACK_LOAD_U* / REX_STACK_STORE_U*
  -DPGR4_OPT_FLUSH=0        : keep dead ctx.fpscr flush-mode checks and msr fpcr writes
  -DPGR4_OPT_PHYS_BASE=0    : compute REX_PHYS_HOST_OFFSET on (reg + imm) per access instead of base reg
  -DPGR4_OPT_DIRECT_CALLS=0 : keep weak,noinline Mac thunks on unhooked functions
  PGR4_OPT_REG_TABLE=0      : (env at codegen) keep 34k-call pgr4_RegisterFunctions instead of static table

Set PGR4_NO_CODEGEN_OPT=1 in the environment at codegen time to skip patching completely.
"""
import os
import pathlib
import re
import sys

if os.environ.get("PGR4_NO_CODEGEN_OPT") == "1":
    print("PGR4_NO_CODEGEN_OPT=1: leaving generated code unpatched")
    sys.exit(0)

if len(sys.argv) < 2:
    sys.exit("usage: patch_codegen_opt.py <generated dir>")

gen_dir = pathlib.Path(sys.argv[1])
src_dir = gen_dir.parent / "src"
MARKER_BEGIN = "// PGR4_CODEGEN_OPT_BEGIN"
MARKER_END = "// PGR4_CODEGEN_OPT_END"

PCH_SNIPPET = """
// PGR4_CODEGEN_OPT_BEGIN
#ifndef PGR4_OPT_STACK
#define PGR4_OPT_STACK 1
#endif
#ifndef PGR4_OPT_FLUSH
#define PGR4_OPT_FLUSH 1
#endif
#ifndef PGR4_OPT_PHYS_BASE
#define PGR4_OPT_PHYS_BASE 1
#endif
#ifndef PGR4_OPT_DIRECT_CALLS
#define PGR4_OPT_DIRECT_CALLS 1
#endif

#if PGR4_OPT_STACK
#include <cstring>
namespace pgr4_codegen_opt {
template <typename T>
inline T LoadStack(const void* p) noexcept {
  T v;
  std::memcpy(&v, p, sizeof(T));
  return v;
}
template <typename T>
inline void StoreStack(void* p, T v) noexcept {
  std::memcpy(p, &v, sizeof(T));
}
}  // namespace pgr4_codegen_opt
#undef REX_STACK_LOAD_U8
#undef REX_STACK_LOAD_U16
#undef REX_STACK_LOAD_U32
#undef REX_STACK_LOAD_U64
#undef REX_STACK_STORE_U8
#undef REX_STACK_STORE_U16
#undef REX_STACK_STORE_U32
#undef REX_STACK_STORE_U64
#define REX_STACK_LOAD_U8(x) (pgr4_codegen_opt::LoadStack<u8>(REX_STACK_ADDR(x)))
#define REX_STACK_LOAD_U16(x) __builtin_bswap16(pgr4_codegen_opt::LoadStack<u16>(REX_STACK_ADDR(x)))
#define REX_STACK_LOAD_U32(x) __builtin_bswap32(pgr4_codegen_opt::LoadStack<u32>(REX_STACK_ADDR(x)))
#define REX_STACK_LOAD_U64(x) __builtin_bswap64(pgr4_codegen_opt::LoadStack<u64>(REX_STACK_ADDR(x)))
#define REX_STACK_STORE_U8(x, y) (pgr4_codegen_opt::StoreStack<u8>(REX_STACK_ADDR(x), static_cast<u8>(y)))
#define REX_STACK_STORE_U16(x, y) (pgr4_codegen_opt::StoreStack<u16>(REX_STACK_ADDR(x), __builtin_bswap16(static_cast<u16>(y))))
#define REX_STACK_STORE_U32(x, y) (pgr4_codegen_opt::StoreStack<u32>(REX_STACK_ADDR(x), __builtin_bswap32(static_cast<u32>(y))))
#define REX_STACK_STORE_U64(x, y) (pgr4_codegen_opt::StoreStack<u64>(REX_STACK_ADDR(x), __builtin_bswap64(static_cast<u64>(y))))
#endif

#if PGR4_OPT_FLUSH
#define PGR4_DISABLE_FLUSH_MODE(ctx) ((void)0)
#define PGR4_DISABLE_FLUSH_MODE_UNCOND(ctx) ((void)0)
#define PGR4_SET_FLUSH_MODE_NJ(ctx) ((void)0)
#else
#define PGR4_DISABLE_FLUSH_MODE(ctx) ((ctx).fpscr.DisableFlushMode())
#define PGR4_DISABLE_FLUSH_MODE_UNCOND(ctx) ((ctx).fpscr.DisableFlushModeUnconditional())
#define PGR4_SET_FLUSH_MODE_NJ(ctx) ((ctx).fpscr.SetFlushMode((ctx).vscr.nj))
#endif

#if PGR4_OPT_PHYS_BASE
// For positive struct/field offsets [0..32767], no valid Xbox 360 allocation spans the disjoint
// 0xDFFFFFFF | 0xE0000000 physical-alias boundary or wraps 32-bit 0xFFFFFFFF -> 0x00000000, and
// lis+imm stays below 0xDFFF8000/0xFFFF8000. Hoisting REX_PHYS_HOST_OFFSET onto the base register
// lets LLVM CSE one offset check across all fields of a struct and fold `o` into [reg, #o].
#define REX_LOAD_BASE_U8(b, o) \\
  (*reinterpret_cast<volatile u8*>(base + static_cast<u32>(b) + REX_PHYS_HOST_OFFSET(b) + static_cast<u32>(o)))
#define REX_LOAD_BASE_U16(b, o) \\
  __builtin_bswap16(*reinterpret_cast<volatile u16*>(base + static_cast<u32>(b) + REX_PHYS_HOST_OFFSET(b) + static_cast<u32>(o)))
#define REX_LOAD_BASE_U32(b, o) \\
  __builtin_bswap32(*reinterpret_cast<volatile u32*>(base + static_cast<u32>(b) + REX_PHYS_HOST_OFFSET(b) + static_cast<u32>(o)))
#define REX_LOAD_BASE_U64(b, o) \\
  __builtin_bswap64(*reinterpret_cast<volatile u64*>(base + static_cast<u32>(b) + REX_PHYS_HOST_OFFSET(b) + static_cast<u32>(o)))
#define REX_STORE_BASE_U8(b, o, y) \\
  (*reinterpret_cast<volatile u8*>(base + static_cast<u32>(b) + REX_PHYS_HOST_OFFSET(b) + static_cast<u32>(o)) = (y))
#define REX_STORE_BASE_U16(b, o, y) \\
  (*reinterpret_cast<volatile u16*>(base + static_cast<u32>(b) + REX_PHYS_HOST_OFFSET(b) + static_cast<u32>(o)) = __builtin_bswap16(y))
#define REX_STORE_BASE_U32(b, o, y) \\
  (*reinterpret_cast<volatile u32*>(base + static_cast<u32>(b) + REX_PHYS_HOST_OFFSET(b) + static_cast<u32>(o)) = __builtin_bswap32(y))
#define REX_STORE_BASE_U64(b, o, y) \\
  (*reinterpret_cast<volatile u64*>(base + static_cast<u32>(b) + REX_PHYS_HOST_OFFSET(b) + static_cast<u32>(o)) = __builtin_bswap64(y))
#else
#define REX_LOAD_BASE_U8(b, o) REX_LOAD_U8(static_cast<u32>(b) + static_cast<u32>(o))
#define REX_LOAD_BASE_U16(b, o) REX_LOAD_U16(static_cast<u32>(b) + static_cast<u32>(o))
#define REX_LOAD_BASE_U32(b, o) REX_LOAD_U32(static_cast<u32>(b) + static_cast<u32>(o))
#define REX_LOAD_BASE_U64(b, o) REX_LOAD_U64(static_cast<u32>(b) + static_cast<u32>(o))
#define REX_STORE_BASE_U8(b, o, y) REX_STORE_U8(static_cast<u32>(b) + static_cast<u32>(o), y)
#define REX_STORE_BASE_U16(b, o, y) REX_STORE_U16(static_cast<u32>(b) + static_cast<u32>(o), y)
#define REX_STORE_BASE_U32(b, o, y) REX_STORE_U32(static_cast<u32>(b) + static_cast<u32>(o), y)
#define REX_STORE_BASE_U64(b, o, y) REX_STORE_U64(static_cast<u32>(b) + static_cast<u32>(o), y)
#endif

#if PGR4_OPT_DIRECT_CALLS && defined(__APPLE__)
// The body keeps its __imp__ name: the PGO profile is stored by function name. The entry is not weak,
// so the compiler can look through it and call or inline the body directly.
#define DEFINE_REX_FUNC_DIRECT(name) \\
  extern "C" void __imp__##name(PPCContext& __restrict, u8*); \\
  extern "C" void name(PPCContext& __restrict ctx, u8* base) { REX_MUSTTAIL return __imp__##name(ctx, base); } \\
  REX_RECOMPILED_CODE_SECTION extern "C" void __imp__##name([[maybe_unused]] PPCContext& __restrict ctx, u8* base)
#elif PGR4_OPT_DIRECT_CALLS
#define DEFINE_REX_FUNC_DIRECT(name) \\
  REX_RECOMPILED_CODE_SECTION extern "C" void name([[maybe_unused]] PPCContext& __restrict ctx, u8* base)
#else
#define DEFINE_REX_FUNC_DIRECT(name) DEFINE_REX_FUNC(name)
#endif
// PGR4_CODEGEN_OPT_END
"""

# Safety invariant for PGR4_OPT_FLUSH: no generated PPC function may ever enable
# flush-to-zero mode or write VSCR.NJ. Fail loudly if codegen ever introduces one.
RE_FORBIDDEN_FLUSH = re.compile(
    r"\b(?:EnableFlushMode|EnableFlushModeUnconditional)\s*\("
    r"|\bvscr\.Write\s*\("
    r"|\bvscr\.nj\s*="
)

RE_DIS = re.compile(r"\bctx\.fpscr\.DisableFlushMode\(\);")
RE_DIS_UNC = re.compile(r"\bctx\.fpscr\.DisableFlushModeUnconditional\(\);")
RE_SET_NJ = re.compile(r"\bctx\.fpscr\.SetFlushMode\(ctx\.vscr\.nj\);")

RE_LOAD_IMM = re.compile(r"\bREX_LOAD_U(8|16|32|64)\(((?:ctx\.)?r\d+\.u32)\s*\+\s*(\d+)\)")
RE_STORE_IMM = re.compile(r"\bREX_STORE_U(8|16|32|64)\(((?:ctx\.)?r\d+\.u32)\s*\+\s*(\d+),\s*")
RE_DEF_FUNC = re.compile(r"^DEFINE_REX_FUNC(?:_DIRECT)?\((sub_[0-9A-Fa-f]+)\)", re.MULTILINE)


def collect_hooked_symbols(src_root: pathlib.Path) -> set[str]:
    if not src_root.is_dir():
        sys.exit(f"expected hook source directory at {src_root}")
    syms: set[str] = set()
    for ext in ("*.cpp", "*.h", "*.inc"):
        for p in sorted(src_root.rglob(ext)):
            txt = p.read_text(encoding="utf-8", errors="ignore")
            for m in re.findall(r"__imp__(sub_[0-9A-Fa-f]+)\b", txt):
                syms.add(m)
            for m in re.findall(r"REX_HOOK(?:_RAW)?\s*\(\s*(sub_[0-9A-Fa-f]+)\s*\)", txt):
                syms.add(m)
            for m in re.findall(r"PGR4_HOOK\s*\(\s*([0-9A-Fa-f]{8})\b", txt):
                syms.add("sub_" + m.upper())
    if not syms:
        sys.exit(f"no hooked sub_* symbols found under {src_root}; aborting PGR4_OPT_DIRECT_CALLS")
    return syms


# 1. Patch PCH header(s) (idempotent; replaces existing opt block cleanly).
pch_files = sorted(gen_dir.rglob("*_pch.h"))
if not pch_files:
    sys.exit(f"no *_pch.h found under {gen_dir}")

for pch in pch_files:
    text = pch.read_text(encoding="utf-8")
    for macro in ("REX_STACK_LOAD_U32", "REX_STACK_STORE_U32", "REX_STACK_ADDR"):
        if f"#define {macro}" not in text:
            sys.exit(f"{pch}: expected #define {macro} not found; generated PCH changed")
    if MARKER_BEGIN in text and MARKER_END in text:
        b = text.index(MARKER_BEGIN)
        e = text.index(MARKER_END) + len(MARKER_END)
        new_text = text[:b].rstrip("\n") + "\n" + PCH_SNIPPET.lstrip("\n") + text[e:].lstrip("\n")
    else:
        new_text = text.rstrip("\n") + "\n" + PCH_SNIPPET
    if new_text != text:
        pch.write_text(new_text, encoding="utf-8")

# 2. Rewrite *_register.cpp 34k-call function into a static registration table + 3-line loop.
reg_patched = 0
reg_entries = 0
if os.environ.get("PGR4_OPT_REG_TABLE", "1") != "0":
    re_setfn = re.compile(r"^\s*registrar->SetFunction\((0x[0-9A-Fa-f]+),\s*([A-Za-z0-9_]+)\);\s*$")
    for rf in sorted(gen_dir.rglob("*_register.cpp")):
        text = rf.read_text(encoding="utf-8")
        if "kPgr4FuncRegs[]" in text:
            continue
        sig = "void pgr4_RegisterFunctions(rex::kernel::IFunctionRegistrar* registrar) {"
        pos = text.find(sig)
        end = text.rfind("}")
        if pos == -1 or end == -1 or end <= pos:
            continue
        body = text[pos + len(sig):end]
        entries = []
        for line in body.splitlines():
            s = line.strip()
            if not s:
                continue
            m = re_setfn.match(line)
            if not m:
                sys.exit(f"{rf}: unexpected line in pgr4_RegisterFunctions: {s}")
            entries.append((m.group(1), m.group(2)))
        if not entries:
            continue
        table = "\n".join(f"  {{{a}, {fn}}}," for a, fn in entries)
        new_text = (
            text[:pos]
            + "namespace {\n"
            + "struct Pgr4RegEntry { uint32_t addr; PPCFunc* fn; };\n"
            + "static const Pgr4RegEntry kPgr4FuncRegs[] = {\n"
            + table
            + "\n};\n}  // namespace\n\n"
            + sig
            + "\n  for (const auto& e : kPgr4FuncRegs) registrar->SetFunction(e.addr, e.fn);\n}\n"
        )
        rf.write_text(new_text, encoding="utf-8")
        reg_patched += 1
        reg_entries += len(entries)

# 3. Verify flush-mode invariant, wrap dead flush calls, hoist positive base-reg offsets,
#    and convert unhooked DEFINE_REX_FUNC definitions to DEFINE_REX_FUNC_DIRECT.
hooked_syms = collect_hooked_symbols(src_dir)
cpp_files = sorted(gen_dir.rglob("*.cpp"))
if not cpp_files:
    sys.exit(f"no *.cpp found under {gen_dir}")

n_dis = n_dis_unc = n_set_nj = n_phys_load = n_phys_store = n_direct = files_patched = 0


def repl_load(m: re.Match) -> str:
    global n_phys_load
    imm = int(m.group(3))
    if 0 <= imm <= 32767:
        n_phys_load += 1
        return f"REX_LOAD_BASE_U{m.group(1)}({m.group(2)}, {imm})"
    return m.group(0)


def repl_store(m: re.Match) -> str:
    global n_phys_store
    imm = int(m.group(3))
    if 0 <= imm <= 32767:
        n_phys_store += 1
        return f"REX_STORE_BASE_U{m.group(1)}({m.group(2)}, {imm}, "
    return m.group(0)


def repl_def(m: re.Match) -> str:
    global n_direct
    sym = m.group(1)
    if sym in hooked_syms:  # also when an earlier run made it direct: rexglue keeps files of an unchanged game
        return f"DEFINE_REX_FUNC({sym})"
    n_direct += 1
    return f"DEFINE_REX_FUNC_DIRECT({sym})"


for f in cpp_files:
    if f.name.endswith("_register.cpp") or f.name.endswith("_init.cpp"):
        continue
    text = f.read_text(encoding="utf-8")
    bad = RE_FORBIDDEN_FLUSH.search(text)
    if bad:
        sys.exit(
            f"{f}: found '{bad.group(0)}' which can enable flush-to-zero; "
            f"PGR4_OPT_FLUSH invariant violated"
        )
    t = text
    t, c1 = RE_DIS.subn("PGR4_DISABLE_FLUSH_MODE(ctx);", t)
    t, c2 = RE_DIS_UNC.subn("PGR4_DISABLE_FLUSH_MODE_UNCOND(ctx);", t)
    t, c3 = RE_SET_NJ.subn("PGR4_SET_FLUSH_MODE_NJ(ctx);", t)
    t = RE_LOAD_IMM.sub(repl_load, t)
    t = RE_STORE_IMM.sub(repl_store, t)
    t = RE_DEF_FUNC.sub(repl_def, t)
    if t != text:
        f.write_text(t, encoding="utf-8")
        n_dis += c1
        n_dis_unc += c2
        n_set_nj += c3
        files_patched += 1

print(
    f"codegen opt: pch={len(pch_files)}, reg_table={reg_patched} ({reg_entries} entries), "
    f"recomp_files={files_patched}, flush=({n_dis}/{n_dis_unc}/{n_set_nj}), "
    f"phys_base=(L:{n_phys_load},S:{n_phys_store}), direct_funcs={n_direct} (kept {len(hooked_syms)} hooks)"
)
