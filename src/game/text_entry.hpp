#pragma once
#include <cstdint>
#include <windows.h>
// Server passwords and VR text entry (see text_entry.cpp).
namespace ss2vr::game::text_entry {
using ExportHook = bool (*)(HMODULE, const char *, void *, void **);
using InternalHook = bool (*)(HMODULE, uint32_t, void *, void **);
// Queues the hooks (engine attach, not on a dedicated server). Optional: when one
// is missing the feature stays off and the game behaves as without it.
void initialize(HMODULE sam, HMODULE engine, HMODULE core, ExportHook hook, InternalHook internalHook);
// [Menu] VrKeyboard and SavePasswords.
void configure(int vrKeyboard, bool savePasswords);
// Main thread, every input poll (menus.cpp), with or without a headset.
void poll();
// CClientInterface::Connect (bridge.cpp), after the join target's globals are set.
void beforeConnect();
// inpUsingGamepad() asked by the focused text gadget's step (Sam2Game 1AFBD3):
// whether it shows the game's own key grid (laser/D-pad typing) in VR.
bool nativeGridWanted();
} // namespace ss2vr::game::text_entry
