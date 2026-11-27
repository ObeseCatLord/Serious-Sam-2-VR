#pragma once
#include <cstdint>
#include <windows.h>
// Live world behind the VR main menu (Floaterra). M0: lab observers only.
namespace ss2vr::game::backdrop {
using RvaInstaller = bool (*)(HMODULE, uint32_t, void *, void **);
using ExportInstaller = bool (*)(HMODULE, const char *, void *, void **);
// Installs nothing unless SS2VR_LAB_BACKDROP_OBSERVE=1 (returns true then).
bool initializeObservers(HMODULE sam, HMODULE engine, RvaInstaller internal, ExportInstaller exported);
// Main thread, between frames (appForeground): arm, start, settle the session.
void frame() noexcept;
// A backdrop session exists (its world is not the player's game).
bool active() noexcept;
} // namespace ss2vr::game::backdrop
