#pragma once
// respawn.1 (V1.8.2): Respawn's Source engine renders at the picked DLSS mode's size through its own viewport scale
// (respawn_policy.h says how it is told). Found by its name and what the values look like, never by an address or the game's
// version; what is not found leaves the game alone, with the reason in the log.
//
// One value of the engine's is touched, the one its own console command sets, and only in memory. The engine does not save it
// (it is no archived variable), and the player's own comes back when DLSS lets go. No code is changed.
namespace scene_feed::respawn_screen
{
// Starts the search on a thread of its own, once a process (discovery.cpp, when the card names the engine).
void Start() noexcept;
// The engine is this one, whatever was found of it.
bool Engine() noexcept;
// The scale was found, and the engine's own dynamic resolution, which would go over it, is off.
bool Found() noexcept;
// The part of the output's width and height to render, or 0 for the player's own setting. Every frame: a change of the
// game's own is put back, and takes effect with its next frame.
void Want(float scale) noexcept;
// What stands there of ours, 0 for the player's own setting.
float Applied() noexcept;
}
