// Copies the files out of an Xbox 360 disc image (XDVDFS). The image is only read.
//   xiso <image> <folder> [name]     name: copy just this file of the disc's top folder
// The folder must be new or empty. Everything in the image's file table is checked, and the free space too, before the
// first byte is written. Output lines: "total <bytes>", "copied <bytes>", "error <text>". Exit code 0 only on success.
// Portable C++20, the same file is tested on Windows (see test_xiso.py).
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

constexpr uint64_t kSector = 2048;
constexpr uint64_t kMaxTable = 16u << 20;  // bytes of one folder's table
constexpr size_t kMaxFiles = 100000;
constexpr int kMaxDepth = 16;
constexpr uint64_t kSpareSpace = 512ull << 20;  // left free on the disk

struct Entry {
  std::string path;  // relative, with /
  uint64_t offset = 0, size = 0;
  bool folder = false;
};

[[noreturn]] void Fail(const std::string& text) { throw std::runtime_error(text); }

uint32_t Le32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24; }
uint32_t Le16(const uint8_t* p) { return p[0] | p[1] << 8; }

std::string Lower(std::string s) {
  for (char& c : s)
    if (c >= 'A' && c <= 'Z') c = char(c + 32);
  return s;
}

class Image {
 public:
  explicit Image(const fs::path& path) : file_(path, std::ios::binary) {
    if (!file_) Fail("the disc image cannot be opened");
    file_.seekg(0, std::ios::end);
    size_ = uint64_t(std::streamoff(file_.tellg()));
  }

  void Read(uint64_t offset, void* to, uint64_t size) {
    if (offset > size_ || size > size_ - offset) Fail("the disc image is incomplete");
    file_.clear();
    file_.seekg(std::streamoff(offset));
    file_.read(static_cast<char*>(to), std::streamsize(size));
    if (!file_ || uint64_t(file_.gcount()) != size) Fail("the disc image cannot be read");
  }

  // Finds the game partition and lists all files and folders, parents first.
  std::vector<Entry> List() {
    static constexpr char kMagic[] = "MICROSOFT*XBOX*MEDIA";
    static constexpr uint64_t kStarts[] = {0, 0xFD90000, 0x2080000, 0x18300000};
    for (uint64_t start : kStarts) {
      const uint64_t at = start + 32 * kSector;
      if (at + kSector > size_) continue;
      uint8_t head[kSector];
      Read(at, head, kSector);
      if (std::memcmp(head, kMagic, 20) || std::memcmp(head + kSector - 20, kMagic, 20)) continue;
      base_ = start;
      Folder(Le32(head + 20), Le32(head + 24), "", 0);
      return std::move(entries_);
    }
    Fail("this is not an Xbox 360 disc image");
  }

 private:
  uint64_t Place(uint32_t sector, uint64_t size) const {
    const uint64_t offset = base_ + sector * kSector;
    if (offset > size_ || size > size_ - offset) Fail("the disc image is incomplete");
    return offset;
  }

  void Folder(uint32_t sector, uint32_t size, const std::string& path, int depth) {
    if (!size) return;
    if (depth > kMaxDepth || size > kMaxTable) Fail("the disc image has a damaged folder");
    if (!folders_.insert(sector).second) Fail("the disc image has a folder inside itself");
    std::vector<uint8_t> table(size);
    Read(Place(sector, size), table.data(), size);
    std::vector<uint32_t> todo{0};  // a binary tree of entries, positions in 4-byte units
    std::set<uint32_t> seen;
    std::set<std::string> names;
    while (!todo.empty()) {
      const uint32_t at = todo.back() * 4;
      todo.pop_back();
      if (!seen.insert(at).second) Fail("the disc image has a damaged folder");
      if (at + 14 > size) Fail("the disc image has a damaged folder");
      const uint8_t* e = &table[at];
      const uint32_t left = Le16(e), right = Le16(e + 2), start = Le32(e + 4), length = Le32(e + 8), n = e[13];
      if (left == 0xFFFF) {  // padding: only an empty folder starts with it
        if (at) Fail("the disc image has a damaged folder");
        return;
      }
      if (left) todo.push_back(left);
      if (right) todo.push_back(right);
      if (at + 14 + n > size) Fail("the disc image has a damaged folder");
      const std::string name(reinterpret_cast<const char*>(e + 14), n);
      if (!GoodName(name) || !names.insert(Lower(name)).second) Fail("the disc image has a bad file name");
      if (!depth && Lower(name) == "$systemupdate") continue;  // the console's own update, not used
      if (entries_.size() >= kMaxFiles) Fail("the disc image has too many files");
      Entry entry{path + name, 0, 0, (e[12] & 0x10) != 0};
      if (!entry.folder) entry.size = length, entry.offset = Place(start, length);
      const std::string inner = entry.path + "/";
      const bool folder = entry.folder;
      entries_.push_back(std::move(entry));
      if (folder) Folder(start, length, inner, depth + 1);
    }
  }

  static bool GoodName(const std::string& name) {
    if (name.empty() || name == "." || name == "..") return false;
    return std::all_of(name.begin(), name.end(),
                       [](char c) { return c >= 32 && c < 127 && !std::strchr("/\\:*?\"<>|", c); });
  }

  std::ifstream file_;
  uint64_t size_ = 0, base_ = 0;
  std::vector<Entry> entries_;
  std::set<uint32_t> folders_;
};

void Say(const char* what, uint64_t bytes) {
  std::printf("%s %llu\n", what, static_cast<unsigned long long>(bytes));
  std::fflush(stdout);
}

void Run(const fs::path& source, const fs::path& out, const std::string& only) {
  Image image(source);
  std::vector<Entry> entries = image.List();
  if (!only.empty())
    std::erase_if(entries, [&](const Entry& e) { return e.folder || Lower(e.path) != Lower(only); });
  const char* need = only.empty() ? "default.xex" : only.c_str();
  if (std::none_of(entries.begin(), entries.end(), [&](const Entry& e) { return !e.folder && Lower(e.path) == Lower(need); }))
    Fail(std::string("the disc image has no ") + need);

  uint64_t total = 0;  // cannot overflow: at most kMaxFiles times 4 GB
  for (const Entry& e : entries) total += e.size;
  fs::create_directories(out);
  if (!fs::is_empty(out)) Fail("the destination folder is not empty");
  const uint64_t free = fs::space(out).available;
  if (free < total + kSpareSpace)
    Fail("not enough free space: " + std::to_string((total + kSpareSpace) / 1000000000 + 1) + " GB needed, " +
         std::to_string(free / 1000000000) + " GB free");
  Say("total", total);

  std::vector<char> block(8u << 20);
  uint64_t copied = 0;
  for (const Entry& e : entries) {
    const fs::path target = out / e.path;
    if (e.folder) {
      fs::create_directory(target);
      continue;
    }
    std::ofstream file(target, std::ios::binary | std::ios::trunc);
    if (!file) Fail("cannot create " + e.path);
    for (uint64_t done = 0; done < e.size;) {
      const uint64_t part = std::min<uint64_t>(block.size(), e.size - done);
      image.Read(e.offset + done, block.data(), part);
      if (!file.write(block.data(), std::streamsize(part))) Fail("cannot write " + e.path);
      done += part, copied += part;
      Say("copied", copied);
    }
    file.close();
    if (!file) Fail("cannot write " + e.path);
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3 || argc > 4) {
    std::printf("error usage: xiso <image> <new folder> [name]\n");
    return 2;
  }
  try {
    Run(argv[1], argv[2], argc > 3 ? argv[3] : "");
  } catch (const fs::filesystem_error& e) {
    std::printf("error the destination cannot be written (%s)\n", e.code().message().c_str());
    return 1;
  } catch (const std::exception& e) {
    std::printf("error %s\n", e.what());
    return 1;
  }
  return 0;
}
