[README](../README.md) · [Install](install.md) · **Using the menu** · [Game compatibility](compatibility.md) · [Games without DLSS](scene-feed.md) · [OptiScaler](optiscaler.md) · [XeMFG](xemfg.md) · [Troubleshooting](troubleshooting.md)

# Using the menu

Press **Backspace** to open or close the menu. The hotkey can be changed there
(**Change key** in the footer). The first launch menu opens when the game
window is foreground and does not reopen automatically after it has been shown
and saved.

The menu has a **Frame generation** tab, a [Keybinds](#keys) tab and, when
NVIDIA's DLSS 5 dll is present, a [DLSS 5](#dlss-5) tab. Each tab has a **Status** section; check it
for what is applied, pending changes or restart instructions.

The mouse and keyboard stay in the menu while it is open, so the game does not
react behind it. When the menu is wide enough, **Status** sits in a column
beside the controls.

With OptiScaler, set frame generation in OptiScaler's menu. Its **MFG Unlocker**
tab contains the DLSS presets, DLSS 5 and, for games without DLSS, the
[Scene feed](optiscaler.md#scene-feed) controls.

The menu also runs in DirectX 11 games. In [games without
DLSS](scene-feed.md) it adds the DLSS quality, texture mip bias, jitter and
layer view controls described there.

## Frame generation

**MFG mode** sets the multiplier. The default, **Follow game**, uses the
game's request up to the current limit. When the game requests a known
fixed multiplier, **Requested** shows it beside **Follow game**. Compare
it with **Applied** and **Limit** to see whether the request was capped.

You can also choose a fixed multiplier, **Off**
for no generated frames, or **Dynamic** when available. Dynamic's **Dynamic
target** is the **Display refresh rate** or a custom FPS value, and **Up to**
is the highest multiplier it may use. It starts from the limit set in the
NVIDIA app, and a change applies while the game runs. Dynamic MFG is unavailable
in Vulkan games. On RTX 50 the menu offers the modes the game's DLSS Frame Generation
reports, up to NVIDIA's per game maximum.

**XeMFG standalone** runs XeSS Frame Generation instead; see
[XeMFG standalone](xemfg.md#xemfg-standalone).

### DLSS-G preset

Choose **Game / driver default**, **A**, **B**, or **Preset C (performance)**
where supported. A new preset applies while Frame Generation runs (it restarts
Frame Generation once) on RTX 50, RTX 40, RTX 30 and RTX 20 in DirectX 12
games. Vulkan games, and DLSS-G versions that only have their original preset,
need a game restart.

## DLSS Super Resolution and Ray Reconstruction presets

When the game runs **DLSS Super Resolution**, the menu shows it and lets you
pick its **SR preset** (J, K, L or M); with **Ray Reconstruction** the same
section offers an **RR preset** of D, E or F (F needs NVIDIA driver 580 or
newer). A new preset applies right away. **Game / driver default** leaves the
choice to the game and the NVIDIA app. SR presets work in DirectX 12 and DirectX
11 games, RR presets in DirectX 12 games, both without OptiScaler.

## DLSS quality

In a game with its own DLSS, **DLSS quality** sets the resolution the game renders
at: **DLAA**, **Quality**, **Balanced**, **Performance**, **Ultra Performance**, or
**Custom** with your own **Render resolution** in percent of the output's width and
height. **Game** leaves the choice to the game. The game's own menu keeps showing its own setting.

Unreal Engine games, Cyberpunk 2077, The Witcher 3 and God of War (2018) follow a
pick while you play. Other games take it the next time they ask DLSS for their
resolution: when a graphics setting changes, or at the next start.

**Dynamic** moves the resolution to hold a frame rate, the same **Dynamic target**
as Dynamic MFG's. With frame generation the multiplier goes first: the resolution
only drops when the highest multiplier can't reach the target, or when the game
itself renders fewer than 24 frames per second, and it comes back first as well.
**Lowest resolution** and **Highest resolution** set how far it goes; the sliders
catch on the sizes of DLSS's own modes, and Ctrl+click types any other. Sizes below
Performance are the last resort. A highest resolution above two thirds needs much
more graphics memory with presets L and M.

[Games without DLSS](scene-feed.md#dlss-quality) have the same choices.

## Latency and display

### V-Sync

**V-Sync: Off** presents the game's frames without V-Sync, for games that keep
V-Sync on with Frame Generation. **Game** keeps the game's setting. NVIDIA
Control Panel V-Sync settings take priority. In Vulkan games, Off applies when
the game next creates its swap chain.

### Reflex FPS limit

**Reflex FPS limit** provides a separate cap where supported. The manual cap is
unavailable while Dynamic is selected or active.

### Latency

**Latency** estimates the time from the start of a game frame to its first
output on screen. It shows the average and the 1% high. **Pin** keeps it on
screen next to the FPS readout.

At higher multipliers, Windows may report only the last output in each group.
When at least 90% of first outputs in the measurement window have only a
lower bound on their display time, the menu shows **Unavailable**. To compare
input response at the same displayed FPS, try a lower multiplier. At 120 FPS,
for example, 4x means roughly 30 game frames per second and 2x means 60.

## Game FG option (RTX 30 and RTX 20)

Some games remove their DLSS Frame Generation option on RTX 30 and RTX 20 cards even
though MFG Unlocker supports it (for example Wuthering Waves, where the option
then appears but Frame Generation does not start yet). To show it, tick
**Game FG option: Unlock** in the menu's Frame generation section, then restart
the game. The choice is saved in `MFG-Unlocker\RTX40MFG-UI.ini` beside the
game executable (`GpuNameOverride` under `[Compatibility]`).

The game then sees an RTX 30 or RTX 20 card (GeForce, or workstation such as the
RTX A4500 or Quadro RTX 5000) as an NVIDIA GeForce RTX 4090, so its
recommended graphics settings may assume one. DLSS, Streamline, the driver and
MFG Unlocker keep using your real GPU. The setting is off by default and does
nothing on other GPUs. MFG Unlocker is not supported in games with
[anti-cheat](compatibility.md#games-with-anti-cheat).

## DLSS 5

With NVIDIA's DLSS 5 dll (`nvngx_dlssnr.dll`) beside the game's executable or
MFG Unlocker, a **DLSS 5** tab applies DLSS 5 in games that run DLSS Super
Resolution, DLAA or Ray Reconstruction. MFG Unlocker does not include or
download the dll, and the tab only appears when one is there.

**The dll must be a version that supports your GPU.** DLSS 5 does not run with
an `nvngx_dlssnr.dll` that does not support your card. If you are looking for
one, the RenoDX Discord server is a good place to start.

### Neural Rendering

**Hook Method** sets where DLSS 5 runs. **Before upscaling (faster)**
processes the DLSS input at render resolution, **After upscaling** processes
the DLSS output, and **Present** processes the final image, game UI included.
**Auto** picks one and shows which, and **Off** turns DLSS 5 off.

**Presets** starts with three looks that set Intensity, Model, Structure, Tone
and Faces & skin together: **Balanced** is the provider's own default,
**Subtle** halves its change and **Strong** goes further. The list shows
**Custom** when you have changed those values yourself. **Intensity** is the
strength of the whole effect, **Model** chooses Model A, B or C, and **Faces &
skin** sets structure enhancement on detected skin and faces; its **Same as
Structure** takes the Structure strength, the provider's own default.

**Save as** keeps your DLSS 5 settings under a name to go back to; saved
presets are listed in **Presets** below the looks (and kept in
`MFG-Unlocker\RTXMFG-Dlss5Presets.txt` beside the game). **Export** copies them to the
clipboard as a code starting with `DLSS5-` to share with other players, and
**Import** applies a pasted code and saves it as a preset. A preset holds the
look, the Hook Method and every other setting on the tab, not Compare or Debug
view.

**From mods** adds the DLSS 5 looks that RenoDX or OptiScaler saved for the game
as presets. MFG Unlocker only reads their files, and its own DLSS 5 stands aside
while one of them runs it.

**Resolution Scale** is the share of the hook method's resolution that the
network processes. **Auto** lowers it when DLSS 5 takes more than about a
third of each rendered frame, never below 75 %, and raises it again with
headroom, never above the slider. **Half rate** runs the network on every
other frame for about half the GPU cost (DirectX 12 and DirectX 11, Before or
After upscaling).

In Vulkan games DLSS 5 runs After upscaling or Auto. In DirectX 11 games it
runs Before upscaling, After upscaling or Auto on a DirectX 12 device of MFG
Unlocker's, which needs Windows 10 version 1703 or later. With OptiScaler, the
DLSS 5 settings are in the **MFG Unlocker** tab of OptiScaler's menu; see
[OptiScaler](optiscaler.md#menus).

### Compare

**Split view** shows the original image left of the line and DLSS 5 to its
right, and **Split position** moves the line. Before upscaling draws no line,
because the upscaler would treat it as part of the image.

While the **Hold to show original** key is held, the game shows its original
image, so DLSS 5 can be compared in motion. DLSS 5 keeps running, and the key
still reaches the game.

### Status and Advanced

The Status section shows whether DLSS 5 is running, its **GPU cost**, the
**Half rate** cost, where **Auto scale** sits, and the **Route**.

**Advanced** holds the rest, including Structure and Tone Intensity, Character
Mask, Pass Count (running the network several times in a row, at extra GPU
cost) and blending.

## Keys

The menu key is in the menu's footer (**Change key**). It is saved in
`MFG-Unlocker\RTX40MFG-UI.ini` beside the game executable, so it can also be
changed without the menu: close the game and set `ToggleKey` under `[Overlay]`
to a
[virtual-key code](https://learn.microsoft.com/windows/win32/inputdev/virtual-key-codes)
in decimal, for example `ToggleKey=45` for Insert or `ToggleKey=119` for F8.

The **Keybinds** tab binds keys to more actions, with or without Ctrl, Shift or
Alt: **Raise multiplier** and **Lower multiplier** (one step through the modes
the Mode list offers), **Dynamic on/off**, **Follow game**, **Off** (RTX 30 and
RTX 20), **2x** to **6x**, **FPS readout on/off** and **Pin panel**. With XeMFG
standalone the frame generation keys set XeMFG's mode. **Next preset**,
**Previous preset** and **Game / driver default** change the preset of the DLSS
the game runs, like the menu's preset row: Ray Reconstruction's (D, E, F) while
it runs, otherwise Super Resolution's (J, K, L, M). Next and Previous start
again after the last preset, and the tab shows which one the keys change. The
DLSS 5 tab's **Hold to show original** key is listed there too. The keys work
with the menu open or closed and still reach the game, so a combination avoids
the game's own keys. A short note at the top of the screen shows what a key
changed; the tab can turn it off. Every action starts unbound. The tab is part
of MFG Unlocker's own menu, not the one in OptiScaler's.

The keys are saved under `[Keybinds]` in the same file, one line per action:
`RaiseMultiplier`, `LowerMultiplier`, `Dynamic`, `FollowGame`, `Off`, `Mode2x`
to `Mode6x`, `FpsReadout`, `PinPanel`, `DlssPresetNext`, `DlssPresetPrevious`
and `DlssPresetDefault`. A value is `Ctrl+`, `Shift+` and `Alt+` as needed,
then the virtual-key code, for example `RaiseMultiplier=Ctrl+0x21` (Ctrl+Page
Up). `ShowNote=0` turns the note off.

## Language

The **language** list in the footer, beside the menu key, sets the menu
language. **Auto** follows the Windows display language. Simplified Chinese
(简体中文), Ukrainian (Українська), Russian (Русский), Italian (Italiano),
Swedish (Svenska), Turkish (Türkçe), Vietnamese (Tiếng Việt), French
(Français), Spanish (Español) and Korean (한국어) are included; diagnostics stay
in English. To add a translation, see
[source/native/locale](../source/native/locale/README.md).

## Settings files

MFG Unlocker keeps its files in an `MFG-Unlocker` folder beside the game's
executable, which the first launch creates. Files an earlier version kept
beside the executable are moved into it then, and an `RTX40MFG-UI.ini` put
beside the executable later is merged into the folder's copy at the next
launch. `RTXMFG-Universal.json` holds the menu settings; keep the folder when
uninstalling if you want to retain them. `RTX40MFG-UI.ini` holds compatibility switches under
`[Compatibility]`, such as `GpuNameOverride` (above) and `Rtx30FlipMetering`
([Troubleshooting](troubleshooting.md#rtx-30-pacing)).
`RTXMFG-<game>-<path-hash>.log` and `RTXMFG-Universal.status.json` are
diagnostics; see [Reporting a bug](troubleshooting.md#reporting-a-bug).
**Write log file** under **Diagnostics** turns the log off; see
[Troubleshooting](troubleshooting.md#reporting-a-bug).
