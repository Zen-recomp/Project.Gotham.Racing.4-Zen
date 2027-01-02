// pgr4 - ReXGlue Recompiled Project

#include <rex/app/title_app.h>

#include <rex/kernel/heap.h>
#include <rex/settings_registry.h>
#include <rex/ui/ui_system.h>
#include <rex/xam/content_manager.h>

#ifdef PGR4_METAL
#include <libproc.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

#include "generated/default/pgr4_init.h"
#include "live.h"
#include "menu_ui.h"
#include "music.h"
#include "script_pad.h"
#include "settings.h"

#ifdef PGR4_METAL
// The console's memory is a shared memory object of 4.5 GB address space, and such an object outlives the program
// until the Mac restarts unless its name is removed. Removed here, right after it was mapped, macOS frees it with
// the process, also after a crash or a forced quit.
static void ForgetSharedMemoryName() {
  const int pid = getpid();
  std::vector<proc_fdinfo> files(1024);
  const int bytes = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, files.data(), int(files.size() * sizeof(proc_fdinfo)));
  for (int i = 0; i < bytes / int(sizeof(proc_fdinfo)); ++i) {
    if (files[i].proc_fdtype != PROX_FDTYPE_PSHM) continue;
    pshm_fdinfo info{};
    if (proc_pidfdinfo(pid, files[i].proc_fd, PROC_PIDFDPSHMINFO, &info, sizeof info) < int(sizeof info)) continue;
    if (info.pshminfo.pshm_stat.vst_size < (int64_t(1) << 32)) continue;  // small ones belong to the system
    if (shm_unlink(info.pshminfo.pshm_name) != 0) std::perror("PGR4: shared memory name");
  }
}
#endif

// The player's downloadable content: every package file in the folder "DLC" beside the settings (or PGR4_DLC). They
// are read where they are, nothing is unpacked. A package taken out of the folder is switched off. Packages that were
// put into the folder of the saved games by hand are left as they are.
static void UseDownloadableContent(rex::xam::IContentManager& content) {
  namespace fs = std::filesystem;
  const char* wanted = std::getenv("PGR4_DLC");
  const fs::path folder = wanted ? fs::path(wanted) : pgr4::SettingsPath().parent_path() / "DLC";
  std::error_code ec;
  std::set<std::string> present;
  for (fs::recursive_directory_iterator it(folder, fs::directory_options::skip_permission_denied, ec), end;
       !ec && it != end; it.increment(ec)) {
    std::error_code file_ec;
    if (!it->is_regular_file(file_ec) || it->path().filename().string().starts_with('.')) continue;
    const auto info = content.InspectPackage(it->path());
    if (!info || info->content_type != rex::kernel::XContentType::kMarketplaceContent) continue;
    const auto done = content.InstallContent(it->path(), {.require_running_title = true, .extract = false});
    if (done) present.insert(done->GetFileName());
    else std::fprintf(stderr, "PGR4 DLC: %s was not accepted\n", it->path().filename().string().c_str());
  }
  // Switched off, never deleted: the file belongs to the player.
  for (const auto& p : content.ListInstalledPackages()) {
    if (!p.in_place) continue;
    if (const bool here = present.contains(p.data.GetFileName()); here != p.enabled)
      (void)content.SetContentEnabled(p.data, here);
  }
  std::fprintf(stderr, "PGR4 DLC: %zu packages\n", present.size());
}

class Pgr4App : public rex::app::TitleApp {
 public:
  Pgr4App() : TitleApp("pgr4", kPPCImageConfig) {}

 protected:
  // The title update's own data lie beside the game's. The player's own packages count as licensed, also those whose
  // header carries no licence bit. Title layer, so the config file, the environment and the command line come first.
  rex::Result<void> OnConfigure(rex::SettingsRegistry& settings) override {
    if (auto base = TitleApp::OnConfigure(settings); !base) return base;
    if (auto set = settings.SetText(rex::SettingLayer::kTitle, "title.update_root", "{title.game_root}"); !set) return set;
    // An idle mouse pointer hides after 3 seconds and comes back when it moves.
    if (auto set = settings.SetText(rex::SettingLayer::kTitle, "ui.cursor_timeout", "3"); !set) return set;
    return settings.SetText(rex::SettingLayer::kTitle, "kernel.license_mask", "1");
  }
  void OnRegisterModules(std::vector<rex::IModule*>& modules) override {
    TitleApp::OnRegisterModules(modules);
    modules.push_back(&script_pad_);
  }

  rex::Result<void> OnTitleLaunch(rex::kernel::TitleRuntime& title) override {
    started_ = true;
    pgr4::StartMenu(GetUI(), GetInput(), title.GetUserLanguage());
    pgr4::StartMusic(title, GetAudio());
    UseDownloadableContent(title.GetContentManager());
#ifdef PGR4_METAL
    pgr4::gfx::StopLive(false);  // the title was restarted
    void* layer = nullptr;
    if (GetUI().HasWindow()) {
      if (auto window = GetUI().GetNativeWindow()) layer = window->layer;
    }
    const char* home = std::getenv("HOME");
    std::string cache = home ? std::string(home) + "/Library/Caches/pgr4" : "";
    if (const char* folder = std::getenv("PGR4_CACHE"); folder && *folder) cache = folder;
    auto& space = static_cast<rex::kernel::GuestAddressSpace&>(title.GetGuestHeap());
    ForgetSharedMemoryName();
    if (!pgr4::gfx::StartLive(space, layer, 1280, 720, cache))
      std::fprintf(stderr, "PGR4: the native renderer is off\n");
#endif
    return TitleApp::OnTitleLaunch(title);
  }
  // Shutdown unloads the title, and frees its memory, before it calls OnShutdown.
  void OnRun() override {
    const bool played = started_ && !rex::app::IsShutdownRequested();
    TitleApp::OnRun();
    pgr4::StopMenu();
    pgr4::StopMusic();
#ifdef PGR4_METAL
    pgr4::gfx::StopLive(true);
    // The runtime now stops the game's threads by throwing rex::ThreadStop through them. Its Mac
    // libraries each have a private copy of that type, so one thrown in librexxam is never caught in
    // librexkernel and ends the process with a crash report. Nothing but the log is written after this
    // point, so leave here. A recording for PGO is written by a normal exit.
    if (played && !std::getenv("LLVM_PROFILE_FILE")) {
      std::fflush(nullptr);
      _exit(0);
    }
#endif
  }
  void OnShutdown() override {
    pgr4::StopMenu();
    pgr4::StopMusic();
#ifdef PGR4_METAL
    pgr4::gfx::StopLive(false);
#endif
    TitleApp::OnShutdown();
  }

 private:
  bool started_ = false;
  pgr4::ScriptPadProvider script_pad_;
};

REX_TITLE_APP(Pgr4App)
