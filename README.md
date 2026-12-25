<p align="center">
  <img src="logo.png" alt="RUM logo" width="128">
</p>

<h1 align="center">RUM</h1>

<p align="center">
  A changed version of <b>VODKA</b> by <b>skuza</b>: a compatibility layer for Xbox Series titles on Windows.
</p>

<p align="center">
  <a href="https://github.com/Cinnadel/Rum/releases/latest"><b>⬇️ Download</b></a> ·
  <a href="https://ko-fi.com/rumport"><b>☕ Support RUM on Ko-fi</b></a>
</p>

<p align="center">
  <img src="launcher.png" alt="The RUM launcher" width="800">
</p>

> [!IMPORTANT]
> RUM is not an official VODKA release, and the VODKA developers have nothing to do with it. Please don't send them problems you have with RUM.
>
> RUM contains no game files. You need your own copy of the game.

## What's different from VODKA

- **Automatic resolution** lowers the upscaling mode while your graphics card misses your frame rate limit, and raises it again when it can. It's off by default. Turn it on in the game under **F10 → Graphics → Image quality**.
- **Stutter finder** writes to the log what was running during long frames. Set `LARP_FIND_STUTTERS=1` before you start the launcher.
- **Parts rewritten in C++:** the code that reads the game's texture, sound and interface files.
- **Report a problem** in the launcher sends a report straight to the person who makes RUM.
- **Its own look:** a new name, logos and a pink theme, in the launcher and in the game's menu.

Every release lists the VODKA version it's based on in `RUM-CHANGELOG.md`.

## What you need

- Windows 10 or 11 (64-bit)
- A processor with AVX2
- An **NVIDIA RTX** card, or an **AMD Radeon RX 6000** or newer, with **8 GB of video memory or more**
- Your own copy of the game

AMD support is experimental. Even fast cards may crash, show missing textures or fail to start.

## How to install

1. Download `RUM-win64.zip` from the [latest release](https://github.com/Cinnadel/Rum/releases/latest).
2. Extract the whole zip to a normal folder, not into Program Files or your game folder.
3. Open `rum-launcher.exe`. Windows may warn about an unknown publisher, because the program isn't signed.
4. Choose your game folder and press **Play**.

Stay online for the first start, because the launcher downloads the NVIDIA and Microsoft files it needs.

If Windows says `MSVCP140.dll` or `VCRUNTIME140.dll` is missing, install Microsoft's Visual C++ Redistributable (x64).

**To update,** download the new zip and extract it into a new folder. RUM doesn't update itself. Your settings are kept in the RUM folder, and so are your saves unless you chose another place for them, so don't delete the old folder until you've moved them.

> [!WARNING]
> Only download RUM from this page. Copies from other places may have been changed.


# My FPS results

**PC:** NVIDIA GeForce RTX 5070, AMD Ryzen 7 9800X3D

| When (2026) | What was running | Result |
|---|---|---|
| Dec 16-19 | 1440p, several longer sessions | Typically 29-37 FPS, some with 8-9 stutters a minute |
| Dec 20 | 1440p, 40 FPS cap | 40 FPS, right at the cap |
| Session read on Dec 23 | RHI's neural rendering switched on partway | Dropped from about 40 to 29 FPS |
| Recording session, before Dec 24 | 40 FPS cap, lower graphics settings, no RHI or mods, slower recording build | 40 FPS in lighter scenes, 38 in busy ones, 34.5 in very busy ones |
| Dec 24 timing test | Graphics timing on, Kerosene and Kerosene Multi loaded | 35.7 FPS on average, with 721 long frames of about 100 ms |

## How to read these

- The sessions had different settings, mods, scenes and program versions, so they can't be compared with each other to show that one version is faster.
- The 40 FPS cap hid anything above 40 in some sessions.
- The recording build and the graphics timing both cost some FPS.
- Without the long frames, the Dec 24 test would have averaged about 42 FPS. That is an estimate, not a measurement.
- There are no results for RUM 1.01, or for the fixed Automatic resolution in the game.


## Questions

**Why is the game program still called `vodka.exe`?**
Mods look for that name. If you rename it, some of them stop working.

**Something doesn't work. What do I do?**
In the launcher, open **System** and choose **Report a problem**. You see the whole report first and can change or delete anything in it. Nothing is sent until you press **Send**.

**What is in a report?**
Your graphics card, Windows version, RUM settings and the last lines of the log, with personal folder names removed. It goes to a private Discord channel.

**Does it work on Linux?**
RUM is made for Windows. VODKA's experimental Linux scripts are in the download, but they haven't been tried with RUM.

## Source code

RUM is free software. Each release has the full source of that version as `SOURCE-CODE.zip`. GitHub's own "Source code" downloads only hold this page, so use `SOURCE-CODE.zip`.

## Credits and licence

RUM is built on [VODKA](https://git.gtahub.st/skuza/vodka) by **skuza** and its contributors, which is itself based on the work of many other projects. They are all credited in `RUM-README.md`, inside the download.

RUM is licensed under **GPL-3.0-or-later**, like VODKA. See [LICENSE](LICENSE). You may use, share and change it under the same terms.

RUM is independent of the game's developer and publisher, and of Microsoft and Xbox.
