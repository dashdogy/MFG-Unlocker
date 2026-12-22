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

See [Games without DLSS](scene-feed.md).

## Frozen picture

For frozen presentation, some users reported that **Preset B** helped in
[issue #6](https://github.com/dashdogy/MFG-Unlocker/issues/6). On RTX 30,
restart after changing presets. This is a reported workaround, not a fix for
every game.

## The game hides Frame Generation on RTX 30 or RTX 20

Some games remove their DLSS Frame Generation option on RTX 30 and RTX 20
cards. Tick **Game FG option: Unlock** in the menu; see
[Game FG option (RTX 30 and RTX 20)](menu.md#game-fg-option-rtx-30-and-rtx-20).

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
