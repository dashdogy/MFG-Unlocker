[README](../README.md) · [Install](install.md) · [Using the menu](menu.md) · [Game compatibility](compatibility.md) · **Games without DLSS** · [OptiScaler](optiscaler.md) · [XeMFG](xemfg.md) · [Troubleshooting](troubleshooting.md)

# Games without DLSS

MFG Unlocker can run DLSS Super Resolution, DLAA and DLSS Frame Generation in
64-bit DirectX 11 and DirectX 12 games that never had them, and XeMFG on any
GPU. While the game draws, it finds the scene's depth, motion vectors and
camera on its own and hands them to the upscaler and the frame generator. The
menu calls this the **scene feed**.

It starts by itself in games without DLSS Frame Generation and stands aside in
games that have it. Vulkan, DirectX 9 and 32-bit games are not supported.

## What each GPU can use

| GPU | Upscaling and DLAA | Frame generation |
|---|---|---|
| RTX 50, 40, 30, 20 | DLSS | DLSS MFG up to 6x, or XeMFG |
| AMD Radeon, Intel Arc | FSR or XeSS, [through OptiScaler](optiscaler.md#scene-feed) | XeMFG |

## Setting it up

1. [Install MFG Unlocker](install.md) under a filename the game loads.
2. On an RTX card, open **Only for games without DLSS** in the download and copy
   the **`RTXMFG-Streamline`** folder inside it to where you put MFG Unlocker.
   It holds `sl.interposer.dll`, the NVIDIA file that starts DLSS. Games with
   DLSS bring their own copy, and these games have none. Your NVIDIA driver
   supplies the rest.
3. For XeMFG, which AMD and Intel cards need, copy Intel's `libxess_fg.dll` and
   `libxell.dll` into an `RTXMFG-XeSS` folder beside MFG Unlocker, as described
   under [XeMFG standalone](xemfg.md#xemfg-standalone). AMD and Intel cards
   don't need `RTXMFG-Streamline`.
4. Start the game and press **Backspace**. If the menu says your driver is
   downloading files, give it a minute or two and restart the game.
5. Pick an **MFG mode** and a **DLSS quality**. For DLSS without generated
   frames, set the MFG mode to **Off**.

Move the camera for a few seconds after loading in. The **Scene feed** rows
under **Status** show what was found: the engine, the depth, and the motion
vectors, which read **Learning** until they have been checked against the
picture. Where a game has no usable vectors, the camera's motion is worked out
from the picture instead, and things that move on their own may smear.

## DLSS quality

DLSS takes the place of the game's own anti-aliasing, and the game's motion blur
is left out (`GameMotionBlur=1` under `[SceneFeed]` in
`MFG-Unlocker\RTX40MFG-UI.ini` keeps it). **DLAA** runs DLSS at the game's own
size. **Quality**, **Balanced**, **Performance** and **Ultra
Performance** upscale from a lower resolution, which the game has to render at.
The mod sets that resolution itself where it knows how, for example in Unity
games running full screen. Otherwise the menu shows the resolution or screen
percentage to pick in the game's options.

Some games keep the lower resolution after the mod is removed. Pick **DLAA**
before uninstalling to go back to the full size. **Game's resolution** leaves
the game's setting alone.

In DirectX 12 games, a game running full screen below the display's resolution
is upscaled to the display. At the display's own resolution DLSS runs as DLAA.

**Texture mip bias** keeps textures as sharp as they are at the output size
while DLSS upscales. **Sub-pixel jitter** lets DLSS resolve finer detail; turn
it off if the picture shakes.

## Games with FSR or XeSS

In a game that ships FSR 3.1 or XeSS but no DLSS Frame Generation, the mod
takes its inputs from the game's own upscaler. Turn that upscaler on and choose
its quality in the game's options: DLSS then runs in its place, and DLSS Frame
Generation replaces the game's own FSR or XeSS frame generation.

## Supported games

There is no list of supported games. The scene feed works from how a game draws
rather than from a profile for each one, so it is made for 64-bit DirectX 11 and
DirectX 12 games in general: Unity, Unreal Engine, FromSoftware's engine and
many others. If your game never had DLSS, try it.

`winmm.dll` and `dinput8.dll` are good filenames to start with, and
[Game compatibility](compatibility.md#games) lists the names we know. If the
menu's **Engine** row says *new to scene feed*, please
[send your log](compatibility.md#reporting-a-game), so support keeps growing.

In Elden Ring and Sekiro the mod also lifts the 60 FPS limit and keeps Sekiro's
game speed right. `FpsUnlock=0` under `[FromSoftware]` in
`MFG-Unlocker\RTX40MFG-UI.ini` turns that off.

MFG Unlocker is not supported in games with
[anti-cheat](compatibility.md#games-with-anti-cheat). Elden Ring runs it offline,
with Easy Anti-Cheat not running.

## When the picture looks wrong

**Layer view**, under **Advanced** in the menu, draws what frame generation is
given over the game: the depth, the motion vectors, or a check of the vectors
against how the picture really moved. A screenshot of it and the **Save report
to the log** button help a bug report more than anything else.

The game's interface can pick up artifacts in generated frames, because most of
these games give the mod no separate copy of it.

To turn the scene feed off in one game, set `Enabled=0` under `[SceneFeed]` in
`MFG-Unlocker\RTX40MFG-UI.ini` and restart.
