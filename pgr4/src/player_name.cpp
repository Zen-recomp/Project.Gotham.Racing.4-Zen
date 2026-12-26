// The player's name. The SDK's only profile is always called "User"; the saves belong to its number, not its name.
#include "settings.h"
#include "generated/default/pgr4_funcs.h"

#include <rex/memory/mapped_ptr.h>

#include <algorithm>
#include <string>

namespace {
const std::string& Name() {
  static const std::string name = pgr4::LoadSettings(pgr4::SettingsPath()).player_name;
  return name;
}

u8* Host(u8* base, u32 address) { return base + address + rex::memory::detail::PhysicalHostOffset(address); }

void Write(u8* to, size_t size) {
  const size_t n = std::min(Name().size(), size - 1);
  std::copy_n(Name().begin(), n, to);
  std::fill(to + n, to + size, u8(0));
}
}  // namespace

// XamUserGetName(user, text, size). 0 = that player is signed in.
REX_EXTERN(__imp__sub_8267B680);
REX_HOOK_RAW(sub_8267B680) {
  const u32 text = ctx.r4.u32, size = ctx.r5.u32;
  __imp__sub_8267B680(ctx, base);
  if (ctx.r3.u32 == 0 && text && size) Write(Host(base, text), std::min<u32>(size, 16));
}

// XamUserGetSigninInfo(user, flags, info). The name is the last of info: 16 bytes at +24.
REX_EXTERN(__imp__sub_828D9778);
REX_HOOK_RAW(sub_828D9778) {
  const u32 info = ctx.r5.u32;
  __imp__sub_828D9778(ctx, base);
  if (ctx.r3.u32 != 0 || !info) return;
  u8* name = Host(base, info) + 24;
  if (*name) Write(name, 16);
}
