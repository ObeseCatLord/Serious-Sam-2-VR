#pragma once
#include <cstdint>
#include <windows.h>
namespace ss2vr::game::menus {
using HookInstaller = bool (*)(HMODULE, uint32_t, void *, void **);
bool initialize(HMODULE sam, HookInstaller install);
bool active();
uint32_t captureGeneration();
bool pointerAvailable();
// GetTickCount64 of the latest native menu input poll (0: never). Diagnostics: a
// native menu that is up while its poll does not run takes no command or pointer.
uint64_t lastPollMs();
// Queue one native menu system command (syscmdOk 0x0B, syscmdBack 0x0C, Left/
// Right/Up/Down 0x0D-0x10, F1/F2 0x15/0x16) for the next menu poll. No OS input,
// so it works without window focus. Returns false when no native menu is open.
bool queueCommand(int command);
// A movie (the title attract demo, Extras, in-level films) plays in front of the
// menus: the main menu stays current but its dispatcher does not run.
bool movieOnTop();
// A menu over a level in VR (the pause menu): the game is told the menu hides
// the world, so it draws the menu alone (over black, which the bridge keys out)
// while the headset keeps the last world frame behind it.
bool worldHidden();
// A menu that takes input is up (not a loading screen or a movie). Main thread.
bool interactiveMenu();
// The game's video options, or the page they open from, were opened in the menu now up.
bool videoOptionsUp();
// Co-op level films the last level change left waiting for the local player (main
// thread, after a simulation step): queued once that player is live in the new level.
void playPendingFilms();
// One of those films is showing over the live network level (or was queued a
// moment ago, or the last one ended under a second ago, so chained films hold).
// Main thread, once per frame.
bool levelFilmShowing();
} // namespace ss2vr::game::menus
