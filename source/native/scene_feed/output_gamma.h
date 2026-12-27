#pragma once
// gammaramp.1 (V1.8.2): a display's gamma controls while a chain of the mod's stands in for exclusive fullscreen.
//
// The game is told that it is in fullscreen, and its window is a borderless one (Chain::SetFullscreenState in live_bridge.cpp,
// EmulateFullscreen in overlay_dxgi_proxy.cpp). Windows gives a display's gamma controls to a chain in real fullscreen only:
// from any other IDXGIOutput::GetGammaControlCapabilities fails and writes nothing. Titanfall 2 asks because it is in fullscreen,
// does not look at the result, and counted the points of its curve from what was on its stack: it ran over the end of that and
// crashed at every launch in fullscreen (27 Dec 2026).
//
// So while a chain stands in, a call that Windows refuses is answered as it answers in fullscreen: the usual capabilities, a curve
// that is taken, and the same one back. What Windows answers itself is left alone. The curve is not shown: the window's picture
// goes through the desktop.
//
// hostgamma.1: beside OptiScaler the chain that stands in is OptiScaler's. It shows a DirectX 11 game's frames through a DirectX 12
// chain and tells the game that chain's fullscreen: Titanfall 2 crashed there at the same place in its code (an RX 6700, 23 Dec
// 2026). The mod does not see that chain before the game asks, nor when it leaves fullscreen. So eHost stands from the moment
// OptiScaler asks for a DirectX 11 game's frames until the process ends. That includes a game in a window, which is then told
// that its curve was taken.
struct IDXGIOutput;

namespace scene_feed::output_gamma
{
enum class Owner : unsigned { eBridge = 1, eProxy = 2, eHost = 4 };
// `on`: the owner's chain tells its game that it is in fullscreen. Called before the game can see it. `output`: any display of
// DXGI's, whose functions all displays share; null: one is looked up.
void StandIn(Owner owner, bool on, IDXGIOutput* output) noexcept;
}
