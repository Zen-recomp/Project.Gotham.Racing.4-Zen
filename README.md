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
  <img src="https://img.shields.io/badge/release-Beta%201-d61420" alt="Beta 1">
  <img src="https://img.shields.io/badge/platform-macOS%20Apple%20Silicon-black?logo=apple" alt="macOS Apple Silicon">
  <img src="https://img.shields.io/badge/renderer-native%20Metal-blue" alt="Native Metal">
  <img src="https://img.shields.io/badge/license-MIT-green" alt="MIT License">
  <a href="https://buymeacoffee.com/zenrecomp">
    <img src="https://img.shields.io/badge/Buy%20Me%20a%20Coffee-support-FFDD00?logo=buymeacoffee&logoColor=black" alt="Buy Me a Coffee">
  </a>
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

**This is Beta 1.** If something looks wrong, please use **Report a problem** in the launcher. Every report helps, thank you!

---

## Table of Contents

- [Features](#features)
- [Quick start](#quick-start)
- [The graphics menu](#the-graphics-menu)
- [What you need](#what-you-need)
- [Getting your game file](#getting-your-game-file)
- [HD textures (optional)](#hd-textures-optional)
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
   in that folder and opens it. The launcher's Update button needs the Terminal line above.

   The [Beta 1 zip](https://github.com/Zen-recomp/Project.Gotham.Racing.4-Zen/releases/tag/v1.0.0-beta.1) works the same way. VirusTotal scan of that zip: [0 of 63 detections](https://www.virustotal.com/gui/file/7f6296e1ccd20595b587eea108db6a658bf32c8fb66a2b93688c2cb68ba33547) (26 December 2026).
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

**<kbd>M</kbd>** on the keyboard, **hold <kbd>Back</kbd> and press <kbd>Y</kbd>** on a controller, or <kbd>F1</kbd>. Choose with the arrow keys or the D-pad; <kbd>M</kbd>, <kbd>Esc</kbd> or <kbd>B</kbd> closes it. On a PlayStation controller, Back is the Create/Share button and Y is Triangle.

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
- **An internet connection** for the build. It downloads the free [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk) (34 MB) and checks its SHA-256.
- **Your own copy of the game:**

  | | |
  |---|---|
  | Game | Project Gotham Racing 4, Xbox 360 disc, title ID `4D5307F9` |
  | Version | the disc as it is, **without a title update** (version `0.0.0.1`) |
  | Media ID and region | `5A381A4E`, all regions |
  | `default.xex` SHA-256 | `f9a411d8f1a1a3c38bd4a5ab509b40a9bf9c07338187c66c073f0493b89f423e` |
  | Accepted | a disc image (`.iso`), either the full disc or only its game partition (XISO), or a folder with the disc's files and `default.xex` at the top |
  | Not accepted | the packed copy an Xbox 360 makes when it installs a game (unpack it first, see below), compressed archives, other versions |

  The SHA-256 decides: the installer checks it before it copies anything big.

---

## Getting your game file

You make this file yourself, from a disc you own. **This project never links to game downloads and does not help find them; issues that ask for them are closed.** The law on private copies differs from country to country: please check yours.

### With your Xbox 360 (no changes to the console)

You need the console, your disc, a USB drive of 16 GB or more, and a Windows PC for one step. An Xbox One or Series console cannot do this.

1. Plug the USB drive into the console. In **Settings → System → Storage**, choose it and format it. **This erases the drive.**
2. Put the disc in. On the dashboard, select the game, press <kbd>X</kbd> for **Game Details**, choose **Install** and pick the USB drive. Plan for 10 to 20 minutes.
3. Connect the drive to the PC. In its hidden folder `Content`, inside `0000000000000000`, find the folder `4D5307F9`. A folder inside it holds a file with a long name and a folder with the same name ending in `.data`: this is your game, packed.
4. Open the long-named file in **[Velocity](https://github.com/hetelek/Velocity)** (free, open source; its [releases](https://github.com/hetelek/Velocity/releases) are for Windows) and extract everything into a new folder.
5. Copy that folder to your Mac. `default.xex` must be directly inside it.

The [Quickstart of the Xenia project](https://github.com/xenia-project/xenia/wiki/Quickstart) shows the same steps with more detail.

### With a disc drive on a computer

A normal DVD drive cannot read the game part of an Xbox 360 disc. These can, with a changed firmware:

| Drive | Firmware |
|---|---|
| Blu-ray drives by Hitachi-LG with the MediaTek MT1959 chip, and drives built on them | [OmniDrive](https://github.com/RibShark/OmniDrive), its page explains drives and flashing |
| Older Samsung/Toshiba DVD drives: SH-D162C, SH-D162D, SH-D163A, SH-D163B and their TS-H35x twins | Kreon |

> [!WARNING]
> Flashing the wrong firmware can ruin a drive. Check the exact model first and follow the firmware's own page.

1. Get **[redumper](https://github.com/superg/redumper)** (free; Mac, Windows and Linux), or **[Media Preservation Frontend](https://github.com/SabreTools/MPF)** if you like windows and buttons better: it runs redumper for you.
2. Insert the disc and run `redumper disc`. On a Mac, put redumper's folder outside Desktop, Documents and Downloads. Plan for up to an hour; it depends on the drive.
3. You get several files. The big **`.iso`**, about 7.8 GB, is the one you need. The Zen Installer takes it as it is.

### Check it, then pick it

- **Folder:** in Terminal, type `shasum -a 256 ` (with the space), drag `default.xex` into the window and press Return. The result must be the SHA-256 in the [table above](#what-you-need).
- **ISO:** nothing to do. The installer looks inside and checks the same number.
- In the Zen Installer, click **Choose…** and pick the `.iso` file or the folder. An ISO is copied out once and is not needed to play. A folder stays where it is, so keep it there.

---

## HD textures (optional)

[PGR4_2026](https://github.com/tazzkiller/PGR4_2026), a separate project for Windows, offers a texture pack: one file, **`textures_hd.pak`**, about 6.5 GB. It is their work. It is not part of this project and we do not host it.

1. Read about it in the notes of their [releases](https://github.com/tazzkiller/PGR4_2026/releases), under "HD texture pack".
2. In the PGR4 launcher, click **How to Get It…** in the row **HD textures**, then **Choose…**, and pick `textures_hd.pak`. The game reads it where it is, so keep it there.
3. Switch it on and off at any time under **HD textures** in the [graphics menu](#the-graphics-menu).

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

Click **Update** in the launcher, or paste the install line from [Quick start](#quick-start) again and build. Only what changed is built. Your saves and settings stay, and the app you have keeps working until the new one is complete. [What's new](WHATS_NEW.md)

---

## Good to know

- **Apple silicon only**, macOS 15.2 or newer.
- **Offline play.** Xbox LIVE features are not part of the port.
- **This version of the game only:** the disc without a title update, see [What you need](#what-you-need).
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
| `JOBS=2 mac/setup.sh` | Fewer compilers at once. The default is one for every 2 GB of memory |
| `mac/update.sh` | Gets the newest version and builds what changed |
| `mac/cleanup.sh` | Removes the compiler's files; `--all` also the built game and the SDK |
| `mac/run.sh` | Starts the built game without the app, in a window |

Everything made from your game (`pgr4/generated`, `pgr4/out`, `pgr4/assets`) is git-ignored: never commit it.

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
2. **Translate:** the recompiler of the [ReXGlue SDK](https://github.com/rexglue/rexglue-sdk) turns the PowerPC program in `default.xex` into C++. `pgr4/disc.toml` and `pgr4/frame_time.toml` say where our own code hooks in, and `tools/patch_*.py` make the result faster on Apple chips.
3. **Compile:** Apple's compiler builds it for ARM64. `pgo/pgr4.profdata`, a list of function names and how often each one ran, tells it which code matters most.
4. **Run:** the SDK's runtime stands in for the console's system. Our hooks (`pgr4/src`) take over the game's Direct3D calls and hand them to the Metal renderer (`render/metal`), which translates the console's shaders to Metal's language on your Mac (`render/shader`).
5. **Start fast:** `mac/data/shader_list.bin` lists checksums and options of the shaders the game uses, never their code, so your Mac can prepare them early.

---

## Rules for forks and downstream releases

This project shares **only** its own source code and build scripts. Every player builds from their own copy. Forks, mirrors and later releases must do the same.

**Never distribute any of these:**

| Content | Reason |
|---|---|
| Disc images, extracted folders, `default.xex`, title updates | Copyrighted game files |
| Models, textures, sounds, videos, text of the game | Copyrighted game data |
| **Generated C++** (`pgr4/generated`) | A mechanical translation of the game's code |
| **Built programs** (`pgr4`, `PGR4.app`) | They contain the game's code |
| Shader caches, `vertex_layouts.txt`, saves, memory dumps, GPU captures | Made from game data |

`tools/release_check.sh` looks for all of this. Run it before you publish. If you find game content here or in a fork, please open an issue without attaching it, so that it can be removed at once.

---

## Credits

- **[ReXGlue SDK](https://github.com/rexglue/rexglue-sdk)** (BSD 3-Clause): recompiler and runtime, building on the research of the **[Xenia project](https://github.com/xenia-project/xenia)**.
- **[pgr4-native](https://github.com/shaunsingh/pgr4-native)** (MIT): the map of the game's Direct3D functions and state.
- **[PGR4_2026](https://github.com/tazzkiller/PGR4_2026)**: the optional HD texture pack.
- **[SDL](https://github.com/libsdl-org/SDL)**, **[Dear ImGui](https://github.com/ocornut/imgui)**, **[MoltenVK](https://github.com/KhronosGroup/MoltenVK)** and **[FFmpeg](https://ffmpeg.org)**, which come with the SDK.
- **[redumper](https://github.com/superg/redumper)**, **[Media Preservation Frontend](https://github.com/SabreTools/MPF)**, **[OmniDrive](https://github.com/RibShark/OmniDrive)** and **[Velocity](https://github.com/hetelek/Velocity)**: tools to keep the games you own.

Do you like the project? <a href="https://buymeacoffee.com/zenrecomp">Buy us a coffee</a>.

---

## License and legal

The code of this project is under the **MIT License** ([`LICENSE`](LICENSE)). Other people's parts keep their own licences: [`LICENSES`](LICENSES/README.md).

No code, data or keys of Microsoft or Bizarre Creations are in this repository.

*Project Gotham Racing*, *Xbox* and *Xbox 360* are trademarks of Microsoft. *Mac*, *macOS* and *Metal* are trademarks of Apple Inc. This project is not affiliated with or endorsed by Microsoft, Bizarre Creations or Apple. Car, motorcycle and place names belong to their owners.

**Rights holders:** to have any material removed, please open an issue. It will be taken down promptly and without dispute.

<sub>Made with help from Claude (Anthropic), Gemini Neon (Google) and Astra (OpenAI GPT).</sub>
