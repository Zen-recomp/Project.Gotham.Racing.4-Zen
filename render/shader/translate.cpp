#include <array>
#include <bit>
#include <utility>

#include "../frame_api.h"
#include "decode.h"
#include "live.h"
#include "msl.h"

namespace pgr4::gfx {
namespace {
using namespace xenos;
constexpr char xyzw[] = "xyzw";
string suffix(U mask) {
  if (mask == 15) return "";
  string s = ".";
  for (int j = 0; j < 4; ++j)
    if (mask >> j & 1) s += xyzw[j];
  return s;
}

string var(U n) { return "v" + to_string(n); }
string color(U n) { return "col" + to_string(n); }
constexpr const char* cmp[] = {"==", "!=", ">", ">="};
constexpr const char* tests[] = {"==", ">", ">=", "!="};
constexpr const char* maxFloat = "3.4028234663852886e+38f";

struct Writer {
  const Program& prog;
  const ShaderOptions& opt;
  ShaderResult& res;
  bool vs;
  string body, setup;
  std::array<bool, 96> streams{};
  std::array<bool, 32> scales{}, biases{}, sizes{};
  bool originalID = false, unconditional = false;
  Analysis analysis;
  uint64_t used = 0;
  bool needsP = false, needsPS = false, needsA0 = false, needsAL = false,
       needsVI = false, needsLOD = false, needsGH = false, needsGV = false;
  string pred(bool sense) {
    needsP = true;
    return sense ? "p" : "!p";
  }
  string reg(U n, bool rel = false) {
    needsAL |= rel;
    used |= uint64_t(1) << n;
    if (!analysis.dynamic) return "r" + to_string(n);
    return "r[" + (rel ? "(" + to_string(n) + "+al)&63" : to_string(n)) + "]";
  }
  Inst full{};
  bool misc = false;
  std::array<int, 32> dimensions;
  Writer(const Program& p, const ShaderOptions& o, ShaderResult& r)
      : prog(p),
        opt(o),
        res(r),
        vs(o.stage == ShaderStage::kVertex),
        analysis(p) {
    dimensions.fill(-1);
    body.reserve(p.size() * 1024);
  }
  void emit(const string& line) {
    body += line;
    body += '\n';
  }
  string dst(U d) {
    if (vs) {
      if (d < 16) {
        res.interpolators_used |= 1u << d;
        return "o." + var(d);
      }
      if (d == 62) return "o.pos";
      if (d == 63) {
        misc = true;
        return "aux";
      }
    } else {
      if (d < 4) {
        res.color_exports |= 1u << d;
        return color(d);
      }
      if (d == 61) {
        res.writes_depth = true;
        return "zout";
      }
    }
    fail("invalid export " + to_string(d));
  }
  std::array<bool, 256> constants{};
  bool relativeConstants = false;
  string source(const Inst& t, U i, bool forceConstant = false) {
    U n = t.reg(i);
    bool temp = t.temp(i) && !forceConstant;
    string a;
    if (temp) {
      a = reg(n & 63, n & 64);
    } else {
      // Only operands that survive liveness become float-buffer reads.
      constants[n] = true;
      relativeConstants |= t.relative(i);
      string idx = to_string(n);
      if (t.relative(i)) {
        if (bits(t.b, 29))
          needsA0 = true;
        else
          needsAL = true;
        idx = "(" + idx + (bits(t.b, 29) ? "+a0" : "+al") + ")&255";
      }
      a = "fc[" + idx + "]";
    }
    string sw;
    for (U j = 0; j < 4; ++j) sw += xyzw[t.lane(i, j)];
    if (sw != "xyzw") a += "." + sw;
    if (temp ? (n & 128) : bits(t.a, 7)) a = "fabs(" + a + ")";
    return t.neg(i) ? "-" + a : a;
  }
  // Products are rounded separately in the non-fast-math pipeline.
  string vectorExpr(const Inst& t, U mask) {
    U v = t.v();
    // Only an exact self-product can drop both Xenos zero tests. Squaring
    // either signed zero or any binary32 subnormal rounds to positive zero.
    auto product = [&]() -> string {
      U lanes = v == 15 ? 15 : v == 16 ? 7 : v == 17 ? 3 : mask;
      if (t.temp(0) != t.temp(1) || t.reg(0) != t.reg(1) ||
          (!t.temp(0) && t.relative(0) != t.relative(1)))
        return "product(a,b)";
      for (U j = 0; j < 4; ++j)
        if ((lanes >> j & 1) && t.lane(0, j) != t.lane(1, j))
          return "product(a,b)";
      // Preserve the original scalar operations for x * -x. They must flush
      // to +0 and vectorizing can change the sign of a propagated NaN.
      if (t.neg(0) != t.neg(1))
        return "float4{product(a.x,b.x),product(a.y,b.y),"
               "product(a.z,b.z),product(a.w,b.w)}";
      return "a*a";
    };
    switch (v) {
      case 0:
        return "a+b";
      case 1:
        return product();
      case 2:
      case 29:
        return "select(b,a,a>=b)";
      case 3:
        return "select(b,a,a<b)";
      case 4:
      case 5:
      case 6:
      case 7:
        return string("select(float4(0.f),float4(1.f),a") + tests[v - 4] + "b)";
      case 8:
        return "a-floor(a)";
      case 9:
        return "trunc(a)";
      case 10:
        return "floor(a)";
      case 11:
        return product() + "+c";
      case 12:
        return "select(c,b,a==0.f)";
      case 13:
        return "select(c,b,a>=0.f)";
      case 14:
        return "select(c,b,a>0.f)";
      case 15:
      case 16:
      case 17:
        emit("float4 m=" + product() + ";");
        return string("float4(m.x+m.y+") + (v == 17   ? "c.x)"
                                            : v == 16 ? "m.z)"
                                                      : "m.z+m.w)");
      case 18:
        return "cubeALU(a.zwx)";
      case 19:
        return "float4(a.x>a.y&&a.x>a.z&&a.x>a.w?a.x:a.y>a.z&&a.y>a.w?a.y:a.z>"
               "a.w?a.z:a.w)";
      case 20:
      case 21:
      case 22:
      case 23:
        return string("float4(a.x==0.f&&b.x") + cmp[v - 20] +
               "0.f?0.f:a.x+1.f)";
      case 24:
      case 25:
      case 26:
      case 27:
        return "float4(0.f)";
      case 28:
        return "float4{1.f,product(a.y,b.y),a.z,b.w}";
      default:
        t.error("unknown vector op");
    }
  }
  string scalarExpr(const Inst& t) {
    U s = t.s();
    switch (s) {
      case 0:
      case 44:
      case 45:
        return "x+y";
      case 1:
        return "x+ps";
      case 2:
      case 42:
      case 43:
        return "product(x,y)";
      case 3:
        return "product(x,ps)";
      case 4:
        return string("ps==-") + maxFloat +
               "||!isfinite(ps)||!isfinite(y)||y<=0.f?-" + maxFloat +
               ":product(x,ps)";
      case 5:
      case 23:
      case 24:
        return "x>=y?x:y";
      case 6:
        return "x<y?x:y";
      case 7:
      case 8:
      case 9:
      case 10:
        return string("float(x") + tests[s - 7] + "0.f)";
      case 11:
        return "x-floor(x)";
      case 12:
        return "trunc(x)";
      case 13:
        return "floor(x)";
      case 14:
        return "exp2(x)";
      case 15:
        return string("x==0.f?-") + maxFloat + ":log2(x)";
      case 16:
        return "log2(x)";
      case 17:
      case 18:
      case 19:
      case 20:
      case 21:
      case 22: {
        string v = s < 20 ? "1.f/x" : "1.f/sqrt(x)";
        return s == 19 || s == 22
                   ? v
                   : "limitInf(" + v + "," +
                         (s == 17 || s == 20 ? maxFloat : "0.f") + ")";
      }
      case 25:
      case 46:
      case 47:
        return "x-y";
      case 26:
        return "x-ps";
      case 27:
      case 28:
      case 29:
      case 30:
        return string("x") + cmp[s - 27] + "0.f?0.f:1.f";
      case 31:
        return "x==1.f?0.f:x==0.f?1.f:x";
      case 32:
        return "x-1.f<=0.f?0.f:x-1.f";
      case 33:
        return maxFloat;
      case 34:
        return "x";
      case 35:
      case 36:
      case 37:
      case 38:
      case 39:
        return "0.f";
      case 40:
        return "sqrt(x)";
      case 48:
        return "sin(x)";
      case 49:
        return "cos(x)";
      case 50:
        return "ps";
      default:
        t.error("unknown scalar op");
    }
  }
  void write(const string& dest, U mask, const string& val) {
    if (mask) emit(dest + suffix(mask) + "=(" + val + ")" + suffix(mask) + ";");
  }
  void alu(const Inst& t, Work w) {
    U v = t.v(), s = t.s();
    bool vec = w.vec || vectorEffect(v);
    bool scalar = w.runScalar;
    needsPS |= scalar;
    needsP |= (v >= 20 && v <= 23) || (s >= 27 && s <= 34);
    needsA0 |= v == 29 || s == 23 || s == 24;
    if (vec) {
      emit("float4 a=" + source(t, 0) + ";");
      if (!(v >= 8 && v <= 10) && v != 19 && v != 18)
        emit("float4 b=" + source(t, 1) + ";");
      if ((v >= 11 && v <= 14) || v == 17)
        emit("float4 c=" + source(t, 2) + ";");
      if (w.vec) emit("float4 vr=" + vectorExpr(t, w.vec) + ";");
    }
    if (scalar && s != 50 && s != 33) {
      emit("float4 src=" + source(t, 2, t.split()) + "; float x=src.w;");
      if (t.split()) {
        string y = reg(t.splitReg()) + "." + xyzw[t.lane(2, 0)];
        if (bits(t.a, 7)) y = "fabs(" + y + ")";
        emit(string("float y=") + (t.neg(2) ? "-" : "") + y + ";");
      } else if (twoScalar(s))
        emit("float y=src.x;");
    }
    if (scalar && s != 50) emit("ps=" + scalarExpr(t) + ";");
    if (v >= 20 && v <= 23)
      emit(string("p=a.w==0.f&&b.w") + cmp[v - 20] + "0.f;");
    if (s >= 27 && s <= 34) emit("p=ps==0.f;");
    if (v == 29 || s == 23 || s == 24) {
      string a = v == 29 ? "a.w" : "x";
      emit("a0=int(clamp(floor(" + a + (s == 24 ? "" : "+0.5f") +
           "),-256.f,255.f));");
    }
    if ((v >= 24 && v <= 27) || (s >= 35 && s <= 39)) {
      if (vs) t.error("pixel kill in vertex shader");
      res.kills = true;
      if (v >= 24 && v <= 27)
        emit(string("if(any(a") + tests[v - 24] + "b))discard_fragment();");
      if (s >= 35 && s <= 39)
        emit(string("if(x") +
             (s == 39 ? "==1.f" : string(tests[s - 35]) + "0.f") +
             ")discard_fragment();");
    }
    if (t.exp() && bits(t.a, 6)) t.error("relative export");
    if (t.exp() && vs && t.vd() == 63 && ((t.vm() | t.sm() | t.zeros()) & 6))
      t.error("edge flag or vertex kill");
    string d = t.exp() ? dst(t.vd()) : w.vec ? reg(t.vd(), bits(t.a, 6)) : "";
    write(d, w.vec, bits(t.a, 24) ? "sat(vr)" : "vr");
    if (w.scalar)
      write(t.exp() ? d : reg(t.sd(), bits(t.a, 14)), w.scalar,
            bits(t.a, 25) ? "float4(sat(ps))" : "float4(ps)");
    write(d, t.ones(), "float4(1.f)");
    write(d, t.zeros(), "float4(0.f)");
  }

  // Fetch swizzles may duplicate or replace lanes with literal zero/one.
  static U sourceMask(const Inst& t, U mask) {
    U lanes = 0;
    for (U j = 0; j < 4; ++j)
      if ((mask >> j & 1) && t.sw(j) < 4) lanes |= 1u << t.sw(j);
    return lanes;
  }
  void pull(const Inst& t, U mask) {
    needsVI = true;
    if (!vs) t.error("vfetch in pixel stage");
    if (!t.mini()) {
      full = t;
      res.vertex_fetch_slots[t.vf() / 32] |= 1u << (t.vf() % 32);
      // Up to the clamp, vertex_id and even id + 0.5 are exactly representable.
      // Keep vi for subsequent minis even if this fetch overwrites its source.
      if (originalID && !t.src() && !(t.a >> 30)) {
        emit("vi=int(min(id,8388607u));");
      } else {
        string input = reg(t.src(), bits(t.a, 11)) + "." + xyzw[t.a >> 30];
        emit("vi=int(clamp(floor(" + input + (bits(t.b, 15) ? "+0.5f" : "") +
             "),-8388608.f,8388607.f));");
      }
    }
    // A full fetch can provide just an index for subsequent mini fetches.
    U lanes = sourceMask(t, mask);
    if (!lanes) return;
    U fmt = t.fmt();
    std::array<int, 4> widths{};
    switch (fmt) {
      case 6:
        widths = {8, 8, 8, 8};
        break;
      case 7:
        widths = {10, 10, 10, 2};
        break;
      case 16:
        widths = {11, 11, 10};
        break;
      case 17:
        widths = {10, 11, 11};
        break;
      case 25:
      case 31:
        widths = {16, 16};
        break;
      case 26:
      case 32:
        widths = {16, 16, 16, 16};
        break;
      case 33:
      case 36:
        widths = {32};
        break;
      case 34:
      case 37:
        widths = {32, 32};
        break;
      case 57:
        widths = {32, 32, 32};
        break;
      case 35:
      case 38:
        widths = {32, 32, 32, 32};
        break;
      default:
        t.error("unknown vfetch format");
    }
    emit("int idx=vi*" + to_string(full.c & 255) + "+(" +
         to_string(sx(bits(t.c, 8, 23), 23)) + ");");
    U slot = full.vf();
    string stream = "stream" + to_string(slot);
    if (!streams[slot]) {
      setup += "const Stream " + stream + "=streamInfo(ft[" +
               to_string(2 * slot) + "],ft[" + to_string(2 * slot + 1) +
               "]);\n";
      streams[slot] = true;
    }
    int pos = 0, loaded = -1;
    string values;
    for (U j = 0; j < 4; ++j) {
      int width = widths[j];
      if (j) values += ",";
      if (!width || !(lanes >> j & 1)) {
        values += "0.f";
        pos += width;
        continue;
      }
      string w = "w" + to_string(pos / 32);
      if (loaded != pos / 32) {
        loaded = pos / 32;
        emit("uint " + w + "=wordAt(mem," + stream + ",idx+" +
             to_string(loaded) + ");");
      }
      if (pos % 32) w = "(" + w + ">>" + to_string(pos % 32) + ")";
      if (fmt == 31 || fmt == 32)
        values += "float(as_type<half>(ushort(" + w + ")))";
      else if (fmt >= 36)
        values += "as_type<float>(" + w + ")";
      else
        values += "unpackField(" + w + "," + to_string(width) + "," +
                  to_string(bits(t.b, 12)) + "," + to_string(bits(t.b, 13)) +
                  "," + to_string(bits(t.b, 14)) + ")";
      pos += width;
    }
    int exp = sx(bits(t.b, 24, 6), 6);
    emit("float4 f=float4{" + values + "}" +
         (exp ? "*exp2(" + to_string(exp) + ".f)" : "") + ";");
  }
  TextureBinding bind(const Inst& t) {
    U n = t.slot();
    if (dimensions[n] >= 0 && dimensions[n] != int(t.dim()))
      t.error("mixed dimensions on one texture slot");
    TextureKind k = opt.texture_kind[n];
    if (t.dim() == 3 && k != TextureKind::kCube && k != TextureKind::k2D)
      t.error("expected cube texture");
    if (t.dim() == 2 && k == TextureKind::kCube)
      t.error("expected volume or stacked texture");
    if (t.dim() == 3)
      k = TextureKind::kCube;
    else if (t.dim() == 2 && k != TextureKind::k2DArray)
      k = TextureKind::k3D;
    else if (t.dim() < 2 && k != TextureKind::k2D)
      t.error("expected 2D texture");
    dimensions[n] = t.dim();
    TextureBinding b{uint8_t(n),
                     uint8_t(res.textures.size()),
                     k,
                     uint8_t(bits(t.b, 12, 2)),
                     uint8_t(bits(t.b, 14, 2)),
                     uint8_t(bits(t.b, 16, 2)),
                     uint8_t(bits(t.b, 18, 3))};
    for (auto& existing : res.textures)
      if (existing.fetch_slot == n && existing.mag_filter == b.mag_filter &&
          existing.min_filter == b.min_filter &&
          existing.mip_filter == b.mip_filter &&
          existing.aniso_filter == b.aniso_filter)
        return existing;
    if (res.textures.size() >= 16) t.error("too many Metal samplers");
    res.textures.push_back(b);
    return b;
  }
  void texture(const Inst& t, U mask) {
    string sw;
    for (int i = 0; i < 3; ++i) sw += xyzw[bits(t.a, 26 + i * 2, 2)];
    string src = reg(t.src(), bits(t.a, 11)) + "." + sw;
    if (t.op() >= 24) {
      needsLOD |= t.op() == 24;
      needsGH |= t.op() == 25;
      needsGV |= t.op() == 26;
      if (t.op() == 24)
        emit("lod=" + src.substr(0, src.size() - 2) + ";");
      else
        emit(string(t.op() == 25 ? "gh=" : "gv=") + src + ";");
      return;
    }
    if (t.op() != 1 && t.op() != 19)
      t.error(string("unsupported ") + fetchName(t.op()));
    auto binding = bind(t);
    auto k = binding.kind;
    bool array = k == TextureKind::k2DArray, cube = k == TextureKind::kCube,
         vol = k == TextureKind::k3D;
    string id = to_string(binding.metal_index), tex = "tex" + id,
           samp = "smp" + id;
    string depth = vol     ? "float(" + tex + ".get_depth())"
                   : array ? "float(" + tex + ".get_array_size())"
                           : "1.f";
    if (array || bits(t.a, 25) || bits(t.c, 16, 15) || t.op() == 19) {
      // Sampler overrides create separate bindings of the same guest texture.
      // Never introduce a query on a path that might not use the resource.
      string name = "extent" + to_string(t.slot());
      string query = "float3{float(" + tex + ".get_width()),float(" + tex +
                     ".get_height())," + depth + "}";
      if (!sizes[t.slot()] && unconditional && !t.pred()) {
        setup += "const float3 " + name + "=" + query + ";\n";
        sizes[t.slot()] = true;
      }
      emit("float3 size3=" + (sizes[t.slot()] ? name : query) + ";");
    }
    emit("float3 q=" + src + ";");
    if (bits(t.a, 25)) emit("q/=size3;");
    if (!t.dim()) emit("q.y=0.5f;");
    if (t.dim() < 2) emit("q.z=0.f;");
    for (U j = 0; j < 3; ++j) {
      int off = sx(bits(t.c, 16 + 5 * j, 5), 5);
      if (off)
        emit(string("q.") + xyzw[j] + "+=" + to_string(off) + ".f*0.5f/size3." +
             xyzw[j] + ";");
    }
    if (t.op() == 19) {
      emit("float3 w=q*size3-0.5f; w-=floor(w);");
      emit(t.dim() < 2 ? "float4 f=float4{w.x,w.y,0.f,0.f};"
                       : "float4 f=float4{w.x,w.y,w.z,0.f};");
      return;
    }
    bool grad = bits(t.c, 0), implicit = bits(t.b, 28) && !vs,
         regLod = bits(t.b, 29);
    needsLOD |= regLod;
    needsGH |= grad;
    needsGV |= grad;
    int bias = sx(bits(t.c, 2, 7), 7);
    string amount = regLod ? "lod" : "0.f";
    if (bias) amount += "+(" + to_string(bias) + ".f/16.f)";
    // The signed 5.5 bias lives in the guest slot, independent of the
    // compact Metal binding. Explicit levels bypass the texture bias.
    U slot = t.slot();
    string tag = to_string(slot);
    if (implicit || grad) {
      if (!biases[slot]) {
        setup += "const float lodBias" + tag + "=float(int(ft[" +
                 to_string(slot * 6 + 4) + "]<<10)>>22)/32.f;\n";
        biases[slot] = true;
      }
      amount += "+lodBias" + tag;
    }
    string mode;
    if (grad) {
      emit("float gradScale=exp2(" + amount + ");");
      string dx = "gh*gradScale", dy = "gv*gradScale";
      if (!vol && !cube) {
        dx = "(" + dx + ").xy";
        dy = "(" + dy + ").xy";
      }
      mode = string(cube  ? "gradientcube"
                    : vol ? "gradient3d"
                          : "gradient2d") +
             "(" + dx + "," + dy + ")";
    } else if (!implicit)
      mode = "level(" + amount + ")";
    else
      mode = "bias(" + amount + ")";
    string coord = cube ? "direction(q)" : vol ? "q" : "q.xy";
    string start = tex + ".sample(" + samp + "," + coord;
    string tail = "," + mode + ")";
    if (array) {
      emit("float layer=clamp(q.z*size3.z-0.5f,0.f,size3.z-1.f);");
      emit("uint l=uint(layer);");
      emit("float4 lo=" + start + ",l" + tail + ";");
      emit("float4 hi=" + start + ",min(l+1u,uint(size3.z)-1u)" + tail + ";");
      emit("float blend=layer-float(l);");
      emit("float4 f=mix(lo,hi,(ft[" + to_string(t.slot() * 6 + 4) +
           "]&1u)?blend:floor(blend+0.5f));");
    } else
      emit("float4 f=" + start + tail + ";");
    U lanes = sourceMask(t, mask);
    for (int i = 0; i < 4; ++i) {
      if (!(lanes >> i & 1)) continue;
      string a = string("f.") + xyzw[i];
      switch (bits(opt.texture_signs[t.slot()], 2 * i, 2)) {
        case 1:  // Backend supplies a signed view for signed components.
          break;
        case 2:
          emit(a + "=" + a + "*2.f-1.f;");
          break;
        case 3:
          emit(a + "=gammaLinear(" + a + ");");
          break;
      }
    }
    // Signed six-bit exponents always produce exact, normal binary32 values.
    if (!scales[slot]) {
      setup += "const float texScale" + tag +
               "=as_type<float>(uint(127+"
               "(int(ft[" +
               to_string(slot * 6 + 3) + "]<<13)>>26))<<23);\n";
      scales[slot] = true;
    }
    emit("f*=texScale" + tag + ";");
  }
  void inst(const Inst& t, Work w) {
    if (!t.fetch && !t.exp() && !w.vec && !w.runScalar && !vectorEffect(t.v()))
      return;
    if (t.fetch && t.op() >= 16 && t.op() <= 18)
      t.error(string("unsupported ") + fetchName(t.op()));
    if (t.fetch && t.op() < 24 && !w.fetch && (t.op() || t.mini())) return;
    emit(t.pred() ? "if(" + pred(t.sense()) + "){" : "{");
    if (t.fetch) {
      if (t.op() == 0)
        pull(t, w.fetch);
      else
        texture(t, w.fetch);
      if (t.op() < 24 && w.fetch) {
        string d = reg(t.dst(), bits(t.a, 18));
        for (U j = 0; j < 4; ++j) {
          U sel = t.sw(j);
          if (w.fetch >> j & 1)
            emit(d + "." + xyzw[j] + "=" +
                 (sel < 4    ? string("f.") + xyzw[sel]
                  : sel == 4 ? "0.f"
                             : "1.f") +
                 ";");
        }
      }
    } else
      alu(t, w);
    emit("}");
  }
  string condition(const Clause& cf) {
    if (cf.op == 1 || cf.op == 2) return "true";
    if (cf.op == 9 || cf.op == 11) {
      if (cf.unconditional()) return "true";
      if (cf.predicated()) return pred(cf.condition());
    }
    if (cf.op == 5 || cf.op == 6) return pred(cf.condition());
    return "(bool(bl[" + to_string(cf.flag() / 32) + "]&" +
           to_string(1u << (cf.flag() % 32)) +
           "u)==" + (cf.condition() ? "true)" : "false)");
  }
  // Forward branches form single-pass regions. A branch spanning two other
  // branches may skip their join; guard only the intervening basic blocks.
  bool structured() {
    if (analysis.calls) return false;
    bool jumps = false, loops = false;
    std::vector<bool> label(prog.size() + 1);
    for (U i = 0; i < prog.size(); ++i) {
      auto& cf = prog[i];
      if (cf.op == 11) {
        if (cf.addr <= i) return false;
        jumps = true;
        label[cf.addr] = true;
      }
      if (cf.op == 7 || cf.op == 8) loops = true;
      if (cf.end() &&
          (cf.op != 2 || i + 1 < prog.size() - (prog.back().op == 0)))
        return false;
    }
    if (loops && jumps) return false;
    originalID = vs && !analysis.dynamic && !loops;
    if (jumps) emit("uint skip=0u;");
    bool guarded = false;
    U target = 0;
    for (U i = 0; i < prog.size(); ++i) {
      auto& cf = prog[i];
      if (guarded && label[i]) {
        emit("}");
        guarded = false;
      }
      if (!guarded && target > i) {
        emit("if(skip<=" + to_string(i) + "u){");
        guarded = true;
      }
      if (cf.exec()) {
        if (cf.op > 2) emit("if(" + condition(cf) + "){");
        unconditional = !guarded && !loops && cf.op <= 2;
        for (U j = 0; j < cf.count; ++j) {
          auto& t = cf.code[j];
          inst(t, analysis.work[i][j]);
          // Any possible r0.x write invalidates the proof, even when
          // predicated.
          if (t.fetch ? t.op() < 24 && !t.dst() && t.sw(0) != 7
                      : !t.exp() && ((!t.vd() && (t.vm() & 1)) ||
                                     (!t.sd() && (t.sm() & 1))))
            originalID = false;
        }
        if (cf.op > 2) emit("}");
      } else if (cf.op == 11) {
        emit("if(" + condition(cf) + ")skip=" + to_string(cf.addr) + "u;");
        if (guarded) emit("}");
        guarded = false;
        target = std::max(target, cf.addr);
      } else if (cf.op == 7) {
        emit("{int saved=al;uint lc=bl[" + to_string(cf.loop() + 8) + "];");
        if (!bits(cf.raw, 13)) emit("al=int((lc>>8)&255u);");
        emit("for(uint it=0u;it<(lc&255u);++it){");
      } else if (cf.op == 8) {
        if (bits(cf.raw, 21)) emit("if(" + pred(cf.condition()) + ")break;");
        emit("al+=int(lc<<8)>>24;} al=saved;}");
      }
    }
    if (guarded) emit("}");
    return true;
  }
  void flow() {
    if (structured()) return;
    emit("int pc=0,sp=0,lp=0,ret[4],left[4],save[4];");
    emit("while(pc>=0){switch(pc++){");
    U index = 0;
    for (auto& cf : prog) {
      emit("case " + to_string(index++) + ":{");
      if (cf.exec()) {
        emit("if(" + condition(cf) + "){");
        for (U j = 0; j < cf.count; ++j)
          inst(cf.code[j], analysis.work[index - 1][j]);
        if (cf.end()) emit("pc=-1;");
        emit("}");
      } else
        switch (cf.op) {
          case 7:
            emit("uint lc=bl[" + to_string(8 + cf.loop()) + "];");
            emit("if(!(lc&255u))pc=" + to_string(cf.addr) +
                 ";else{save[lp]=al;left[lp++]=int(lc&255u);");
            if (!bits(cf.raw, 13)) emit("al=int((lc>>8)&255u);");
            emit("}");
            break;
          case 8:
            emit("if(--left[lp-1]>0" +
                 (bits(cf.raw, 21) ? "&&" + pred(!cf.condition()) : "") + "){");
            emit("al+=int(bl[" + to_string(8 + cf.loop()) + "]<<8)>>24;pc=" +
                 to_string(cf.addr) + ";}else al=save[--lp];");
            break;
          case 9:
          case 11:
            emit("if(" + condition(cf) + "){");
            if (cf.op == 9) emit("ret[sp++]=pc;");
            emit("pc=" + to_string(cf.addr) + ";}");
            break;
          case 10:
            emit("if(sp)pc=ret[--sp];");
            break;
        }
      emit("break;}");
    }
    emit("default:pc=-1;break;}}");
  }

  string args(bool entry) {
    string a;
    auto add = [&](string type, string name, string attr, U i) {
      a += ",\n " + type + " " + name;
      if (entry) a += " [[" + attr + "(" + to_string(i) + ")]]";
    };
    add("constant Sys&", "sys", "buffer", kBufferSystem);
    add("constant float4*", "fc", "buffer", kBufferFloat);
    add("constant uint*", "bl", "buffer", kBufferBoolLoop);
    add("constant uint*", "ft", "buffer", kBufferFetch);
    add("const device uint*", "mem", "buffer", kBufferMemory);
    for (auto& b : res.textures) {
      static constexpr const char* types[] = {
          "texture2d<float>", "texture2d_array<float>", "texture3d<float>",
          "texturecube<float>"};
      add(types[int(b.kind)], "tex" + to_string(b.metal_index), "texture",
          b.metal_index);
      add("sampler", "smp" + to_string(b.metal_index), "sampler",
          b.metal_index);
    }
    return a;
  }
  string varying() {
    string a = vs ? "struct Vary { float4 pos [[position, invariant]];\n"
                  : "struct Vary { float4 pos [[position]];\n";
    for (U i = 0; i < opt.interpolator_count; ++i) {
      if (!vs && !(res.interpolators_used >> i & 1)) continue;
      a += "float4 " + var(i) + " [[user(locn" + to_string(i) + ")";
      if (!vs && (opt.centroid_mask >> i & 1)) a += ", centroid_perspective";
      a += "]];\n";
    }
    if (vs && opt.clip_planes)
      a += "float clips [[clip_distance]] [" +
           to_string(std::popcount(opt.clip_planes)) + "];\n";
    if (opt.point_sprite && (vs || opt.param_gen_pos != 255))
      a += "float2 sprite [[user(sprite_uv)]];\n";
    return a + "};\n";
  }
  string init() {
    string s = setup;
    if (analysis.dynamic)
      s += "float4 r[64]={};\n";
    else
      for (U i = 0; i < 64; ++i)
        if (used >> i & 1) s += "float4 " + reg(i) + "=float4(0.f);\n";
    if (needsP) s += "bool p=false;";
    if (needsPS) s += "float ps=0.f;";
    if (needsLOD) s += "float lod=0.f;";
    if (needsGH) s += "float3 gh=float3(0.f);";
    if (needsGV) s += "float3 gv=float3(0.f);";
    if (needsVI) s += "int vi=0;";
    if (needsA0) s += "int a0=0;";
    if (needsAL) s += "int al=0;";
    s += "\n";
    if (vs) {
      s += "Vary o={};\n";
      if (misc) s += "float4 aux=float4(0.f);\n";
      if ((analysis.entry[0].r[0] & 1) && (analysis.dynamic || (used & 1)))
        s += reg(0) + ".x=float(id);\n";
    } else {
      if (res.writes_depth) s += "float4 zout=float4(0.f);\n";
      for (int i = 0; i < 4; ++i)
        if ((res.color_exports >> i & 1) || (i == 0 && opt.alpha_func != 7))
          s += "float4 " + color(i) + "=float4(0.f);\n";
      for (U i = 0; i < opt.interpolator_count; ++i)
        if (i != opt.param_gen_pos && analysis.entry[0].r[i] &&
            (analysis.dynamic || (used >> i & 1))) {
          s += reg(i) + "=input." + var(i) + ";\n";
          res.interpolators_used |= 1u << i;
        }
      if (opt.param_gen_pos != 255 &&
          (analysis.dynamic || ((used >> opt.param_gen_pos) & 1))) {
        s += "float2 px=floor(input.pos.xy/sys.textureScale);\n";
        s += reg(opt.param_gen_pos) + "=float4{front?px.x:-px.x,";
        s += opt.point_sprite ? "-px.y,input.sprite.x,input.sprite.y};\n"
                              : "px.y,0.f,0.f};\n";
      }
    }
    return s;
  }
  string vertex() {
    string a = string(common) + pulling + varying();
    bool sizeExport = opt.point_sprite && misc;
    a += "inline Vary runVS(uint id" + args(false) +
         (sizeExport ? ",thread float& diameter" : "") + "){\n" + init() + body;
    if (sizeExport) a += "diameter=aux.x;\n";
    U clip = 0;
    for (U i = 0; i < 6; ++i)
      if (opt.clip_planes >> i & 1)
        a += "o.clips[" + to_string(clip++) + "]=dot(o.pos,sys.plane[" +
             to_string(i) + "]);\n";
    a += R"MSL(
 float4 pos=o.pos;
 if(sys.flags&4u)pos.w=1.f/pos.w;
 if(sys.flags&1u)pos.xy*=pos.w;
 if(sys.flags&2u)pos.z*=pos.w;
 pos.xyz=pos.xyz*sys.scale.xyz+sys.offset.xyz*pos.w;
 o.pos=pos;
)MSL";

    a += "return o;}\nvertex Vary vs_main(uint id [[vertex_id]],uint instance "
         "[[instance_id]]" +
         args(true) + "){\n";
    string pass = ",sys,fc,bl,ft,mem";
    for (auto& t : res.textures)
      pass +=
          ",tex" + to_string(t.metal_index) + ",smp" + to_string(t.metal_index);
    if (sizeExport) pass += ",diameter";
    pass += ")";
    if (opt.rect_list) {
      a += "Vary corners[3];for(uint "
           "j=0;j<3;++j)corners[j]=runVS(instance*3u+j" +
           pass + ";\n";
      a += R"MSL(
 float2 a=corners[1].pos.xy-corners[2].pos.xy;
 float2 b=corners[2].pos.xy-corners[0].pos.xy;
 float2 c=corners[0].pos.xy-corners[1].pos.xy;
 float x=dot(a,a),y=dot(b,b),z=dot(c,c);
 uint k=x>=y&&x>=z?0u:y>=z?1u:2u;
 if(id<3u)return corners[(k+id)%3u];
 Vary u=corners[(k+1u)%3u],v=corners[(k+2u)%3u],w=corners[k];
 u.pos=u.pos+v.pos-w.pos;
)MSL";
      for (U i = 0; i < opt.interpolator_count; ++i) {
        string f = "." + var(i);
        a += "u" + f + "=u" + f + "+v" + f + "-w" + f + ";\n";
      }
      for (U i = 0; i < clip; ++i) {
        string f = ".clips[" + to_string(i) + "]";
        a += "u" + f + "=u" + f + "+v" + f + "-w" + f + ";\n";
      }
      a += "return u;\n";
    } else if (opt.point_sprite) {
      if (sizeExport) a += "float diameter;\n";
      a += "Vary o=runVS(instance" + pass + ";\n";
      a += "o.sprite=float2{float(id&1u),float((id>>1)&1u)};\n";
      a += sizeExport ? "float2 size=float2(max(diameter,0.f));\n"
                      : "float2 size=sys.point;\n";
      a += "o.pos.xy+=float2{(id&1u)?1.f:-1.f,(id&2u)?-1.f:1.f}*0.5f*size*sys."
           "pointNDC*o.pos.w;return o;\n";
    } else
      a += "return runVS(id" + pass + ";\n";
    return a + "}\n";
  }
  string pixel() {
    U mask = res.color_exports & opt.color_targets;
    bool output = mask || res.writes_depth;
    string locals = init();
    string a = string(common) + varying();
    if (mask & opt.float10_targets) {
      // The ordered lower-bound test also maps NaN to zero.
      a += R"MSL(inline float4 clampFloat10(float4 v) {
  const float4 limit = float4{31.875f,31.875f,31.875f,1.f};
  v = select(float4(0.f),v,v>0.f);
  return select(v,limit,v>limit);
}
)MSL";
    }
    if (output) {
      a += "struct Pixel {\n";
      for (U i = 0; i < 4; ++i)
        if (mask >> i & 1)
          a += "float4 " + color(i) + " [[color(" + to_string(i) + ")]];\n";
      if (res.writes_depth) a += "float depth [[depth(any)]];\n";
      a += "};\n";
    }
    a += string("fragment ") + (output ? "Pixel" : "void") +
         " ps_main(Vary input [[stage_in]]" +
         (opt.param_gen_pos != 255 ? ",bool front [[front_facing]]" : "") +
         args(true) + "){\n" + locals + body;
    if (opt.alpha_func != 7) {
      res.kills = true;
      constexpr const char* fn[] = {"", "<", "==", "<=", ">", "!=", ">="};
      if (!opt.alpha_func)
        a += "discard_fragment();\n";
      else
        a += string("if(!(col0.w") + fn[opt.alpha_func] +
             "sys.ref))discard_fragment();\n";
    }
    if (output) {
      a += "Pixel o;\n";
      for (U i = 0; i < 4; ++i) {
        if (!(mask >> i & 1)) continue;
        string value = color(i) + "*sys.color." + xyzw[i];
        if (opt.float10_targets >> i & 1) value = "clampFloat10(" + value + ")";
        a += "o." + color(i) + "=" + value + ";\n";
      }
      if (res.writes_depth) a += "o.depth=zout.x;\n";
      a += "return o;\n";
    }
    return a + "}\n";
  }
  // Visit each reachable function at its greatest known call depth. Forward
  // traversal follows both outcomes of conditional transfers.
  std::vector<int> visited;
  void validateCalls(U start, int depth) {
    if (depth > 4) fail("call depth exceeds four at CF " + to_string(start));
    if (visited.empty()) visited.assign(prog.size(), -1);
    std::vector<U> pending{start};
    while (!pending.empty()) {
      U i = pending.back();
      pending.pop_back();
      if (i >= prog.size() || visited[i] >= depth) continue;
      visited[i] = depth;
      auto& cf = prog[i];
      if (cf.op == 9) validateCalls(cf.addr, depth + 1);
      if (cf.op == 11) pending.push_back(cf.addr);
      if (cf.op == 2 || (cf.op == 10 && depth) ||
          (cf.op == 11 && cf.unconditional()))
        continue;
      pending.push_back(i + 1);
    }
  }
  // Compilers put literals at c255, so shaders read few constants spread over
  // the whole file. Renumber them densely so the backend uploads only those.
  void packConstants() {
    std::array<U, 256> packed{};
    for (U i = 0; i < 256; ++i)
      if (constants[i]) {
        packed[i] = U(res.float_constant_map.size());
        res.float_constant_map.push_back(uint8_t(i));
      }
    res.float_constants = U(res.float_constant_map.size());
    string out;
    size_t from = 0;
    for (size_t at; (at = res.msl.find("fc[", from)) != string::npos;) {
      at += 3;
      const size_t end = res.msl.find(']', at);
      out.append(res.msl, from, at - from);
      out += to_string(packed[std::stoul(res.msl.substr(at, end - at))]);
      from = end;
    }
    res.msl = out.append(res.msl, from);
  }
  void run() {
    for (auto& cf : prog) {
      if (cf.op == 12 && cf.alloc() == 3) res.uses_memexport = true;
      for (auto& t : cf.code)
        if (!t.fetch && t.exp() && t.vd() >= 32 && t.vd() <= 37)
          res.uses_memexport = true;
    }
    if (res.uses_memexport) fail("memory export is unsupported");
    if (opt.interpolator_count > 16 || opt.alpha_func > 7 ||
        opt.color_targets > 15 || opt.float10_targets > 15 ||
        (opt.rect_list && opt.point_sprite))
      fail("invalid shader options");
    if (opt.clip_planes > 63 ||
        (opt.param_gen_pos != 255 && opt.param_gen_pos >= 16))
      fail("invalid clip plane mask or param_gen_pos");
    // param_gen_pos has already been resolved by the backend from the control
    // registers. Reject cross-loop branches which could overflow the dispatch
    // stack.
    std::vector<U> loops, scope(prog.size());
    for (U i = 0; i < prog.size(); ++i) {
      auto& cf = prog[i];
      scope[i] = loops.empty() ? 0 : loops.back() + 1;
      if (cf.op == 7) {
        needsAL = true;
        if (loops.size() >= 4)
          fail("loop nesting exceeds four at CF " + to_string(i));
        loops.push_back(i);
      }
      if (cf.op == 8) {
        if (loops.empty() || loops.back() + 1 != cf.addr ||
            prog[loops.back()].addr != i + 1 ||
            prog[loops.back()].loop() != cf.loop())
          fail("unmatched endloop at CF " + to_string(i));
        loops.pop_back();
      }
    }
    if (!loops.empty()) fail("unterminated loop");
    for (U i = 0; i < prog.size(); ++i) {
      auto& cf = prog[i];
      if (cf.op == 11 && (scope[cf.addr] != scope[i] || cf.addr == i))
        fail("invalid jump at CF " + to_string(i));
      if (cf.op == 9 && (scope[cf.addr] || scope[i]))
        fail("call across loop boundary at CF " + to_string(i));
      if (cf.op == 10 && scope[i])
        fail("return from inside loop at CF " + to_string(i));
    }
    if (analysis.calls) validateCalls(0, 0);
    flow();
    if (vs && (res.interpolators_used >> opt.interpolator_count))
      fail("VS exports beyond interpolator_count");
    res.msl = vs ? vertex() : pixel();
    if (!relativeConstants) packConstants();
    res.ok = true;
  }
};
}  // namespace
ShaderResult TranslateShader(const uint32_t* code, uint32_t n,
                             const ShaderOptions& options) {
  ShaderResult r;
  try {
    auto p = xenos::decode(code, n);
    Writer(p, options, r).run();
  } catch (const std::exception& e) {
    r.error = e.what();
  }
  return r;
}
}  // namespace pgr4::gfx
