[README](../README.md) · [Install](install.md) · [Using the menu](menu.md) · [Game compatibility](compatibility.md) · **Games without DLSS** · [OptiScaler](optiscaler.md) · [XeMFG](xemfg.md) · [Troubleshooting](troubleshooting.md)

# Games without DLSS

MFG Unlocker can run DLSS Super Resolution, DLAA and DLSS Frame Generation in
64-bit DirectX 11 and DirectX 12 games that never had them, and XeMFG on any
GPU. In [Vulkan games](#vulkan-games) it adds frame generation. While the game
draws, it finds the scene's depth, motion vectors and camera on its own and hands
them to the upscaler and the frame generator. The menu calls this the **scene
feed**.

It starts by itself in games without DLSS Frame Generation and stands aside in
games that have it. DirectX 9 and 32-bit games are not supported.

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
   supplies the rest: use driver **621.24 or newer**. With an older one, put
   `nvngx_dlssg.dll` and `nvngx_dlss.dll` in that folder too.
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
from the picture instead. The motion of things that move on their own is measured in
the picture wherever the vectors leave it out.

## DLSS quality

DLSS takes the place of the game's own anti-aliasing, and the game's motion blur
is left out (`GameMotionBlur=1` under `[SceneFeed]` in
`MFG-Unlocker\RTX40MFG-UI.ini` keeps it). **DLAA** runs DLSS at the game's own
size. **Quality**, **Balanced**, **Performance** and **Ultra
Performance** upscale from a lower resolution, which the game has to render at.
The mod sets that resolution itself where it knows how: in Unity games running
full screen, Unreal Engine games, Elden Ring, Sekiro, Fallout 4, Skyrim Special
Edition, Far Cry 5 and Titanfall 2. Otherwise the menu shows the resolution or
screen percentage to pick in the game's options.

**Dynamic** moves that resolution to hold a frame rate, as described under
[DLSS quality](menu.md#dlss-quality). Elden Ring, Sekiro and some Unity games pause
for a moment at every new resolution, so Dynamic changes it seldom there and in
large steps.

Some games keep the lower resolution after the mod is removed. Pick **DLAA**
before uninstalling to go back to the full size.

**Performance** is the default, so that heavy games run well from the start.
Pick **Quality** or **DLAA** for a sharper picture. To turn DLSS off, untick
**DLSS** above the quality.

Elden Ring's full screen runs as a borderless window, so that its resolution can
change while you play.

In 2D games DLSS stays off, because there is no depth for it. Frame generation
works from the picture there.

In DirectX 12 games, DLSS can upscale a smaller frame when the game runs full
screen and the output stays at the display's resolution. Check the DLSS
status in the menu if the quality you picked does not take effect.

- **Native size (`output_follows_game`)** means changing the game's resolution
  also resized the output. For example, Performance on a 4K display needs a
  1920x1080 frame and a 3840x2160 output. With both at 1920x1080, DLSS runs as
  DLAA. Restore the display's resolution and try full screen. If the output
  keeps shrinking with the frame, lowering the resolution again won't help.
- **Unavailable (`depth_size`)** means the depth buffer and the picture
  available to DLSS have different sizes. Some games stretch the picture to
  the output size before the mod sees it. Restore the game's render scale to
  100% and pick **DLAA** to try matching them again. Frame generation can keep
  working while upscaling is unavailable.

Fallout 4 and Skyrim tie their physics to the frame rate and run too fast above
60 FPS. The mod holds the game itself at 60 FPS there, and frame generation adds
its frames on top. **Hold game at 60 FPS** under **Latency and display** turns
that off, for example with another mod that fixes the game's speed. High FPS
Physics Fix and SSE Display Tweaks are recognized, and the game is then left
alone.

**Texture mip bias** keeps textures as sharp as they are at the output size
while DLSS upscales. **Sub-pixel jitter** lets DLSS resolve finer detail; turn
it off if the picture shakes.

## Games with FSR or XeSS

In a game that ships FSR 3.1 or XeSS but no DLSS Frame Generation, the mod
takes its inputs from the game's own upscaler. Turn that upscaler on and choose
its quality in the game's options: DLSS then runs in its place, and DLSS Frame
Generation replaces the game's own FSR or XeSS frame generation.

## Vulkan games

A Vulkan game without DLSS Frame Generation gets it from the scene feed, or
XeMFG on any GPU. If the game has DLSS, FSR or XeSS upscaling, turn it on: the
mod takes the depth and motion vectors from it, and the game keeps its own
upscaling. Without an upscaler, the mod finds them in what the game draws.

The setup is the same as above. Vulkan games may not load DirectX filenames, so
start with `winmm.dll` or `dinput8.dll`. `BridgeVulkan=0` under `[SceneFeed]` in
`MFG-Unlocker\RTX40MFG-UI.ini` leaves Vulkan games alone.

Some emulators render into a child window. The Vulkan bridge can use a
visible view that fills the main window's client area. If the log reports
`child_window`, try full screen or hide any side panels and restart.

## Which games can I use it in?

**Try it in any 64-bit DirectX 11, DirectX 12 or Vulkan game.** There is no list
of supported games: the mod works from how a game draws, so yours doesn't need a
profile. That covers Unity, Unreal Engine, Creation Engine, Frostbite,
FromSoftware's engine and many others.

Rename `MFGUnlocker.dll` to `winmm.dll` or `dinput8.dll` to start with. If the
menu doesn't open, try [another name](install.md#supported-filenames). Here are
a few examples, with the name each one uses:

| Game | Name | Notes |
|---|---|---|
| Elden Ring | `dinput8.dll` | Offline, with Easy Anti-Cheat not running |
| Enshrouded | `winmm.dll` or `dinput8.dll` | Vulkan; keeps its own DLSS upscaling |
| Fallout 4 | `winhttp.dll` | |
| Far Cry 5 | `winmm.dll` | In the `bin` folder |
| God of War (2018) | `version.dll` | Has its own DLSS upscaling |
| Kerbal Space Program 2 | `winmm.dll` | |
| Mirror's Edge Catalyst | `dxgi.dll` | |
| Red Dead Redemption 2 | `d3d12.dll` | DirectX 12; has its own DLSS upscaling |
| Sekiro: Shadows Die Twice | `dinput8.dll` | |
| Skyrim Special Edition | `winhttp.dll` | Turn TAA on in the launcher |
| Star Wars Jedi: Fallen Order | `winhttp.dll` | |
| Subnautica | `winmm.dll` | |
| SWORN | Unknown | Only tested [through OptiScaler](optiscaler.md#scene-feed) |
| The Forest | `winmm.dll` | |
| Titanfall 2 | `winmm.dll` | In `bin\x64_retail`; single player |
| Vampire Survivors | `winmm.dll` | A 2D game: frame generation only |
| XCOM 2 and War of the Chosen | `dinput8.dll` | Beside each game's own executable |

If something doesn't work in your game, please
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

The mod looks for the picture as it was before the game drew its interface, so that
the interface holds still in generated frames. Where a game has no such picture,
its interface can pick up artifacts.

To turn the scene feed off in one game, set `Enabled=0` under `[SceneFeed]` in
`MFG-Unlocker\RTX40MFG-UI.ini` and restart.
