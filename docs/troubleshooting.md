[README](../README.md) · [Install](install.md) · [Using the menu](menu.md) · [Game compatibility](compatibility.md) · [Games without DLSS](scene-feed.md) · [OptiScaler](optiscaler.md) · [XeMFG](xemfg.md) · **Troubleshooting**

# Troubleshooting

Compatibility varies by game; artifacts, freezes, black screens and crashes
remain possible. Check [Game compatibility](compatibility.md) for the filename
that works in your game. Fully close the game before changing any files.

## The menu does not appear

- Check that the DLL is beside the actual game executable, not the launcher.
- Check the filename. If no `RTXMFG-*.log` appeared in the `MFG-Unlocker`
  folder beside the executable (or in `%TEMP%`), the game did not load that
  name; see
  [Choosing a filename](compatibility.md#choosing-a-filename).
- Remove any leftover older mod files; see [Upgrade](install.md#upgrade).
- With OptiScaler, MFG Unlocker's settings are in the **MFG Unlocker** tab of
  OptiScaler's menu, or its menu shows beside OptiScaler's only in some cases;
  see [OptiScaler](optiscaler.md#menus).

If the log says `no_swap_chain_seen` or `no_swap_chain_reached_the_mod`, the
mod loaded but hadn't seen a game swap chain when it wrote the report.
Check the latest `State` line after loading into gameplay. If `chains=0/0`
and `presents=0` persist, changing the menu key won't help. Check
`SCENEFEED_CARD way_in` for the file that actually loaded and `graphics` for
other graphics mods. Test with one installation of MFG Unlocker and other
overlays disabled. Include the log from that run in your report.

## The menu keeps waiting for frame generation

**Waiting for the game to request frame generation** means MFG Unlocker has
found the game's DLSS Frame Generation, but the game has not turned it on yet.
MFG Unlocker changes the multiplier only once the game asks for frame
generation.

- Turn on **DLSS Frame Generation** in the game's graphics settings. Some games
  also need DLSS Super Resolution or DLAA turned on first.
- Load into the game itself: some games start frame generation only outside
  their menus.
- If the game's option is missing or greyed out with MFG Unlocker but present
  without it, report it with the log and status files.

**Waiting for an active DLSS-G pipeline** means the game's DLSS Frame
Generation has not started in a way MFG Unlocker can control yet. Check the
filename in [Game compatibility](compatibility.md#games), restart the game, and
send the log if it stays.

## A game without DLSS shows no frame generation

- On an RTX card, check that the `RTXMFG-Streamline` folder itself, not the
  **Only for games without DLSS** folder around it in the download, is beside MFG
  Unlocker and holds `sl.interposer.dll`. For XeMFG, check the `RTXMFG-XeSS`
  folder instead.
- On an RTX card, use NVIDIA driver **621.24 or newer**. With an older one, put
  `nvngx_dlssg.dll` and `nvngx_dlss.dll` in the `RTXMFG-Streamline` folder.
- If the menu says your driver is downloading files, wait a minute or two and
  restart the game. If it says this PC could not get them, update the NVIDIA
  driver and check the internet connection.
- Turn the camera for a few seconds. **Status** shows whether the depth and
  motion vectors were found.
- DirectX 9 and 32-bit games are not supported.

If the report says `feed_not_attached`, a swap chain did reach the mod.
Look for the reason after that code or the earlier `SCENEFEED_LIVE` lines.
For example, `init_0x8` with `slInit returned eErrorNoPlugins` means
Streamline could not start its plug-ins. Include any `Failed to load plugin`
lines in your report, even if the driver cache lists the files as present.

See [Games without DLSS](scene-feed.md).

## Frozen picture

With ReShade and an HDR add-on, check the log for `picture_format_changed`.
The game and the presentation bridge need compatible buffers. If the add-on
changes the format, try disabling just the HDR add-on and restarting the
game. To keep the add-on and turn off the bridge, set `BridgeD3D11=0` under
`[SceneFeed]` in `MFG-Unlocker\RTX40MFG-UI.ini` for DirectX 11 games.

For frozen presentation, some users reported that **Preset B** helped in
[issue #6](https://github.com/dashdogy/MFG-Unlocker/issues/6). On RTX 30,
restart after changing presets. This is a reported workaround, not a fix for
every game.

## RTX 40 stays at 2x

Some games ship a DLSS Frame Generation file older than 310.7, such as
Assassin's Creed IV Black Flag Resynced and Wuthering Waves (310.6), or
S.T.A.L.K.E.R. 2 (310.4). On RTX 40 that version can't generate more than one
frame safely: above 2x the picture would freeze. MFG Unlocker therefore holds
these games at 2x, and from V1.8.0 the menu says **The active DLSS-G provider
lacks verified multi-frame support**; earlier versions said **Waiting for an
active DLSS-G pipeline**. The log names the file:
`RTX 40: this DLSS-G provider has no multi-frame count/index check to restore
(DLSS-G before 310.7); frame generation is held at 2X with it`.

Restarting the game doesn't change this. To go past 2x, the game needs a newer
DLSS Frame Generation:

- In the NVIDIA app, under **Graphics** > **Program Settings**, pick the game
  and set its **DLSS Override** model presets, Frame Generation included, to
  **Latest**. The driver then uses its own, newer DLSS Frame Generation, and
  the log says `frame generation above 2X is allowed again`. A driver update
  can reset this setting, so check it again after updating.
- Or replace the game's `nvngx_dlssg.dll` with version 310.7 or newer. Some
  launchers put the original file back when they check the game's files.

## The game hides Frame Generation on RTX 30 or RTX 20

Some games remove their DLSS Frame Generation option on RTX 30 and RTX 20
cards. Tick **Game FG option: Unlock** in the menu; see
[Game FG option (RTX 30 and RTX 20)](menu.md#game-fg-option-rtx-30-and-rtx-20).

DLSS Frame Generation also needs **Hardware-accelerated GPU scheduling** on in
Windows (**Settings** > **System** > **Display** > **Graphics** > **Advanced
graphics settings**). Restart the PC after turning it on.

## Frame generation stays off with failure 177

If the log shows `failure=177`, the Streamline DLSS-G plug-in
(`sl.dlss_g.dll`) was absent when the graphics device was set up. It may
have failed to load or unloaded during Streamline startup. The file can
still be present on disk. Check GPU support separately.

Include the earlier Streamline startup lines, the full log and status file
from the same run in your report. If you also see a hang with XeMFG,
include a separate log from that run. Failure 177 concerns DLSS-G.

## Frame generation stays off on RTX 30 or RTX 20 with an older Streamline

On RTX 30 and RTX 20, MFG Unlocker has to recognise the game's Streamline
`sl.dlss_g.dll`. Some games ship one it doesn't, such as Black Myth: Wukong
(Streamline 2.7.4). The log then says `Ampere MFG wrapper allocation layout
unrecognized`, the menu's Ampere diagnostics show failures 170 and 174, and
frame generation stays off.

Players reported in
[#140](https://github.com/dashdogy/MFG-Unlocker/issues/140) that this
workaround brings it back. It is not a fix for every game:

1. Close the game and back up the folder that holds its `sl.*.dll` files.
2. From NVIDIA's [Streamline 2.12.0](https://github.com/NVIDIA-RTX/Streamline/releases/tag/v2.12.0)
   download, copy `sl.interposer.dll`, `sl.common.dll`, `sl.dlss_g.dll`,
   `sl.pcl.dll` and `sl.reflex.dll` from `bin\x64` (not `bin\x64\development`)
   over the game's copies. Replace all five: `sl.dlss_g.dll` alone left the
   game at 2x with its Frame Generation option greyed out.
3. Leave the game's `nvngx_dlssg.dll` as it is.

A game update or a file check in the launcher puts the original files back.

## RTX 30 pacing

RTX 30 DLSS Frame Generation uses the driver's flip metering by default. To go
back to the V1.5.0 pacing, set `Rtx30FlipMetering=0` under `[Compatibility]` in
`MFG-Unlocker\RTX40MFG-UI.ini` beside the game executable, then restart the
game.

## Games with anti-cheat

MFG Unlocker is not supported in games with anti-cheat, so don't install it in
them; see [Games with anti-cheat](compatibility.md#games-with-anti-cheat).

## Antivirus warnings

Windows Defender and some other antivirus programs flagged V1.7.1's DLL as a
trojan and removed it from game folders. MFG Unlocker loads under a system
DLL's name and hooks the game, which antivirus heuristics can mistake for
malware, and V1.7.1 also unpacked its GPU programs at run time. V1.7.2 ships
those programs uncompressed again, which is why the file is bigger.

Download MFG Unlocker only from
[GitHub Releases](https://github.com/dashdogy/MFG-Unlocker/releases), and
compare its SHA-256 with `SHA256SUMS.txt` from the same release, for example
with `Get-FileHash .\MFGUnlocker.dll` in PowerShell (renaming the DLL does not
change it). If the values match and your antivirus still removes the file,
report it to the vendor as a false positive, for Defender through Microsoft's
[file submission page](https://www.microsoft.com/wdsi/filesubmission).

## Reporting a bug

Open a [bug report](https://github.com/dashdogy/MFG-Unlocker/issues/new?template=bug-report.yml) with:

- the game, GPU and driver;
- the proxy filename (or OptiScaler plugin);
- the multiplier and preset;
- `RTXMFG-<game>-<path-hash>.log` and `RTXMFG-Universal.status.json`;
- with OptiScaler, also `OptiScaler.log`.

The log and status file are in the `MFG-Unlocker` folder beside the game's
executable, with the mod settings. If that folder cannot be written, the log
goes to `%TEMP%` instead. Each launch keeps the previous runtime log as
`RTXMFG-<game>-<path-hash>.previous.log` and creates a new log. The status file
is replaced on each launch, then rewritten when the mod's state changes and
every 30 seconds.

The log is on by default. To stop writing it, untick **Write log file** under
**Diagnostics** in the menu; with OptiScaler, it is at the bottom of MFG
Unlocker's tab in OptiScaler's menu. It is saved as `[Diagnostics] Logging=0`
in `MFG-Unlocker\RTX40MFG-UI.ini` beside the game. The change applies at the
next game start. Tick it again before you report a bug.

Attach the files themselves, not copied lines: reports without the log and
status files are closed. Screenshots and video are welcome alongside them.

For a game that does not work at all, use the
[game compatibility report](https://github.com/dashdogy/MFG-Unlocker/issues/new?template=game-compatibility.yml)
instead; it needs the same files. Feature requests and translations have their
own [form](https://github.com/dashdogy/MFG-Unlocker/issues/new?template=feature-request.yml).
