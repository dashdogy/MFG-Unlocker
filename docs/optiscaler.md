[README](../README.md) · [Install](install.md) · [Using the menu](menu.md) · [Game compatibility](compatibility.md) · [Games without DLSS](scene-feed.md) · **OptiScaler** · [XeMFG](xemfg.md) · [Troubleshooting](troubleshooting.md)

# OptiScaler

MFG Unlocker runs as an [OptiScaler](https://github.com/optiscaler/OptiScaler)
plugin, for both DLSS MFG and XeMFG. Use a current OptiScaler 10 build; the
0.9.x releases are not supported.

## Which OptiScaler build

MFG Unlocker V1.8.2 works with a current upstream OptiScaler 10 nightly,
nightly-20261122 or newer: DLSS MFG, XeMFG, and
[XeMFG as OptiScaler's DLSS Frame Generation](xemfg.md#xemfg-as-optiscalers-dlss-frame-generation),
which is also how XeMFG runs in Vulkan games. The **MFG Unlocker** tab in
OptiScaler's menu (OptiScaler's plugin tabs) needs a nightly from 4 November
2026 on.

**[OptiScaler for MFG Unlocker V1.8.2](https://github.com/dashdogy/OptiScaler/releases/tag/mfgunlocker-v1.8.2)**
(dashdogy/OptiScaler) adds two things:

- **[Switching frame generation while you play](#switch-while-you-play)**, without
  a restart.
- **The Plugin FG input**, through which MFG Unlocker feeds
  [games without DLSS](#scene-feed) to OptiScaler's upscalers and frame
  generation.

Install OptiScaler as usual from its nightly-20261227, then replace
`OptiScaler.dll` with the one from that release, keeping the name it was
installed under. It also fixes crashes in DirectX 11 games when frame generation
starts, as in The Evil Within 2, or while OptiScaler's menu is open, missing
upscaling in Vulkan games that look for NGX's extension list before starting it,
and XeFG's Dynamic multiplier staying at 3x under V-Sync. If you use our V1.8.0
or V1.8.1 build, replace it with this one.

The earlier build,
[OptiScaler for MFG Unlocker V1.7.2](https://github.com/dashdogy/OptiScaler/releases/tag/mfgunlocker-v1.7.2),
stays available. Keep it if you use Dynamic MFG with the `DLSSG` output, its
**Use as FPS limit** option, or its game fixes that are not in OptiScaler yet:
the V1.8.2 build has none of these.

**Vulkan games with `FGOutput = XeFG`:** only the V1.7.2 build can do this, and
it is deprecated. Before you move to the V1.8.2 build or a nightly, switch those
games to
[XeMFG as OptiScaler's DLSS Frame Generation](xemfg.md#xemfg-as-optiscalers-dlss-frame-generation)
(`FGOutput = DLSSG` and `FGNvngxReplacement = MFGUnlocker`). Otherwise the game
runs without generated frames and shows no error.

## Install as a plugin

1. Rename `MFGUnlocker.dll` to `MFGUnlocker.asi` and place it in OptiScaler's
   plugins folder (`OptiScaler\plugins` beside OptiScaler).
2. OptiScaler loads plugins by default since nightly-20261221. With an older one,
   set `LoadAsiPlugins = true` under `[Plugins]` in `OptiScaler.ini`.
3. Choose the frame generation under `[FrameGen]`, then restart the game:
   - **DLSS MFG:** `FGOutput = DLSSG` and `FGNvngxReplacement = None`. Pick the
     multiplier with **Override DLSSG Ratio** in OptiScaler's menu.
   - **[XeMFG](xemfg.md#xemfg-with-optiscaler):** `FGOutput = XeFG`.
   - **[XeMFG as OptiScaler's DLSS Frame Generation](xemfg.md#xemfg-as-optiscalers-dlss-frame-generation):**
     `FGOutput = DLSSG` and `FGNvngxReplacement = MFGUnlocker`.

Do not also install MFG Unlocker under a proxy filename. On RTX 30 the DLSS MFG
route is experimental; if it does not start, use XeMFG.

### Which generator makes the frames

`FGOutput = DLSSG` only sets how the frames are shown. `FGNvngxReplacement`
decides what makes them, and OptiScaler's menu lists the same choices under
**FG Nvngx Replacement**:

| `FGNvngxReplacement` | In the menu | Generator |
|---|---|---|
| `None` | None (Real DLSSG) | NVIDIA's DLSS MFG |
| `MFGUnlocker` | MFGUnlocker | XeMFG |
| `Arturs` | Enabler | FSR, by DLSS Enabler |
| `Nukems` | Nukem's | FSR 3 |
| `FFX` | FSR 3/4 FG | FSR 3 or 4 |

Left at `auto`, OptiScaler uses an FSR replacement whenever it finds one, so set
`None` for DLSS MFG. The menu describes that choice as for RTX 40 and above;
with MFG Unlocker it is also the one for RTX 30 and RTX 20. If it is greyed out,
set it in `OptiScaler.ini` and restart.

## Switch while you play

With our V1.8.2 build, **FG Input** and **FG Output** in OptiScaler's menu change
while the game runs. Point at an entry to see whether it **Applies immediately**
or **Needs a restart**. The game freezes for a moment: one to three seconds for
XeFG, and up to about five the first time you pick DLSSG.

- **DirectX 12 games** switch between None, OptiFG, DLSSG and FSR FG as the
  input, with any output except Flip Meter. After picking the FSR FG input, turn
  the game's own FSR Frame Generation off and on once.
- **DirectX 11 games** switch between None and OptiFG.
- **A restart is still needed** in Vulkan games, and to pick **Plugin**, Nvngx or
  XeFG as the input. A game that started with **Plugin** can switch away from it
  and back. In exclusive fullscreen the output stays as it is; use borderless.
- **XeFG as the output** also needs a restart once a DLSSG replacement from the
  `custom` folder, such as dlssg-to-xefg, has generated frames.

It costs one copy of each frame, and is on whenever an FG input is set.
`LiveSwitching = false` under `[FrameGen]` turns it off.

## When upscaling or the provider is missing

Some Vulkan games look for `NVSDK_NGX_VULKAN_RequiredExtensions` before
starting NGX. If upscaling is missing at launch, check that the NGX proxy the
game loaded exports this name. Our V1.7.2 OptiScaler build lacks it; our builds
since V1.8.0 have it.

If frames are generated but not by DLSS MFG, check
[which generator is selected](#which-generator-makes-the-frames).
`OptiScaler.log` names it in the line `Nvngx FG provider ... loaded`; with
`None` there is no such line.

If the provider is listed but frame generation stays off, check the OptiScaler
log from startup. A game and OptiScaler can each load a different
`sl.dlss_g.dll`. If the same address and mapped path appear under both roles
before a feature lookup fails, use our V1.8.2 build, which keeps one role per
loaded module. Include the log from that launch and the
[provider messages](xemfg.md#xemfg-as-optiscalers-dlss-frame-generation) when
reporting a failure.

## Menus

Set frame generation in OptiScaler's menu. With our OptiScaler build or an
upstream nightly from 4 November 2026 on, open **MFG Unlocker** under
**Plugins** for the DLSS presets, [DLSS 5](menu.md#dlss-5) and the
[Scene feed](#scene-feed).

For presets A, B and C, set **FG Output** to **DLSSG** and **FG Nvngx
Replacement** to **None (Real DLSSG)**. Open **Plugins → MFG Unlocker →
DLSS presets → DLSS-G preset**. The control shows your selection. If the
provider reports a different preset, the status line shows the one in use
and labels your choice **Requested**. Preset C needs DLSS-G 310.9.16 or newer.
A separate **Limit** line explains when NVIDIA's game profile caps the
multiplier below the wrapper's maximum. Changing the preset won't raise it.

In `RTXMFG-Universal.json`, `"optiScalerUi": "shared"` puts the controls in
MFG Unlocker's own menu beside OptiScaler. `"optiScalerUi": "optiscaler"`
hides that separate menu. Older hosts and proxy installs need a running
DLSS feature to show the shared menu.
Forza Motorsport and Forza Horizon hide the separate menu by default.

## Scene feed

In [games without DLSS](scene-feed.md), MFG Unlocker can hand OptiScaler the
frame's depth, motion vectors and camera. OptiScaler's upscaler (DLSS, FSR or
XeSS) and its frame generation then run on them, which is how AMD and Intel
cards get upscaling in these games.

This needs [our OptiScaler build](#which-optiscaler-build) and MFG Unlocker
installed as its [plugin](#install-as-a-plugin):

1. On an RTX card, copy `sl.interposer.dll` from **Only for games without DLSS**
   in MFG Unlocker's download into `OptiScaler\streamline`. AMD and Intel cards
   don't need it.
2. In OptiScaler's menu, set **FG Input** to **Plugin (MFGUnlocker)** and
   restart the game.
3. Open the **MFG Unlocker** tab and set the quality under **Scene feed**.

Games with their own DLSS Frame Generation, FSR or XeFG inputs don't need this.
Set **FG Input** to the game's own there, not **Plugin**.

**DLSS quality** sets the size the game is asked to render at. **Auto** follows
OptiScaler's own ratio, which is 1.0 in a game with no upscaler, so it runs at
native size and gains no frame rate: pick **Quality** or lower to upscale. The
tab shows the sizes in use, and the resolution or screen percentage to set
yourself in games that pick their own. Some games keep the last size after you
quit; select **DLAA** to go back to the full one. When FSR or XeSS does the work
the tab says **Upscaler** and **Upscaling quality** instead. The choice is saved
as `OptiDlssMode` under `[SceneFeed]` in `MFG-Unlocker\RTX40MFG-UI.ini`.

**Upscaling only** gives a game OptiScaler's upscaling without frame generation,
and works with a stock OptiScaler too. Set **FG Input** and **FG Output** to
None, tick **Upscaling only** in the **MFG Unlocker** tab, restart, and choose
the upscaler in OptiScaler's **Upscaling** tab.

## Uninstall

Close the game and remove `MFGUnlocker.asi` from OptiScaler's plugins folder.
