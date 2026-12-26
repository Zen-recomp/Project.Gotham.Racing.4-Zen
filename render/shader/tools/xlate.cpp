#include <iostream>
#include <map>
#include <sstream>

#include "corpus.h"
using namespace corpus;
using Table = std::map<string, std::map<string, int>>;

struct Listing {
  std::ifstream in;
  int line = 0;
  U compared = 0;
  string current, op, addr, predicate;
  explicit Listing(fs::path file) {
    file.replace_filename(file.stem().stem().string() +
                          file.extension().string());
    in.open(file);
    if (!in) fail("missing listing");
    next();
  }
  void next() {
    op.clear();
    addr.clear();
    predicate.clear();
    while (std::getline(in, current)) {
      ++line;
      auto end = current.find("*/");
      if (end != string::npos) {
        std::istringstream(current.substr(2, end - 2)) >> addr;
      }
      std::istringstream tokens(
          current.substr(end == string::npos ? 0 : end + 2));
      if (!(tokens >> op) || op == "label") continue;
      if (op == "+") {
        addr = "+";
        tokens >> op;
      }
      if (op == "(p0)" || op == "(!p0)") {
        predicate = op;
        tokens >> op;
      }
      return;
    }
  }
  void expect(bool yes, const string& expected) {
    if (!yes)
      fail("listing line " + to_string(line) + " expected " + expected +
           " got " + addr + " " + predicate + " " + op);
  }
  void contains(const string& text) {
    auto pos = current.find(text);
    expect(pos != string::npos, text);
    auto end = pos + text.size();
    expect(end == current.size() || current[end] < '0' || current[end] > '9',
           text);
  }
  void check(string address, string name, int pred = -1) {
    string p = pred < 0 ? "" : pred ? "(p0)" : "(!p0)";
    expect(addr == address && op == name && predicate == p,
           address + " " + p + " " + name);
    ++compared;
    next();
  }
  void compare(const Program& prog, Table& table) {
    U index = 0;
    for (auto& cf : prog) {
      string name = cfName[cf.op];
      if (cf.op == 11)
        name = cf.unconditional() ? "jmp"
               : cf.predicated()  ? "jmp_pred"
                                  : "cjmp";
      ++table["CF"][name];
      int pred = -1;
      if (cf.op == 5 || cf.op == 6) {
        name = cf.end() ? "exece" : "exec";
        pred = cf.condition();
      }
      if (cf.op == 13 || cf.op == 14) name = cf.end() ? "cexece" : "cexec";
      if (cf.op == 7 || cf.op == 8 || cf.op == 9 || cf.op == 11)
        contains("L" + to_string(cf.addr));
      if (cf.op == 7 || cf.op == 8) contains("i" + to_string(cf.loop()));
      if (cf.op == 8 && bits(cf.raw, 21)) pred = cf.condition();
      if (name == "jmp_pred") {
        name = "jmp";
        pred = cf.condition();
      }
      if (name == "cjmp" || name == "cexec" || name == "cexece")
        contains(string(cf.condition() ? " b" : " !b") + to_string(cf.flag()));
      check(to_string(index / 2) + "." + to_string(index % 2), name, pred);
      ++index;
      for (auto& t : cf.code) {
        string pc = to_string(t.pc);
        if (t.sync) {
          check(pc, "serialize");
          pc.clear();
        }
        int cond = t.pred() ? int(t.sense()) : -1;
        if (t.fetch) {
          name = fetchName(t.op());
          if (!t.op()) {
            name += t.mini() ? "_mini" : "_full";
            ++table["vertex format"][formatName(t.fmt())];
            contains("FMT_" + string(formatName(t.fmt())));
            // The listing counts down from the last physical vertex slot.
            if (!t.mini()) contains("vf" + to_string(95 - t.vf()) + ",");
          } else if (t.op() < 24) {
            name += dimName[t.dim()];
            ++table["texture dimension"][dimName[t.dim()]];
            contains("tf" + to_string(t.slot()));
          }
          check(pc, name, cond);
          ++table["fetch"][name];
        } else {
          string v = string(vecName[t.v()]) + (bits(t.a, 24) ? "_sat" : "");
          string s = string(scName[t.s()]) + (bits(t.a, 25) ? "_sat" : "");
          // Listings may show filler max and retain_prev operations even
          // when they have no destination. Require every effectful half.
          if (t.hasV() || op == v) {
            check(pc, v, cond);
            ++table["vector"][vecName[t.v()]];
            pc = "+";
          }
          if (t.s() != 50 || t.smask() || pc != "+" || addr == "+") {
            check(pc, s, cond);
            ++table["scalar"][scName[t.s()]];
          }
        }
      }
    }
    expect(op.empty(), "end of listing");
  }
};

int main(int argc, char** argv) try {
  if (argc != 2) {
    std::cerr << "usage: xlate <folder>\n";
    return 2;
  }
  Table table;
  U vs = 0, ps = 0, errors = 0, checks = 0;
  for (auto& file : paths(argv[1])) try {
      auto w = read(file);
      auto p = decode(w.data(), w.size());
      Listing l(file);
      l.compare(p, table);
      checks += l.compared;
      ++(file.extension() == ".vert" ? vs : ps);
    } catch (const std::exception& e) {
      if (++errors <= 10)
        std::cerr << file.filename().string() << " " << e.what() << "\n";
    }
  for (auto& [kind, ops] : table)
    for (auto& [name, count] : ops)
      std::cout << kind << "\t" << name << "\t" << count << "\n";
  std::cout << "checked " << vs + ps << " (VS " << vs << ", PS " << ps
            << "), listing operations " << checks << ", errors " << errors
            << "\n";
  return errors ? 1 : 0;
} catch (const std::exception& e) {
  std::cerr << e.what() << "\n";
  return 1;
}
