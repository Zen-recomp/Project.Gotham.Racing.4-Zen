// The player's downloadable content: finds the game's marketplace packages, tells their names, copies them into the
// folder the game reads. The picked files and folders are only read.
//   dlc add <DLC folder> <file or folder>...
//   dlc list <DLC folder>
//   dlc update <new folder> <file name>=<SHA-256>,... <file or folder>...   finds the game's title update, as the
//              console keeps it (a package) or unpacked, and writes these files of it into the folder. Folders are
//              searched a few levels deep.
// Output lines, the parts divided by tabs:
//   list: "pack <bytes> <ok|incomplete> <path in the folder> <name>"
//   add:  "total <bytes>", "copied <bytes>", "added <name>", "already <name>", "refused <file> <reason>",
//         "other <number of this game's packages that are no game content, such as avatar items>",
//         "foreign <number of packages of other games>"
//   update: "update <file it came from>"
//   "error <text>". Exit code 0 only when nothing went wrong; a refused file is no error.
// Portable C++20, the same file is tested on Windows (see test_dlc.py).
//
// The header of a package (STFS): numbers are big endian, texts are UTF-16 with 128 characters for each language.
//   0x000 "LIVE", "PIRS" or "CON "      0x344 kind of content, 2 = marketplace content
//   0x32C content id, 20 bytes          0x34C size of the content, 8 bytes; it begins after the header, whose size is
//   0x340 size of the header            0x360 title id              rounded up to 4 KB
//   0x3A9 0 = all in this file, 1 = the data are in other files     0x411 names in 9 languages, the first is English
//   0x354 media id of the disc          0x379 where the list of files is (see Unpack)
#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string>
#include <tuple>
#include <vector>

#ifdef __APPLE__
#include <sys/clonefile.h>
#endif

namespace fs = std::filesystem;

namespace {

constexpr uint32_t kTitle = 0x4D5307F9;
constexpr uint32_t kMarketplace = 2;
constexpr uint32_t kTitleUpdate = 0xB0000;
constexpr size_t kHeader = 0x971A;                // up to the end of the texts
constexpr uint64_t kSpareSpace = 512ull << 20;    // left free on the disk

[[noreturn]] void Fail(const std::string& text) { throw std::runtime_error(text); }

uint32_t Be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; }
uint64_t Be64(const uint8_t* p) { return uint64_t(Be32(p)) << 32 | Be32(p + 4); }

std::string Utf8(const fs::path& path) {
  const std::u8string text = path.generic_u8string();
  return std::string(text.begin(), text.end());
}

// A tab or a line break would cut an output line in two.
std::string OneLine(std::string text) {
  for (char& c : text)
    if (uint8_t(c) < 32 || c == 127) c = ' ';
  const size_t first = text.find_first_not_of(' ');
  return first == text.npos ? "" : text.substr(first, text.find_last_not_of(' ') - first + 1);
}

std::string FromUtf16(const uint8_t* p, size_t units) {
  std::string out;
  const auto unit = [&](size_t i) { return i < units ? uint32_t(p[2 * i] << 8 | p[2 * i + 1]) : 0u; };
  for (size_t i = 0; i < units && unit(i); ++i) {
    uint32_t c = unit(i);
    if (c >= 0xD800 && c < 0xDC00 && unit(i + 1) >= 0xDC00 && unit(i + 1) < 0xE000)
      c = 0x10000 + ((c - 0xD800) << 10) + (unit(++i) - 0xDC00);
    else if (c >= 0xD800 && c < 0xE000) c = 0xFFFD;
    if (c < 0x80) {
      out += char(c);
    } else if (c < 0x800) {
      out += {char(0xC0 | c >> 6), char(0x80 | (c & 63))};
    } else if (c < 0x10000) {
      out += {char(0xE0 | c >> 12), char(0x80 | (c >> 6 & 63)), char(0x80 | (c & 63))};
    } else {
      out += {char(0xF0 | c >> 18), char(0x80 | (c >> 12 & 63)), char(0x80 | (c >> 6 & 63)), char(0x80 | (c & 63))};
    }
  }
  return OneLine(out);
}

struct Package {
  fs::path path;
  uint64_t size = 0;
  uint32_t title = 0, kind = 0, media = 0;
  bool whole = false;     // the file is as long as its header says
  bool one_file = false;  // its data are not in other files
  std::string id;         // the name the console gives the file: content id and the first byte of the title id
  std::string name;

  bool ForGame() const { return title == kTitle && kind == kMarketplace; }
};

bool Magic(const uint8_t* p) { return !std::memcmp(p, "LIVE", 4) || !std::memcmp(p, "PIRS", 4) || !std::memcmp(p, "CON ", 4); }

// False: not a package.
bool Read(const fs::path& path, Package& out) {
  std::ifstream file(path, std::ios::binary);
  std::vector<uint8_t> h(4);
  if (!file || !file.read(reinterpret_cast<char*>(h.data()), 4) || !Magic(h.data())) return false;
  h.resize(kHeader);
  if (!file.read(reinterpret_cast<char*>(h.data() + 4), std::streamsize(kHeader - 4))) return false;
  std::error_code ec;
  out = {};
  out.path = path;
  out.size = fs::file_size(path, ec);
  if (ec) return false;
  out.kind = Be32(&h[0x344]);
  out.title = Be32(&h[0x360]);
  out.media = Be32(&h[0x354]);
  out.one_file = Be32(&h[0x3A9]) == 0;
  const uint64_t header = (uint64_t(Be32(&h[0x340])) + 0xFFF) & ~uint64_t(0xFFF), content = Be64(&h[0x34C]);
  out.whole = header >= kHeader && header <= out.size && content <= out.size - header;
  for (int i = 0; i < 21; ++i) {
    char digits[3];
    std::snprintf(digits, sizeof digits, "%02X", i < 20 ? h[0x32C + i] : h[0x360]);
    out.id += digits;
  }
  for (size_t language = 0; language < 9 && out.name.empty(); ++language) out.name = FromUtf16(&h[0x411 + language * 0x100], 128);
  if (out.name.empty()) out.name = OneLine(Utf8(path.filename()));
  return true;
}

bool Hidden(const fs::path& path) { return Utf8(path.filename()).starts_with('.'); }

// Every package below `folder`. What cannot be read is left out, links are not followed.
template <typename Found>
void Walk(const fs::path& folder, const fs::path& leave_out, Found found) {
  std::error_code ec;
  for (fs::recursive_directory_iterator it(folder, fs::directory_options::skip_permission_denied, ec), end;
       !ec && it != end; it.increment(ec)) {
    std::error_code file_ec;
    if (it->is_directory(file_ec)) {
      if (Hidden(it->path()) || (!leave_out.empty() && fs::equivalent(it->path(), leave_out, file_ec)))
        it.disable_recursion_pending();
      continue;
    }
    if (Hidden(it->path()) || !it->is_regular_file(file_ec)) continue;
    if (Package p; Read(it->path(), p)) found(std::move(p));
  }
}

void Say(const char* what, uint64_t number) {
  std::printf("%s\t%llu\n", what, static_cast<unsigned long long>(number));
  std::fflush(stdout);
}
void Say(const char* what, const std::string& text) {
  std::printf("%s\t%s\n", what, text.c_str());
  std::fflush(stdout);
}

std::vector<Package> Installed(const fs::path& folder) {
  std::vector<Package> all;
  if (fs::is_directory(folder))
    Walk(folder, {}, [&](Package p) { if (p.ForGame()) all.push_back(std::move(p)); });
  std::sort(all.begin(), all.end(), [](const Package& a, const Package& b) { return std::tie(a.name, a.path) < std::tie(b.name, b.path); });
  return all;
}

int List(const fs::path& folder) {
  for (const Package& p : Installed(folder)) {
    const std::string place = Utf8(p.path.lexically_relative(folder));
    if (place != OneLine(place)) continue;
    std::printf("pack\t%llu\t%s\t%s\t%s\n", static_cast<unsigned long long>(p.size), p.whole ? "ok" : "incomplete",
                place.c_str(), p.name.c_str());
  }
  return 0;
}

// Our own name for a copy that is not complete. The game does not look at names that begin with a dot.
fs::path PartName(const fs::path& folder, const std::string& id) { return folder / ("." + id + ".part"); }

void Copy(const Package& p, const fs::path& part, uint64_t& copied) {
  std::error_code ec;
  fs::remove(part, ec);
#ifdef __APPLE__
  // On one APFS disk the copy takes no space and no time.
  if (clonefile(p.path.c_str(), part.c_str(), 0) == 0) {
    Say("copied", copied += p.size);
    return;
  }
#endif
  const uint64_t free = fs::space(part.parent_path()).available;
  if (free < p.size + kSpareSpace)
    Fail("not enough free space: " + std::to_string((p.size + kSpareSpace) / 1000000 + 1) + " MB needed, " +
         std::to_string(free / 1000000) + " MB free");
  std::ifstream in(p.path, std::ios::binary);
  std::ofstream out(part, std::ios::binary | std::ios::trunc);
  if (!in) Fail(p.name + " cannot be read");
  if (!out) Fail("the folder for downloadable content cannot be written");
  std::vector<char> block(4u << 20);
  for (uint64_t done = 0; done < p.size;) {
    const uint64_t size = std::min<uint64_t>(block.size(), p.size - done);
    if (!in.read(block.data(), std::streamsize(size))) Fail(p.name + " cannot be read");
    if (!out.write(block.data(), std::streamsize(size))) Fail(p.name + " cannot be written");
    done += size;
    Say("copied", copied += size);
  }
  out.close();
  if (!out) Fail(p.name + " cannot be written");
}

// What an earlier run left when it was stopped in the middle of a copy.
void RemoveParts(const fs::path& folder) {
  std::vector<fs::path> old;
  for (const fs::directory_entry& e : fs::directory_iterator(folder)) {
    const std::string name = Utf8(e.path().filename());
    if (name.size() == 48 && name.starts_with('.') && name.ends_with(".part") && e.is_regular_file()) old.push_back(e.path());
  }
  for (const fs::path& path : old) fs::remove(path);
}

int Add(const fs::path& folder, const std::vector<fs::path>& picked) {
  std::vector<Package> wanted;
  std::set<std::string> seen;
  uint64_t other = 0, foreign = 0, total = 0;
  const auto take = [&](Package p) {
    if (p.title != kTitle) return void(++foreign);
    if (p.kind == kTitleUpdate)
      return Say("refused", OneLine(Utf8(p.path.filename())) + "\tthis is a title update, which the installer takes, not downloadable content");
    if (p.kind != kMarketplace) return void(++other);
    const std::string file = OneLine(Utf8(p.path.filename()));
    if (!p.one_file) return Say("refused", file + "\tthis kind of package is not supported");
    if (!p.whole) return Say("refused", file + "\tthe file is not complete");
    if (!seen.insert(p.id).second) return;
    total += p.size;
    wanted.push_back(std::move(p));
  };
  for (const fs::path& path : picked) {
    std::error_code ec;
    if (fs::is_directory(path, ec)) {
      Walk(path, folder, take);
    } else if (Package p; Read(path, p)) {
      take(std::move(p));
    } else {
      Say("refused", OneLine(Utf8(path.filename())) + (fs::exists(path, ec) ? "\tthis is not a package" : "\tthis file cannot be read"));
    }
  }
  std::sort(wanted.begin(), wanted.end(), [](const Package& a, const Package& b) { return a.name < b.name; });
  if (!wanted.empty()) {
    fs::create_directories(folder);
    RemoveParts(folder);
    std::set<std::string> here;
    for (const Package& p : Installed(folder))
      if (p.whole) here.insert(p.id);
    Say("total", total);
    uint64_t copied = 0;
    for (const Package& p : wanted) {
      if (here.contains(p.id)) {
        Say("already", p.name);
        Say("copied", copied += p.size);
        continue;
      }
      const fs::path part = PartName(folder, p.id);
      try {
        Copy(p, part, copied);
        Package check;
        if (!Read(part, check) || check.id != p.id || !check.whole) Fail(p.name + " was not copied completely");
        fs::rename(part, folder / p.id);
      } catch (...) {
        std::error_code ec;
        fs::remove(part, ec);
        throw;
      }
      Say("added", p.name);
    }
  }
  if (other) Say("other", other);
  if (foreign) Say("foreign", foreign);
  return 0;
}

// ---- The title update -----------------------------------------------------------------------------------------------

std::string Sha256(const std::vector<uint8_t>& data) {
  static constexpr uint32_t k[64] = {
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
      0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
      0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
      0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
      0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
      0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
      0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
      0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
  };
  std::array<uint32_t, 8> h = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                               0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  std::vector<uint8_t> all = data;
  all.push_back(0x80);
  while (all.size() % 64 != 56) all.push_back(0);
  for (int i = 7; i >= 0; --i) all.push_back(uint8_t(uint64_t(data.size()) * 8 >> (8 * i)));
  for (size_t at = 0; at < all.size(); at += 64) {
    uint32_t w[64];
    for (size_t i = 0; i < 16; ++i) w[i] = Be32(&all[at + 4 * i]);
    for (size_t i = 16; i < 64; ++i)
      w[i] = w[i - 16] + w[i - 7] + (std::rotr(w[i - 15], 7) ^ std::rotr(w[i - 15], 18) ^ w[i - 15] >> 3) +
             (std::rotr(w[i - 2], 17) ^ std::rotr(w[i - 2], 19) ^ w[i - 2] >> 10);
    std::array<uint32_t, 8> v = h;
    for (size_t i = 0; i < 64; ++i) {
      const uint32_t t1 = v[7] + (std::rotr(v[4], 6) ^ std::rotr(v[4], 11) ^ std::rotr(v[4], 25)) +
                          ((v[4] & v[5]) ^ (~v[4] & v[6])) + k[i] + w[i];
      const uint32_t t2 = (std::rotr(v[0], 2) ^ std::rotr(v[0], 13) ^ std::rotr(v[0], 22)) +
                          ((v[0] & v[1]) ^ (v[0] & v[2]) ^ (v[1] & v[2]));
      v = {t1 + t2, v[0], v[1], v[2], v[3] + t1, v[4], v[5], v[6]};
    }
    for (size_t i = 0; i < 8; ++i) h[i] += v[i];
  }
  std::string text;
  for (uint32_t x : h) {
    char digits[9];
    std::snprintf(digits, sizeof digits, "%08x", x);
    text += digits;
  }
  return text;
}

constexpr uintmax_t kMostUpdate = 64u << 20;  // the game's own is 2 MB

std::vector<uint8_t> Whole(const fs::path& path) {
  std::error_code ec;
  const uintmax_t size = fs::file_size(path, ec);
  if (ec || size > kMostUpdate) return {};
  std::vector<uint8_t> data(static_cast<size_t>(size));
  std::ifstream file(path, std::ios::binary);
  if (!file || !file.read(reinterpret_cast<char*>(data.data()), std::streamsize(size))) return {};
  return data;
}

std::string Lower(std::string text) {
  for (char& c : text) c = c >= 'A' && c <= 'Z' ? char(c + 32) : c;
  return text;
}

// One file of a package, by its name; empty when there is none or the package is damaged.
// Blocks of 4 KB follow the header. Before every 170 of them is a table with 24 bytes for each (the last 3: the block
// that comes next in the file), and before every 170 tables one more table. Packages the console may also write to
// keep each table twice.
std::vector<uint8_t> Unpack(const std::vector<uint8_t>& p, const std::string& wanted) {
  constexpr size_t kBlock = 0x1000, kPer = 170;
  if (p.size() < kHeader) return {};
  const size_t start = (size_t(Be32(&p[0x340])) + 0xFFF) & ~size_t(0xFFF);
  const size_t copies = p[0x37B] & 1 ? 1 : 2;
  const auto le24 = [&](size_t at) { return size_t(p[at]) | size_t(p[at + 1]) << 8 | size_t(p[at + 2]) << 16; };
  const auto tables = [&](size_t n) {  // before block n
    size_t count = (n / kPer + 1) * copies;
    if (n >= kPer) count += (n / (kPer * kPer) + 1) * copies;
    return count;
  };
  const auto place = [&](size_t n) { return start + (n + tables(n)) * kBlock; };
  const auto next = [&](size_t n) -> size_t {
    const size_t entry = place(n - n % kPer) - copies * kBlock + n % kPer * 24 + 21;
    return entry + 3 <= p.size() ? size_t(p[entry]) << 16 | size_t(p[entry + 1]) << 8 | p[entry + 2] : 0xFFFFFF;
  };
  const size_t list_blocks = p[0x37C] | p[0x37D] << 8;
  size_t block = le24(0x37E);
  for (size_t i = 0; i < list_blocks && block != 0xFFFFFF; ++i, block = next(block)) {
    const size_t at = place(block);
    if (at + kBlock > p.size()) return {};
    for (size_t e = at; e < at + kBlock; e += 64) {
      const size_t length = p[e + 0x28] & 63;
      const std::string name(reinterpret_cast<const char*>(&p[e]), std::min<size_t>(length, 40));
      if (p[e + 0x28] & 0x80 || Lower(name) != Lower(wanted)) continue;
      const size_t size = Be32(&p[e + 0x34]);
      if (size > p.size()) return {};
      std::vector<uint8_t> out;
      out.reserve(size);
      for (size_t n = le24(e + 0x2F); out.size() < size; n = next(n)) {
        const size_t from = place(n), part = std::min(kBlock, size - out.size());
        if (n == 0xFFFFFF || from + part > p.size()) return {};
        out.insert(out.end(), p.begin() + std::ptrdiff_t(from), p.begin() + std::ptrdiff_t(from + part));
      }
      return out;
    }
  }
  return {};
}

struct Wanted {
  std::string name, sum;
  std::vector<uint8_t> data;
};

// The file with this name in a folder, in any spelling.
fs::path Beside(const fs::path& folder, const std::string& name) {
  std::error_code ec;
  for (fs::directory_iterator it(folder, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec))
    if (Lower(Utf8(it->path().filename())) == Lower(name)) return it->path();
  return folder / name;
}

int Update(const fs::path& folder, const std::string& list, const std::vector<fs::path>& picked) {
  std::vector<Wanted> files;
  for (size_t at = 0; at < list.size();) {
    const size_t end = std::min(list.find(',', at), list.size()), is = list.find('=', at);
    if (is >= end) Fail("usage: <file name>=<SHA-256>,...");
    files.push_back({list.substr(at, is - at), list.substr(is + 1, end - is - 1), {}});
    at = end + 1;
  }
  if (files.empty()) Fail("usage: <file name>=<SHA-256>,...");
  std::string other;  // why the best of the files that were no good was no good
  const auto take = [&](const fs::path& path) {
    const std::string name = Utf8(path.filename());
    Package p;
    if (Read(path, p)) {
      if (p.title != kTitle || p.kind != kTitleUpdate) return false;
      const std::vector<uint8_t> package = Whole(path);
      for (Wanted& w : files) w.data = Unpack(package, w.name);
      if (files[0].data.empty()) other = "the title update " + OneLine(name) + " is not complete";
    } else if (Lower(name) == Lower(files[0].name)) {
      for (Wanted& w : files) w.data = Whole(Beside(path.parent_path(), w.name));
    } else {
      return false;
    }
    if (files[0].data.empty()) return false;
    if (Sha256(files[0].data) != files[0].sum) {
      char media[9];
      std::snprintf(media, sizeof media, "%08X", p.media);
      other = OneLine(name) + " is a title update for another version of the game" + (p.media ? std::string(" (media ID ") + media + ")" : "");
      return false;
    }
    for (const Wanted& w : files)
      if (w.data.empty() || Sha256(w.data) != w.sum) {
        other = "the title update's file " + w.name + " is missing or damaged (beside " + OneLine(name) + ")";
        return false;
      }
    fs::create_directories(folder);
    // The first file tells that the update is there, so it is written last.
    for (size_t i = files.size(); i-- > 0;) {
      const fs::path target = folder / files[i].name;
      fs::path part = target;
      part += ".part";
      std::ofstream out(part, std::ios::binary | std::ios::trunc);
      out.write(reinterpret_cast<const char*>(files[i].data.data()), std::streamsize(files[i].data.size()));
      out.close();
      if (!out) Fail("the title update cannot be written");
      fs::rename(part, target);
    }
    Say("update", OneLine(name));
    return true;
  };
  for (const fs::path& path : picked) {
    std::error_code ec;
    if (!fs::is_directory(path, ec)) {
      if (take(path)) return 0;
      if (other.empty() && picked.size() == 1) Fail(OneLine(Utf8(path.filename())) + " is not a title update of this game");
      continue;
    }
    int seen = 0;
    for (fs::recursive_directory_iterator it(path, fs::directory_options::skip_permission_denied, ec), end; !ec && it != end; it.increment(ec)) {
      if (++seen > 20000) break;
      std::error_code file_ec;
      if (it->is_directory(file_ec)) {
        if (Hidden(it->path()) || it.depth() >= 4) it.disable_recursion_pending();
      } else if (!Hidden(it->path()) && it->is_regular_file(file_ec) && take(it->path())) {
        return 0;
      }
    }
  }
  Fail(other.empty() ? "no title update of this game was found" : other);
}

}  // namespace

int main(int argc, char** argv) {
  const std::string what = argc > 1 ? argv[1] : "";
  try {
    if (what == "list" && argc == 3) return List(argv[2]);
    if (what == "update" && argc > 4) return Update(argv[2], argv[3], std::vector<fs::path>(argv + 4, argv + argc));
    if (what == "add" && argc > 3) return Add(argv[2], std::vector<fs::path>(argv + 3, argv + argc));
  } catch (const fs::filesystem_error& e) {
    Say("error", "the folder for downloadable content cannot be used (" + OneLine(e.code().message()) + ")");
    return 1;
  } catch (const std::exception& e) {
    Say("error", OneLine(e.what()));
    return 1;
  }
  Say("error", "usage: dlc add <DLC folder> <file or folder>...  |  dlc list <DLC folder>  |  "
               "dlc update <new folder> <file name>=<SHA-256>,... <file or folder>...");
  return 2;
}
