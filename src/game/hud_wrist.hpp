#pragma once
// Wrist HUD ([HUD] Mode): which of the game's HUD elements is drawing, and
// so which watch-style wrist panel its draws belong to. The game's CHUD
// renders each element through its vtable (slot 0x28); the exported element
// vtables are patched to note the element around that call.
#include <windows.h>

namespace ss2vr::game::hud_wrist {

enum Side : int { Head = -1, Left = 0, Right = 1 };
// Patches the element vtables of Sam2Game (main thread, at attach).
bool install(HMODULE game, HMODULE engine) noexcept;
// Restores them (rollback).
void uninstall() noexcept;
// During an element's render: its side, index and class name; otherwise Head/-1/null.
int currentSide() noexcept;
int currentIndex() noexcept;
const char *currentElement() noexcept;
constexpr unsigned MaxElements = 32;
// [HUD] Mode (true: wrists), WristScale (metres per HUD canvas width) and
// WristOffsetCm (metres along the forearm, + toward the elbow).
void configure(bool wrists, float scale, float offset = 0) noexcept;
bool wrists() noexcept;
float scale() noexcept;
float offset() noexcept;
// The element's 2D vertex bounds bound since the last take (its positions in
// the engine's 2D space, from _gfxBindVertexArray); false when none.
bool takeBounds(float (&minimum)[3], float (&maximum)[3]) noexcept;
// Which wrist shows an ammo element: `hand` -1 the lone weapon's ammo, 0 the
// game's left-hand ammo, 1 its right-hand ammo; returns Left or Right (the
// physical hand holding that weapon). Set by the engine.
using AmmoSide = int (*)(int hand);
void setAmmoSide(AmmoSide resolver) noexcept;

} // namespace ss2vr::game::hud_wrist
