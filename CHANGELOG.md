# Changelog

What changed in each release. Downloads and the full release notes are on
[GitHub Releases](https://github.com/dashdogy/MFG-Unlocker/releases).

## [V1.8.2](https://github.com/dashdogy/MFG-Unlocker/releases/tag/v1.8.2) - 27 Dec 2026

**Custom DLSS** allows a user to set the exact DLSS internal render resolution.
**Dynamic DLSS** automatically adjusts it to maintain a target frame rate. The
menu now allows a user to select the [DLSS quality](docs/menu.md#dlss-quality)
mode in games with native DLSS.

DLSS upscaling is now supported in Skyrim Special Edition, Titanfall 2, Far Cry 5
and Sekiro. DLSS is also available in more DirectX 12 games without native
support, including when ReShade is installed ([#270](https://github.com/dashdogy/MFG-Unlocker/issues/270)). It can replace the
built-in FSR 2 in Resident Evil 4, and the motion vectors of Rise of the Tomb
Raider are now supported. Both were contributed by
[mavismmg](https://github.com/mavismmg)
([#265](https://github.com/dashdogy/MFG-Unlocker/pull/265), [#266](https://github.com/dashdogy/MFG-Unlocker/pull/266), [#267](https://github.com/dashdogy/MFG-Unlocker/pull/267)).
DLSS no longer switches off and on repeatedly in Kingdom Come: Deliverance.

Missing motion vectors of moving characters and objects are now estimated, which
reduces smearing, and interface elements remain static in generated frames in
more games.

The mod now adds less frame time in Elden Ring and Sekiro. Input latency is lower
in DirectX 11 games when frame generation is disabled, and path traced hair in
The Witcher 3 uses less VRAM
([#261](https://github.com/dashdogy/MFG-Unlocker/issues/261), [#271](https://github.com/dashdogy/MFG-Unlocker/issues/271)).

**Live switching** allows a user to change the frame generation input and output
[without restarting the game](docs/optiscaler.md#switch-while-you-play). It
requires the
[updated OptiScaler build](docs/optiscaler.md#which-optiscaler-build). Titanfall 2
no longer crashes at launch when OptiScaler is installed, XeMFG and FakeXEMFG can
be installed in the same game, and RTX 30 and RTX 20 cards can again use
multipliers above 2x alongside OptiScaler.

The menu now opens in more DirectX 11 games, and its mouse input works alongside
other overlays and Windows display scaling
([#269](https://github.com/dashdogy/MFG-Unlocker/issues/269)).

## [V1.8.1](https://github.com/dashdogy/MFG-Unlocker/releases/tag/v1.8.1) - 23 Dec 2026

Vulkan games without DLSS Frame Generation can run it up to 6x, or XeMFG on any
GPU. The mod takes the depth and motion vectors from the game's own DLSS, FSR or
XeSS upscaling, and finds them in what the game draws where there is no
upscaler. The game keeps its own upscaling. See
[Vulkan games](docs/scene-feed.md#vulkan-games).

DLSS upscaling reaches more of the games that never had it. In Fallout 4 the
DLSS quality drives the engine's own dynamic resolution, and the mod holds the
game at 60 FPS while frame generation adds its frames on top, so the physics keep
their speed. **Hold game at 60 FPS** turns that off. In Elden Ring the DLSS
quality sets the resolution the game renders at, and full screen runs as a
borderless window. In Unreal Engine games on DirectX 12, DLSS takes the place of
the game's TAA or TSR and the DLSS quality sets the render scale, also in games
that already render below the screen's size. Unreal Engine 5's motion vectors are
read. Unity games on the Universal Render Pipeline upscale without OptiScaler, on
Unity 6 as well. DLSS also takes the place of anti-aliasing that turns an 8-bit
picture into floating point, as in Prey, and works in games that draw their scene
into several depth buffers in turns
([#254](https://github.com/dashdogy/MFG-Unlocker/issues/254)).

**Performance** is the default DLSS quality in games without DLSS, so that heavy
games run well from the start. A quality you picked stays, and **Game's
resolution** is now **DLAA**.

Generated frames are steadier in games without DLSS. Plain walls no longer trail
in a turning view, good motion vectors are no longer thrown out, and the
interface, a weapon in hand and subtitles keep still in games that write no
motion vectors. In 2D games frame generation works from the picture, and DLSS
stays off because there is no depth for it.

The **SR preset** works in DirectX 11 games with their own DLSS, and the menu
shows their DLSS. God of War (2018) gets frame generation from its own DLSS.

DLSS and DLSS Frame Generation start in games without DLSS when the NVIDIA app's
DLSS override is off. Before, they needed it on many PCs. This takes
NVIDIA driver 621.24 or newer; with an older one, put `nvngx_dlssg.dll` and
`nvngx_dlss.dll` in the `RTXMFG-Streamline` folder. When DLSS Frame Generation
can't start, the menu says why. A leftover `nvngx_dlssg.dll` in the game's folder
no longer keeps the scene feed off.

On RTX 30 and RTX 20, frame generation goes past 2x beside ReShade
([#249](https://github.com/dashdogy/MFG-Unlocker/issues/249)), and with
OptiScaler's other frame generators, such as DLSS Enabler.

The multiplier list on RTX 20 and 30 cards now reads 2x to 6x, as on RTX 40 and
50.

The menu opens in more games: when the DLL is named `dxgi.dll` in a game without
Streamline, in games whose engine looks DirectX up by itself
([#251](https://github.com/dashdogy/MFG-Unlocker/issues/251)), in DirectX 11
games that set up their display before their graphics device, such as God of War
(2018), where frame generation now runs too, and in DirectX 11 games that
upscale on a DirectX 12 device of their own
([#252](https://github.com/dashdogy/MFG-Unlocker/issues/252)). It no longer stays
at "Waiting for current backend status" after some starts, and some games no
longer crash while they close.

XeMFG's Dynamic multiplier set to **At least** comes back from 3x to 2x under
V-Sync. PresentMon, and overlays built on it, show PC latency in games without
DLSS.

[Our OptiScaler build](docs/optiscaler.md#which-optiscaler-build) for V1.8.1 has
the same V-Sync change, and The Evil Within 2 no longer crashes when frame
generation starts. In DirectX 11 games without DLSS, such as SWORN, the quality
modes stay on when OptiScaler runs together with ReShade. With FakeXEMFG's
plugin installed too, OptiScaler can use MFGUnlocker again instead of saying it
can't be loaded. In Vulkan games, restart the game after choosing it.

## [V1.8.0](https://github.com/dashdogy/MFG-Unlocker/releases/tag/v1.8.0) - 22 Dec 2026

DLSS Super Resolution, DLAA and DLSS Frame Generation up to 6x now run in
DirectX 11 and DirectX 12 games that never had them. The mod finds the scene's
depth, motion vectors and camera while the game draws, leaves out the game's own
anti-aliasing and motion blur, and hands the result to DLSS. XeMFG can use the
same inputs on any GPU. Unity games keep a sharp interface at the output size
while DLSS upscales, HDR games keep their HDR output, and textures keep the
detail they have at the output size. NVIDIA's driver supplies everything except
`sl.interposer.dll`, which is in the download's **Only for games without DLSS**
folder. No other game needs it. See
[Games without DLSS](docs/scene-feed.md).

Games that ship FSR or XeSS but no DLSS Frame Generation can run DLSS from the
inputs of the game's own upscaler, and DLSS Frame Generation in place of the
game's FSR or XeSS frame generation.

With [our OptiScaler build](docs/optiscaler.md#which-optiscaler-build), MFG
Unlocker feeds these games to OptiScaler's upscalers and frame generation, with
the quality set in its **MFG Unlocker** tab. **Upscaling only** does the
upscaling part with a stock OptiScaler.

DLSS Frame Generation and XeMFG standalone have an **Off** multiplier. NVIDIA's
Dynamic MFG has an **Up to** limit that applies while the game runs and starts
from the one set in the NVIDIA app
([#216](https://github.com/dashdogy/MFG-Unlocker/issues/216),
[#81](https://github.com/dashdogy/MFG-Unlocker/issues/81)), and the menu shows
the multiplier Dynamic is running.

On RTX 30, generated frames were made but not shown in some games. Repeated
outputs are now matched to the same queue and Present, so they reach the screen
([#225](https://github.com/dashdogy/MFG-Unlocker/issues/225)). Games that connect
to Streamline by hand, such as The First Descendant, keep their full multiplier.

XeMFG standalone has a **Block Hudless** option for games whose menus or cursor
move at the base frame rate
([#237](https://github.com/dashdogy/MFG-Unlocker/issues/237)), and **Use
XeMFG's swap chain** brings back the presentation path that Dynamic runs best
on in Phantom Blade Zero
([#229](https://github.com/dashdogy/MFG-Unlocker/issues/229)). It can be on from
the moment a game starts, and turning it off hands back to DLSS Frame Generation
with its full multiplier. In Vulkan games a change in the HUD image no longer
resets the whole generator, and an old output is never shown again after a pause
([#232](https://github.com/dashdogy/MFG-Unlocker/issues/232)), and under Wine
the frame's markers are accepted in either order
([#244](https://github.com/dashdogy/MFG-Unlocker/issues/244)). A brief loss of
depth no longer makes XeFG stutter.

The Witcher 3: the path-traced hair buffers are released once the GPU is done
with them, which ends the memory growth and freezes around wolves
([#226](https://github.com/dashdogy/MFG-Unlocker/issues/226)), and the hair
starts when another mod hooks DirectX 12 first
([#247](https://github.com/dashdogy/MFG-Unlocker/issues/247)).

The menu is wider, with **Status** in its own column in titled groups. The game
no longer reacts to the mouse and keyboard while the menu is open. **Layer
view**, under Advanced, draws the depth and motion vectors that frame generation
gets. **From mods** on the DLSS 5 tab adds the looks saved by RenoDX and
OptiScaler as presets, and DLSS 5 stands aside while one of those mods runs it.
Spanish comes from daviddaco1
([#241](https://github.com/dashdogy/MFG-Unlocker/pull/241)) and Korean from
tyfa-sys ([#246](https://github.com/dashdogy/MFG-Unlocker/issues/246)).

Settings, logs and status files moved to an `MFG-Unlocker` folder beside the
game's executable. The first launch moves the files of earlier versions there.

Elden Ring and Sekiro run without their 60 FPS limit, with Sekiro's game speed
kept right.

On Intel Arc, XeMFG can run as OptiScaler's DLSS Frame Generation in Vulkan
games (experimental).

A game with a long executable or DLL name could be closed by the mod's own
diagnostics when it handled an error at startup. That is fixed, thanks to Likanuu
([#228](https://github.com/dashdogy/MFG-Unlocker/pull/228)).

NVIDIA's per game list was refreshed: 420 titles, up from 414. Anno 117: Pax
Romana, Guns of Eschaton and Rayman Legends Retold are new at 6x, and Assetto
Corsa EVO, Edge of Memories and HUNGER at 4x.

## [V1.7.3](https://github.com/dashdogy/MFG-Unlocker/releases/tag/v1.7.3) - 3 Dec 2026

XeMFG standalone behind a game's DLSS Frame Generation generates the frame
count you pick again. Since V1.7.2 the count never reached the frame generator
in follow mode, so it stayed at 2x
([#204](https://github.com/dashdogy/MFG-Unlocker/issues/204),
[#207](https://github.com/dashdogy/MFG-Unlocker/issues/207),
[#211](https://github.com/dashdogy/MFG-Unlocker/issues/211)).

The Witcher 3: path-traced hair works again on patch 5.02, which loads a newer
Agility SDK runtime. MFG Unlocker now accepts any Microsoft-signed runtime
instead of a list of known files
([#217](https://github.com/dashdogy/MFG-Unlocker/issues/217)). The crash
right after the game turns frame generation off and on is fixed too
([#208](https://github.com/dashdogy/MFG-Unlocker/issues/208)).

On 30 and 20 series, games missing from NVIDIA's list that bring no usable
DLSS Frame Generation files now get NVIDIA's own over the air, so frame
generation can start (Horizon Zero Dawn Remastered,
[#186](https://github.com/dashdogy/MFG-Unlocker/issues/186)). Vulkan games
that bring their own NGX loader reach the driver's runtime
(X4: Foundations, [#164](https://github.com/dashdogy/MFG-Unlocker/issues/164)),
and in Vulkan games one repeated frame no longer drops the session to 2x.

With XeMFG as OptiScaler's DLSS Frame Generation and ReShade loaded, XeMFG
stays on the fast tensor core (CUDA) port.

In Arknights: Endfield on Vulkan, switching XeMFG standalone on no longer holds
the game's own frame generation off, and the menu shows why XeMFG can't run
there. On Intel Arc in Vulkan games the provider's refusal is logged once
instead of on every frame.

With OptiScaler's XeFG output, the frame latency is no longer raised before
anything is generated, which cuts input lag while frame generation is off
(Starfield). Under Wine, a fault in XeLL's calls is contained instead of
crashing the game (Wuthering Waves on Linux).

Menu changes save again in GTA V Enhanced, whose DirectStorage held the
settings file open ([#197](https://github.com/dashdogy/MFG-Unlocker/issues/197)).
The menu has a Russian translation, thanks to KAPTOHKA
([#187](https://github.com/dashdogy/MFG-Unlocker/issues/187)). The GPU name
override covers RTX A-series, Quadro RTX and TITAN RTX cards and leaves the
RTX 2000 Ada alone ([#214](https://github.com/dashdogy/MFG-Unlocker/issues/214)).

Our OptiScaler build is optional now. V1.7.3 works with a current OptiScaler
nightly, including XeMFG as OptiScaler's DLSS Frame Generation, which is now
how XeMFG runs in Vulkan games: XeFG on Vulkan through our OptiScaler build is
deprecated. Our build, unchanged from V1.7.2, still adds Dynamic MFG with the
DLSSG output and its game fixes; see
[OptiScaler](docs/optiscaler.md#which-optiscaler-build).

The log now has the menu's progress in every state line, the loaded overlays
and proxy DLLs, a crash dump when the game crashes while closing, and the stage
at which a Vulkan device was lost.

## [V1.7.2](https://github.com/dashdogy/MFG-Unlocker/releases/tag/v1.7.2) - 23 Nov 2026

A bugfix release built from your V1.7.1 reports on GitHub and Discord.

The crash when quitting Cyberpunk 2077 is fixed. MFG Unlocker now lets go of
its Streamline plug-ins before the game shuts Streamline down.

In DX12 games with DLSS FG, XeMFG standalone now swaps in for the game's own
frame gen instead of taking its swap chain over, so switching it on and off in
game is more stable and the game keeps presenting while it switches. It works
on 50, 40, 30 and 20 series (experimental). The frame count is fixed there:
Dynamic and the FPS limit don't apply, and the menu says so.
`"xemfgStreamline": 2` in `RTXMFG-Universal.json` goes back to the takeover.
See [XeMFG standalone](docs/xemfg.md#xemfg-standalone).

Everywhere else switching XeMFG standalone is more reliable: XeFG's context is
ready before the game's frame gen is released, a move that fails is tried
again, and turning it back on is much quicker because XeFG's compute pipelines
are kept for the session.

With XeMFG through optiscaler, Dying Light 2 and Dying Light: The Beast no
longer pile up VRAM and stutter: the XeFG context is kept when the game changes
its depth or motion vector format instead of being made again. XeMFG also stays
on the fast tensor core (CUDA) port all session instead of dropping off it
after about ten frame gen restarts
([#174](https://github.com/dashdogy/MFG-Unlocker/issues/174)).

Dead Space and A Plague Tale: Requiem get their DLSS back. They ship
Streamline 1.x, which MFG Unlocker now leaves alone.

DLSS 5 now works in Microsoft Flight Simulator 2024, whose depth has mip levels
([#171](https://github.com/dashdogy/MFG-Unlocker/issues/171)), and the menu
shows up there again with ReShade
([#180](https://github.com/dashdogy/MFG-Unlocker/issues/180)). In Arknights:
Endfield on Vulkan the menu should show up again too
([#176](https://github.com/dashdogy/MFG-Unlocker/issues/176)).

Frame gen now works in Trails through Daybreak, Daybreak II and Trails beyond
the Horizon, and A Plague Tale: Resonance should no longer crash at launch with
optiscaler.

Linux and Proton: DLSS 5 no longer fails on its shaders
([#169](https://github.com/dashdogy/MFG-Unlocker/issues/169)) or on Wine's
copy-on-write pages ([#170](https://github.com/dashdogy/MFG-Unlocker/issues/170)),
and 30 series frame gen gets past the same check
([#172](https://github.com/dashdogy/MFG-Unlocker/issues/172)).

Windows Defender should stop flagging the mod. V1.7.1 unpacked its GPU
programs at run time; V1.7.2 ships them uncompressed again, which is why the
file is bigger. See
[Antivirus warnings](docs/troubleshooting.md#antivirus-warnings).

If frame gen won't turn on in Black Myth: Wukong or Horizon Zero Dawn
Remastered, the log now says why, so please send it.

The Path traced hair section only shows up in games that use RTX Hair, and
tells you why if it can't turn on.

NVIDIA's game list is updated to 414 titles: War Thunder and Where Winds Meet
now go up to 6x, and EVE Vanguard (4x), GeForce 8800 GTX - 20 Years of a
Legend, GRAVHOUNDS and Hunting Simulator 3 (6x) are new.

[Our optiscaler build for V1.7.2](docs/optiscaler.md#which-optiscaler-build)
adds crash fixes for Assassin's Creed Mirage, World War Z on Vulkan, Dead Space
on exit, Marvel's Spider-Man: Miles Morales after a GPU hang and the Metro
Redux games, keeps DLSS FG on in Red Dead Redemption 2 on Vulkan, and turns
XeFG off instead of crashing in Crimson Desert on AMD while RTSS runs.

## [V1.7.1](https://github.com/dashdogy/MFG-Unlocker/releases/tag/v1.7.1) - 13 Nov 2026

DLSS 5 Auto is now significantly smoother, no more stutter when it changes the
resolution scale, and it follows your Dynamic MFG fps target.

DLSS 5 presets are here. Save your favourite looks under a name with **Save
as**, share them as a simple `DLSS5-` code with **Export** and **Import**, and
pick them from the **Presets** list next to the built-in looks. The DLSS 5 tab
is also much easier to find your way around. See [DLSS 5](docs/menu.md#dlss-5).

DLSS 5 and the menu now work in DX11 games too. DLSS 5 runs there Before
upscaling, After upscaling or Auto on MFG Unlocker's own DX12 device (Windows
10 version 1703 or later), and Half rate works in DX11 as well as DX12.

New live latency readout in the menu, with its 1% high, in games that run
Reflex. Pin it on screen right next to your fps.

Switch XeMFG standalone on and off, or swap it for DLSS FG, on the fly, no
restart needed.

New Keybinds tab: put Dynamic, raise or lower the multiplier, 2x to 6x, the
FPS readout and the DLSS presets on any key, with or without Ctrl, Shift or
Alt. See [Keys](docs/menu.md#keys).

With DLSS FG the menu now runs as smooth as your output fps.

AMD pacing got a big overhaul for smoother frames and lower latency. On Radeon
RX 9000 (Adrenalin 26.10.1 or newer) the driver's flip meter paces 2x, and
above 2x and on older Radeons our flip queue paces every frame. On NVIDIA,
flip metering is only used where the driver reports support. Wine/Proton keep
V1.6.1's pacing. See [Pacing](docs/xemfg.md#pacing).

XeMFG as optiscaler's DLSS FG (the nvngx replacer, `FGNvngxReplacement =
MFGUnlocker`) in DX12 and Vulkan games, up to 6x with Dynamic MFG, which can
also be your fps limit (experimental). Every GPU runs our port of Intel's
multi frame model there by default, on the tensor cores on NVIDIA, 30 and 20
series included. No extra dll anymore: MFG Unlocker registers itself through
optiscaler's plugin API with
[our optiscaler build](docs/optiscaler.md#which-optiscaler-build), so the old
`OptiScaler\custom\MFGUnlocker` folder can go. See
[XeMFG as OptiScaler's DLSS Frame Generation](docs/xemfg.md#xemfg-as-optiscalers-dlss-frame-generation).

RTX Hair now runs on 40 and 30 series and turns on by itself in DX12 and
Vulkan games with NVIDIA RTX Hair. In Vulkan games like Indiana Jones and the
Great Circle it now uses far less VRAM and no longer stutters when characters
come close. To turn it off, put `Universal=0` under `[RtxHair]` in an
`RTXMFG.RtxHair.ini` beside the game. See
[Path traced hair](docs/compatibility.md#path-traced-hair).

30 and 20 series are no longer stuck at 2x in Streamline 2.12 games like
Darktide, and 40 series no longer drops to 2x mid-game when a game loads an
older DLSS FG dll (Indiana Jones and the Great Circle, AION 2).

NVIDIA's game list is updated to 410 titles: Half-Life 2 RTX and Portal with
RTX now go up to 6x, and Phantom Blade Zero, Planet Zoo 2 and The Blood of
Dawnwalker are new.

With optiscaler our menu now lives in its own MFG Unlocker tab in optiscaler's
menu, with the DLSS presets and DLSS 5, and it works with the official
nightlies from 4 November 2026 on too. `"optiScalerUi": "shared"` in
`RTXMFG-Universal.json` brings back our own menu. See
[OptiScaler](docs/optiscaler.md#menus).

Our optiscaler build for V1.7.1 also fixes Crimson Desert's fps cap with the
DLSSG output, keeps DLSS working in Modern Warfare 4 (its Streamline refuses
newer plugins) and stops the Like a Dragon: Pirate Yakuza in Hawaii crash.

Plus fixes for crashes and freezes in BeamNG.drive, shadPS4, Indiana Jones and
the Great Circle and Dying Light: The Beast (with optiscaler's XeFG), Pragmata
and Modern Warfare 4's menu, a key staying stuck after closing the menu, and
far fewer writes to the game folder, with a **Write log file** switch under
**Diagnostics** to turn the log off.

## [V1.7.0](https://github.com/dashdogy/MFG-Unlocker/releases/tag/v1.7.0) - 25 Oct 2026

- **DLSS 5 support in the menu.** With NVIDIA's DLSS 5 dll (`nvngx_dlssnr.dll`)
  beside the game's executable or MFG Unlocker, a **DLSS 5** tab applies DLSS 5
  in games that run DLSS Super Resolution, DLAA or Ray Reconstruction. Choose
  the **Hook Method** (Auto, Before upscaling, After upscaling or Present), a
  **Look** (Subtle, Balanced or Strong) and the **Resolution Scale** (with
  **Auto**, which lowers it to keep DLSS 5's cost in budget, never below 75 %);
  **Advanced** holds the rest. **Half rate** runs the network on every other
  frame for about half the cost (DirectX 12, Before or After upscaling). In
  Vulkan games DLSS 5 runs After upscaling or Auto. MFG Unlocker does not
  include or download the dll, and the tab only appears when one is there.
- **XeMFG standalone (experimental).** XeSS Multi Frame Generation without
  OptiScaler, in DirectX 12 and Vulkan games, at 2x to 6x or Dynamic. See
  [XeMFG standalone](docs/xemfg.md#xemfg-standalone).
- **MFG Unlocker's menu beside OptiScaler.** With OptiScaler, MFG Unlocker's
  menu now shares the screen with OptiScaler's while the game runs DLSS Super
  Resolution, DLAA, Ray Reconstruction or DLSS 5, and offers the DLSS presets
  and DLSS 5 there. Frame generation stays in OptiScaler's menu. Forza
  Motorsport and Forza Horizon keep it hidden. To hide it in every game, set
  `"optiScalerUi": "optiscaler"` in `RTXMFG-Universal.json`.
- **Smoother XeMFG.** A new flip queue presents each batch of XeMFG frames
  on an even cadence, which removes the stutter some games had. On AMD Radeon
  RX 7000 and RX 9000 with Adrenalin 26.10.1 or newer it also drives the
  driver's flip meter. Radeon RX 6000 and older, and Wine/Proton, keep V1.6.1's
  pacing. To go back to V1.6.1's pacing on any GPU, set `XeFGFlipQueue = off`
  under `[XeFG]` in `OptiScaler.ini`.
- **XeMFG in Vulkan games through OptiScaler** runs on OptiScaler's
  XeFG-on-Vulkan path with any frame generation input. Use the OptiScaler
  build linked under [OptiScaler support](docs/optiscaler.md).
- **RTX 30 and RTX 20:** DLSS Frame Generation starts when the game's
  Streamline allocates fewer frame buffers than MFG Unlocker expected
  (Final Fantasy VII Rebirth on an RTX 2070 SUPER), and when NVIDIA's runtime
  answers Streamline's startup check with an error. When it can't start,
  MFG Unlocker tells Streamline to keep it off instead of retrying every
  frame (Doom: The Dark Ages's video memory grew until it crashed while the
  retries ran).
- **Also:** the Reflex FPS limit works with Streamline Reflex 2.7 to 2.14
  (Wuthering Waves); a French menu translation; the menu's cursor follows the
  mouse smoothly while frame generation runs; and the log has timestamps, a
  crash record with a minidump beside it, and a `Session end` line.

## [V1.6.1](https://github.com/dashdogy/MFG-Unlocker/releases/tag/v1.6.1) - 20 Oct 2026

- **Change DLSS presets while you play, on every RTX card.** Live preset
  switching now works on RTX 50, RTX 30 and RTX 20 cards as well as RTX 40:
  the DLSS Frame Generation preset (Game/driver, A, B or C) and the DLSS
  Super Resolution and Ray Reconstruction presets apply while the game runs.
  Frame Generation restarts once when its preset changes. Vulkan games, and
  DLSS Frame Generation versions that only have their original preset, still
  need a game restart. See [Usage](docs/menu.md).
- **RTX 50 series support.** MFG Unlocker recognises RTX 50 cards, and the
  menu works there as on the other cards: MFG mode and Dynamic, the DLSS
  presets, the Reflex FPS limit and the FPS readout. RTX 50 runs DLSS MFG
  natively, so MFG Unlocker changes nothing in NVIDIA's code there.
- **RTX 30 and RTX 20:** a fix for the DLSS Frame Generation option staying
  greyed out when the NVIDIA app's DLSS override supplies DLSS Frame
  Generation (reported in Final Fantasy VII Rebirth). If it still happens,
  the log now says why.

## [V1.6.0](https://github.com/dashdogy/MFG-Unlocker/releases/tag/v1.6.0) - 19 Oct 2026

- **DLSS presets while you play.** DLSS Frame Generation presets
  apply while Frame Generation runs (RTX 40). A new menu section shows whether DLSS Super
  Resolution or Ray Reconstruction is running and switches their presets live.
  See [Usage](docs/menu.md).
- **DLSS Frame Generation on RTX 20** (experimental): RTX 2060 to RTX 2080 Ti,
  the same way as on RTX 30. Support is experimental; if you run into errors,
  please attach your logs to an issue.
- **RTX 30 DLSS Frame Generation in Vulkan games** (experimental). **V-Sync: Off**
  and the measured DLSS FPS now also work in Vulkan games.
- **XeMFG:** XeSS Frame Generation 1.3.4 support, smoother pacing after a game
  hitch, evenly spaced generated frames with flip metering, and no more freeze
  then jump on fast camera turns. See [XeSS MFG (XeMFG)](docs/xemfg.md).
- **Logs are written to the game folder** instead of `%TEMP%`.
- **Fixes two crashes at game launch:** when Streamline loads the NVIDIA app's
  newer DLSS Frame Generation plug-in in place of the game's own copy, and with
  OptiScaler in some Streamline games such as Subnautica 2.

**Many fixes for RTX 30 series cards:**

- **No more stall between generated frames at 3x and above.** RTX 30 DLSS
  Frame Generation now uses the driver's flip metering by default.
- **Star Wars Outlaws:** the black flicker after a resize or fullscreen switch
  is fixed.
- **OptiScaler:** RTX 30 DLSS Frame Generation is detected correctly when
  OptiScaler is loaded, and OptiScaler's own DLSSG output can now start it on
  RTX 30 (experimental). See [OptiScaler support](docs/optiscaler.md).
- **Game FG option: Unlock** shows the DLSS Frame Generation option in games
  that hide it on RTX 30 cards. See
  [Compatibility and troubleshooting](docs/troubleshooting.md).
- **XeMFG runs on the tensor cores** of RTX 30 cards.

Also new:

- **XeMFG on tensor cores.** On RTX 20, RTX 30, RTX 40 and RTX 50 GPUs the
  model's network layers run on the tensor cores. On other GPUs the model runs
  about 7% faster than in V1.5.0.
- **XeMFG uses the driver's flip metering on NVIDIA GPUs**, the way DLSS Frame
  Generation paces its frames on RTX 40. See [XeSS MFG (XeMFG)](docs/xemfg.md).
- **XeMFG Dynamic** holds its target better and no longer stays on a higher
  multiplier once the target is reached. It needs OptiScaler's Dynamic MFG for
  XeFG, in OptiScaler nightlies from 20 October 2026 on; see
  [XeSS MFG (XeMFG)](docs/xemfg.md).
- **Native 5x and 6x on Intel Arc.**
- **RTX 40 with OptiScaler's DLSSG output** is no longer stuck at 2x.
- **XeMFG is no longer stuck at 2x in games that start it right at launch**
  (seen in Trails in the Sky 2nd Chapter with OptiScaler). MFG Unlocker now
  hooks XeSS Frame Generation before OptiScaler first creates it.
- **Lower XeMFG latency without flip metering** (AMD and Intel GPUs, or with
  flip metering off). MFG Unlocker's pacing no longer holds each frame back by
  XeSS Frame Generation's GPU latency; frames go out on XeFG's own schedule.
- **Updated NVIDIA game list:** games such as Dragon's Dogma 2 are no longer
  capped at 2x.
- **Menu translations:** Simplified Chinese, Ukrainian, Italian, Swedish,
  Turkish and Vietnamese. A **Pin** button keeps the menu on screen, and
  **Pin FPS** shows a small real and DLSS FPS readout in the top left corner
  (DLSS Frame Generation only).
- Includes the VRAM leak fix from V1.5.0-hotfix.1.

## [V1.5.0 Hotfix 1](https://github.com/dashdogy/MFG-Unlocker/releases/tag/v1.5.0-hotfix.1) - 15 Oct 2026

- **Fixes a VRAM leak when Frame Generation is switched on again.**
  In The Witcher 3 each switch kept about 425 MiB of video memory until the
  game was closed.

## [V1.5.0](https://github.com/dashdogy/MFG-Unlocker/releases/tag/v1.5.0) - 13 Oct 2026

- **New name: Universal MFG Unlocker.** The download contains
  `MFGUnlocker.dll`. When upgrading, remove the old `RTXMFG.dll` (or its renamed
  copy) first so only one copy loads. Settings in `RTXMFG-Universal.json` carry
  over.
- **OptiScaler support.** MFG Unlocker now runs as an OptiScaler plugin
  (`MFGUnlocker.asi` in `OptiScaler\plugins`), working with OptiScaler's frame
  generation, latency reduction and menu. See
  [OptiScaler support](docs/optiscaler.md).
- **XeSS Multi Frame Generation through OptiScaler**, 2x to 6x on any GPU, with
  Intel's multi frame model by default. See [XeSS MFG (XeMFG)](docs/xemfg.md).
- **DLSS Frame Generation Preset C**, NVIDIA's new performance mode, on RTX 40
  and RTX 30, including at 3x to 6x. Select **Preset C** in the menu or in the
  NVIDIA app's DLSS override. It needs DLSS Frame Generation 310.9.16, which
  the NVIDIA app provides.
- **RTX 30 series support is now stable**, with smoother pacing at 3x and above
  and DLSS Frame Generation 310.9.16.

## [V1.4.2](https://github.com/dashdogy/MFG-Unlocker/releases/tag/v1.4.2) - 8 Oct 2026

- Added more resilient detection for path-traced hair in The Witcher 3, which
  should help keep the mod working after game patches.

## [V1.4.1 Hotfix 1](https://github.com/dashdogy/MFG-Unlocker/releases/tag/v1.4.1-hotfix.1) - 2 Oct 2026

- **Fixes path-traced HairWorks compatibility with ReShade and RenoDX in
  The Witcher 3.**
- Fixes cases of hair disappearing after loading a save or moving to another area.
- Keeps hair diagnostics available throughout longer sessions, improving logs
  for bug reports.

## [V1.4.1](https://github.com/dashdogy/MFG-Unlocker/releases/tag/v1.4.1) - 1 Oct 2026

- **Refines path-traced HairWorks in The Witcher 3 on RTX 40.**
- Fixes hair setting changes and save/reload behavior, and reduces per-frame
  CPU overhead from hair processing.
- Prevents unrelated overlay command lists from disabling path-traced hair
  for the rest of the session, and improves hair resource cleanup.
- Adds clearer hair activity and cost information to the menu and runtime log.
- Fixes menu access in **Where Winds Meet** and input handling in the
  **Microsoft Store version of Microsoft Flight Simulator 2024**.
- Keeps the previous session's runtime log as `*.previous.log` to help diagnose
  problems after a restart.

## [V1.4](https://github.com/dashdogy/MFG-Unlocker/releases/tag/v1.4.0) - 1 Oct 2026

- **Unlocks path-traced HairWorks in The Witcher 3 on RTX 40 series GPUs.**
  V1.4 brings animated hair into the game's path-traced
  lighting, with support built into RTXMFG and controlled by the game's hair settings.
- Adds HUDless detection and an optional tint view for inspecting the game's
  HUDless input. UI recomposition remains controlled by the game.
- Adds a **V-Sync: Off** option alongside **Game**, with status showing whether
  the request was applied. NVIDIA Control Panel settings take priority.
- Fixes menu discovery through newer DXGI factory interfaces and Streamline's
  manual interface upgrades, including The Witcher 3's DirectX 12 path and Wuthering Waves.
- Improves early Streamline interception and plugin unload/reload handling.

## [V1.3.3 Hotfix 2](https://github.com/dashdogy/MFG-Unlocker/releases/tag/v1.3.3-hotfix.2) - 18 Sep 2026

- Restores missing menus in MSFS 2024 and GTA V Enhanced, including HDR and
  locked-status-file handling. The MSFS menu fix is confirmed in-game.
- Improves renderer detection and fixes the small-stack startup overflow.
- Reuses one log and one status file per installation, overwritten on launch.

Dying Light 2 and Subnautica 2 in-game retests remain pending.

## [V1.3.3](https://github.com/dashdogy/MFG-Unlocker/releases/tag/v1.3.3) - 13 Sep 2026

- Clean installs default to **Follow game** and open the full menu on first
  launch. Saved fixed/Dynamic choices are preserved when upgrading.
- Rebuilds menu startup and DirectX 12 swapchain handling to avoid patching
  shared Streamline methods.
- Corrects active Frame Generation detection, pending multiplier reporting,
  and NVIDIA per-game override limits.
- Shows Dynamic as unavailable for older runtimes and incompatible ranges,
  instead of leaving the option on "checking" after a limit is established.
- Restores the verified DLSS-G count/index gate on RTX 40, addressing the
  reported 2x lock, freezing and black-screen regression.
- Restores Vulkan menu interception through direct imports, dynamic resolvers
  and Streamline's internal loader path, including mixed semaphore ownership.

The latest Vulkan correction passed local rendering regression tests. An
Indiana Jones in-game retest is still pending; this is not a compatibility
guarantee for that game or every Vulkan title.

## [V1.2](https://github.com/dashdogy/MFG-Unlocker/releases/tag/v1.2) - 4 Sep 2026

1. Added one Universal build for DirectX 12 and Vulkan games.
2. Added live fixed and Dynamic controls through the ReShade menu.
3. Added automatic game capability limits, Ada temporal correction, and telemetry.

If this mod helps you, [help me get through university on Ko-fi](https://ko-fi.com/dashdogy).

## Older releases

- [V1.3.3 Hotfix 1](https://github.com/dashdogy/MFG-Unlocker/releases/tag/v1.3.3-hotfix.1) - 17 Sep 2026
- [V1.3.2](https://github.com/dashdogy/MFG-Unlocker/releases/tag/v1.3.2) - 10 Sep 2026
- [V1.2.1](https://github.com/dashdogy/MFG-Unlocker/releases/tag/v1.2.1) - 9 Sep 2026
- [V1.1](https://github.com/dashdogy/MFG-Unlocker/releases/tag/v1.1) - 1 Sep 2026
- [V1.0.3](https://github.com/dashdogy/MFG-Unlocker/releases/tag/v1.0.3) - 31 Aug 2026
- [V1.0.0](https://github.com/dashdogy/MFG-Unlocker/releases/tag/v1.0.0) - 31 Aug 2026
- [V0.7.0](https://github.com/dashdogy/MFG-Unlocker/releases/tag/v0.7.0) - 29 Aug 2026
- [V0.6.1](https://github.com/dashdogy/MFG-Unlocker/releases/tag/v0.6.1) - 29 Aug 2026
