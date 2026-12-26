#pragma once
#include <array>

#include "decode.h"

namespace pgr4::gfx::xenos {
// Live lanes on entry to a clause. Predicated writes may preserve the
// previous value. Dynamic addressing and calls conservatively keep all lanes.
struct Live {
  std::array<U, 64> r{};
  bool prev = false;
  bool operator==(const Live&) const = default;
  void merge(const Live& b) {
    for (U i = 0; i < 64; ++i) r[i] |= b.r[i];
    prev |= b.prev;
  }
};
struct Work {
  U vec = 0, scalar = 0, fetch = 0;
  bool runScalar = false;
};
inline bool vectorEffect(U v) { return (v >= 20 && v <= 27) || v == 29; }
inline bool scalarEffect(U s) {
  return s == 23 || s == 24 || (s >= 27 && s <= 39);
}
inline bool twoScalar(U s) {
  return s == 0 || s == 2 || (s >= 4 && s <= 6) || (s >= 23 && s <= 25);
}
inline Work transfer(Live& l, const Inst& t, bool conservative) {
  if (conservative) {
    l.r.fill(15);
    l.prev = true;
  }
  Work w;
  if (t.fetch) {
    if (t.op() < 24) {
      for (U j = 0; j < 4; ++j)
        if (t.sw(j) != 7) w.fetch |= 1u << j;
      w.fetch &= l.r[t.dst()];
      if (!t.pred()) l.r[t.dst()] &= ~w.fetch;
    }
    if (t.op() == 0) {
      if (!t.mini()) l.r[t.src()] |= 1u << (t.a >> 30);
    } else {
      U n = t.op() == 24 ? 1 : t.op() >= 25 ? 3 : std::min(3u, t.dim() + 1);
      for (U j = 0; j < n; ++j) l.r[t.src()] |= 1u << bits(t.a, 26 + 2 * j, 2);
    }
    return w;
  }
  w.vec = t.vmask() & (t.exp() ? 15 : l.r[t.vd()]);
  w.scalar = t.smask() & (t.exp() ? 15 : l.r[t.sd()]);
  U s = t.s(), v = t.v();
  w.runScalar = w.scalar || scalarEffect(s) || (l.prev && s != 50);
  if (!t.pred()) {
    if (!t.exp()) {
      l.r[t.vd()] &= ~w.vec;
      l.r[t.sd()] &= ~w.scalar;
    }
    if (s != 50) l.prev = false;
  }
  auto read = [&](U i, U mask) {
    if (t.temp(i))
      for (U j = 0; j < 4; ++j)
        if (mask >> j & 1) l.r[t.reg(i) & 63] |= 1u << t.lane(i, j);
  };
  if (w.runScalar) {
    if (s == 50 || s == 1 || s == 3 || s == 4 || s == 26) l.prev = true;
    if (t.split())
      l.r[t.splitReg()] |= 1u << t.lane(2, 0);
    else if (s != 50 && s != 33)
      read(2, twoScalar(s) ? 9 : 8);
  }
  if (w.vec || vectorEffect(v)) {
    U m = w.vec;
    if (v == 15 || v == 19 || (v >= 24 && v <= 27)) m = 15;
    if (v == 16) m = 7;
    if (v == 17) m = 3;
    if (v == 18) m = 13;
    if (v >= 20 && v <= 23) m = 9;
    if (v == 29) m |= 8;
    read(0, m);
    if (!(v >= 8 && v <= 10) && v != 18 && v != 19) read(1, m);
    if ((v >= 11 && v <= 14) || v == 17) read(2, v == 17 ? 1 : m);
  }
  return w;
}
struct Analysis {
  bool dynamic = false, calls = false;
  std::vector<Live> entry;
  std::vector<std::array<Work, 6>> work;
  explicit Analysis(const Program& p) : entry(p.size() + 1), work(p.size()) {
    for (auto& cf : p) {
      calls |= cf.op == 9 || cf.op == 10;
      for (auto t : cf.code) {
        if (t.fetch)
          dynamic |= bits(t.a, 11) || bits(t.a, 18);
        else {
          if (!t.exp()) dynamic |= bits(t.a, 6) || bits(t.a, 14);
          for (U i = 0; i < 3; ++i)
            if (t.temp(i) && !(i == 2 && t.split()) && (t.reg(i) & 64))
              dynamic = true;
        }
      }
    }
    bool changed;
    do {
      changed = false;
      for (size_t i = p.size(); i-- != 0;) {
        auto& cf = p[i];
        Live l = cf.end() ? Live{} : entry[i + 1];
        if (cf.op == 11 && cf.unconditional())
          l = entry[cf.addr];
        else if (cf.op == 11 || cf.op == 7 || cf.op == 8)
          l.merge(entry[cf.addr]);
        for (U j = cf.count; j-- != 0;)
          work[i][j] = transfer(l, cf.code[j], dynamic || calls);
        if (cf.exec() && cf.op > 2) l.merge(entry[i + 1]);
        if (entry[i] != l) {
          changed = true;
          entry[i] = l;
        }
      }
    } while (changed);
  }
};
}  // namespace pgr4::gfx::xenos
