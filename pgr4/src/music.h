// The console's music player (XMP): plays the disc's songs when the game asks for a playlist.
#pragma once

namespace rex::kernel {
class TitleRuntime;
}
namespace rex::apu {
class IAudioSystem;
}

namespace pgr4 {
// Called again when the title restarts. Without a start the game's playlists stay silent.
void StartMusic(rex::kernel::TitleRuntime& title, rex::apu::IAudioSystem& audio);
void StopMusic();
}  // namespace pgr4
