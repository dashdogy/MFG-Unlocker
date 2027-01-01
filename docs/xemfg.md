[README](../README.md) · [Install](install.md) · [Using the menu](menu.md) · [Game compatibility](compatibility.md) · [Games without DLSS](scene-feed.md) · [OptiScaler](optiscaler.md) · **XeMFG** · [Troubleshooting](troubleshooting.md)

# XeSS MFG (XeMFG)

XeMFG unlocks Intel XeSS Frame Generation beyond 2x, up to 6x, on NVIDIA, AMD
and Intel GPUs. It runs on its own ([XeMFG standalone](#xemfg-standalone),
experimental), [through OptiScaler](#xemfg-with-optiscaler), or as
[OptiScaler's DLSS Frame Generation](#xemfg-as-optiscalers-dlss-frame-generation)
(experimental).

MFG Unlocker uses the XeSS Frame Generation files that come with the game or
OptiScaler (or, standalone, the `RTXMFG-XeSS` folder); it does not include
Intel's runtime.

## XeMFG standalone

Experimental. MFG Unlocker runs XeSS Frame Generation itself, without
OptiScaler, in DirectX 12 and Vulkan games:

1. Download Intel's XeSS SDK (3.0.2 is tested) and copy `libxess_fg.dll` and
   `libxell.dll` into a folder named `RTXMFG-XeSS` beside MFG Unlocker. MFG
   Unlocker does not include Intel's runtime, and leaves XeMFG off with a
   version it does not recognize (the menu says why).
2. Open the menu, tick **XeMFG standalone** and choose the **MFG mode** (2x to
   6x, **Off** or **Dynamic**). Both apply while the game runs; when a game needs a
   restart or a settings change first, the menu says so.
3. In games with DLSS Frame Generation, turn it on in the game's settings.
   XeMFG replaces it: DLSS Frame Generation itself stays off, and XeMFG uses its
   inputs, including the game's HUD-less image. Other DirectX 12 games need DLSS,
   XeSS or FSR 3.1 upscaling (or newer). Vulkan games need DLSS upscaling here;
   without it they work through the [scene feed](scene-feed.md#vulkan-games).
   If the menu shows `no_dlss_inputs` with FSR selected, the game has supplied no
   usable DLSS inputs. Turn off the game's own FSR or XeSS frame generation.
   DirectX 11 and DirectX 12 games with no upscaler at all work through the
   [scene feed](scene-feed.md).

**In DirectX 12 games with DLSS Frame Generation**, XeMFG runs as the game's
own DLSS Frame Generation: the game's Streamline keeps its swap chain,
presenting, pacing and Reflex, and switching XeMFG on or off only swaps the
generator behind it, so the game keeps presenting while it switches. This works
on RTX 50, RTX 40, RTX 30 and RTX 20. There the frame count is fixed: Dynamic
and the FPS limit do not apply, and the menu says so. Where this route cannot
run (other games, other GPUs, or XeSS Frame Generation refusing the game's
inputs), XeMFG takes the game's swap chain over as before.

**Use XeMFG's swap chain** in the DirectX 12 standalone panel restores the
older presentation path for games such as Phantom Blade Zero. Enable it,
choose Dynamic and restart in borderless or windowed mode. Check the applied
multiplier and Dynamic target after the game resumes. The checkbox saves
`"xemfgStreamline": 2` in `RTXMFG-Universal.json`. Clearing it restores Auto
(`0`) at the next launch. This choice cannot move an existing swap chain.
It has no effect on OptiScaler or Vulkan.

When XeMFG controls presentation, **Use target as cap** can set a lower
limit than the manual FPS limit. For example, with a 120 FPS limit and a
90 FPS Dynamic target, **Status** shows the 120 FPS request alongside the
90 FPS cap. Turning off the cap keeps the manual limit.

**Block Hudless** in the XeMFG standalone panel makes DirectX 12 XeMFG
ignore the game's HUD-less image on both the Streamline and swap chain
routes. Try it if menus or the cursor still move at the base frame rate.
Interpolating the whole picture can distort text. The default is off.
The corresponding setting is `"xemfgBlockHudless": true` in
`RTXMFG-Universal.json`. It leaves OptiScaler, Vulkan and native DLSS-G alone.

**Dynamic** changes the frame count every game frame so XeMFG's frame rate
follows the **Dynamic target** (the FPS limit when one is set, otherwise just
under the display's refresh rate, or a value you set), up to the **Up to**
count. **Rounding** picks the count closest to the target, the fewest that
reach it, or the most that stay under it. **Allow 1X** lets it turn frame
generation off, and **Use target as cap** holds the frame rate at the target
with the FPS limit.

Its limits for now: on Vulkan only DLSS upscaling inputs are used; games with
display-resolution motion vectors are not supported; FSR 2 and FSR 3.0 built
into a game cannot be read; and without the game's HUD-less image, the HUD is
interpolated with the scene. The menu's status shows the inputs in use and what
XeMFG is waiting for.

## XeMFG with OptiScaler

In OptiScaler, set the frame generation output to XeFG (`FGOutput = XeFG`
under `[FrameGen]`) and choose the frame count in its menu. See
[OptiScaler](optiscaler.md) for installing MFG Unlocker as a plugin.
OptiScaler's frame limit applies to output frames: at 6x, a 117 FPS limit
leaves about 19.5 real frames per second, so raise or remove it.

**XeMFG in Vulkan games** runs as
[OptiScaler's DLSS Frame Generation](#xemfg-as-optiscalers-dlss-frame-generation).
The XeFG-on-Vulkan output (`FGOutput = XeFG`) exists only in
[our V1.7.2 OptiScaler build](optiscaler.md#which-optiscaler-build) and is
deprecated. Switch before replacing that build, because other builds generate no
frames with that setting.

**Dynamic XeMFG** (XeMFG standalone has its own, above) needs OptiScaler with
Dynamic MFG for XeFG
([pull request #1220](https://github.com/optiscaler/OptiScaler/pull/1220),
merged on 19 October 2026): an
[OptiScaler nightly](https://github.com/optiscaler/OptiScaler-nightly/releases)
from 20 October 2026 on, or the next OptiScaler release. Tick **Dynamic MFG**
next to **Frame Gen** in OptiScaler's menu and set the **Target FPS**; the
slider, then shown as **Max Frame Gen**, sets the highest multiplier.

## XeMFG as OptiScaler's DLSS Frame Generation

Experimental. OptiScaler can hand DLSS Frame Generation to another provider
(its Nvngx replacement). MFG Unlocker's provider runs XeMFG there, up to 6x, in
Vulkan and DirectX 12 games; Streamline presents and paces the frames as it does
for DLSS Frame Generation. The ported model can use CUDA on both APIs under the
[tensor core settings](#model-and-tensor-cores). On DirectX 12, wrapped command
lists that cannot be established as runtime lists keep DXIL. On Vulkan, missing
NVX extensions or an unsupported descriptor shape keep SPIR-V.

On this route every GPU runs MFG Unlocker's port of Intel's multi frame model
by default (on NVIDIA with its tensor cores). `XeFGModel = default` under
`[XeFG]` in `OptiScaler.ini` selects XeFG's own 2x model instead, and
`XeFGModel = port` the multi frame model. Restart after changing it. Each
generated frame is made when DLSS Frame Generation asks for it, as XeSS Frame
Generation spreads its own frames.

1. Install MFG Unlocker as an
   [OptiScaler plugin](optiscaler.md#install-as-a-plugin) (`MFGUnlocker.asi` in
   `OptiScaler\plugins`) with an OptiScaler nightly from nightly-20261122 on, or
   [our OptiScaler build](optiscaler.md#which-optiscaler-build). MFG Unlocker
   registers its provider with OptiScaler under the name `MFGUnlocker`, so no
   extra DLL is needed. Without the plugin the provider does not load and
   OptiScaler falls back to another one.
2. If an earlier version left `mfgunlocker_xemfg.dll` in
   `OptiScaler\custom\MFGUnlocker\dlssg`, delete that folder; the plugin's
   provider replaces it.
3. Under `[FrameGen]` in `OptiScaler.ini`, set `FGOutput = DLSSG` and
   `FGNvngxReplacement = MFGUnlocker`, or pick **MFGUnlocker** in the FG Nvngx
   list of OptiScaler's menu. In games without their own DLSS Frame Generation
   use `FGInput = Upscaler`; `FGInput = NvngxFG` uses the game's own DLSS Frame
   Generation instead.
4. OptiScaler needs Streamline for this route: keep the `streamline` folder
   from OptiScaler's package beside it.

Its limits for now: it needs XeSS Frame Generation 1.3.1.78 (the XeSS 3.0.2
SDK's `libxess_fg.dll`) or 1.3.4.95; with another version the provider stays
unloaded and OptiScaler says it fell back. In DirectX 12 games the motion
vectors must cover the same pixel area as the depth (the game's own rectangles
are used when it passes them), and the game's UI texture is not used (its
HUD-less image is). Dynamic MFG on this route needs
[our V1.7.2 OptiScaler build](optiscaler.md#which-optiscaler-build).

The provider runs on its own copy of OptiScaler's `libxess_fg.dll`, kept in
`%LOCALAPPDATA%\RTXMFG\XeFG`, so another DLSS-G to XeFG replacement in the same
game does not get in its way. If the copy cannot be made, it uses OptiScaler's
file directly. The `provider_image` line in the RTXMFG log says which one it is.

If a live switch fails, save the provider choice in the INI before launching
and restart the game. The host can keep a provider or a maximum from startup.
Check the RTXMFG and OptiScaler logs from that same launch.

- `ngx_provider_registered` reports the startup INI choice. A visible tab alone
  does not establish provider registration. Look for the provider registration
  in both logs.
- `ngx_provider_exports` reports the first offer and first refusal separately.
  A refusal gives the reason and the active XeFG and XeLL file versions when
  available. Check the SDK pair before changing the game installation.
- `ngx_provider_max` shows what the host was offered. Next check
  `d3d12_provider_init` or `vk_provider_init`, any `ngx_provider_unavailable`
  or provider refusal, feature creation and batches. If the host never asks for
  a feature, check its input and Streamline startup errors.
- If a DirectX 12 game recreates its device, the old feature must be released
  first. The provider can reuse the model on the same single-node adapter with
  the same XeFG and XeLL pair. Restart after switching graphics adapters.

## Pacing

In `flip_queue_display`, `slot_minus_submit_ms` is the scheduled slot minus
the batch hand-over time. A negative value means the slot had already passed.
This is the signed value historically logged as `latency_ms` in
`flip_queue_stats`. The separate `first_flip_estimate_ms` estimates the delay
from hand-over to the planned first flip, including a known gate pass delay.
An unavailable sample is `null`. Neither field measures input-to-display latency.

A flip queue presents each batch of XeMFG frames on an even cadence, which
removes the stutter some games had. On AMD Radeon RX 9000 with Adrenalin
26.10.1 or newer it also turns on the driver's flip meter at 2X; the driver
offers it only at 2X, so above that the flip queue paces every frame itself.
Radeon RX 7000 and older have no driver flip meter and use the flip queue
alone. Wine/Proton keep V1.6.1's pacing.

On NVIDIA GPUs whose driver reports flip metering support, MFG Unlocker paces
XeMFG's frames with the driver's flip metering, the way DLSS Frame Generation
does on RTX 40. Other NVIDIA GPUs get every frame paced by MFG Unlocker, as on
AMD.

## Model and tensor cores

MFG Unlocker runs Intel's multi frame model on any GPU by default.

On RTX 20, RTX 30, RTX 40 and RTX 50 GPUs, the model's int8 network layers run
on the tensor cores (CUDA kernels launched inside XeFG's own command list;
their output is identical to Intel's). Other GPUs, and any layer this does not
cover, run as before.

This also applies to XeMFG as OptiScaler's DLSS Frame Generation, on DirectX 12
and Vulkan. Both routes admit the same supported RTX architectures by default;
layers the route cannot handle keep the existing DXIL or SPIR-V path in the
same frame. `XeFGTensorCores = off` turns CUDA off on every route. For
diagnosis, `XeFGTensorCoresMask` selects layers by a hexadecimal 17-bit mask
(default `1ffff`), and `XeFGTensorCoresVulkanBarriers = on` adds a full barrier
after each Vulkan launch (default `off`).

In **Miles Morales** on a desktop RTX 3080 Ti, the DirectX 12 Nvngx replacement
under OptiScaler defaults to DXIL. This is a precaution after reports of device
hangs during play. The log records `miles_morales_3080ti_auto`. An explicit
`XeFGTensorCores = on` keeps CUDA eligible and can expose the hang again.

## Intel Arc

On DirectX 12, XeMFG uses Intel's native driver model and pacer. MFG Unlocker
restores 5x and 6x when it recognizes the loaded XeFG and XeLL driver pair; an
unknown driver keeps its stock limits. Arc support is experimental. Leave the
frame generation override in Intel Graphics Software off or following the game.
The model and tensor core settings do not apply to that native route.

The experimental Vulkan **NvngxFG → MFG Unlocker** provider under OptiScaler
can use the portable model on a single-node Intel adapter when Windows confirms
the device identity and the game supplies the required Vulkan features. Use the
default model. This route records into the game's command buffer. The standalone
and hosted Vulkan swap chains still decline Intel devices. Select the provider
before launch. Restart to switch between this route and a native XeFG context
on the same SDK pair. An active, in-progress or untracked native context
prevents the portable model from taking over that pair.

## OptiScaler.ini settings

These go under `[XeFG]` in `OptiScaler.ini`. Restart the game after changing
them.

| Setting | Effect |
|---|---|
| `XeFGModel = default` | Uses Intel's 2x model instead of its multi frame model. |
| `XeFGTensorCores = off` | Turns off the tensor core path on RTX GPUs, on every route. |
| `XeFGFlipMetering = off` | Turns off flip metering pacing on NVIDIA GPUs; `on` uses it even where the driver does not report it. |
| `XeFGNativeBuffers = auto` | On the OptiScaler XeFG output, keep the original swapchain count if the larger chain's pixel data alone would exceed the remaining local video memory budget. The log records this as `native_buffers_budget`. Use `off` to keep the original count unconditionally. |
| `XeFGFlipQueue = off` | Goes back to V1.6.1's pacing on any GPU. |
| `XeFGSceneChangeThreshold = intel` (or a threshold from 0 to 1) | Uses Intel's scene-change detector. |
| `XeFGHdr10Flag = stock` | Uses XeFG's own HDR10 handling. Does not apply on Arc. |

XeFG's scene-change detector is off by default. It treated fast camera turns as
scene cuts, so the picture froze and then jumped; real cuts still reset when
the game reports them.

XeFG's own HDR10 handling is off by default. With it on, players with very
bright HDR displays saw interpolation errors in the brightest areas.
