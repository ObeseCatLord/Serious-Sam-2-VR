#pragma once
#include <cstdint>
#include <windows.h>
// Menu backdrop: a live Floaterra behind the VR main menu (lab only for now:
// SS2VR_LAB_BACKDROP=1; SS2VR_LAB_BACKDROP_OBSERVE=1 logs the engine routines).
namespace ss2vr::game::backdrop {
using RvaInstaller = bool (*)(HMODULE, uint32_t, void *, void **);
using ExportInstaller = bool (*)(HMODULE, const char *, void *, void **);
// Installs nothing unless one of the lab switches is set (returns true then).
bool initializeObservers(HMODULE sam, HMODULE engine, RvaInstaller internal, ExportInstaller exported);
// Main thread, between frames (appForeground): arm, start, settle, watch the session.
void frame() noexcept;
// A backdrop session exists (its world is not the player's game).
bool active() noexcept;
// Engine settings the session changed (no player body), put back before cvars are saved.
void restoreCvars() noexcept;
} // namespace ss2vr::game::backdrop
