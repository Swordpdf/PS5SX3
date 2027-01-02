<p align="center">
  <img src=".github/images/ps5sx3-banner.jpg" alt="PS5SX3" width="100%">
</p>

<h3 align="center">RPCS3, the PS3 emulator, on a jailbroken PS5.</h3>

<p align="center">
  <img alt="Newest version: 1.20" src="https://img.shields.io/badge/newest%20version-1.20-ff6870">
  <img alt="Platform: jailbroken PS5" src="https://img.shields.io/badge/platform-jailbroken%20PS5-d63a4a">
  <img alt="Renderer: Vulkan" src="https://img.shields.io/badge/renderer-Vulkan-ad2438">
  <img alt="Based on RPCS3" src="https://img.shields.io/badge/based%20on-RPCS3-86182a">
  <img alt="Licence: GPL-2.0-only" src="https://img.shields.io/badge/licence-GPL--2.0--only-5c1020">
</p>

<p align="center">
  <a href="#which-build-to-get">Builds</a> ·
  <a href="#what-you-need">What you need</a> ·
  <a href="#getting-started">Getting started</a> ·
  <a href="#controls">Controls</a> ·
  <a href="#guides">Guides</a> ·
  <a href="#known-limitations">Known limitations</a> ·
  <a href="#building-from-source">Building</a> ·
  <a href="https://discord.gg/PS5SX2">Discord</a>
</p>

---

PS5SX3 is a port of [RPCS3](https://github.com/RPCS3/rpcs3) to the PS5. It isn't streaming: RPCS3's recompilers run on the PS5's own CPU, and its Vulkan renderer draws on the PS5's own GPU. Pick a game from a PS3-style menu and play it on your TV in up to 4K.

It's a passion project, made in spare time out of love for the PS3's library. Nothing is for sale. It started as numbered test builds (TB1 to TB26) and now has versions, starting with **1.0**. It's still young, so expect rough edges. Bug reports are very welcome.

<p align="center">
  <img src=".github/images/menu-games.jpg" alt="The PS3-style menu with a list of games" width="100%">
</p>

## Which build to get

| Build | For | Where to get it | PS5 firmware |
|---|---|---|---|
| **1.20** (newest) | Testers | The zip from the [newest release](https://github.com/Swordpdf/PS5SX3/releases/latest), copied over by FTP | Up to 14.42 |
| **TB24.1** | Everyone else | The PS5SX3 Installer, or the in-app updater | Up to 13.60 |

Each one also comes as a **fast** build: the same thing, compiled for more speed.

TB25 was pulled because it didn't show games kept on the console. If you still have it, move to 1.20.

## Highlights

**Your games**
- Plays disc images (`.iso`), game folders and PSN packages (`.pkg`), and installs updates and DLC.
- Plays PS3 discs from the PS5's own drive or a USB Blu-ray drive, or copies them to the console.
- Keeps games, installed data and saves on the console, a USB drive or an M.2 drive.
- Gets game updates from Sony's server, and lets you pick which version of a game to play.
- Puts single games on the PS5's home screen.

**Picture and speed**
- Applies recommended settings to every game by itself, with [tuned ones](#games-with-tuned-settings) for about 50 games.
- Draws at up to 300% resolution (4K), with FSR 1, NIS or SGSR upscaling.
- Makes 30 frames a second look like 60 with AMD FSR 3 frame generation.

**Playing**
- Savestates, trophies as PS5 notifications, game patches and cheats.
- Up to 4 players, PS3 guitars and drums, Skylanders portals, and real Buzz! buzzers.
- Button mapping for every game or just one.

**Online and friends**
- Online play through RPCN, RPCS3's free stand-in for PSN.
- Friends in the menu: messages, profiles, trophies, game invites and who is playing what.

**The menu**
- Eight languages: English, French, German, Greek, Italian, Russian, Spanish and Ukrainian.
- Works with a USB keyboard too.

| A game's options | Settings |
|:---:|:---:|
| <img src=".github/images/menu-options.jpg" alt="A game's options"> | <img src=".github/images/menu-settings.jpg" alt="The Settings column"> |

<p align="center">
  <img src=".github/images/menu-online-status.jpg" alt="The Online Status page" width="75%"><br> Online Status (the names and numbers here are examples)
</p>

## What you need

| You need | Details |
|---|---|
| **A jailbroken PS5** | With kstuff loaded |
| **[ShadowMountPlus](https://github.com/drakmor/ShadowMountPlus)** | 1.7-beta5 or newer. It puts PS5SX3 on the home screen and lets it see `/data` |
| **An ELF loader on port 9021** | For the installer, discs, updates, home screen tiles and trophy notifications. Most jailbreak setups have one |
| **The PS3 firmware** | `PS3UPDAT.PUP`, 4.92 or newer, from Sony's PS3 system software page |
| **Your own games** | With the `.dkey` of each encrypted disc image and the `.rap` licence of each PSN game |

No Sony firmware, games or keys come with PS5SX3.

## Getting started

1. **Install PS5SX3**, one of two ways:
   - **1.20:** copy the contents of the zip's `PPSA99303` folder to `/data/homebrew/PPSA99303` by FTP.
   - **TB24.1:** send `PS5SX3-Installer.elf` to your ELF loader (port 9021). It downloads the build, checks it and installs it.
2. **Add the PS3 firmware.** Put `PS3UPDAT.PUP` at the top of a USB drive. PS5SX3 installs it at its next start.
3. **Add your games** to `/data/homebrew/PPSA99303/rpcs3/games/`, or to a `PS3ISO`, `GAMES` or `PS3` folder in `/data` or at the top of a USB drive.
4. **Start PS5SX3** from its home screen tile. It looks for new games at every start.

> [!IMPORTANT]
> Never delete the `rpcs3` folder inside `PPSA99303`. Your games, saves and settings are in it.

You don't need to send `PS5SX3Helper.elf` yourself. PS5SX3 starts it when it needs it.

## Controls

| In the menu | What it does |
|---|---|
| Cross | Start the game |
| Triangle | The game's options: patches, button mapping, game version, trophies, delete and more |
| Square | The game's settings |
| Options | The game's trophies |
| L2 / R2 | Jump through the list |

| In a game | What it does |
|---|---|
| L1 + R1 + touch pad | The PS button: opens the in-game menu to resume, save a state, take a screenshot, change patches and cheats, restart or exit |

## Guides

### Updating

- **In the app:** **Settings > System Update > Check for updates**, then **Install now**. PS5SX3 closes, installs the new build and starts again. The fast build updates to the next fast build.
- **By FTP:** close PS5SX3 and copy the new `PPSA99303` folder over the old one.

Your games, saves and settings stay either way.

> [!WARNING]
> Did you move your data to a drive while on TB25? It may have copied nothing. Since 1.0, PS5SX3 keeps the old folder, with `-kept` at the end of its name. Take your games and saves out of it before you go back to TB24.1, which can delete it.

### Where files go

<details>
<summary>Games, packages, saves, cheats and logs</summary>
<br>

| What | Where |
|---|---|
| Games (`.iso` with its `.dkey`, game folders) | `rpcs3/games/`, a `PS3ISO`, `GAMES` or `PS3` folder in `/data` or on a USB drive, or a folder added in **Settings > Library Settings > Game folders** |
| Packages (`.pkg`) and licences (`.rap`) | Any games folder, `rpcs3/packages/`, `/data/pkg/`, or the top of a USB drive |
| PS3 firmware (`PS3UPDAT.PUP`) | The top of a USB drive, its `PS3/UPDATE/` folder, or the games folder |
| Cheats (`.ncl`) | `rpcs3/cheats/` |
| Saves | `rpcs3/dev_hdd0/home/00000001/savedata/` |
| Savestates | `rpcs3/savestates/<title ID>/` |
| Logs | `rpcs3/logs/` |

Every `rpcs3/` path is inside `/data/homebrew/PPSA99303/`, unless you moved the data to another drive.

</details>

### Frame generation and upscaling

- **Frame generation** adds an extra frame between two real ones. Set it in **Settings > Display Settings**, or for one game in its Game Settings. On a 60 Hz display it leaves a game 30 real frames a second, so it stays off in games that reach 50 by themselves, with **On** too. (To have it there all the same, choose **On** and set the game's **Frame rate limit** to 30 fps.) **Auto** adds it there only to games at about 30. Moving edges can smear and controls react a little later, so turn it off for fighting and rhythm games.
- **Upscaling** (Bilinear, FSR 1, NIS or SGSR) is in each game's Game Settings. It matters when the game is drawn smaller than your screen. At 300%, a 720p game is already 4K.

### Playing online

1. Make a free RPCN account with RPCS3 on a PC. PS5SX3 can't make one yet.
2. Enter it in **Settings > Network Settings > RPCN account**. The Friends column uses the same account.
3. If a game needs a community server, put that server's DNS on the same page. There's room for a second one.

### Games with tuned settings

PS5SX3 comes with its own settings for about 50 games, worked out from testers' reports and measurements on the console. They apply while **Recommended settings** is on for the game.

<details>
<summary>Some of them, and what they do</summary>
<br>

| Game | What the settings do |
|---|---|
| God of War: Ascension | Avoids a crash in version 1.12, and runs its heaviest scenes faster |
| Grand Theft Auto IV | 300% resolution with FSR, and faster settings |
| Ratchet & Clank: Tools of Destruction | A heavy scene runs at about 58 fps instead of 44 (4K, PS5 Pro) |
| Ratchet & Clank: A Crack in Time | A heavy scene holds 60 fps instead of about 47 (4K, PS5 Pro) |
| Need for Speed: The Run, Battlefield 3, Battlefield Hardline | Frame generation off, because it froze them |
| Batman: Arkham Origins, Arkham Asylum GOTY, Saints Row 2 | Multithreaded RSX off, because it hung them |
| Alice: Madness Returns, Blur, LittleBigPlanet | Fixes for crashes and freezes |

</details>

To see how other games run, look in the tested-games channel on [Discord](https://discord.gg/PS5SX2).

### What PS5SX3 sends

- **A report when you close it:** performance numbers, the app's logs and your settings, with IP and MAC addresses taken out. It has your console's ID, so that reports from different consoles can be told apart. Most fixes start from these reports, so thank you for leaving them on. To stop them, make an empty file `rpcs3/logs/logger-no-upload`.
- **Which game is running,** with a random number for your console: no name, no account. It makes the player counts on the Online Status page. To stop it, turn off **Settings > Network Settings > Count my games anonymously**.
- **Friends:** once you sign in with RPCN, your messages, profile and shared trophies go through PS5SX3's own server.

## Known limitations

- **Demanding games can be slow,** most of all on a regular PS5. A game that doesn't work in RPCS3 on a PC won't work here either.
- **The first start of a game takes a while,** because its code is compiled first. Later starts are much quicker.
- **Savestates** made with a newer build don't load in an older one, and some games can't load them at all.
- **No PS3 Eye camera or PlayStation Move** yet.
- **Some USB Blu-ray drives** don't work yet.
- **Rest mode:** close a game that's on a USB drive first, or it can't read its files when the console wakes.
- **KB-RPCS3** uses the same title ID and folder as PS5SX3. Keep only one of them on a console.

## Building from source

`main` holds only what a full build needs. You build it on Linux (x86-64) with git, curl, unzip, patch, tar with xz, make, CMake, Ninja, Python 3 and a C/C++ compiler.

**1. Get the sources,** next to each other in one folder:

```sh
git clone https://github.com/Swordpdf/PS5SX3.git rpcs3
git clone https://github.com/mihawk-99/PS5_Vulkan.git
git -C PS5_Vulkan checkout 252bf912a745     # the version PS5SX3 is built with
cd rpcs3
git submodule update --init --depth 1
```

**2. Make the toolchain** in `../toolchain`. This is needed once:

```sh
tools/ps5/setup-toolchain.sh        # clang/lld 22.1.8, the payload SDKs, libc++ and FFmpeg for the PS5
git clone --depth 1 --branch v1.4.341 https://github.com/KhronosGroup/Vulkan-Headers.git ../toolchain/vulkan-headers-1.4.341
tools/ps5/build-llvm.sh ../toolchain/ps5-llvm-22.1.8     # the recompilers' LLVM
```

`build-llvm.sh` wants the LLVM 22.1.8 source in `PS5_LLVM_SRC`, and the paths of the toolchain in `PS5_LLVM_DIR`, `PS5_PAYLOAD_SDK` and `PS5_LIBCXX_DIR`. The start of the script explains them.

**3. Build the graphics driver** (RADV), with PS5SX3's two patches:

```sh
(cd ../PS5_Vulkan && tools/build-radv.sh release)
PS5_VULKAN_DIR="$(realpath ../PS5_Vulkan)" tools/ps5/radv/build-radv-patched.sh "$(realpath ../toolchain)/radv"
```

If your system has no LLVM 22 development packages, `tools/ps5/build-clc-tools.sh` builds what Mesa needs first.

**4. Build the installer and PS5SX3:**

```sh
tools/ps5/installer/fetch-deps.sh
export PS5_PAYLOAD_ELF_SDK="$(realpath ../toolchain/ps5-payload-sdk-1442)"
make -C tools/ps5/installer ps5
export PS5_INSTALLER_ELF="$PWD/tools/ps5/installer/build/ps5/PS5SX3-Installer.elf"
export PS5_RADV_ARCHIVE="$(realpath ../toolchain/radv/libvulkan_radeon.ps5.a)"
tools/build-ps5.sh --llvm --vulkan
```

The finished app is `build-ps5-llvm-vk/title/PPSA99303/`. Copy that folder to `/data/homebrew/` on the console.

The PS5 code is in [`rpcs3/ps5/`](rpcs3/ps5/), and the build scripts are in [`tools/ps5/`](tools/ps5/). Changes to RPCS3's own files are small and sit behind `RPCS3_PLATFORM_PS5`, so that new RPCS3 versions can be merged. The history is RPCS3's own up to `1707d7fc8` (28 September 2026), with the port's commits on top. RPCS3's desktop app, its tests and the port's own tests aren't on `main`.

## Credits

PS5SX3 is made by **Phillow** ([@Phi10w](https://x.com/Phi10w)), **Bushigan** ([@Bushigan](https://x.com/Bushigan)) and **sword** ([@sword_pdf](https://x.com/sword_pdf)), with menu icons by **sl1kz**.

Contributors:

- **[gervasigretzner17-maker](https://github.com/gervasigretzner17-maker):** support for real Buzz! buzzers.

It stands on the work of:

- **The RPCS3 team and contributors:** RPCS3 itself, RPCN, the per-game settings and the patch database.
- **[Mihawk-99](https://github.com/mihawk-99):** [PS5_Vulkan](https://github.com/mihawk-99/PS5_Vulkan) and its RADV-PS5, the driver behind everything PS5SX3 draws.
- **The Mesa project:** RADV.
- **John Törnblom:** the ps5-payload-dev SDK.
- **drakmor:** [ShadowMountPlus](https://github.com/drakmor/ShadowMountPlus), based on **VoidWhisper**'s ShadowMount.
- **AMD** (FidelityFX Super Resolution), **NVIDIA** (Image Scaling) and **Qualcomm** (Snapdragon Game Super Resolution).
- **LaunchBox Games Database:** the art for games you don't own.
- **Inter, PromptFont and Font Awesome Free:** the menu's fonts and logos ([`rpcs3/ps5/shelf/fonts/`](rpcs3/ps5/shelf/fonts/)).

## Licence

RPCS3 is GPL-2.0-only ([`LICENSE`](LICENSE)), and so is the code written for this port. Everything upstream keeps its own notices.

<details>
<summary>What else is in the build</summary>
<br>

Everything linked into PS5SX3 has a licence that fits GPL-2.0-only. Their texts are in [`rpcs3/ps5/title/licenses/`](rpcs3/ps5/title/licenses/).

| Part | Licence |
|---|---|
| The title's own runtime (C library gaps, thread stacks, heap) | MIT |
| dlmalloc | MIT-0 |
| RADV / Mesa | MIT |
| LLVM's libc++, libc++abi, libunwind and builtins | Apache-2.0 WITH LLVM-exception |
| NVIDIA Image Scaling | MIT |
| Snapdragon Game Super Resolution | BSD-3-Clause |

The payload SDK gives the title only its import stubs, no code. The package also carries separate programs that are never linked into the title: the notifications relay (source GPL-2.0-or-later), and the Helper, the installer and `sce_module/libc.prx` (GPL-3.0-or-later).

</details>

## Disclaimer

PS5SX3 is an independent project. It isn't affiliated with or endorsed by the RPCS3 team or Sony Interactive Entertainment. "PlayStation", "PS3" and "PS5" are trademarks of Sony Interactive Entertainment, and game names belong to their owners. Please use your own firmware file and your own games.
