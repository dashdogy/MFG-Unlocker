#pragma once
// fromsoftfps.1 (was eldenfps.1-2): FromSoftware's engine runs its games at most at 60 fps, and in exclusive fullscreen
// Elden Ring sets the monitor to 60 Hz on every mode change. In any game of that engine (fromsoft_fps_policy.h
// HasEngineMarkers: Elden Ring, Sekiro, and Dark Souls III and Armored Core VI by the same pacer), this raises the
// frame limit, applies the speed fix where the game has one (Sekiro), and removes the 60 Hz lock where the game has
// it (Elden Ring). These are the changes EldenRingFpsUnlockAndMore and SekiroFpsUnlockAndMore make from outside the
// process. The mod runs there only offline: in Elden Ring without Easy Anti-Cheat.
// Settings, [FromSoftware] in RTX40MFG-UI.ini in MFG-Unlocker beside the game (read once, at the worker's start; [EldenRing] is read
// when [FromSoftware] does not say):
//   FpsUnlock=1        on (default) | 0: the game's own 60 fps limit and 60 Hz lock stay
//   FrameRateLimit=0   frames per second, 30 to 360; 0 (default): the primary display's refresh rate
// A thread of ours looks for the sites until the game's code can be read: Sekiro's is encrypted on disk (Steam's DRM)
// and decrypted at start. Each site must be found exactly once with its stock value, or nothing is changed, and the
// log says why (FROMSOFT_FPS lines). Where the game has the speed fix, the frame limit is never raised without it.
// eldenfps.2: as a backstop, the menu's swap chain proxy gives the display's rate to a 60 Hz or unspecified fullscreen
// mode the game passes to swap chain creation or ResizeTarget (FullscreenRefresh), and logs each fullscreen change.
namespace fromsoft_fps {
// Once per process, outside the loader lock, before the game creates its window. Does nothing outside the engine.
void Apply() noexcept;
// The display rate to give the game's exclusive fullscreen mode, in Hz; 0 outside the engine, with FpsUnlock off, or
// when the display offers nothing above 60 Hz.
unsigned FullscreenRefresh() noexcept;
}
