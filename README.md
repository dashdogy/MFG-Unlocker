# Universal MFG Unlocker V1.7.3

**README** · [Install](docs/install.md) · [Using the menu](docs/menu.md) · [Game compatibility](docs/compatibility.md) · [OptiScaler](docs/optiscaler.md) · [XeMFG](docs/xemfg.md) · [Troubleshooting](docs/troubleshooting.md)

Multi Frame Generation for Windows x64 games, in one DLL. It brings **DLSS
Multi Frame Generation** controls to RTX 50, RTX 40, RTX 30 and RTX 20 series
GPUs, with fixed multipliers up to 6x and Dynamic MFG where supported, on their
own or through [OptiScaler](docs/optiscaler.md). RTX 50
cards run DLSS MFG natively, so MFG Unlocker changes nothing in NVIDIA's code
there and only adds its menu controls.

It also runs **XeSS Multi Frame Generation (XeMFG)** on NVIDIA, AMD and Intel
GPUs, on its own ([XeMFG standalone](docs/xemfg.md#xemfg-standalone),
experimental) or through OptiScaler, and **DLSS 5** in games that run DLSS
Super Resolution, DLAA or Ray Reconstruction, with an NVIDIA DLSS 5 dll that
supports your GPU ([details](docs/menu.md#dlss-5)).

For DLSS MFG the game must already have a Streamline DLSS Frame Generation
integration. Available modes depend on the GPU, the active runtime and NVIDIA's
per game MFG override maximum. A listed maximum does not guarantee that the
active Frame Generation pipeline can apply it.

If this mod helps you, [help me get through university on Ko-fi](https://ko-fi.com/dashdogy).

## Quick start

1. Download `MFGUnlocker-v1.7.3.zip` from
   [Releases](https://github.com/dashdogy/MFG-Unlocker/releases) and extract it.
2. Rename `MFGUnlocker.dll` to a filename the game loads early, usually
   `version.dll` or `winmm.dll`. [Game compatibility](docs/compatibility.md)
   lists the name for each game.
3. Place it beside the **actual game executable**, not the launcher.
4. Launch the game, enable Frame Generation, and press **Backspace** to open
   the menu.

The [install guide](docs/install.md) has the full steps, every supported
filename, upgrading and uninstalling. To use OptiScaler, see
[OptiScaler](docs/optiscaler.md). MFG Unlocker is not supported in games with
[anti-cheat](docs/compatibility.md#games-with-anti-cheat).

## What's new in V1.7.3

- **[XeMFG standalone](docs/xemfg.md#xemfg-standalone) in DLSS Frame
  Generation games** generates the frame count you pick again, instead of
  staying at 2x (Where Winds Meet, Wuthering Waves, MechWarrior 5: Clans).
- **The Witcher 3:** path-traced hair works again on patch 5.02, and the crash
  after turning frame generation off and on is fixed.
- **RTX 30 and RTX 20:** frame generation can start in games missing from
  NVIDIA's list that bring no usable DLSS Frame Generation files, such as
  Horizon Zero Dawn Remastered, and in X4: Foundations on Vulkan. In Vulkan
  games one repeated frame no longer drops a session to 2x.
- **XeMFG as OptiScaler's DLSS Frame Generation** keeps the tensor core port
  with ReShade loaded (Dragon's Dogma 2, Wuthering Waves).
- **Arknights: Endfield:** XeMFG standalone no longer holds the game's own
  frame generation off, and the menu says why XeMFG can't run there.
- **Settings** save again in GTA V Enhanced, the menu has a **Russian**
  translation, and the GPU name override covers RTX A-series, Quadro RTX and
  TITAN RTX cards.
- **OptiScaler:** our OptiScaler build is optional now, and in Vulkan games
  XeMFG runs as
  [OptiScaler's DLSS Frame Generation](docs/xemfg.md#xemfg-as-optiscalers-dlss-frame-generation).
- **Logs** now show more about the menu, crashes at exit and Vulkan device
  loss, so reports can be settled sooner.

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
French translation, and to KAPTOHKA for the Russian translation.

## Links and licence

The dedicated Cyberpunk 2077 mod is also available on
[Nexus Mods](https://www.nexusmods.com/cyberpunk2077/mods/33286).

Original project code is licensed under the [MIT License](LICENSE).
For source builds, see [BUILD.md](BUILD.md).

Third party components retain their respective licences and notices.
`MFGUnlocker.dll` also embeds XeSS Frame Generation program data derived from
Intel's XeSS SDK. That data is Intel's work, is not covered by the MIT License,
and remains subject to Intel's licence terms. See [NOTICE.md](NOTICE.md).
