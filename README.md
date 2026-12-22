# Universal MFG Unlocker V1.8.1

**README** · [Install](docs/install.md) · [Using the menu](docs/menu.md) · [Game compatibility](docs/compatibility.md) · [Games without DLSS](docs/scene-feed.md) · [OptiScaler](docs/optiscaler.md) · [XeMFG](docs/xemfg.md) · [Troubleshooting](docs/troubleshooting.md)

Multi Frame Generation for Windows x64 games, in one DLL. It brings **DLSS
Multi Frame Generation** controls to RTX 50, RTX 40, RTX 30 and RTX 20 series
GPUs, with fixed multipliers up to 6x and Dynamic MFG where supported, on their
own or through [OptiScaler](docs/optiscaler.md). RTX 50
cards run DLSS MFG natively, so MFG Unlocker changes nothing in NVIDIA's code
there and only adds its menu controls.

It also brings **DLSS, DLAA and DLSS Frame Generation to DirectX 11 and DirectX
12 games that never had them**, and DLSS Frame Generation to Vulkan games. It
isn't limited to a list of games. See [Games without DLSS](docs/scene-feed.md).

It also runs **XeSS Multi Frame Generation (XeMFG)** on NVIDIA, AMD and Intel
GPUs, on its own ([XeMFG standalone](docs/xemfg.md#xemfg-standalone),
experimental) or through OptiScaler, and **DLSS 5** in games that run DLSS
Super Resolution, DLAA or Ray Reconstruction, with an NVIDIA DLSS 5 dll that
supports your GPU ([details](docs/menu.md#dlss-5)).

In games with DLSS Frame Generation, the available modes depend on the GPU, the
active runtime and NVIDIA's per game MFG override maximum. A listed maximum does
not guarantee that the active Frame Generation pipeline can apply it.

If this mod helps you, [help me get through university on Ko-fi](https://ko-fi.com/dashdogy).

## Quick start

1. Download `MFGUnlocker-v1.8.1.zip` from
   [Releases](https://github.com/dashdogy/MFG-Unlocker/releases) and extract it.
2. Rename `MFGUnlocker.dll` to a filename the game loads early, usually
   `version.dll` or `winmm.dll`. [Game compatibility](docs/compatibility.md)
   lists the name for each game.
3. Place it beside the **actual game executable**, not the launcher.
4. Launch the game, enable Frame Generation if it has the option, and press
   **Backspace** to open the menu.

`MFGUnlocker.dll` is the only file you need in games that have DLSS Frame
Generation. The ZIP's other folder, **Only for games without DLSS**, is for RTX
cards in [games that never had it](docs/scene-feed.md). Ignore it otherwise.

The [install guide](docs/install.md) has the full steps, every supported
filename, upgrading and uninstalling. To use OptiScaler, see
[OptiScaler](docs/optiscaler.md). MFG Unlocker is not supported in games with
[anti-cheat](docs/compatibility.md#games-with-anti-cheat).

## What's new in V1.8.1

**[DLSS and frame generation in games that never had them](docs/scene-feed.md)**,
a bunch of bugfixes for V1.8.0:

- **[Vulkan games](docs/scene-feed.md#vulkan-games)** without DLSS Frame
  Generation get it too, up to 6x, or XeMFG. The mod reads the game's own DLSS,
  FSR or XeSS, or finds the depth and motion itself.
- **2D games** such as Vampire Survivors get frame generation, made from the
  picture alone.
- **Creation Engine games** run with DLSS upscaling and frame generation. The game
  itself is held at 60 FPS, so its physics keep their speed.
- **Newer FromSoftware games, such as Elden Ring:** the DLSS quality now sets the
  resolution the game renders at.
- **Unreal Engine games on DirectX 12:** DLSS takes the place of the game's TAA or
  TSR, and the DLSS quality sets the render scale.
- **Unity games** on the Universal Render Pipeline upscale with DLSS without
  OptiScaler, and interfaces and subtitles hold still in more games.
- **Performance** is the default DLSS quality in games without DLSS.
- **DLSS starts without the NVIDIA app's override** in games that never had it.
- **RTX 30 and RTX 20** go past 2x beside ReShade again, and with OptiScaler's
  other frame generators.
- **The menu opens in more games:** as `dxgi.dll`, in games whose engine loads
  DirectX by itself, and in DirectX 11 games that upscale through DirectX 12. It
  no longer stays empty after some starts.
- **XeMFG's Dynamic multiplier** set to **At least** comes back down under V-Sync.
- **PC latency** shows in PresentMon and overlays built on it.

Your game doesn't have to be on a list. Try it, and see
[a few examples](docs/scene-feed.md#which-games-can-i-use-it-in) with the filename each one
uses.

The full list, and every earlier release, is in the [changelog](CHANGELOG.md).

## Reporting problems

Read [Troubleshooting](docs/troubleshooting.md) first. Report bugs with the
[bug report](https://github.com/dashdogy/MFG-Unlocker/issues/new?template=bug-report.yml),
and a game where the mod does not work with the
[game compatibility report](https://github.com/dashdogy/MFG-Unlocker/issues/new?template=game-compatibility.yml).
Both need the log files listed in Troubleshooting: reports without them are
closed. Feature requests and translations have their own
[form](https://github.com/dashdogy/MFG-Unlocker/issues/new?template=feature-request.yml).

## Translation credits

Thanks to Shi (@ shinsir on Discord) for editing the whole Vietnamese
translation, to Slideulidou (@ slideulidou on Discord) for editing the
French translation, to KAPTOHKA for the Russian translation, to daviddaco1 for
the Spanish translation, and to tyfa-sys for the Korean translation.

## Links and licence

The dedicated Cyberpunk 2077 mod is also available on
[Nexus Mods](https://www.nexusmods.com/cyberpunk2077/mods/33286).

Original project code is licensed under the [MIT License](LICENSE).
For source builds, see [BUILD.md](BUILD.md).

Third party components retain their respective licences and notices.
`MFGUnlocker.dll` also embeds XeSS Frame Generation program data derived from
Intel's XeSS SDK. That data is Intel's work, is not covered by the MIT License,
and remains subject to Intel's licence terms. The ZIP's folder for games
without DLSS holds NVIDIA's `sl.interposer.dll`, unmodified, under its own MIT
License. See [NOTICE.md](NOTICE.md).
