#pragma once
// Original shift/mask decoder. Field positions, opcode numbers and semantics
// from the ReXGlue / Xenia rex/xenos/{ucode,format,fetch,state}.h ISA
// descriptions. No dependence on compiler bitfield order, unaligned casts or
// toolkit headers.
#include <algorithm>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace pgr4::gfx::xenos {
using U = uint32_t;
using std::string;
using std::to_string;

constexpr U bits(uint64_t word, int pos, int n = 1) {
  return (word >> pos) & ((1ull << n) - 1);
}
constexpr int sx(U value, int n) {
  int sign = 1 << (n - 1);
  return (int(value) ^ sign) - sign;
}
[[noreturn]] inline void fail(const string& reason) {
  throw std::runtime_error(reason);
}

inline constexpr const char* cfName[] = {
    "cnop",    "exec",        "exece",        "cexec",
    "cexece",  "exec_pred",   "exece_pred",   "loop",
    "endloop", "call",        "ret",          "jmp",
    "alloc",   "cexec_clean", "cexece_clean", "mark_vfetch_done"};
inline constexpr const char* vecName[] = {
    "add",          "mul",          "max",          "min",          "seq",
    "sgt",          "sge",          "sne",          "frc",          "trunc",
    "floor",        "mad",          "cndeq",        "cndge",        "cndgt",
    "dp4",          "dp3",          "dp2add",       "cube",         "max4",
    "setp_eq_push", "setp_ne_push", "setp_gt_push", "setp_ge_push", "killeq",
    "killgt",       "killge",       "killne",       "dst",          "maxa"};
inline constexpr const char* scName[] = {
    "adds",    "adds_prev", "muls",       "muls_prev", "muls_prev2", "maxs",
    "mins",    "seqs",      "sgts",       "sges",      "snes",       "frcs",
    "truncs",  "floors",    "exp",        "logc",      "log",        "rcpc",
    "rcpf",    "rcp",       "rsqc",       "rsqf",      "rsq",        "maxas",
    "maxasf",  "subs",      "subs_prev",  "setp_eq",   "setp_ne",    "setp_gt",
    "setp_ge", "setp_inv",  "setp_pop",   "setp_clr",  "setp_rstr",  "killseq",
    "killsgt", "killsge",   "killsne",    "killsone",  "sqrt",       nullptr,
    "mulsc",   "mulsc",     "addsc",      "addsc",     "subsc",      "subsc",
    "sin",     "cos",       "retain_prev"};
inline constexpr const char* dimName[] = {"1D", "2D", "3D", "Cube"};
inline const char* fetchName(U n) {
  switch (n) {
    case 0:
      return "vfetch";
    case 1:
      return "tfetch";
    case 16:
      return "getBorderColorFrac";
    case 17:
      return "getCompTexLOD";
    case 18:
      return "getGradients";
    case 19:
      return "getWeights";
    case 24:
      return "setTexLOD";
    case 25:
      return "setGradientH";
    case 26:
      return "setGradientV";
    default:
      return nullptr;
  }
}
inline const char* formatName(U n) {
  switch (n) {
    case 6:
      return "8_8_8_8";
    case 7:
      return "2_10_10_10";
    case 16:
      return "10_11_11";
    case 17:
      return "11_11_10";
    case 25:
      return "16_16";
    case 26:
      return "16_16_16_16";
    case 31:
      return "16_16_FLOAT";
    case 32:
      return "16_16_16_16_FLOAT";
    case 33:
      return "32";
    case 34:
      return "32_32";
    case 35:
      return "32_32_32_32";
    case 36:
      return "32_FLOAT";
    case 37:
      return "32_32_FLOAT";
    case 38:
      return "32_32_32_32_FLOAT";
    case 57:
      return "32_32_32_FLOAT";
    default:
      return nullptr;
  }
}

struct Inst {
  U pc, a, b, c;
  bool fetch, sync;
  U op() const { return a & 31; }
  U dim() const { return bits(c, 14, 2); }
  U fmt() const { return bits(b, 16, 6); }
  bool mini() const { return bits(b, 30); }
  U slot() const { return bits(a, 20, 5); }
  U vf() const { return 3 * slot() + bits(a, 25, 2); }
  U dst() const { return bits(a, 12, 6); }
  U src() const { return bits(a, 5, 6); }
  U sw(U i) const { return bits(b, i * 3, 3); }
  U v() const { return bits(c, 24, 5); }
  U s() const { return a >> 26; }
  bool exp() const { return bits(a, 15); }
  U vd() const { return a & 63; }
  U sd() const { return bits(a, 8, 6); }
  U vm() const { return bits(a, 16, 4); }
  U sm() const { return bits(a, 20, 4); }
  U vmask() const { return vm() & (exp() ? ~sm() : 15); }
  U smask() const { return sm() & (exp() ? ~vm() : 15); }
  U ones() const { return exp() ? vm() & sm() : 0; }
  U zeros() const { return exp() && bits(a, 14) ? 15 & ~(vm() | sm()) : 0; }
  bool hasV() const { return v() != 2 || vm() || (!exp() && vd()); }
  bool hasS() const { return s() != 50 || smask() || sd(); }
  bool pred() const { return bits(b, fetch ? 31 : 28); }
  bool sense() const { return fetch ? bits(c, 31) : bits(b, 27); }
  // Sources are numbered 0..2, from most to least significant byte.
  U reg(U i) const { return bits(c, 16 - 8 * i, 8); }
  U lane(U i, U j) const { return (j + bits(b, 16 - 8 * i + 2 * j, 2)) & 3; }
  bool neg(U i) const { return bits(b, 26 - i); }
  bool temp(U i) const { return bits(c, 31 - i); }
  bool relative(U i) const {
    return bits(b, 31 - ((i && !temp(0)) || (i == 2 && !temp(1))));
  }
  bool split() const { return s() >= 42 && s() <= 47; }
  U splitReg() const { return (s() & 1) | (temp(2) << 1) | (b & 60); }
  [[noreturn]] void error(const string& why) const {
    fail("instruction " + to_string(pc) + ": " + why);
  }
};

struct Clause {
  uint64_t raw;
  U op, addr, count;
  std::vector<Inst> code;
  bool exec() const { return (op >= 1 && op <= 6) || op == 13 || op == 14; }
  bool end() const { return exec() && !(op & 1); }
  bool condition() const { return bits(raw, 42); }
  U flag() const { return bits(raw, 34, 8); }
  U loop() const { return bits(raw, 16, 5); }
  bool unconditional() const { return bits(raw, 13); }
  bool predicated() const { return bits(raw, 14); }
  U alloc() const { return bits(raw, 41, 2); }
};

using Program = std::vector<Clause>;
inline Program decode(const U* w, U n) {
  if (!w || n < 3 || n % 3 || n > 3 * (4096 + 6))
    fail("invalid microcode length " + to_string(n));
  Program out;
  U limit = n / 3;
  bool end = false, full = false;
  for (U pair = 0; pair < limit; ++pair) {
    auto p = w + 3 * pair;
    for (U half = 0; half < 2; ++half) {
      uint64_t raw = half ? (uint64_t(p[2]) << 16) | (p[1] >> 16)
                          : p[0] | (uint64_t(p[1] & 65535) << 32);
      Clause cf{raw, bits(raw, 44, 4), bits(raw, 0, 13), 0, {}};
      if (cf.exec()) {
        end |= cf.end();
        cf.addr &= 4095;
        cf.count = bits(raw, 12, 3);
        if (cf.addr <= pair || cf.addr + cf.count > n / 3 || cf.count > 6)
          fail("bad exec range at CF " + to_string(out.size()));
        limit = std::min(limit, cf.addr);
        cf.code.reserve(cf.count);
        for (U i = 0; i < cf.count; ++i) {
          U pc = cf.addr + i;
          Inst t{pc,
                 w[3 * pc],
                 w[3 * pc + 1],
                 w[3 * pc + 2],
                 bool(bits(raw, 16 + i * 2)),
                 bool(bits(raw, 17 + i * 2))};
          if (t.fetch) {
            if (!fetchName(t.op()))
              t.error("unknown fetch " + to_string(t.op()));
            if (!t.op()) {
              if (!formatName(t.fmt()))
                t.error("unknown format " + to_string(t.fmt()));
              if (t.mini() && !full) t.error("vfetch_mini without full");
              if (!t.mini() && bits(t.a, 25, 2) == 3)
                t.error("invalid vertex slot");
              full = true;
            }
            if (t.op() < 24)
              for (int j = 0; j < 4; ++j)
                if (t.sw(j) == 6) t.error("reserved fetch selector");
          } else {
            if (t.v() >= std::size(vecName))
              t.error("unknown vector " + to_string(t.v()));
            if (t.s() >= std::size(scName) || !scName[t.s()])
              t.error("unknown scalar " + to_string(t.s()));
          }
          cf.code.push_back(t);
        }
      }
      out.push_back(std::move(cf));
    }
  }
  if (!end) fail("missing terminating exec");
  for (auto& cf : out)
    if ((cf.op == 7 || cf.op == 8 || cf.op == 9 || cf.op == 11) &&
        cf.addr >= out.size())
      fail(string(cfName[cf.op]) + " target outside control flow");
  return out;
}
}  // namespace pgr4::gfx::xenos
