// clang++ -std=c++20 vertex_layouts_test.cpp && run it in a scratch folder
#include "../src/vertex_layouts.h"

#define CHECK(x) \
  if (!(x)) return std::printf("FAILED line %d: %s\n", __LINE__, #x), 1

int main() {
  using pgr4::gfx::VertexLayouts;
  const char* path = "layouts_test.txt";
  std::remove(path);
  const std::vector<uint32_t> loaded = {1, 2, 3, 4}, a = {1, 9, 3, 4}, b = {1, 2, 0xFFFFFFFF, 0};
  {
    VertexLayouts l;
    l.WriteTo(path);
    CHECK(l.Learn(7, loaded, a) && l.Learn(7, loaded, b));
    CHECK(!l.Learn(7, loaded, a) && !l.Learn(7, loaded, loaded) && !l.Learn(7, loaded, {1}));
    CHECK(l.Versions(7, loaded).size() == 2 && l.Versions(8, loaded).empty());
  }
  if (std::FILE* f = std::fopen(path, "a")) {  // damage: garbage, no value, huge position, cut off
    std::fputs("hello\n7 1\n7 1:\n7 fffff:1\n\n0 1:1\n7 0:5 x\n7 100:5\n7 0:12", f);
    std::fclose(f);
  }
  VertexLayouts l;
  l.Read(path), l.Read(path), l.Read("missing.txt");
  const auto v = l.Versions(7, loaded);  // 100:5 is well formed but does not fit this shader
  CHECK(v.size() == 2 && v[0] == a && v[1] == b);
  std::remove(path);
  std::printf("vertex layouts: passed\n");
}
