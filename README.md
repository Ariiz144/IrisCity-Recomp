Just want to play the game on Linux? Grab the latest release from [Ariiz144/IrisCity-Recomp Releases](https://github.com/Ariiz144/IrisCity-Recomp/releases).

# IrisCity-Recomp: GTA V (Xbox 360) recompiled for Linux

Grand Theft Auto V for Xbox 360 (Title Update 27), **statically recompiled** from the console's
PowerPC executable into native x86-64 Linux code, with a native Vulkan renderer tuned for Intel
Tiger Lake Iris Xe (`i5-1135G7` / CachyOS). Built with [ReXGlue](https://github.com/rexglue/rexglue-sdk) v0.10.0.

**No game is included, ever.** Not in this repository, not in any release. You bring your own
Xbox 360 discs and title update; everything made from them (the recompiled code, the game files,
the translated shaders) is made on your own computer and stays there.

> [!WARNING]
> **Forking, mirroring or publishing your own builds?** Read
> [Keeping it clean](#keeping-it-clean-rules-for-forks-and-downstream-releases) first. The
> recompiled game code, the game's shaders and anything else made from the discs are **Rockstar
> Games' copyrighted work**. They must never be in a repository, release, mirror or download link.
> This project's GPL license covers only our own code and cannot give anyone the right to share
> Rockstar's.

**Downloads: [Releases](https://github.com/Ariiz144/IrisCity-Recomp/releases).**

See [`CHANGES.md`](CHANGES.md) for IrisCity-Recomp's verified FPS, frame-pacing, audio, stability,
and rendering glitch fixes over upstream `gtav-recomp` `v0.6.0-linux`.

---

## Contents
- [How it works](#how-it-works)
- [What you need](#what-you-need)
- [Settings and controls](#settings-and-controls)
- [Reporting bugs](#reporting-bugs)
- [Linux setup](#linux-setup)
- [Troubleshooting](#troubleshooting)
- [Building from source](#building-from-source)
- [Repository layout](#repository-layout)
- [Keeping it clean: rules for forks and downstream releases](#keeping-it-clean-rules-for-forks-and-downstream-releases)
- [License and legal](#license-and-legal)

---

## How it works

1. **Setup copies and checks your game.** The launcher reads your Disc 1 and Disc 2 (ISO images or
   extracted folders) and your Title Update 27, copies the game files into its game folder, and
   checks every file against known-good SHA-256 hashes, so a damaged or wrong dump is caught
   up front.
2. **Your executable is recompiled on your machine.** The bundled ReXGlue codegen turns the game's
   PowerPC code into C++ (811 source files). Their hashes are checked against the reference build,
   so every player gets the same code. Then the bundled LLVM/clang compiles them into a native game
   library (`gtav_game.so`). This takes 15-30 minutes once.
3. **The game runs on our runtime and renderer.** An Xbox 360 runtime (kernel, file system, audio)
   and a native Vulkan renderer that replays the game's draws directly. Game shaders are translated
   to SPIR-V the first time they are seen.

What the downloads contain: the Linux launcher and runtime, the native Vulkan renderer, the codegen
tool, LLVM clang and lld, the shader tools (`XenosRecomp`, `dxc`), and reference hashes. Every
release is checked to ensure no game files, generated code, or translated shaders are included.

## What you need

- **Your own GTA V for Xbox 360**: Disc 1 (Install) and Disc 2 (Play), as ISO images or extracted
  folders, and **Title Update 27** (the `tu00000009_00000000` file from your console, or a folder
  with `disc002/default.xexp` and `disc002/update.rpf`). Other title updates won't work: the
  recompilation is made for TU27's executable.
- **Linux x86-64**:
  - OS: x86-64 Linux with glibc 2.35+ and GCC 13+ `libstdc++` (CachyOS, Arch, Ubuntu 24.04, Debian 13, Fedora 39+)
  - CPU: AVX2 (Intel Haswell / AMD Zen or newer)
  - GPU: Vulkan driver + loader (tuned for Intel Iris Xe / Tiger Lake with Mesa ANV)
  - Extra: a desktop session (X11 or Wayland)
  - Memory/Disk: 8 GB RAM or more; about 25 GB free during setup, about 17 GB afterwards.
  - Controls: keyboard & mouse work out of the box; Xbox or PlayStation controllers work through SDL.

## Settings and controls

- **Settings menu**: `F1` (with keyboard and mouse), `Esc` (controller only), or `RB + Back` on a
  controller. Fullscreen (also `F11` / `Alt+Enter`), Resolution (up to 2560x1440, applies on the
  next start), Language, frame rate limit, VSync, stereo mix and the renderer options.
- **Keyboard and mouse**: GTA V PC's default keys, switching with what you do (on foot, driving,
  flying, bicycle, submarine, parachute, pause menu). Mouse wheel and `1`-`9` select weapons,
  `F5`-`F7` switch characters, `Esc` pauses. **Settings > Controls** remaps every action (primary
  and secondary key), has mouse options (invert, sensitivity per context) and remaps controller
  buttons. Saved to `controls.ini`.
- **First launch**: the game's shaders are translated on your computer while it loads ("Preparing
  shaders" in the corner); later launches reuse them.

## Reporting bugs

Open the settings menu and press **Create bug report**: it saves one zip
(`data/logs/gtav-bug-report-<date>.zip`) with the game log, crash info, your settings and system
info, and opens its folder. If the game crashed, the next start makes one automatically and shows
where it is. [Open an issue](https://github.com/Ariiz144/IrisCity-Recomp/issues/new/choose) and drag
the zip in. For a mission bug, a save from just before it helps too.

## Linux setup

1. Download `iriscity-recomp-linux-x64.tar.gz` and unpack it:
   ```bash
   tar xf iriscity-recomp-linux-x64.tar.gz
   ```
2. Open `gtav_launcher` (double-click it, or run `./gtav_launcher`). The setup window opens: choose
   Disc 1, Disc 2 and the title update, then press **Install**. (Without a desktop, setup runs in
   the terminal: `./gtav_launcher --setup "Disc 1.iso" "Disc 2.iso" tu00000009_00000000`.)
3. Press **Play**. Setup also adds "GTA V recomp" to your applications menu.

Later: the menu entry or `./gtav_launcher` starts the game. `./gtav_launcher --setup` (or the menu
entry's "Run setup again") opens the setup window. Logs: `data/logs`.

**Steam Deck**: in desktop mode Steam keeps the Deck's controls on its desktop layout (trackpad =
mouse), so the game sees no controller. Add `gtav_launcher` to Steam (*Add a Non-Steam Game*),
start it from Steam (desktop or Game Mode) and pick the *Gamepad* controller layout.

## Troubleshooting

- **Setup says files differ from a known good dump**: your ISO or TU is damaged or modified.
  Re-dump it. The title update must be TU27.
- **Missing objects (holes, invisible things) right after starting**: shaders are being translated.
  This fixes itself within minutes as shaders are cached.
- **Logs**: `data/logs` in the game folder (`gtav.log`, `install.log`, etc.). Please attach them
  when you report a problem.

## Building from source

The release is built from this repository plus the upstream trees with our overrides integrated
directly under `vendor/` (`vendor/plume/`, `vendor/XenosRecomp/`, `vendor/rexglue-sdk/`,
`vendor/ffmpeg/`, `vendor/sdl3/`).

- Release process, clean-room rules and taint scanning: [`docs/RELEASE_CLEANROOM.md`](docs/RELEASE_CLEANROOM.md)
- Release script: `tools/release/build_release_linux.sh` and `tools/release/make_release_linux.py`

## Repository layout

- `gtav/`: the game project: CMake, manifest of entry points, `src/` hooks, fixes and the native
  Vulkan renderer (`src/native/`)
- `gtav/fs/`: freestanding headers the game library is compiled with (no OS or compiler SDK headers)
- `loader/`: the Linux launcher and installer (`install.cpp`, `main_linux.cpp`)
- `tools/game_dll/`: interface generation, the reference hashes' sources, dev builds of the game library
- `tools/release/`: release packaging, taint scanning, README shipped in the package
- `scripts/`: manifest derivation, XEX / STFS / ISO extraction
- `docs/`: Linux notes, architecture and release process documents

## Keeping it clean: rules for forks and downstream releases

This project only works because it **never distributes Rockstar Games' or Microsoft's work**. The
downloads contain our launcher, runtime, renderer and tools, and nothing from the game. Every player
recompiles their own copy from their own discs. If you fork this repository, mirror the releases,
package it for a store or distro, or share builds with friends, the same rules apply to you.

### Never distribute any of these

| What | Why it is Rockstar's / Microsoft's |
|---|---|
| Disc images (ISO), extracted disc folders, `default.xex` / `default.xexp`, `.rpf` archives, install packages | the game itself |
| Title updates (`tu00000009_00000000`, `update.rpf`), or links to sites that host them | the game's executable and data |
| Extracted assets: models, textures, audio, maps, scripts, text | the game's data |
| **The generated C++** (the 811 files the codegen writes) | a mechanical translation of the game's code is still the game's code |
| **Compiled game libraries**: `gtav_game.so` or any binary with the game linked in | compiled game code |
| **Game shaders in any form**: the originals, HLSL, SPIR-V (`data/spirv`), pipeline caches | translated game code |
| Your game folder (`data/`), saves, memory dumps, GPU captures, traces, and logs that contain game memory | game data |

Only the "empty" runtime release package may be shared. It contains no game code, and it is useless
without a game the player builds from their own discs.

### Rules for working on the code

- **Never use the leaked Rockstar source code**, not even for names, comments or structure. Work only
  from your own analysis of your own copy of the game.
- Don't commit anything game-derived, even temporarily. Git history is permanent, and a deleted
  file stays downloadable from old commits.
- Function addresses, sizes and hook names (our manifest, the codegen partition, `expected.txt`
  hashes) are our own analysis and are fine. Code copied from the game is not, including code
  pasted from a disassembly or from the generated C++.

### Before you publish anything

1. Build the release from a clean checkout with the release scripts in `tools/release/`.
2. Run the taint scan on the finished package: `tools/release/scan_release.sh`. It checks the package
   byte for byte against the generated code, a compiled game library and the game's shaders, and it
   must pass.
3. Unpack your own download and look at what is in it before you share the link.

The process is described in [`docs/RELEASE_CLEANROOM.md`](docs/RELEASE_CLEANROOM.md).

### Why this matters

- **The GPL can't help you here.** The GNU GPL covers *our* code, and you may share and modify that
  freely under its terms. It gives no rights to Rockstar's or Microsoft's work, because nobody here
  owns them. Sharing a build with the game inside is copyright infringement by whoever shares it,
  whatever license file sits next to it.
- **Recompiling isn't a clean room.** The output of the recompiler is the game's code in another
  form. It is legal for you to make it from a copy you own. It isn't legal to hand it to someone else.
- **One bad mirror can end the project for everyone.** A takedown aimed at a build with game content
  can take this repository with it.

If you find game content in this repository, in a release, or in a fork that links here, please open
an issue (without attaching the content) so it can be removed.

## License and legal

This project is free software under the **GNU GPL, version 3 or later** (`LICENSE`). Bundled
third-party components keep their own licenses; every package carries them in `LICENSES/`, and each
release attaches the complete corresponding source.

No Rockstar Games or Microsoft code, data, shaders or title-update files are in this repository or
in any release, and the project never used leaked source code. What you make from your own discs is
for you alone: don't share your game folder (see
[Keeping it clean](#keeping-it-clean-rules-for-forks-and-downstream-releases)). The GPL applies
to this project's own code only; it grants no rights to Rockstar Games' or Microsoft's work.

Grand Theft Auto V is a trademark of Take-Two Interactive Software. This project is not affiliated
with or endorsed by Rockstar Games, Take-Two Interactive, or Microsoft.
