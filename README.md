# Universal MFG Unlocker V1.8.0

**README** · [Install](docs/install.md) · [Using the menu](docs/menu.md) · [Game compatibility](docs/compatibility.md) · [Games without DLSS](docs/scene-feed.md) · [OptiScaler](docs/optiscaler.md) · [XeMFG](docs/xemfg.md) · [Troubleshooting](docs/troubleshooting.md)

Multi Frame Generation for Windows x64 games, in one DLL. It brings **DLSS
Multi Frame Generation** controls to RTX 50, RTX 40, RTX 30 and RTX 20 series
GPUs, with fixed multipliers up to 6x and Dynamic MFG where supported, on their
own or through [OptiScaler](docs/optiscaler.md). RTX 50
cards run DLSS MFG natively, so MFG Unlocker changes nothing in NVIDIA's code
there and only adds its menu controls.

New in V1.8.0, it also brings **DLSS, DLAA and DLSS Frame Generation to DirectX
11 and DirectX 12 games that never had them**. It isn't limited to a list of
games. See [Games without DLSS](docs/scene-feed.md).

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

1. Download `MFGUnlocker-v1.8.0.zip` from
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

## What's new in V1.8.0

- **[Games without DLSS](docs/scene-feed.md):** DLSS, DLAA and DLSS Frame
  Generation up to 6x in DirectX 11 and DirectX 12 games that never had them,
  across Unity, Unreal Engine and many other engines. The mod finds the game's
  depth, motion vectors and camera by itself, so it needs no profile for each
  game. XeMFG works there too, on any GPU.
- **Games with only FSR or XeSS** can run DLSS and DLSS Frame Generation from
  the game's own upscaler.
- **[OptiScaler](docs/optiscaler.md#scene-feed)** can take these games' frames
  for its own upscalers and frame generation, so FSR and XeSS upscaling reach
  them on AMD and Intel cards.
- **Off** joins the multipliers for DLSS Frame Generation and XeMFG, for DLSS
  without generated frames, and **Up to** caps the multiplier NVIDIA's Dynamic
  MFG may use. Both apply while the game runs.
- **RTX 30:** generated frames reach the screen in games where they were made
  but not shown, and The First Descendant keeps its full multiplier.
- **XeMFG standalone** can block the game's HUD-less image, go back to its own
  swap chain for Dynamic (Phantom Blade Zero), and no longer shows stale frames
  when a Vulkan game's HUD changes.
- **The Witcher 3:** path-traced hair no longer fills video memory when wolves
  appear, and it works beside mods that hook DirectX 12 first.
- **Menu:** Status sits beside the controls with FPS and latency on top, the
  mouse and keyboard stay in the menu while it is open, and DLSS 5 looks from
  RenoDX and OptiScaler carry over as presets.
- **One folder:** settings and logs now live in `MFG-Unlocker` beside the game's
  executable. Your existing files move there on the first launch.
- **Spanish** translation by [daviddaco1](https://github.com/daviddaco1) and
  **Korean** translation by [tyfa-sys](https://github.com/tyfa-sys).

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
