<p align="center">
  <picture>
    <source media="(prefers-color-scheme: dark)" srcset="docs/images/zen-logo-white.png">
    <img src="docs/images/zen-logo.png" alt="Zen Recomp" width="120">
  </picture>
</p>

<h1 align="center">Project Gotham Racing 4 — Zen Recomp</h1>

<p align="center">
  <strong>Native Apple Silicon static recompilation of <em>Project Gotham Racing 4</em> (Xbox 360, 2007) for macOS.</strong>
</p>

<p align="center">
  <img src="https://img.shields.io/badge/release-Beta%208-d61420" alt="Beta 8">
  <img src="https://img.shields.io/badge/platform-macOS%20Apple%20Silicon-black?logo=apple" alt="macOS Apple Silicon">
  <img src="https://img.shields.io/badge/renderer-native%20Metal-blue" alt="Native Metal">
  <img src="https://img.shields.io/badge/license-MIT-green" alt="MIT License">
  <a href="https://buymeacoffee.com/zenrecomp">
    <img src="https://img.shields.io/badge/Buy%20Me%20a%20Coffee-support-FFDD00?logo=buymeacoffee&logoColor=black" alt="Buy Me a Coffee">
  </a>
</p>

<p align="center">
  <a href="https://recomplauncher.com/game/project-gotham-racing-4-zen"><picture><source media="(prefers-color-scheme: dark)" srcset="https://recomplauncher.com/assets/press/launcher/badge-light.svg"><img alt="Get it on RecompLauncher" src="https://recomplauncher.com/assets/press/launcher/badge-dark.svg" height="48"></picture></a>
</p>

**Project.Gotham.Racing.4-Zen** turns the game's own PowerPC program into native ARM64 code on your Mac: **no emulator, no Rosetta, no Wine, no virtual machine**. A **Metal** renderer written for this game draws it at **60 frames a second**, from 720p up to 4K, and a small launcher does the rest.

> [!TIP]
> ## Open the graphics menu in the game
> **Keyboard:** press <kbd>M</kbd> &nbsp;&nbsp;·&nbsp;&nbsp; **Controller:** hold <kbd>Back</kbd> and press <kbd>Y</kbd> &nbsp;&nbsp;(<kbd>F1</kbd> works too)
>
> Resolution (**720p, 1080p, 1440p, 4K**), anti-aliasing, texture sharpness, MetalFX and HD textures are all in there. You see every change at once, while you play. [Which settings suit my Mac?](#the-graphics-menu)

<p align="center">
  <img src="docs/images/menu.png" alt="The graphics menu in the game" width="720">
</p>

> [!IMPORTANT]
> **This repository contains no game files, no code of the game, no assets and no keys.** You build the port on your own Mac from your own legally obtained copy of *Project Gotham Racing 4*. The built app and the generated code must never be shared.

**This port stands on other people's work.** The [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk) translates and runs the game's code, the [Xenia project](https://github.com/xenia-project/xenia) did the Xbox 360 research behind it, and [pgr4-native](https://github.com/shaunsingh/pgr4-native) mapped how this game draws. Our part is the Mac side: the Metal renderer, the in-game menu, the launcher and the installer. [Full credits](#credits)

**This is Beta 11.** If something looks wrong, please use **Report a problem** in the launcher. Every report helps, thank you!

---

## Table of Contents

- [Features](#features)
- [Quick start](#quick-start)
- [The graphics menu](#the-graphics-menu)
- [What you need](#what-you-need)
- [Getting your game file](#getting-your-game-file)
- [HD textures (optional)](#hd-textures-optional)
- [Premium Challenge Pack (optional)](#premium-challenge-pack-optional)
- [Controls](#controls)
- [What stays on your Mac](#what-stays-on-your-mac)
- [Updating](#updating)
- [Good to know](#good-to-know)
- [Build it by hand](#build-it-by-hand)
- [Why not CrossOver?](#why-not-crossover)
- [How it works](#how-it-works)
- [Rules for forks and downstream releases](#rules-for-forks-and-downstream-releases)
- [Credits](#credits)
- [License and legal](#license-and-legal)

---

## Features

| Category | What's included |
|---|---|
| **Native Apple Silicon** | The game's program, translated ahead of time to ARM64 with direct calls and profile-guided optimization. |
| **60 frames a second** | Real frames of the game, evenly paced, with the game's own timing. Measured on an 8 GB M1 MacBook Air: 1080p at 60 with HD textures. 30 is there too; 90, 120 and your display's own rate are experimental, for 120 Hz screens. |
| **Metal renderer** | Written for this game: 720p to 4K, 2x and 4x anti-aliasing, up to 16x texture filtering, **MetalFX** upscaling, shaders cached on disk. |
| **Graphics menu in the game** | <kbd>M</kbd>, or hold <kbd>Back</kbd> and press <kbd>Y</kbd>. Every change shows at once. |
| **HD textures** | Reads the optional texture pack of another project, see [HD textures](#hd-textures-optional). |
| **Premium Challenge Pack** | Ten more cars and bikes, and the World Challenge Mode, from your own pack, see [Premium Challenge Pack](#premium-challenge-pack-optional). |
| **Controllers and keyboard** | Xbox, PlayStation and other controllers macOS knows, over USB or Bluetooth, or the keyboard. |
| **Launcher** | Takes your ISO or game folder, suggests graphics for your Mac, sets the frame rate, your player name and your own keys, backs up your saves, updates the game and makes problem reports. Works with macOS **Game Mode**. |
| **Easy build** | One line in Terminal. Needs only Apple's free Command Line Tools: no Xcode, no Homebrew. |

<p align="center">
  <img src="docs/images/launcher.png" alt="The launcher" width="460">
</p>

---

## Quick start

**You need your own copy of the game** as a disc image (ISO) or as a folder with its files. Not there yet? See [Getting your game file](#getting-your-game-file).

1. Open **Terminal** (`Cmd+Space`, type `Terminal`, press Return), paste this line and press Return:

   ```sh
   curl -fsSL https://raw.githubusercontent.com/Zen-recomp/Project.Gotham.Racing.4-Zen/main/quick-install.sh | bash
   ```

   It asks for Apple's Command Line Tools if they are missing, downloads this project to
   `~/Project.Gotham.Racing.4-Zen` and opens the **Zen Installer**.

   Add the path to your game at the end and the installer opens with it already picked:

   ```sh
   curl -fsSL https://raw.githubusercontent.com/Zen-recomp/Project.Gotham.Racing.4-Zen/main/quick-install.sh | bash -s -- ~/Downloads/pgr4.iso
   ```

   <details><summary>Without Terminal</summary>

   Download this repository (**Code → Download ZIP**, then unzip it into a folder without spaces in its
   path) and double-click **Install.command**. The first time, macOS may refuse it: open **System
   Settings → Privacy & Security** and click **Open Anyway**. It builds the Zen Installer from the source
   in that folder and opens it.

   The [Beta 8 zip](https://github.com/Zen-recomp/Project.Gotham.Racing.4-Zen/releases/tag/v1.0.0-beta.8) works the same way.
   </details>

   <details><summary>With RecompLauncher</summary>

   Pick your ISO or game folder in [RecompLauncher](https://recomplauncher.com/game/project-gotham-racing-4-zen). It builds the game, starts it and
   brings new versions. Saves, settings and logs stay in the game's folder there (`recompdata`).
   </details>

2. In the Zen Installer, click **Choose…** (or drop your ISO or game folder on the window), then click
   **Build PGR4**. Plan for 5 to 20 minutes; most of it is copying the disc's files and compiling.
3. Click **Open Game**. **PGR4** is now in `~/Applications`. Pick your settings and click **Play**.
4. **In the game, press <kbd>M</kbd>, or hold <kbd>Back</kbd> and press <kbd>Y</kbd> on the controller, to open the graphics menu.** The game reminds you until you have opened it once:

   <p align="center">
     <img src="docs/images/hint.png" alt="The reminder: press M, or hold Back and press Y" width="620">
   </p>

If the build stops, the installer shows why. The whole log is in `~/Library/Logs/Zen Installer.log`; start again and it goes on where it stopped.

---

## The graphics menu

**<kbd>M</kbd>** on the keyboard, **hold <kbd>Back</kbd> and press <kbd>Y</kbd>** on a controller, or <kbd>F1</kbd>. Choose with the arrow keys or the D-pad; <kbd>M</kbd>, <kbd>Esc</kbd> or <kbd>B</kbd> closes it. On a PlayStation controller, Back is the Create/Share button and Y is Triangle. The last row, **Quit game**, closes the game when you press it twice, and the mouse pointer hides by itself when you do not move it.

The launcher has the same settings, with a suggestion for your Mac.

| Setting | Values | What it does |
|---|---|---|
| **Resolution** | 720p, 1080p, 1440p, 4K | How sharp the picture is. This needs the most graphics power. "This screen" marks the one that fits your display. |
| **Anti-aliasing** | Game default, Off, 2x, 4x | Smooths jagged edges. |
| **Texture sharpness** | Game default, 2x to 16x | Keeps the road clear in the distance. |
| **Upscaling** | Standard, MetalFX | How the picture is enlarged to your screen. MetalFX gives crisper edges. |
| **Picture** | Original shape, Stretched | Keeps the game's 16:9 shape, or fills the whole screen. |
| **HD textures** | On, Off | With the optional [texture pack](#hd-textures-optional). |

**Where to start:**

| Your Mac | Resolution | |
|---|---|---|
| M1, M2, M3, M4 and newer | **1080p** | Measured on an 8 GB M1 MacBook Air: 60 with HD textures |
| Pro chips | **1440p** | Recommendation |
| Max and Ultra chips | **4K** | Recommendation |

For more headroom, go one resolution down and switch Upscaling to MetalFX. Room to spare? Try 4x anti-aliasing and 16x texture sharpness. On a MacBook Air, which has no fan, a cool place helps in long sessions.

---

## What you need

- **A Mac with Apple silicon** (M1 or newer) and **macOS 15.2 or newer**.
- **About 10 GB of free space** when you start from an ISO: 6.2 GB for the game's files and up to 2.5 GB for the build. With an extracted folder, which is used where it is, 3 GB are enough.
- **Apple's Command Line Tools**, version 16.3 or newer. The install line asks for them if they are missing. Xcode and Homebrew are not needed.
- **An internet connection** for the build. It downloads the free [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk) (34 MB) and the source of [FFmpeg](https://ffmpeg.org) (11 MB), which plays the songs, and checks their SHA-256.
- **Your own copy of the game:**

  | | |
  |---|---|
  | Game | Project Gotham Racing 4, Xbox 360 disc, title ID `4D5307F9` |
  | Version | the files as they are on the disc (version `0.0.0.1`) |
  | Media ID and region | `5A381A4E`, all regions |
  | `default.xex` SHA-256 | `f9a411d8f1a1a3c38bd4a5ab509b40a9bf9c07338187c66c073f0493b89f423e` |
  | Accepted | a disc image (`.iso`), either the full disc or only its game partition (XISO), or a folder with the disc's files and `default.xex` at the top |
  | Not accepted | the packed copy an Xbox 360 makes when it installs a game, compressed archives, other versions |
  | Optional | the game's **title update 2** for media ID `5A381A4E`, for the [Premium Challenge Pack](#premium-challenge-pack-optional) |

  The SHA-256 decides: the installer checks it before it copies anything big.

---

## Getting your game file

Have your own **`.iso`** of the game ready, then:

1. Run the install line from the [Quick start](#quick-start). The **Zen Installer** opens.
2. Click **Choose…** and pick your `.iso`, or drop it on the window. It checks by itself that this is the [right version](#what-you-need).
3. Click **Build PGR4** and wait until it is done.
4. Click **Open Game**, then **Play**.

A folder with the game's files and `default.xex` at the top works too. The installer copies what it needs out of an ISO, so the game does not need the ISO afterwards. A folder is used where it is, so keep it there.

**This project never links to game downloads and does not help find them; issues that ask for them are closed.**

---

## HD textures (optional)

[PGR4_2026](https://github.com/tazzkiller/PGR4_2026), a separate project for Windows, offers a texture pack: one file, **`textures_hd.pak`**, about 6.5 GB. It is their work. It is not part of this project and we do not host it.

1. Read about it in the notes of their [releases](https://github.com/tazzkiller/PGR4_2026/releases), under "HD texture pack".
2. In the PGR4 launcher, click **How to Get It…** in the row **HD textures**, then **Choose…**, and pick `textures_hd.pak`. The game reads it where it is, so keep it there.
3. Switch it on and off at any time under **HD textures** in the [graphics menu](#the-graphics-menu).

---

## Premium Challenge Pack (optional)

The ten vehicles and the World Challenge Mode of the pack work too. You need your own files of both, as an Xbox 360 stores them:

- **the pack**, and
- **the game's title update 2**, for media ID `5A381A4E` (its name begins with `TU_` or `tu`).

In the PGR4 launcher, click **Add…** in the row **Downloadable content** and pick both files, or a folder that holds them. The launcher then builds the update into the game by itself, which takes 5 to 20 minutes. You do this once; your saves and settings stay.

If you install the game for the first time, you can also choose the title update in the Zen Installer. It is then built in from the start.

The game plays without both. They are used only on your Mac and never belong in this repository.

---

## Controls

Connect a controller over Bluetooth or USB before or while you play. The keyboard acts as a controller too. These are its keys at the start; the launcher changes them under **More options → Controls**. Your **player name** in the game is there too:

| Controller | Keyboard | | Controller | Keyboard |
|---|---|---|---|---|
| Left stick (steer) | <kbd>W</kbd> <kbd>A</kbd> <kbd>S</kbd> <kbd>D</kbd> | | Right stick | Arrow keys |
| Right trigger (gas) | <kbd>E</kbd> or <kbd>O</kbd> | | Left trigger (brake) | <kbd>Q</kbd> or <kbd>I</kbd> |
| A | <kbd>Space</kbd> or <kbd>;</kbd> | | B | <kbd>Backspace</kbd> or <kbd>'</kbd> |
| X | <kbd>L</kbd> | | Y | <kbd>P</kbd> |
| Left / right shoulder | <kbd>1</kbd> / <kbd>3</kbd> | | Press left / right stick | <kbd>F</kbd> / <kbd>K</kbd> |
| Start | <kbd>Return</kbd> or <kbd>X</kbd> | | Back | <kbd>Tab</kbd> or <kbd>Z</kbd> |
| D-pad | <kbd>Shift</kbd> + arrow keys | | **Graphics menu** | <kbd>**M**</kbd> or <kbd>F1</kbd> |

---

## What stays on your Mac

| What | Where |
|---|---|
| The app | `~/Applications/PGR4.app`, or the folder you chose |
| Settings, saves, shader cache | `~/Library/Application Support/pgr4` |
| The game's files, copied from an ISO | `~/Library/Application Support/pgr4/game` (6.2 GB) |
| This project, for updates | `~/Project.Gotham.Racing.4-Zen` |
| Logs | `~/Library/Logs/PGR4` and `~/Library/Logs/Zen Installer.log` |

The compiler's files are kept, so that an update builds only what changed. **Free Up Space** in the installer removes them, or `mac/cleanup.sh` in Terminal. The app, the game's files and your saves are never touched.

To remove everything, delete the first four. The third is inside the second, so **your saves go with it**. The launcher can back them up first: **More options → Saved game**.

---

## Updating

Click **Check for updates** at the bottom of the launcher, or paste the install line from [Quick start](#quick-start) again and build. Only what changed is built. Your saves and settings stay, and the app you have keeps working until the new one is complete. [What's new](WHATS_NEW.md)

---

## Good to know

- **Apple silicon only**, macOS 15.2 or newer.
- **Offline play.** Xbox LIVE features are not part of the port.
- **This version of the game only:** the disc with media ID `5A381A4E`, with or without title update 2, see [What you need](#what-you-need).
- **The first minutes:** your Mac prepares the shaders of each new place once and keeps them.
- **Experimental:** frame rates above 60, for 120 Hz screens.
- **Signed on your Mac:** you build the app yourself, so it is not notarized by Apple.

---

## Build it by hand

```sh
git clone https://github.com/Zen-recomp/Project.Gotham.Racing.4-Zen.git ~/Project.Gotham.Racing.4-Zen
cd ~/Project.Gotham.Racing.4-Zen
mac/setup.sh /path/to/pgr4.iso        # or the folder with default.xex; ends with ~/Applications/PGR4.app
```

`mac/setup.sh` skips finished steps, so you can stop it and start it again. After the first time it needs no path.

| Script | What it does |
|---|---|
| `mac/setup.sh --app-folder <folder> <game>` | Puts the app somewhere else |
| `mac/setup.sh --update <file> <game>` | Adds the game's title update 2 |
| `JOBS=2 mac/setup.sh` | Fewer compilers at once. The default is one for every 2 GB of memory |
| `mac/update.sh` | Gets the newest version and builds what changed |
| `mac/cleanup.sh` | Removes the compiler's files; `--all` also the built game and the SDK |
| `mac/run.sh` | Starts the built game without the app, in a window |

Everything made from your game (`pgr4/generated`, `pgr4/out`, `pgr4/assets`, `pgr4_update2`) is git-ignored: never commit it.

---

## Why not CrossOver?

CrossOver and Wine run **Windows** programs, and *Project Gotham Racing 4* never came out for Windows. It is an Xbox 360 game, so there is nothing to install in CrossOver.

What you could run there is a Windows program that plays the Xbox 360 version, such as an emulator. The game then goes through several layers on its way to your Mac:

| | Windows emulator in CrossOver | This project |
|---|---|---|
| **The game's code** | PowerPC, translated to Intel code while you play, then to ARM by Rosetta | PowerPC, translated to ARM once, when you build it |
| **Graphics** | Xbox 360 to Direct3D or Vulkan, then to Metal | Xbox 360 straight to Metal |
| **Windows layer** | Wine | None |
| **On your Mac** | A Windows program in a CrossOver bottle | A normal Mac app with Game Mode, MetalFX and its own graphics menu |
| **Price** | CrossOver is a paid app | Free and open source |

CrossOver is great for Windows games. For this one, a native app is the shorter way. Either way you need your own copy of the game.

---

## How it works

1. **Read:** `mac/launcher/xiso.cpp` copies the files out of the disc image and checks the version.
2. **Translate:** the recompiler of the [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk) turns the PowerPC program in `default.xex` into C++. `pgr4/disc.toml` and `pgr4/frame_time.toml` say where our own code hooks in (`pgr4/update2.map` has the same places in the program with title update 2), and `tools/patch_*.py` make the result faster on Apple chips.
3. **Compile:** Apple's compiler builds it for ARM64. `pgo/pgr4.profdata`, a list of function names and how often each one ran, tells it which code matters most.
4. **Run:** the SDK's runtime stands in for the console's system. Our hooks (`pgr4/src`) take over the game's Direct3D calls and hand them to the Metal renderer (`render/metal`), which translates the console's shaders to Metal's language on your Mac (`render/shader`).
5. **Start fast:** `mac/data/shader_list.bin` lists checksums and options of the shaders the game uses, never their code, so your Mac can prepare them early.

---

## Rules for forks and downstream releases

This project shares **only** its own source code and build scripts. Every player builds from their own copy. Forks, mirrors and later releases must do the same.

**Never distribute any of these:**

| Content | Reason |
|---|---|
| Disc images, extracted folders, `default.xex`, title updates, downloadable content | Copyrighted game files |
| Models, textures, sounds, videos, text of the game | Copyrighted game data |
| **Generated C++** (`pgr4/generated`) | A mechanical translation of the game's code |
| **Built programs** (`pgr4`, `PGR4.app`) | They contain the game's code |
| Shader caches, `vertex_layouts.txt`, saves, memory dumps, GPU captures | Made from game data |

`tools/release_check.sh` looks for all of this. Run it before you publish. If you find game content here or in a fork, please open an issue without attaching it, so that it can be removed at once.

---

## Credits

**This port would not exist without these projects.** Please visit them, star them and support them.

### The foundation

| Project | What this port owes them |
|---|---|
| **[ReXGlue SDK](https://github.com/rexglue/rexglue-sdk)** by Tom (crack), Rien (graine), Carlos Estrague (mrcmunir) and contributors | **The recompiler and the runtime.** It turns the game's PowerPC code into C++ and stands in for the console's system: memory, threads, files, sound and input. Every start of the game runs on their work. (BSD 3-Clause) |
| **[Xenia project](https://github.com/xenia-project/xenia)** by Ben Vanik and contributors | **The years of Xbox 360 research** that ReXGlue is built on. Our renderer also follows Xenia for the graphics chip's registers, shader instructions, texture layouts and number formats. (BSD 3-Clause) |
| **[pgr4-native](https://github.com/shaunsingh/pgr4-native)** by shaunsingh and its authors | **The map of how this game draws.** Our Direct3D hooks and the reading of the game's graphics state are ported from it, and parts of our renderer follow it. (MIT) |

pgr4-native names the projects it grew from: [safzanpirani/pgr4-native](https://github.com/safzanpirani/pgr4-native), [MTR-PGR4](https://github.com/MissingThePixel/MTR-PGR4), [PGR4-Recomp](https://github.com/beatrixzy/PGR4-Recomp) and [Xenia Canary](https://github.com/xenia-canary/xenia-canary). ReXGlue thanks [XenonRecomp](https://github.com/hedge-dev/XenonRecomp) and [rexdex's recompiler](https://github.com/rexdex/recompiler). Our thanks go to all of them too.

### Also part of it

- **[PGR4_2026](https://github.com/tazzkiller/PGR4_2026)** by tazzkiller: the optional HD texture pack.
- **[SDL](https://github.com/libsdl-org/SDL)**, **[Dear ImGui](https://github.com/ocornut/imgui)**, **[MoltenVK](https://github.com/KhronosGroup/MoltenVK)** and **[FFmpeg](https://ffmpeg.org)**, which come with the SDK. FFmpeg also decodes the race music.
- **Bizarre Creations**, who made the game.

### What we made

The Metal renderer and its shader translator (with the parts named above), the in-game graphics menu, frame pacing up to 120 fps, the tools that make the translated code faster on Apple chips, the launcher and the installer.

Which file follows which project, with the full licence texts: [`LICENSES`](LICENSES/README.md).

Do you like the project? <a href="https://buymeacoffee.com/zenrecomp">Buy us a coffee</a>.

---

## License and legal

The code of this project is under the **MIT License** ([`LICENSE`](LICENSE)). Other people's parts keep their own licences: [`LICENSES`](LICENSES/README.md).

No code, data or keys of Microsoft or Bizarre Creations are in this repository.

*Project Gotham Racing*, *Xbox* and *Xbox 360* are trademarks of Microsoft. *Mac*, *macOS* and *Metal* are trademarks of Apple Inc. This project is not affiliated with or endorsed by Microsoft, Bizarre Creations or Apple. Car, motorcycle and place names belong to their owners.

**Rights holders:** to have any material removed, please open an issue. It will be taken down promptly and without dispute.

<sub>Made with help from Claude (Anthropic), Gemini Neon (Google) and Astra (OpenAI GPT).</sub>
