// The Xenos multiply returns 0 when either factor is zero or subnormal. The translated source (and
// the player's cache of it) tests both factors and joins the results; the smaller magnitude needs
// one test only. fmin() returns the other operand for a NaN, so a NaN factor behaves as before:
// 0 next to a zero, NaN otherwise. Replaced when a shader is compiled, so cached sources get it too.
#pragma once
#include <string>
#include <string_view>

namespace pgr4::metal {
inline std::string OneTestProduct(std::string msl) {
  constexpr std::string_view forms[][2] = {
      {" return fabs(a)<1.1754943508222875e-38f || fabs(b)<1.1754943508222875e-38f ? 0.f : a*b;",
       " return fmin(fabs(a),fabs(b))<1.1754943508222875e-38f ? 0.f : a*b;"},
      {" return select(a*b,float4(0.f),(fabs(a)<1.1754943508222875e-38f)|(fabs(b)<1.1754943508222875e-38f));",
       " return select(a*b,float4(0.f),fmin(fabs(a),fabs(b))<1.1754943508222875e-38f);"},
  };
  for (const auto& f : forms)
    if (const size_t at = msl.find(f[0]); at != std::string::npos) msl.replace(at, f[0].size(), f[1]);
  return msl;
}
}  // namespace pgr4::metal
