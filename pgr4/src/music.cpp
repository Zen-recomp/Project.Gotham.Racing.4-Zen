// The console's music player (XMP, app 0xFA), after Xenia's xmp_app.cc (message numbers and structures).
// The SDK keeps the player's lists but plays nothing, so all of the app's messages end here.
//
// PGR4_MUSIC=0:     off, the SDK answers again.
// PGR4_MUSIC_LOG=1: every message in the log.

#include "music.h"

#include "generated/default/pgr4_funcs.h"
#include "song_decoder.h"

#include <rex/apu/audio_system.h>
#include <rex/filesystem/file.h>
#include <rex/filesystem/file_system.h>
#include <rex/kernel/object/notification_broadcaster.h>
#include <rex/kernel/title_runtime.h>
#include <rex/memory/mapped_ptr.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <random>
#include <semaphore>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr u32 kXmp = 0xFA;
constexpr u32 kOk = 0, kFail = 0x80004005, kNotFound = 0x80070490;
constexpr u32 kStateChanged = 0x0A000001, kBehaviorChanged = 0x0A000002, kControllerChanged = 0x0A000003;
enum State : u32 { kIdle = 0, kPlaying = 1, kPaused = 2 };

bool Env(const char* name, char value) {
  const char* e = std::getenv(name);
  return e && *e == value;
}
const bool kOff = Env("PGR4_MUSIC", '0'), kLog = Env("PGR4_MUSIC_LOG", '1');

// The game's memory: big endian.
struct Guest {
  u8* base;
  u8* At(u32 a) const { return base + a + rex::memory::detail::PhysicalHostOffset(a); }
  u32 Load(u32 a) const {
    const u8* p = At(a);
    return u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | p[3];
  }
  void Store(u32 a, u32 v) const {
    if (!a) return;
    u8* p = At(a);
    p[0] = u8(v >> 24), p[1] = u8(v >> 16), p[2] = u8(v >> 8), p[3] = u8(v);
  }
  std::u16string Text(u32 a) const {
    std::u16string s;
    if (!a) return s;
    for (const u8* p = At(a); s.size() < 1024 && (p[0] | p[1]); p += 2) s += char16_t(p[0] << 8 | p[1]);
    return s;
  }
  void StoreText(u32 a, const std::u16string& s, size_t room) const {
    u8* p = At(a);
    for (size_t i = 0; i < room; ++i) {
      const char16_t c = i + 1 < room && i < s.size() ? s[i] : u'\0';
      p[2 * i] = u8(c >> 8), p[2 * i + 1] = u8(c);
    }
  }
};

struct Song {
  u32 handle = 0;
  std::string path;
  std::array<std::u16string, 5> text;  // name, artist, album, album artist, genre
  u32 track = 0, duration = 0, format = 0;
};
using Songs = std::vector<Song>;

class Player {
 public:
  void Start(rex::kernel::TitleRuntime& title, rex::apu::IAudioSystem& audio) {
    Stop();
    title_ = &title, audio_ = &audio;
    quit_ = false;
    worker_ = std::thread([this] { Run(); });
    on_ = true;
  }

  void Stop() {
    on_ = false;
    {
      std::lock_guard lock(mutex_);
      quit_ = true;
    }
    wake_.notify_all();
    if (worker_.joinable()) worker_.join();
    std::lock_guard lock(mutex_);
    lists_.clear(), now_.clear();
    state_ = kIdle, at_ = 0, ++request_;
  }

  bool On() const { return on_; }

  // False: not a message this knows.
  bool Message(const Guest& g, u32 message, u32 args, u32& result) {
    auto arg = [&](u32 i) { return g.Load(args + 4 * i); };
    if (kLog && message != 0x70009)
      std::fprintf(stderr, "pgr4-music: message %05X (%08X %08X %08X %08X)\n", message, args ? arg(0) : 0,
                   args ? arg(1) : 0, args ? arg(2) : 0, args ? arg(3) : 0);
    result = kOk;
    switch (message) {
      case 0x70002: result = Play(g.Load(arg(1)), arg(2)); break;
      case 0x70003: SetState(kPaused, kPlaying); break;
      case 0x70004: Halt(); break;
      case 0x70005: SetState(kPlaying, kPaused); break;
      case 0x70006: result = Skip(1); break;
      case 0x70007: result = Skip(-1); break;
      case 0x70008: {
        {
          std::lock_guard lock(mutex_);
          mode_ = arg(1), repeat_ = arg(2), flags_ = arg(3);
        }
        Notify(kBehaviorChanged, 0);
        break;
      }
      case 0x70009: {
        // The game's threads ask in a loop.
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        std::lock_guard lock(mutex_);
        g.Store(arg(1), state_);
        break;
      }
      case 0x7000B: g.Store(arg(1), std::bit_cast<u32>(volume_.load())); break;
      case 0x7000C: {
        const float v = std::bit_cast<float>(arg(1));
        volume_ = v >= 0 ? std::min(v, 1.0f) : 0.0f;  // not a number: silent
        break;
      }
      case 0x7000D: Create(g, args); break;
      case 0x7000E: result = Info(g, arg(2)); break;
      case 0x70013: result = Delete(g.Load(arg(1))); break;
      case 0x7001A:
        // Who may play. Nobody else plays music here, so the game always may.
        Notify(kControllerChanged, !arg(2));
        break;
      case 0x7001B: g.Store(arg(1), 0), g.Store(arg(2), 0); break;
      case 0x70029: {
        std::lock_guard lock(mutex_);
        g.Store(arg(1), mode_), g.Store(arg(2), repeat_), g.Store(arg(3), flags_);
        break;
      }
      case 0x7002E: g.Store(arg(2), 4 + arg(1) * 128); break;
      default: return false;
    }
    return true;
  }

 private:
  static constexpr size_t kFrame = rex::apu::kAudioChannelSamples;

  // One use of a stream. The mixer releases a slot for each frame it took.
  struct Output {
    static constexpr int kSlots = 4;  // 21 ms; the mixer takes one frame every 5.3 ms
    explicit Output(rex::apu::IAudioSystem& system) : audio(system) {
      auto stream = audio.OpenStream([this] { free.release(); });
      if (stream) id = *stream, open = true;
    }
    ~Output() {
      if (open) audio.CloseStream(id);  // after its last callback
    }
    rex::apu::IAudioSystem& audio;
    std::counting_semaphore<64> free{kSlots};
    rex::apu::AudioStreamID id{};
    bool open = false;
  };

  void Notify(u32 id, u32 data) { title_->GetNotificationBroadcaster().BroadcastNotification(id, data); }

  void Create(const Guest& g, u32 args) {
    const u32 storage = g.Load(args + 4), songs = g.Load(args + 12), count = std::min(g.Load(args + 16), 4096u);
    const u32 handles = g.Load(args + 28), out = g.Load(args + 32);
    Songs list;
    std::lock_guard lock(mutex_);
    for (u32 i = 0; songs && i < count; ++i) {
      const u32 in = songs + 36 * i;
      Song s;
      s.handle = ++next_;
      for (char16_t c : g.Text(g.Load(in))) s.path += c < 0x80 ? char(c) : '?';  // names on the disc are ASCII
      for (u32 k = 0; k < 5; ++k) s.text[k] = g.Text(g.Load(in + 4 + 4 * k));
      s.track = g.Load(in + 24), s.duration = g.Load(in + 28), s.format = g.Load(in + 32);
      if (kLog) std::fprintf(stderr, "pgr4-music:   song %u %s\n", s.handle, s.path.c_str());
      if (handles) g.Store(handles + 4 * i, s.handle);
      list.push_back(std::move(s));
    }
    const u32 handle = ++next_;
    g.Store(storage, handle);
    g.Store(out, storage);
    lists_[handle] = std::move(list);
  }

  u32 Delete(u32 handle) {
    bool playing;
    {
      std::lock_guard lock(mutex_);
      if (!lists_.erase(handle)) return kNotFound;
      playing = handle == list_ && state_ != kIdle;
    }
    if (playing) Halt();
    return kOk;
  }

  u32 Play(u32 handle, u32 song) {
    {
      std::lock_guard lock(mutex_);
      auto list = lists_.find(handle);
      if (list == lists_.end()) return kNotFound;
      if (list->second.empty()) return kFail;
      now_ = list->second, list_ = handle, at_ = 0;
      if (mode_ == 1) std::shuffle(now_.begin(), now_.end(), random_);
      for (size_t i = 0; song && i < now_.size(); ++i)
        if (now_[i].handle == song) at_ = i;
      state_ = kPlaying, ++request_, broken_ = 0;
    }
    wake_.notify_all();
    Notify(kStateChanged, kPlaying);
    Notify(kBehaviorChanged, 1);
    return kOk;
  }

  void Halt() {
    {
      std::lock_guard lock(mutex_);
      state_ = kIdle, ++request_;
      now_.clear();
    }
    wake_.notify_all();
    Notify(kStateChanged, kIdle);
  }

  void SetState(State from, State to) {
    u32 state;
    {
      std::lock_guard lock(mutex_);
      if (state_ == from) state_ = to;
      state = state_;
    }
    wake_.notify_all();
    Notify(kStateChanged, state);
  }

  u32 Skip(int by) {
    {
      std::lock_guard lock(mutex_);
      if (now_.empty()) return kNotFound;
      at_ = (at_ + now_.size() + size_t(by)) % now_.size();
      state_ = kPlaying, ++request_, broken_ = 0;
    }
    wake_.notify_all();
    Notify(kStateChanged, kPlaying);
    return kOk;
  }

  u32 Info(const Guest& g, u32 to) {
    std::lock_guard lock(mutex_);
    if (now_.empty() || !to) return kFail;
    const Song& s = now_[at_];
    g.Store(to, s.handle);
    // 992 bytes; every text has room for 40 letters. The game shows the song's name when the track number changes.
    for (u32 k = 0; k < 5; ++k) g.StoreText(to + 576 + 80 * k, s.text[k], 40);
    g.Store(to + 976, s.track), g.Store(to + 980, s.duration), g.Store(to + 984, s.format);
    return kOk;
  }

  std::vector<uint8_t> LoadSong(const std::string& path) {
    auto file = title_->GetFileSystem().Open(path, {.require_file = true});
    if (!file) return {};
    std::vector<uint8_t> bytes(size_t(file->file->GetInfo().size));
    size_t have = 0;
    while (have < bytes.size()) {
      auto n = file->file->Read(std::span(bytes).subspan(have), have);
      if (!n || !*n) return {};
      have += *n;
    }
    return bytes;
  }

  // The song came to its end, or could not be played.
  void Finished(u64 request, bool played) {
    bool more;
    {
      std::lock_guard lock(mutex_);
      if (request != request_ || now_.empty()) return;
      broken_ = played ? 0 : broken_ + 1;
      more = broken_ < now_.size() && (at_ + 1 < now_.size() || repeat_ == 0);
      if (more) at_ = (at_ + 1) % now_.size();
      else state_ = kIdle, now_.clear();
      ++request_;
    }
    Notify(kStateChanged, more ? kPlaying : kIdle);
  }

  void Run() {
    std::unique_lock lock(mutex_);
    while (true) {
      wake_.wait(lock, [&] { return quit_ || state_ == kPlaying; });
      if (quit_) return;
      const u64 request = request_;
      const std::string path = now_[at_].path;
      lock.unlock();
      const bool played = PlaySong(request, path);
      Finished(request, played);
      lock.lock();
    }
  }

  bool PlaySong(u64 request, const std::string& path) {
    auto song = pgr4::SongDecoder::Open(LoadSong(path));
    std::fprintf(stderr, "pgr4-music: %s %s\n", song ? "playing" : "cannot play", path.c_str());
    if (!song) return false;
    Output output(*audio_);
    if (!output.open) std::fprintf(stderr, "pgr4-music: no free sound stream, the song passes silently\n");
    std::array<float, rex::apu::kAudioFrameSamples> frame{};  // planar, left and right first, the rest silent
    float gain = 0;                                          // from silence: no click
    while (true) {
      {
        std::unique_lock lock(mutex_);
        wake_.wait(lock, [&] { return quit_ || request_ != request || state_ != kPaused; });
        if (quit_ || request_ != request) return true;
      }
      if (!output.open) std::this_thread::sleep_for(std::chrono::microseconds(5333));
      else if (!output.free.try_acquire_for(std::chrono::milliseconds(20))) continue;
      const size_t n = title_->IsAudioPaused() ? kFrame : song->Read(&frame[0], &frame[kFrame], kFrame);
      if (title_->IsAudioPaused()) std::fill_n(frame.begin(), 2 * kFrame, 0.0f);
      if (!n) return true;
      std::fill(&frame[n], &frame[0] + kFrame, 0.0f);
      std::fill(&frame[kFrame] + n, &frame[kFrame] + kFrame, 0.0f);
      const float target = volume_.load(), step = (target - gain) / float(kFrame);
      for (size_t i = 0; i < kFrame; ++i) {
        gain += step;
        frame[i] *= gain, frame[kFrame + i] *= gain;
      }
      gain = target;
      if (output.open && !audio_->Submit(output.id, rex::apu::AudioFrame(frame))) output.free.release();
      if (kLog) LogLevel(frame, gain);
    }
  }

  // Once a second: is there a sound, and how loud.
  void LogLevel(const std::array<float, rex::apu::kAudioFrameSamples>& frame, float gain) {
    for (size_t i = 0; i < 2 * kFrame; ++i) peak_ = std::max(peak_, std::abs(frame[i]));
    if (++frames_ < 188) return;
    std::fprintf(stderr, "pgr4-music: volume %.2f peak %.3f\n", gain, peak_);
    frames_ = 0, peak_ = 0;
  }

  rex::kernel::TitleRuntime* title_ = nullptr;
  rex::apu::IAudioSystem* audio_ = nullptr;
  std::atomic<bool> on_{false};
  std::atomic<float> volume_{1.0f};
  std::thread worker_;
  unsigned frames_ = 0;
  float peak_ = 0;

  std::mutex mutex_;  // everything below. Never held while the SDK is called.
  std::condition_variable wake_;
  bool quit_ = false;
  u32 state_ = kIdle, mode_ = 0, repeat_ = 0, flags_ = 0;
  u32 next_ = 0;
  u64 request_ = 0;  // counts up with every change of the song
  std::map<u32, Songs> lists_;
  Songs now_;  // a copy: the game may delete a list while it plays
  u32 list_ = 0;
  size_t at_ = 0, broken_ = 0;
  std::minstd_rand random_{std::random_device{}()};
};

Player& ThePlayer() {
  static auto* player = new Player;  // never destroyed: the game's threads may still ask at the end
  return *player;
}

// The SDK's own function behind one that is replaced here.
PPCFunc* Original(const char* name) {
#ifdef _WIN32
  for (const char* dll : {"rexkernel.dll", "rexkernelrd.dll", "rexkerneld.dll", "rexxam.dll", "rexxamrd.dll", "rexxamd.dll"})
    if (HMODULE module = GetModuleHandleA(dll))
      if (auto f = GetProcAddress(module, name)) return reinterpret_cast<PPCFunc*>(f);
  void* found = nullptr;
#else
  void* found = dlsym(RTLD_NEXT, name);
#endif
  if (!found) {
    std::fprintf(stderr, "PGR4: the SDK has no %s\n", name);
    std::abort();
  }
  return reinterpret_cast<PPCFunc*>(found);
}

bool Mine(u32 app) { return app == kXmp && !kOff && ThePlayer().On(); }

// A message that waits for its answer: (app, message, buffer, length).
void Call(PPCContext& ctx, u8* base, PPCFunc* original) {
  u32 result;
  if (Mine(ctx.r3.u32) && ThePlayer().Message({base}, ctx.r4.u32, ctx.r5.u32, result)) ctx.r3.u64 = result;
  else original(ctx, base);
}

// One that reports to an overlapped structure: (app, message, overlapped, buffer, length, ...). The SDK fills
// that in and wakes the game, so it gets a message with the same result and no effect: 7000C only sets
// the volume of its silent player, FFFFF is unknown to it.
void Request(PPCContext& ctx, u8* base, PPCFunc* original) {
  u32 result;
  if (Mine(ctx.r3.u32) && ctx.r6.u32 && ThePlayer().Message({base}, ctx.r4.u32, ctx.r6.u32, result))
    ctx.r4.u64 = result == kOk ? 0x7000C : 0xFFFFF;
  original(ctx, base);
}

}  // namespace

#define PGR4_XMSG(name, how)                                    \
  REX_EXTERN(__imp__##name);                                    \
  REX_HOOK_RAW(__imp__##name) {                                 \
    static PPCFunc* const original = Original("__imp__" #name); \
    how(ctx, base, original);                                   \
  }
PGR4_XMSG(XMsgInProcessCall, Call)
PGR4_XMSG(XMsgSystemProcessCall, Call)
PGR4_XMSG(XMsgStartIORequest, Request)
PGR4_XMSG(XMsgStartIORequestEx, Request)

void pgr4::StartMusic(rex::kernel::TitleRuntime& title, rex::apu::IAudioSystem& audio) {
  if (!kOff) ThePlayer().Start(title, audio);
}
void pgr4::StopMusic() { ThePlayer().Stop(); }
