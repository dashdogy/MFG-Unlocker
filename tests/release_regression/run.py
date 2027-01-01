"""Run the release harnesses in isolated directories with an exact DLL.

This does not launch or install into games. Windows presentation cases briefly
create test windows; Vulkan requires a compatible NVIDIA Vulkan device.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import threading
import time


# xefgrace.1: the profiled XeSS SDK 3.0.2 pair (libxess_fg 1.3.1 / libxell 1.3.2), as OptiScaler 10 ships it.
XESS_PAIR = {'libxess_fg.dll': 'EC5E0C65E075570C6EDE72618BB666D0BE0C2E10B2EA9762C0FE8CB8E375AB27',
             'libxell.dll': 'D2030DCD694FDA8F2EC7E044B13E6DB8F0B56D4BA9113A5EFAD334E3F3DED8C7'}


# bgfocus.1: what each foreground case needs from Windows (focus_standin.h). These only need to be told that their
# window is in front: their input arrives through window messages, keybinds-menu's through the key poll. A case listed
# here also runs beside the others under --jobs, so it must use nothing shared outside its own folder.
FOCUS_STANDIN = {'factory-revision-menu', 'first-launch', 'first-launch-zh', 'first-launch-uk', 'first-launch-it',
                 'first-launch-sv', 'first-launch-tr', 'first-launch-vi', 'first-launch-fr', 'startup-menu',
                 'd3d11-with-d3d12-menu',
                 'hdr-startup-menu', 'layered-menu', 'reshade-wrapped-menu', 'manual-upgrade-immediate-menu',
                 'interposer-entry-menu', 'interposer-host-menu', 'd3d11-menu', 'd3d11-mt-menu', 'd3d11-adapter-menu',
                 'd3d11-chain-menu', 'd3d11-after-d3d12', 'd3d12-with-d3d11-menu', 'engine-menu', 'keybinds-menu',
                 'unreadable-imports-menu', 'own-name-d3d11-menu', 'own-name-d3d11-adapter-menu',
                 'd3d11-engine-menu', 'd3d11-engine-adapter-menu', 'd3d11-linked-engine-menu',
                 'd3d11-early-parent-menu', 'd3d11-early-with-d3d12-menu', 'd3d11-reshade-early-menu', 'd3d11-unaligned-menu'}
# These move the real mouse through the low-level hook, raw input or DirectInput: only the real desktop proves them.
FOCUS_CLAIM = {'directinput-menu', 'slowpump-menu', 'ownpump-menu', 'rawsink-menu'}


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest().upper()


def runtime_log(executable):
    normalized = str(executable).replace('/', '\\')
    normalized = ''.join(chr(ord(c)+32) if 'A' <= c <= 'Z' else c for c in normalized)
    identity = 14695981039346656037
    raw = normalized.encode('utf-16-le')
    for i in range(0, len(raw), 2):
        identity = ((identity ^ int.from_bytes(raw[i:i+2], 'little')) * 1099511628211) & 0xffffffffffffffff
    stem = executable.stem[:40].lower()
    stem = ''.join(c if c.isascii() and (c.isalnum() or c in '-_') else '_' for c in stem)
    # In MFG-Unlocker beside the executable (each case runs from its own writable folder).
    return Path(executable).parent/'MFG-Unlocker'/f'RTXMFG-{stem}-{identity:016X}.log'


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--dll', type=Path, required=True)
    parser.add_argument('--harness-dir', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--provider', type=Path)
    parser.add_argument('--provider-without-gate', type=Path,
                        help='A DLSS-G provider before 310.7 (no count/index check), for GitHub issue 149')
    parser.add_argument('--probe-wrapper', type=Path,
                        help='Exact local Streamline DLSS-G wrapper for the unload/reload regression')
    parser.add_argument('--xess-pair', type=Path,
                        help='Folder with the profiled XeSS SDK 3.0.2 libxess_fg.dll/libxell.dll for the XeFG route timing cases')
    parser.add_argument('--session-diagnostics', action='store_true',
                        help='Beta builds with MFG_UNLOCK_SESSION_DIAGNOSTICS: the crash and exit record case')
    parser.add_argument('--only', nargs='*')
    parser.add_argument('--focus', choices=('auto', 'real', 'elsewhere'), default='auto',
                        help='auto: foreground cases use the focus stand-in where it is enough. real: every case takes the real '
                             'foreground, as before. elsewhere: negative control, the stand-in says another process is in front')
    parser.add_argument('--jobs', type=int, default=1,
                        help='Run the stand-in cases this many at a time (implies --keep-going); the others run one by one, after them')
    parser.add_argument('--keep-going', action='store_true',
                        help='Run every case and report the failures at the end, instead of stopping at the first')
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error('--jobs must be at least 1')
    dll = args.dll.resolve(strict=True)
    harness = args.harness_dir.resolve(strict=True)
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    cases = [(f'default-{mode}', 'StartupDefaultsTests', mode, 'winmm.dll')
             for mode in ('clean', 'legacy', 'fixed', 'dynamic', 'follow', 'environment')]
    cases += [('loader-version', 'ReleaseLoadCheck', 'loader', 'version.dll'),
              ('crash-reporter-host', 'ReleaseLoadCheck', 'crash-reporter', 'winmm.dll'),
              # pluginprov.2: a CEF helper (BeamNG.drive starts its own executable with --type=renderer).
              ('chromium-helper-host', 'ReleaseLoadCheck', 'chromium-helper', 'winmm.dll'),
              ('adapter-parent-menu','WarpPresentHarness','adapter-parent-menu','winmm.dll'),
              ('adapter-parent-coexist-menu','WarpPresentHarness','adapter-parent-coexist-menu','winmm.dll'),
              ('adapter-parent-unaligned-menu','WarpPresentHarness','adapter-parent-unaligned-menu','winmm.dll'),
              ('loader-winmm', 'ReleaseLoadCheck', 'loader', 'winmm.dll'),
              ('themida-imports', 'ThemidaImportHost', '', 'version.dll'),
              ('api-set-imports', 'ApiSetImportHost', '', 'version.dll'),
              ('control', 'ControlResolverTests', 'control', 'winmm.dll'),
              ('control-locked', 'ControlResolverTests', 'control-locked', 'winmm.dll'),
              # slshutdown.1: the host's slShutdown is the final release of its plug-ins (Cyberpunk 2077 exit crash).
              ('slshutdown', 'ControlResolverTests', 'slshutdown', 'winmm.dll'),
              # sl1pass.1: a Streamline 1.x game (Dead Space, A Plague Tale: Requiem) keeps its own Streamline entries.
              ('streamline-one', 'StreamlineOneTests', 'streamline-one', 'winmm.dll'),
              ('status-transport', 'StatusTransportTests', '', 'winmm.dll'),
              ('scoped-import', 'ScopedImportTests', '', 'winmm.dll'),
              ('scoped-factory', 'ScopedFactoryTests', '', 'winmm.dll'),
              ('factory-revision-menu', 'WarpPresentHarness', 'factory-revision-menu', 'winmm.dll'),
              ('factory-revision-present', 'WarpPresentHarness', 'factory-revision-present', 'winmm.dll'),
              ('factory-revision-unsupported', 'WarpPresentHarness', 'factory-revision-unsupported', 'winmm.dll'),
              ('unaligned-graphics-menu', 'WarpPresentHarness', 'unaligned-graphics-menu', 'winmm.dll'),
              ('rwx-unaligned-graphics-menu', 'WarpPresentHarness', 'rwx-unaligned-graphics-menu', 'winmm.dll'),
              ('unaligned-graphics-coexist-menu', 'WarpPresentHarness', 'unaligned-graphics-coexist-menu', 'winmm.dll'),
              # noslfactory.1: Elden Ring's shape, unaligned factory imports and no Streamline anywhere near the game.
              ('unaligned-graphics-nosl-menu', 'WarpPresentHarness', 'unaligned-graphics-nosl-menu', 'winmm.dll'),
              # noslfactory.2: the same with an overlay hooking the factory entries afterwards (Steam at SteamAPI_Init):
              # on the entry, and in Steam's own shape, which detours the candidate's relay past the entry's jumps.
              ('unaligned-graphics-late-overlay-menu', 'WarpPresentHarness', 'unaligned-graphics-late-overlay-menu', 'winmm.dll'),
              ('unaligned-graphics-steam-overlay-menu', 'WarpPresentHarness', 'unaligned-graphics-steam-overlay-menu', 'winmm.dll'),
              ('policy', 'NvidiaPolicyTests', '', 'winmm.dll'),
              ('dynamic-availability', 'DynamicAvailabilityTests', '', 'winmm.dll'),
              ('vulkan-menu-status', 'VulkanMenuStatusTests', '', 'winmm.dll'),
              ('first-launch', 'WarpPresentHarness', 'first-launch-menu', 'winmm.dll'),
              ('first-launch-zh', 'WarpPresentHarness', 'first-launch-menu', 'winmm.dll'),
              ('first-launch-uk', 'WarpPresentHarness', 'first-launch-menu', 'winmm.dll'),
              ('first-launch-it', 'WarpPresentHarness', 'first-launch-menu', 'winmm.dll'),
              ('first-launch-sv', 'WarpPresentHarness', 'first-launch-menu', 'winmm.dll'),
              ('first-launch-tr', 'WarpPresentHarness', 'first-launch-menu', 'winmm.dll'),
              ('first-launch-vi', 'WarpPresentHarness', 'first-launch-menu', 'winmm.dll'),
              ('first-launch-fr', 'WarpPresentHarness', 'first-launch-menu', 'winmm.dll'),
              ('pinned-fps-menu', 'WarpPresentHarness', 'pinned-fps-menu', 'winmm.dll'),
              ('startup-menu', 'WarpPresentHarness', 'startup-menu', 'winmm.dll'),
              ('unaligned-menu', 'WarpPresentHarness', 'unaligned-menu', 'winmm.dll'),
              ('rwx-unaligned-menu', 'WarpPresentHarness', 'rwx-unaligned-menu', 'winmm.dll'),
              ('rwx-aligned-menu', 'WarpPresentHarness', 'rwx-aligned-menu', 'winmm.dll'),
              ('hdr-startup-menu', 'WarpPresentHarness', 'hdr-startup-menu', 'winmm.dll'),
              ('hdr-unsupported-menu', 'WarpPresentHarness', 'hdr-unsupported-menu', 'winmm.dll'),
              ('layered-menu', 'WarpPresentHarness', 'layered-slinit-menu', 'winmm.dll'),
              ('reshade-wrapped-menu', 'WarpPresentHarness', 'reshade-wrapped-menu', 'winmm.dll'),
              ('manual-upgrade-factory-menu', 'WarpPresentHarness', 'manual-upgrade-factory-menu', 'winmm.dll'),
              ('manual-upgrade-swapchain-passthrough', 'WarpPresentHarness', 'manual-upgrade-swapchain-passthrough', 'winmm.dll'),
              ('manual-upgrade-immediate-menu', 'WarpPresentHarness', 'manual-upgrade-immediate-menu', 'winmm.dll'),
              ('interposer-entry-menu', 'WarpPresentHarness', 'interposer-entry-menu', 'winmm.dll'),
              ('unreadable-imports-menu', 'WarpPresentHarness', 'unreadable-imports-menu', 'winmm.dll'),
              ('interposer-host-menu', 'WarpPresentHarness', 'interposer-host-menu', 'winmm.dll'),
              ('interposer-host-dynamic', 'WarpPresentHarness', 'interposer-host-dynamic', 'winmm.dll'),
              ('vsync-override-menu', 'WarpPresentHarness', 'vsync-override-menu', 'winmm.dll'),
              ('directinput-menu', 'WarpPresentHarness', 'directinput-menu', 'winmm.dll'),
              ('slowpump-menu', 'WarpPresentHarness', 'slowpump-menu', 'winmm.dll'),
              ('ownpump-menu', 'WarpPresentHarness', 'ownpump-menu', 'winmm.dll'),
              ('rawsink-menu', 'WarpPresentHarness', 'rawsink-menu', 'winmm.dll'),
              # dx11menu.1: the menu on a D3D11 WARP device's swap chains, through each route a DirectX 11 game
              # takes: the application's factory, the factory its device's adapter gives (GetParent), and
              # D3D11CreateDeviceAndSwapChain.
              # D3D11PresentHarness links no D3D12, like a DirectX 11 game; d3d11-mt-menu runs with the game's
              # multithread protection on. d3d11-after-d3d12 and d3d12-with-d3d11-menu are D3D12 applications with
              # a D3D11 device and window: no DirectX 11 menu there, and the D3D12 menu unchanged.
              # dx12helper.1: d3d11-with-d3d12-menu is a DirectX 11 game whose upscaler has a D3D12 device, made after the
              # D3D11 one: it keeps the DirectX 11 menu until the application makes a D3D12 swapchain.
              ('d3d11-menu', 'D3D11PresentHarness', 'd3d11-menu', 'winmm.dll'),
              ('d3d11-mt-menu', 'D3D11PresentHarness', 'd3d11-mt-menu', 'winmm.dll'),
              ('d3d11-adapter-menu', 'D3D11PresentHarness', 'd3d11-adapter-menu', 'winmm.dll'),
              ('d3d11-chain-menu', 'D3D11PresentHarness', 'd3d11-chain-menu', 'winmm.dll'),
              ('d3d11-after-d3d12', 'D3D11PresentHarness', 'd3d11-after-d3d12', 'winmm.dll'),
              ('d3d11-with-d3d12-menu', 'D3D11PresentHarness', 'd3d11-with-d3d12-menu', 'winmm.dll'),
              ('d3d12-with-d3d11-menu', 'WarpPresentHarness', 'd3d12-with-d3d11-menu', 'winmm.dll')]
    cases += [(name, 'EngineFactoryTests', name, 'winmm.dll') for name in
              ('engine-direct', 'engine-dynamic', 'engine-late', 'engine-middleware', 'engine-external',
               'engine-conflict', 'engine-vulkan-resolver')]
    cases += [('engine-menu', 'WarpPresentHarness', 'engine-menu', 'winmm.dll')]
    # dxginame.1: the DLL named dxgi.dll in a game without Streamline (Mirror's Edge Catalyst). Windows loads it with the
    # executable, whose factory imports and lookups then reach its own exports instead of System32's: a renderer's
    # resolver and imports, the DirectX 11 menu through the factory and through the device's adapter, and imports off an
    # eight-byte boundary.
    cases += [('own-name-resolver', 'EngineFactoryTests', 'engine-own-name', 'dxgi.dll'),
              ('own-name-d3d11-menu', 'D3D11PresentHarness', 'd3d11-menu', 'dxgi.dll'),
              ('own-name-d3d11-adapter-menu', 'D3D11PresentHarness', 'd3d11-adapter-menu', 'dxgi.dll'),
              ('own-name-unaligned', 'WarpPresentHarness', 'own-name-unaligned', 'dxgi.dll')]
    cases += [(f'optiscaler-{mode}', 'OptiScalerHostTests', mode, 'winmm.dll') for mode in
              ('standalone', 'proxy', 'plugin', 'late', 'optin', 'hidden', 'shared', 'forza', 'forza-shared',
               'impostor', 'fakenvapi', 'streamline', 'second-streamline', 'streamline-device', 'streamline-warp',
               'menutab', 'menutab-plugin', 'menutab-shared', 'menutab-default',
               'menutab-fork2')]
    cases += [(f'gpuname-{mode}', 'GpuNameStartupTests', mode, 'winmm.dll') for mode in ('off', 'on', 'invalid')]
    if args.session_diagnostics:
        cases.append(('session-diagnostics', 'SessionDiagnosticsTests', 'diagnostics', 'winmm.dll'))
    # keybinds.1: the Keybinds tab's saved form and mode selection, and its keys with the menu closed.
    cases += [('keybinds-policy', 'KeybindsPolicyTests', '', 'winmm.dll'),
              ('keybinds-menu', 'WarpPresentHarness', 'keybinds-menu', 'winmm.dll')]
    # menuinput.1: what the game reads through DirectInput and raw input while the menu holds input.
    cases += [('menu-input-gate', 'MenuInputGateTests', '', 'winmm.dll')]
    # overlayhooks.1: its hooks, alone and beside an overlay that checks its own on the same entries (EA's, Titanfall 2).
    cases += [('menu-input-hooks', 'MenuInputHookTests', 'plain', 'winmm.dll'),
              ('menu-input-hooks-overlay', 'MenuInputHookTests', 'overlay', 'winmm.dll'),
              ('menu-input-hooks-overlay-through', 'MenuInputHookTests', 'overlay-through', 'winmm.dll')]
    # displayscaling.1: real pixels for a program that does not know Windows' display scaling.
    cases += [('display-scaling', 'DisplayScalingTests', '', 'winmm.dll')]
    cases += [('small-stack-resolver', 'SmallStackResolverTests', 'small-stack', 'winmm.dll')]
    # V1.8.1: a DXVK runtime's own Vulkan resolver reaches the menu's gateways; a DLL of the same name without DXVK's
    # version resource keeps the native entries.
    cases += [('dxvk-resolver', 'DxvkResolverTests', 'dxvk', 'winmm.dll')]
    # enginedll.1: an engine DLL that looks DirectX up itself (Kingdom Come: Deliverance, GitHub issue 251) reaches the
    # menu's gateways once the executable uses it; unused DLLs, mods, libraries and wrappers keep the native entries. Then
    # the DirectX 11 menu itself through such a DLL's factory, and through its device's adapter.
    cases += [('engine-lookup', 'EngineLookupTests', 'engine-lookup', 'winmm.dll'),
              ('d3d11-engine-menu', 'D3D11PresentHarness', 'd3d11-engine-menu', 'winmm.dll'),
              ('d3d11-engine-adapter-menu', 'D3D11PresentHarness', 'd3d11-engine-adapter-menu', 'winmm.dll')]
    # hiddenimports.1: a protected engine DLL, whose import table no header names (Far Cry 5). engine-lookup covers the
    # table, this one the menu through it.
    cases += [('d3d11-hidden-engine-menu', 'D3D11PresentHarness', 'd3d11-hidden-engine-menu', 'winmm.dll')]
    # linkeddx11.1: an engine DLL that links D3D11CreateDevice and takes the factory from the device's adapter (Titanfall
    # 2). engine-lookup covers its import and the display scaling, this one the menu through it.
    cases += [('d3d11-linked-engine-menu', 'D3D11PresentHarness', 'd3d11-linked-engine-menu', 'winmm.dll')]
    # earlyparent.1: a game that links D3D11 and takes its factory from the enumerated adapter before it creates its device
    # (God of War, 2018), and the same executable with an upscaler's D3D12 device: the route is armed early, and once.
    cases += [('d3d11-early-parent-menu', 'D3D11LinkedPresentHarness', 'd3d11-early-parent-menu', 'winmm.dll'),
              ('d3d11-early-with-d3d12-menu', 'D3D11LinkedPresentHarness', 'd3d11-with-d3d12-menu', 'winmm.dll')]
    # packeddx11.1 (Assassin's Creed Origins, GitHub issue 269): the first of those with a ReShade beside the game as
    # dxgi.dll, and a packed executable whose import slots can't be written: the D3D11 device and factory entries are relayed.
    cases += [('d3d11-reshade-early-menu', 'D3D11LinkedPresentHarness', 'd3d11-early-parent-menu', 'winmm.dll'),
              ('d3d11-unaligned-menu', 'D3D11LinkedPresentHarness', 'd3d11-unaligned-menu', 'winmm.dll')]
    cases += [('log-retention', 'LogRetentionTests', 'retention', 'winmm.dll')]
    cases += [('log-rotation', 'LogRetentionTests', 'log-rotation', 'winmm.dll')]
    cases += [('interval-retention', 'LogRetentionTests', 'interval-retention', 'winmm.dll')]
    cases += [('log-location', 'LogRetentionTests', 'log-location', 'winmm.dll')]
    # V1.8: an earlier version's files beside the executable are taken into MFG-Unlocker at the first launch.
    cases += [('earlier-layout', 'LogRetentionTests', 'earlier-layout', 'winmm.dll')]
    cases += [(name, executable, 'vulkan', 'winmm.dll') for name, executable in (
        ('vulkan-direct', 'VulkanMenuTests'), ('vulkan-dynamic', 'VulkanDynamicMenuTests'),
        ('vulkan-streamline', 'VulkanStreamlineMenuTests'), ('vulkan-mixed', 'VulkanMixedMenuTests'))]
    if args.provider:
        cases.append(('provider-gate', 'ProviderGateTests', 'provider', 'winmm.dll'))
    if args.provider_without_gate:
        cases.append(('provider-gate-missing', 'ProviderGateTests', 'provider-missing', 'winmm.dll'))
    if args.probe_wrapper:
        args.probe_wrapper = args.probe_wrapper.resolve(strict=True)
        cases.append(('plugin-probe-lifetime', 'PluginProbeLifetimeTests', 'probe', 'winmm.dll'))
    if args.xess_pair:
        args.xess_pair = args.xess_pair.resolve(strict=True)
        for filename, expected in XESS_PAIR.items():
            if sha(args.xess_pair/filename) != expected:
                parser.error(f'{args.xess_pair/filename} is not the profiled SDK 3.0.2 {filename}')
        cases += [(f'optiscaler-{mode}', 'OptiScalerHostTests', mode, 'winmm.dll') for mode in ('xefg-proxy', 'xefg-plugin')]
        # xefgmenu.1: the menu on OptiScaler's XeFG output (D3D12 on the default adapter, a test window).
        cases += [(f'optiscaler-{mode}', 'OptiScalerHostTests', mode, 'winmm.dll') for mode in
                  ('xefg-output', 'xefg-output-optin', 'xefg-output-hidden', 'xefg-output-factory')]
    if args.only:
        unknown = set(args.only) - {case[0] for case in cases}
        if unknown:
            parser.error(f'Unknown or unavailable cases: {sorted(unknown)}')
        cases = [case for case in cases if case[0] in args.only]
    # First launches with a menu language saved: its font is built at the first frame
    # and the full menu draws in that language.
    languages = {'first-launch-zh': 'zh-CN', 'first-launch-uk': 'uk-UA',
                 'first-launch-it': 'it-IT', 'first-launch-sv': 'sv-SE',
                 'first-launch-tr': 'tr-TR', 'first-launch-vi': 'vi-VN',
                 'first-launch-fr': 'fr-FR'}
    # crashhost.1: the harness runs under a crash reporter's executable name.
    # optimenu.1: and under Forza Motorsport's for the ForzaTech default.
    host_names = {'crash-reporter-host': 'UnityCrashHandler64.exe',
                  'optiscaler-forza': 'forza_steamworks_release_final.exe',
                  'optiscaler-forza-shared': 'forza_steamworks_release_final.exe'}
    # menumouse.1: the menu window gets no mouse messages, so the low-level hook
    # must take the mouse for that reason (issues 78 and 121, AION 2).
    unrouted = {'ownpump-menu', 'rawsink-menu'}
    # dx11menu.1: the D3D11 chains got the DirectX 11 renderer.
    d3d11_menus = {'d3d11-menu', 'd3d11-mt-menu', 'd3d11-adapter-menu', 'd3d11-chain-menu',
                   'own-name-d3d11-menu', 'own-name-d3d11-adapter-menu', 'd3d11-engine-menu', 'd3d11-engine-adapter-menu',
                   'd3d11-hidden-engine-menu', 'd3d11-linked-engine-menu'}
    # enginedll.1: what the log must say about the DLLs that look DirectX up themselves.
    engine_lines = {name: ('renderer-imports result=armed (engine)',)
                    for name in ('engine-lookup', 'd3d11-engine-menu', 'd3d11-engine-adapter-menu', 'd3d11-hidden-engine-menu')}
    engine_lines['engine-lookup'] += ('result=left-native reason=named_as_a_windows_dll',
                                      'result=left-native reason=exports_directx_itself',
                                      # hiddenimports.1: every entry taken, one that holds a stub, and none filled
                                      'unlisted-imports tables=1 entries=4 taken=4', 'unlisted-imports tables=1 entries=4 taken=3',
                                      'left-native symbol=CreateDXGIFactory1', 'in=StubEngine.dll', 'in=no_module')
    engine_lines['d3d11-hidden-engine-menu'] += ('unlisted-imports tables=1 entries=4 taken=4',)
    # linkeddx11.1: the renderer that links D3D11, and the real pixels the game gets with it (displayscaling.2).
    linked_lines = ('renderer-imports result=armed (linked) imports=1 published=1', 'Display scaling: this game does not say')
    engine_lines['engine-lookup'] += linked_lines
    engine_lines['d3d11-linked-engine-menu'] = linked_lines
    # and the route each case must have taken.
    d3d11_routes = {'d3d11-adapter-menu': 'adapter-parent entry armed from application D3D11 device adapter',
                    'own-name-d3d11-adapter-menu': 'adapter-parent entry armed from application D3D11 device adapter',
                    'd3d11-engine-adapter-menu': 'adapter-parent entry armed from application D3D11 device adapter',
                    'd3d11-linked-engine-menu': 'adapter-parent entry armed from application D3D11 device adapter',
                    'd3d11-chain-menu': 'MFG_PROXY_UI state=active boundary=d3d11-swapchain-return',
                    'd3d11-after-d3d12': 'DirectX 11 swap chain in a D3D12 or Vulkan application',
                    'd3d11-with-d3d12-menu': 'DirectX 11 game with a DirectX 12 device of its own',
                    'd3d12-with-d3d11-menu': 'DirectX 11 swap chain in a D3D12 or Vulkan application'}
    # and, in a D3D12 application, what must never appear: a DirectX 11 renderer or arming from its D3D11 device.
    d3d11_absent = {name: ('renderer registered api=d3d11', 'armed from application D3D11 device adapter')
                    for name in ('d3d11-after-d3d12', 'd3d12-with-d3d11-menu')}
    # dx12helper.1: a D3D11 game with its upscaler's D3D12 device gets the DirectX 11 renderer too.
    d3d11_menus.add('d3d11-with-d3d12-menu')
    # earlyparent.1: armed from the enumerated adapter, and by nothing after it. Every other case keeps its own route: the
    # line must not appear in a D3D12 application, beside OptiScaler, or where D3D11 is not linked.
    early_parent = {'d3d11-early-parent-menu', 'd3d11-early-with-d3d12-menu', 'd3d11-reshade-early-menu'}
    d3d11_menus |= early_parent
    # packeddx11.1: what the log must say about the packed executable's imports.
    packed_lines = {'d3d11-unaligned-menu': ('MFG_UNALIGNED_IMPORT prepared symbol=D3D11CreateDevice caller=main-executable',
                                             'MFG_UNALIGNED_IMPORT prepared symbol=CreateDXGIFactory1 caller=main-executable',
                                             'MFG_PROXY_UI deferred factory imports armed outside the loader: no Streamline')}
    d3d11_menus |= set(packed_lines)
    d3d11_routes.update({name: 'adapter-parent entry armed from application D3D11 device adapter' for name in packed_lines})
    d3d11_routes['d3d11-early-with-d3d12-menu'] = d3d11_routes['d3d11-with-d3d12-menu']
    # noslfactory.1: which boundary armed the factory imports DllMain deferred. With sl.interposer.dll beside the
    # executable (MSFS 2024's layout) they stay with slInit; with no Streamline (Elden Ring) the first boundary outside
    # the loader arms them. These cases are staged without the interposer fixture.
    late_overlay = {'unaligned-graphics-late-overlay-menu', 'unaligned-graphics-steam-overlay-menu'}
    no_interposer = {'unaligned-graphics-nosl-menu'} | late_overlay
    deferred_boundary = {'unaligned-graphics-menu': 'stay with slInit', 'rwx-unaligned-graphics-menu': 'stay with slInit',
                         'unaligned-graphics-coexist-menu': 'stay with slInit',
                         'unaligned-graphics-nosl-menu': 'armed outside the loader: no Streamline'}
    deferred_boundary.update({name: 'armed outside the loader: no Streamline' for name in late_overlay})
    # noslfactory.2: with an overlay stacked on the relays, the executable's factory calls through it are taken and the
    # overlay's own (the fixture's ForeignFactory) stay native, each logged by name.
    stacked_verdicts = ("the game's call through a detour stacked on this relay is taken",
                        "left native: a stacked detour's call, not the game's own")
    def focus_of(name):
        if args.focus == 'real':
            return None
        if name in FOCUS_STANDIN:
            return 'standin' if args.focus == 'auto' else 'elsewhere'
        return 'claim' if name in FOCUS_CLAIM else None
    rows = []
    failed = []
    results_lock = threading.Lock()
    keep_going = args.keep_going or args.jobs > 1
    # engine-external loads this from the output folder: copied once, so that no case writes it while another runs.
    shutil.copy2(harness/'EngineFactoryFixture.dll', output/'ExternalEngineFixture.dll')
    def run_case(name, executable, mode, proxy):
        destination = Path(tempfile.mkdtemp(prefix=name+'-', dir=output))
        for filename in (executable+'.exe', 'sl.interposer.dll',
                         'ControlWrapperFixture.dll', 'ExistingOverlayFixture.dll', 'ScopedCallerFixture.dll', 'EngineFactoryFixture.dll',
                         'OptiScalerHostFixture.dll', 'OptiScalerMenuTabFixture.dll', 'FakeNvapiFixture.dll', 'MaximumClampFixture.dll',
                         'RendererHostFixture.dll', 'RendererDynamicFixture.dll'):
            if filename == 'sl.interposer.dll' and name in no_interposer | early_parent | set(packed_lines):
                continue
            shutil.copy2(harness/filename, destination/filename)
        for filename in ('LateEngineFixture.dll', 'sl.enginefixture.dll'):
            shutil.copy2(harness/'EngineFactoryFixture.dll', destination/filename)
        if name == 'dxvk-resolver':
            for filename in ('DxvkRuntimeFixture.dll', 'DxvkImpostorFixture.dll'):
                shutil.copy2(harness/filename, destination/filename)
        if name in engine_lines:
            for filename in ('EngineLookupFixture.dll', 'EngineLinkedFixture.dll', 'EngineWrapperFixture.dll',
                             'EngineHiddenFixture.dll'):
                shutil.copy2(harness/filename, destination/filename)
        if (harness/'hotpatch'/'sl.interposer.dll').is_file():
            (destination/'hotpatch').mkdir()
            shutil.copy2(harness/'hotpatch'/'sl.interposer.dll', destination/'hotpatch'/'sl.interposer.dll')
        # sl1pass.1: the Streamline 1.x shaped interposer, under its own folder because of its name.
        if (harness/'streamline1'/'sl.interposer.dll').is_file():
            (destination/'streamline1').mkdir()
            shutil.copy2(harness/'streamline1'/'sl.interposer.dll', destination/'streamline1'/'sl.interposer.dll')
        if name == 'd3d11-reshade-early-menu':
            shutil.copy2(harness/'ReShadeDxgiFixture.dll', destination/'dxgi.dll')
        candidate = destination/proxy
        shutil.copy2(dll, candidate)
        if mode.startswith('xefg-'):
            (destination/'OptiScaler').mkdir()
            for filename in XESS_PAIR:
                shutil.copy2(args.xess_pair/filename, destination/'OptiScaler'/filename)
        # V1.8: the menu's settings are in MFG-Unlocker beside the executable. first-launch writes none, so the
        # candidate makes the folder itself.
        settings = destination/'MFG-Unlocker'/'RTX40MFG-UI.ini'
        if name != 'first-launch':
            settings.parent.mkdir(exist_ok=True)
        if name in languages:
            settings.write_text(f'[Overlay]\nLanguage={languages[name]}\n', encoding='utf-8')
        elif name in ('pinned-fps-menu', 'd3d11-menu', 'own-name-d3d11-menu'):
            # d3d11-menu: the saved readout must not appear in a DirectX 11 game (no frame generation rates).
            settings.write_text(
                '[Overlay]\nFirstLaunchMenuShown=1\nPinnedFps=1\n', encoding='utf-8')
        elif name == 'keybinds-menu':
            # keybinds.1: Ctrl+Page Up raises and F9 toggles the FPS readout; 6x is bound to Backspace, the menu key,
            # which stays the menu's. keybinds.3: F7 is the next DLSS preset (no DLSS runs here, so it writes nothing).
            settings.write_text(
                '[Overlay]\nFirstLaunchMenuShown=1\n[Keybinds]\nRaiseMultiplier=Ctrl+0x21\nFpsReadout=0x78\n'
                'Mode6x=0x08\nDlssPresetNext=0x76\n', encoding='utf-8')
        elif name != 'first-launch':
            settings.write_text(
                '[Overlay]\nFirstLaunchMenuShown=1\n', encoding='utf-8')
        provider_hash = sha(args.provider) if mode == 'provider' else None
        probe_hash = sha(args.probe_wrapper) if mode == 'probe' else None
        host = destination/host_names.get(name, executable+'.exe')
        if host.name != executable+'.exe':
            shutil.copy2(destination/(executable+'.exe'), host)
        command = [str(host)]
        if mode == 'vulkan':
            command += [str(candidate), str(destination)]
        elif mode == 'provider':
            command += [str(args.provider.resolve()), 'dll', str(candidate)]
        elif mode == 'provider-missing':
            command += [str(args.provider_without_gate.resolve()), 'missing']
        elif mode == 'probe':
            command += [str(candidate), str(args.probe_wrapper)]
        elif mode:
            command += [mode, str(candidate)]
        if mode == 'chromium-helper':
            command += ['--type=renderer', '--no-sandbox']
        environment = dict(os.environ)
        for key in ('RTXMFG_SLOT_FAULT', 'RTX_MFG_ACTIVE_MULTIPLIER',
                    'RTX_MFG_CONFIG_PATH', 'RTX_MFG_STATUS_PATH', 'MFG_HARNESS_FOCUS'):
            environment.pop(key, None)
        focus = focus_of(name)
        if focus:
            environment['MFG_HARNESS_FOCUS'] = focus
        def run(label, command):
            started = time.monotonic()
            with (destination/(label+'.stdout.txt')).open('wb') as stdout, \
                 (destination/(label+'.stderr.txt')).open('wb') as stderr:
                process = subprocess.Popen(command, cwd=destination, env=environment,
                    stdout=stdout, stderr=stderr, creationflags=subprocess.CREATE_NO_WINDOW)
                try:
                    code = process.wait(timeout=120)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()
                    code = -1
            text = (destination/(label+'.stdout.txt')).read_text(encoding='utf-8', errors='replace')
            logfile = runtime_log(Path(command[0]))
            if logfile.is_file():
                shutil.copy2(logfile, destination/(label+'.runtime.log'))
            seconds = round(time.monotonic()-started, 2)
            row = dict(name=label, pid=process.pid, exit=code, focus=focus, seconds=seconds,
                       passed=code == 0 and not any(line.startswith('FAIL ') for line in text.splitlines()),
                       assertions=sum(line.startswith('PASS ') for line in text.splitlines()),
                       notChecked=[line for line in text.splitlines() if line.startswith('NOT CHECKED ')],
                       dllSHA256=sha(candidate), harnessSHA256=sha(Path(command[0])), directory=str(destination))
            log = destination/(label+'.runtime.log')
            log = log.read_bytes().decode('utf-16' if log.read_bytes()[:2] == b'\xff\xfe' else 'utf-8', errors='replace') if log.is_file() else ''
            if label in languages:
                row['languageFontReady'] = f'UI language {languages[label]}: font ready' in log
                row['passed'] &= row['languageFontReady']
            if label in unrouted:
                row['noMessagesRoute'] = 'mouse-route=low-level-hook reason=no-window-messages installed=1' in log
                row['passed'] &= row['noMessagesRoute']
            if label == 'streamline-one':
                # sl1pass.1: the log names the interposer the Streamline hooks stayed off.
                row['streamlineOneLogged'] = 'Streamline 1.x interposer: no Streamline hooks installed' in log
                row['passed'] &= row['streamlineOneLogged']
            if label == 'slshutdown':
                # slshutdown.1: one shutdown unloaded the plug-in, the other kept it for its other holder.
                row['slShutdownLogged'] = ('Streamline slShutdown: references released first' in log
                                           and 'unloaded=1 kept=0' in log and 'unloaded=0 kept=1' in log)
                row['passed'] &= row['slShutdownLogged']
            if label in d3d11_menus:
                row['d3d11Renderer'] = 'MFG_PROXY_UI renderer registered api=d3d11' in log
                row['passed'] &= row['d3d11Renderer']
            if label in d3d11_routes:
                row['d3d11Route'] = d3d11_routes[label] in log
                row['passed'] &= row['d3d11Route']
            if label in engine_lines:
                row['engineLogged'] = all(text in log for text in engine_lines[label])
                row['passed'] &= row['engineLogged']
            if label in packed_lines:
                row['packedImports'] = all(text in log for text in packed_lines[label])
                row['passed'] &= row['packedImports']
            if label in d3d11_absent:
                row['d3d11Absent'] = not any(text in log for text in d3d11_absent[label])
                row['passed'] &= row['d3d11Absent']
            early_armed = 'MFG_PROXY_UI adapter-parent entry armed before the D3D11 device' in log
            if label in early_parent:
                row['earlyParentOnce'] = early_armed and log.count('MFG_PROXY_UI adapter-parent entry armed') == 1
                row['passed'] &= row['earlyParentOnce']
            elif early_armed:
                row['earlyParentUnexpected'] = True
                row['passed'] = False
            if label in deferred_boundary:
                # Exactly one decision, the expected one.
                decisions = log.count('MFG_PROXY_UI deferred factory imports ')
                row['deferredBoundary'] = decisions == 1 and f'MFG_PROXY_UI deferred factory imports {deferred_boundary[label]}' in log
                row['passed'] &= row['deferredBoundary']
            if label in no_interposer:
                # noslfactory.3: the menu factory's adapter armed the adapter-parent route (no device gateway).
                row['adapterParentFromMenuFactory'] = ('MFG_PROXY_UI adapter-parent entry armed from an adapter the menu'
                                                       ' factory gave the executable') in log
                row['passed'] &= row['adapterParentFromMenuFactory']
            if label in late_overlay:
                relay_lines = [line for line in log.splitlines() if 'MFG_PROXY_UI factory relay api=' in line]
                row['stackedVerdicts'] = all(any('forwarder=ScopedCallerFixture.dll' in line and verdict in line
                                                 for line in relay_lines) for verdict in stacked_verdicts)
                row['passed'] &= row['stackedVerdicts']
            if provider_hash:
                row['providerSHA256'] = provider_hash
                row['providerUnchanged'] = sha(args.provider) == provider_hash
                row['passed'] &= row['providerUnchanged']
            if probe_hash:
                row['probeWrapperPath'] = str(args.probe_wrapper)
                row['probeWrapperSHA256'] = probe_hash
                row['probeWrapperUnchanged'] = sha(args.probe_wrapper) == probe_hash
                row['passed'] &= row['probeWrapperUnchanged']
            with results_lock:
                rows.append(row)
                print(json.dumps(row), flush=True)
                (output/'results.json').write_text(json.dumps(rows, indent=2), encoding='utf-8')
                if not row['passed']:
                    failed.append(label)
            if not row['passed'] and not keep_going:
                raise SystemExit(f'Failed {label}: see {destination}')
            return row['passed']
        if run(name, command) and name == 'first-launch':
            # Same executable directory and persisted marker, new process.
            run('first-launch-restart', [command[0], 'startup-menu', str(candidate)])
    lanes = [case for case in cases if args.jobs > 1 and focus_of(case[0]) in ('standin', 'elsewhere')]
    if lanes:
        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            # list(): a lane's exception is raised here, not dropped.
            list(pool.map(lambda case: run_case(*case), lanes))
    # The rest one by one on a quiet machine: they take the real foreground, or are not known to be independent.
    for case in cases:
        if case not in lanes:
            run_case(*case)
    if failed:
        raise SystemExit(f'Failed {", ".join(failed)}: see {output}')
    for row in rows:
        for line in row.get('notChecked', []):
            print(f'{row["name"]}: {line}')
    print(f'COMPLETE cases={len(rows)} assertions={sum(row["assertions"] for row in rows)}'
          f' not_checked={sum(len(row.get("notChecked", [])) for row in rows)}')


if __name__ == '__main__':
    main()
