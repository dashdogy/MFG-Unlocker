#pragma once
// dunia.1 (V1.8.2): Dunia renders at the picked DLSS mode's size through its own resolution scale (dunia_policy.h says how it
// is told). Found by what the code and the values look like, never by an address or the game's version; what is not found
// leaves the game alone, with the reason in the log.
//
// What is written is what the engine's own setter writes, the scale the player saved excepted, so nothing of it reaches the
// game's settings file. dunia.3: then the engine's own update of its settings is called, which tells the renderer and the
// controller of the scene's size, on the game's main thread, where its options screen calls it (a WH_GETMESSAGE hook on that
// thread alone, as ue3_screen.h has it). No code is changed.
#include <Windows.h>

namespace scene_feed::dunia_screen
{
// Starts the search on a thread of its own, once a process (discovery.cpp, when the card names the engine).
void Start() noexcept;
// The scale was found and holds what it should.
bool Found() noexcept;
// The part of the output's width and height to render, or 0 for the player's own setting. Every frame: a change of the
// game's own is put back. `window`: the game's, whose thread is asked.
void Want(float scale, HWND window) noexcept;
// What the engine was last told, 0 for the player's own setting.
float Applied() noexcept;
}
