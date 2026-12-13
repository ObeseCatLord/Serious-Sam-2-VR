#include "backdrop.hpp"
#include "game.hpp"
#include "menu.hpp"
#include "multiplayer.hpp"
#include "native_memory.hpp"
#include <atomic>
#include <cstdint>
#include <cstdio>

// Menu backdrop: a live Floaterra (5_6_SkyIslands) behind the VR main menu.
// Lab only for now (SS2VR_LAB_BACKDROP=1): at the idle main menu a local game of
// Floaterra is started without a loading screen, its player is placed at a
// vantage with its tracking origin taken, and the world is left frozen behind
// the menu (rendered as behind a pause menu). The session is not a game:
// the main menu stays the main menu, and nothing of the player's progress is
// written (chapter start/finish, stats, achievements, favorite chapter, saved
// games; the profile's stored level status, the source of Continue, is never
// visible to the session's boot code). Any game start, load or join stops it.
// SS2VR_LAB_BACKDROP_OBSERVE=1 logs the engine routines involved (lab M0).
// Sam2Game RVAs and conventions (fingerprinted build 2.224.00:747079, epilogues checked):
//   0x25d60 local start   __thiscall(game, const char *)  ret 4
//   0x24490 stop game     __thiscall(game)                ret
//   0x21700 close menus + queue CMSLoading  __thiscall(game)  ret
//   0x1fba0 simulation started?  __thiscall(game) -> int   ret
//   0x221280 save profile cdecl(profile, int)
//   0x220d90 write Profile.dat  cdecl(profile, int)
//   0x22e40 save game     __thiscall(game, const char *)  ret 4
//   0xe5c40 stats/achievements set  __thiscall(this)      ret
//   0x222d20 active profile  cdecl() -> profile
namespace ss2vr::game::backdrop {
namespace {
uintptr_t sam = 0, samEnd = 0;
uint64_t started = 0;
std::atomic<unsigned> lines{0};
using GetProfile = void *(__cdecl *)();
GetProfile activeProfile = nullptr;
// State (main thread: frame() from the foreground hook; stop, pause and start run there too).
enum class State { Off, Loading, Settling, Live, Failed };
std::atomic<State> state{State::Off};
std::atomic<bool> enabled{false}; // [Menu] Backdrop or the lab switch
bool hooksReady = false, labForced = false;
void **gameGlobal = nullptr;    // Sam2Game+0x403350: the game object
uintptr_t mainMenuVtable = 0;   // CMainMenu's vftable (export): the root main menu is current
bool starting = false;          // Inside the backdrop's own local start (its first stop is ours)
int *noPuppets = nullptr;       // ren_bNoPuppets (Engine, not persisted): no player body in the backdrop
int savedNoPuppets = 0;
bool puppetsHidden = false;
// men_bAttractMode (Sam2Game+0x3fdfe0, int, persisted: cvar table entry flags 6):
// the idle main menu's attract film would cover the backdrop (Floaterra replaces it).
int *attractMode = nullptr;
int savedAttract = 0;
bool attractOff = false;
uint64_t idleSince = 0, stateSince = 0, sessionSince = 0, activeSince = 0, viewLostSince = 0;
unsigned recoveries = 0;
float pose[4]{140.5f, 96.f, -442.8f, 0.f}; // Vantage: island rim over the chain (lab V1033).
const char *const World = "Content/SeriousSam2/Levels/05_Ellenier/5_6_SkyIslands/5_6_SkyIslands.wld";
constexpr uint64_t LoadDeadlineMs = 60000, ViewLostMs = 2000;
using ThisSim = void(__fastcall *)(void *, void *);
ThisSim unblockWorldStart = nullptr;
int(__cdecl *simIsLoading)() = nullptr;
void *(__cdecl *simAddNewSimulation)() = nullptr;
void(__cdecl *simSetCurrent)(void *) = nullptr;
// The profile's stored level status while it is hidden from the session's boot code.
void **detachedSlot = nullptr;
void *detachedStatus = nullptr;

bool session() noexcept { const State v = state.load(); return v == State::Loading || v == State::Settling || v == State::Live; }
const char *name(State v) {
    switch (v) { case State::Off: return "off"; case State::Loading: return "loading"; case State::Settling: return "settling";
                 case State::Live: return "live"; default: return "failed"; }
}
void setState(State v, const char *why) {
    log("Backdrop %s -> %s (%s) t=%llums", name(state.load()), name(v), why, static_cast<unsigned long long>(GetTickCount64() - stateSince));
    state = v;
    stateSince = GetTickCount64();
    activeSince = viewLostSince = 0;
}
void hidePuppets(bool hide) {
    if (noPuppets && hide != puppetsHidden) {
        if (hide) { savedNoPuppets = *noPuppets; *noPuppets = 1; } else *noPuppets = savedNoPuppets;
        puppetsHidden = hide;
    }
    if (attractMode && hide != attractOff) {
        if (hide) { savedAttract = *attractMode; *attractMode = 0; } else *attractMode = savedAttract;
        attractOff = hide;
    }
}
// Continue: the profile's stored level status (profile+0x84) is hidden while the
// session's start code runs (0x25d60 deletes it when a level is named;
// PrepareChapterToStart boots from it) and attached again right after.
void detach(void *profile) {
    if (detachedSlot || !profile || !readableMemory(static_cast<char *>(profile) + 0x84, 4, true)) return;
    detachedSlot = reinterpret_cast<void **>(static_cast<char *>(profile) + 0x84);
    detachedStatus = *detachedSlot;
    *detachedSlot = nullptr;
}
void reattach() {
    if (!detachedSlot) return;
    *detachedSlot = detachedStatus;
    detachedSlot = nullptr;
    detachedStatus = nullptr;
}

using ThisVoid = void(__fastcall *)(void *, void *);
using ThisInt = int(__fastcall *)(void *, void *);
using ThisStr = int(__fastcall *)(void *, void *, const char *);
using ThisArgInt = void(__fastcall *)(void *, void *, int);
using ThisArgStr = void(__fastcall *)(void *, void *, const char *);
using ThisArgStrLL = void(__fastcall *)(void *, void *, const char *, long, long);
using ThisArgPtr = int(__fastcall *)(void *, void *, void *);
using CdeclProfile = int(__cdecl *)(void *, int);

ThisStr oLocalStart = nullptr, oSaveGame = nullptr;
ThisVoid oStop = nullptr, oCloseMenus = nullptr, oStats = nullptr, oMarkFinished = nullptr, oFavorite = nullptr;
ThisVoid oLocalPause = nullptr, oLocalUnPause = nullptr;
ThisInt oSimStarted = nullptr;
ThisArgInt oMarkStarted = nullptr;
ThisArgStr oAward = nullptr;
ThisArgStrLL oProgress = nullptr;
ThisArgPtr oPrepareChapter = nullptr;
CdeclProfile oSaveProfile = nullptr, oWriteProfile = nullptr;

uint32_t callerRva(void *address) {
    const auto a = reinterpret_cast<uintptr_t>(address);
    return a >= sam && a < samEnd ? uint32_t(a - sam) : 0;
}
void *continueSlot(void *profile) {
    if (!profile || !readableMemory(static_cast<char *>(profile) + 0x84, 4)) return nullptr;
    return *reinterpret_cast<void **>(static_cast<char *>(profile) + 0x84);
}
void note(const char *what, void *caller, const char *detail = "") {
    if (lines.fetch_add(1, std::memory_order_relaxed) >= 400) return;
    void *profile = activeProfile ? activeProfile() : nullptr;
    log("Backdrop observe %s t=%llums caller=Sam2Game+%x%s profile=%p profile84=%p player=%08x level=%d %s", what,
        static_cast<unsigned long long>(GetTickCount64() - started), callerRva(caller),
        callerRva(caller) ? "" : "(other)", profile, continueSlot(profile), livePlayerHandle(), int(levelActive()), detail);
}
// The session ended (any stop, or ours): settings it changed are restored.
void ended(const char *why, bool failed) {
    hidePuppets(false);
    reattach();
    idleSince = 0;
    recoveries = 0;
    setState(failed ? State::Failed : State::Off, why);
}

int __fastcall localStart(void *game, void *edx, const char *world) {
    char detail[300];
    std::snprintf(detail, sizeof detail, "world=\"%s\"", world && readableMemory(world, 1) ? world : "?");
    note("local start enter", __builtin_return_address(0), detail);
    const int r = oLocalStart(game, edx, world);
    note("local start exit", __builtin_return_address(0));
    return r;
}
void __fastcall stopGame(void *game, void *edx) {
    note("stop game enter", __builtin_return_address(0));
    if (session() && !starting) {
        // A stop while the world still loads waits for the loader (stopping a
        // world mid-load is not known to be safe); a short hitch at most.
        if (state.load() == State::Loading && simIsLoading)
            for (int i = 0; i < 5000 && simIsLoading(); ++i) Sleep(1);
        ended("game stopped", false);
    }
    hidePuppets(false); // Never left on for a real game.
    oStop(game, edx);
    note("stop game exit", __builtin_return_address(0));
}
void __fastcall closeMenus(void *game, void *edx) {
    note("close menus + loading", __builtin_return_address(0));
    if (session()) return; // The backdrop's level start keeps the main menu open (no CMSLoading).
    oCloseMenus(game, edx);
}
int __fastcall simStarted(void *game, void *edx) {
    const int r = session() ? 0 : oSimStarted(game, edx); // The backdrop is not a game: the main menu.
    char detail[32];
    std::snprintf(detail, sizeof detail, "result=%d", r);
    note("simulation started? (default menu)", __builtin_return_address(0), detail);
    return r;
}
int __fastcall prepareChapter(void *self, void *edx, void *chapter) {
    // The session must not boot from (or into) the player's Continue status.
    const bool hide = session();
    if (hide) detach(activeProfile ? activeProfile() : nullptr);
    note(hide ? "PrepareChapterToStart (Continue hidden)" : "PrepareChapterToStart", __builtin_return_address(0));
    const int r = oPrepareChapter(self, edx, chapter);
    if (hide) reattach();
    return r;
}
int __cdecl saveProfile(void *profile, int flag) {
    char detail[64];
    std::snprintf(detail, sizeof detail, "arg profile=%p flag=%d", profile, flag);
    note("save profile", __builtin_return_address(0), detail);
    return oSaveProfile(profile, flag);
}
int __cdecl writeProfile(void *profile, int flag) {
    char detail[64];
    std::snprintf(detail, sizeof detail, "arg profile=%p flag=%d", profile, flag);
    note(session() ? "write Profile.dat during backdrop" : "write Profile.dat", __builtin_return_address(0), detail);
    // Written with the player's Continue status attached, even inside a start.
    void **slot = detachedSlot;
    void *hidden = detachedStatus;
    if (slot) *slot = hidden;
    const int r = oWriteProfile(profile, flag);
    if (slot) *slot = nullptr;
    return r;
}
int __fastcall saveGame(void *game, void *edx, const char *file) {
    char detail[300];
    std::snprintf(detail, sizeof detail, "file=\"%s\"", file && readableMemory(file, 1) ? file : "?");
    note(session() ? "save game REFUSED (backdrop)" : "save game", __builtin_return_address(0), detail);
    return session() ? 0 : oSaveGame(game, edx, file);
}
void __fastcall stats(void *self, void *edx) {
    note(session() ? "stats set SUPPRESSED (backdrop)" : "stats/achievements set", __builtin_return_address(0));
    if (!session()) oStats(self, edx);
}
void __fastcall markStarted(void *self, void *edx, int flag) {
    char detail[32];
    std::snprintf(detail, sizeof detail, "flag=%d", flag);
    note(session() ? "chapter MarkStarted SUPPRESSED (backdrop)" : "chapter MarkStarted", __builtin_return_address(0), detail);
    if (!session()) oMarkStarted(self, edx, flag);
}
void __fastcall markFinished(void *self, void *edx) {
    note(session() ? "chapter MarkFinished SUPPRESSED (backdrop)" : "chapter MarkFinished", __builtin_return_address(0));
    if (!session()) oMarkFinished(self, edx);
}
void __fastcall favorite(void *self, void *edx) {
    note(session() ? "StoreFavoriteChapter SUPPRESSED (backdrop)" : "StoreFavoriteChapter", __builtin_return_address(0));
    if (!session()) oFavorite(self, edx);
}
void __fastcall award(void *self, void *edx, const char *name) {
    note(session() ? "AwardAchievement SUPPRESSED (backdrop)" : "AwardAchievement", __builtin_return_address(0),
         name && readableMemory(name, 1) ? name : "?");
    if (!session()) oAward(self, edx, name);
}
void __fastcall progress(void *self, void *edx, const char *name, long value, long maximum) {
    note(session() ? "SetAchievementProgress SUPPRESSED (backdrop)" : "SetAchievementProgress", __builtin_return_address(0),
         name && readableMemory(name, 1) ? name : "?");
    if (!session()) oProgress(self, edx, name, value, maximum);
}
// Pause state per frame: logged on change only, with the first local puppet.
std::atomic<int> paused{-1};
std::atomic<uint32_t> lastPlayer{0};
void pauseState(int state, void *caller) {
    const uint32_t player = livePlayerHandle();
    if (paused.exchange(state) != state || lastPlayer.exchange(player) != player)
        note(state ? "LocalPause (state change)" : "LocalUnPause (state change)", caller);
}
void __fastcall localPause(void *sim, void *edx) {
    pauseState(1, __builtin_return_address(0));
    // The menu is up, so the frame update pauses every frame: the backdrop's world
    // must step until its player stands at the vantage (then it is left frozen).
    const State v = state.load();
    if (v == State::Loading || v == State::Settling) { oLocalUnPause(sim, edx); return; }
    oLocalPause(sim, edx);
}
void __fastcall localUnPause(void *sim, void *edx) {
    pauseState(0, __builtin_return_address(0));
    oLocalUnPause(sim, edx);
}
void *simulationOf(void *game) {
    return readableMemory(static_cast<char *>(game) + 8, 4) ? *reinterpret_cast<void **>(static_cast<char *>(game) + 8) : nullptr;
}
// Our own end of a session (failure, lost view): stopped while still guarded,
// then the front end's empty simulation restored as the game's own callers do.
void tearDown(void *game, const char *why) {
    log("Backdrop tear-down: %s", why);
    if (state.load() == State::Loading && simIsLoading)
        for (int i = 0; i < 5000 && simIsLoading(); ++i) Sleep(1);
    starting = true; // Our stop: the stop hook leaves the state to us.
    oStop(game, nullptr);
    starting = false;
    if (!simulationOf(game) && simAddNewSimulation && simSetCurrent) {
        void *sim = simAddNewSimulation();
        *reinterpret_cast<void **>(static_cast<char *>(game) + 8) = sim;
        simSetCurrent(sim);
    }
    ended(why, true);
}
bool rootMainMenu() {
    const uintptr_t menu = sam ? *reinterpret_cast<uintptr_t *>(sam + 0x40a270) : 0;
    return menu && mainMenuVtable && readableMemory(reinterpret_cast<void *>(menu), 4) &&
           *reinterpret_cast<uintptr_t *>(menu) == mainMenuVtable;
}
void startSession(void *game) {
    void *profile = activeProfile ? activeProfile() : nullptr;
    if (!profile || !readableMemory(static_cast<char *>(profile) + 0x84, 4, true)) { ended("no active profile", true); return; }
    detach(profile);
    hidePuppets(true); // No attract film and no player body from the start of the session.
    sessionSince = GetTickCount64();
    setState(State::Loading, "start");
    log("Backdrop start world=%s profile=%p profile84=%p", World, profile, detachedStatus);
    starting = true;
    oLocalStart(game, nullptr, World);
    starting = false;
    reattach();
    log("Backdrop local start returned; profile84 restored=%p", continueSlot(profile));
}
} // namespace

void frame() noexcept {
    if (!gameGlobal) return;
    void *game = *gameGlobal;
    if (!game) return;
    if (!enabled.load()) {
        // Turned off (VR options): a running session ends now, the menu over black.
        if (session()) { tearDown(game, "turned off"); setState(State::Off, "turned off"); }
        return;
    }
    {
        // Lab (SS2VR_LAB_BACKDROP_NEWGAME=<world>): the new-game start (the difficulty
        // screen's Proceed calls 0x25d60 with the level) issued over the backdrop
        // once Temp/SS2VR/newgame-request exists.
        static char newGame[260] = {};
        static const bool wanted = GetEnvironmentVariableA("SS2VR_LAB_BACKDROP_NEWGAME", newGame, sizeof newGame) > 0;
        if (wanted && GetFileAttributesA("Temp\\SS2VR\\newgame-request") != INVALID_FILE_ATTRIBUTES) {
            DeleteFileA("Temp\\SS2VR\\newgame-request");
            log("Lab new game of %s over the menu backdrop (state %s)", newGame, name(state.load()));
            localStart(game, nullptr, newGame);
            return;
        }
    }
    const uint64_t now = GetTickCount64();
    const State v = state.load();
    if (v == State::Failed) return; // Once per process: the menu over black as before.
    if (v == State::Off) {
        const bool idle = vrInputLive() && menus::interactiveMenu() && !menus::movieOnTop() && rootMainMenu() &&
                          !multiplayer::server() && !multiplayer::remoteClient() && !levelActive() && !livePlayerHandle() &&
                          oSimStarted && !oSimStarted(game, nullptr) && !(simIsLoading && simIsLoading()) && activeProfile &&
                          activeProfile();
        if (!idle) { idleSince = 0; return; }
        if (!idleSince) idleSince = now;
        if (now - idleSince >= 1000) startSession(game);
        return;
    }
    if (v == State::Loading || v == State::Settling) {
        if (void *sim = simulationOf(game); sim && unblockWorldStart) unblockWorldStart(sim, nullptr); // The loading screen's OK.
        if (now - sessionSince > LoadDeadlineMs) { tearDown(game, "not settled within 60 s"); return; }
    }
    if (v == State::Loading && livePlayerHandle()) {
        // Retried each frame until the engine takes it (the spawn point is a black hall).
        if (teleportLocalPlayer(pose[0], pose[1], pose[2], pose[3])) {
            log("Backdrop player %08x at the vantage %.1f,%.1f,%.1f heading %.2f", livePlayerHandle(), pose[0], pose[1], pose[2], pose[3]);
            hidePuppets(true);
            setState(State::Settling, "player placed");
        }
    } else if (v == State::Settling) {
        // The teleport hands the mod a new rider state (its snapshot restarts): the
        // world keeps stepping until the player's tracking origin is taken again
        // (levelActive) and has held for 1.5 s; only then is it left frozen.
        if (!levelActive()) activeSince = 0;
        else if (!activeSince) activeSince = now;
        if (activeSince && now - activeSince >= 1500) setState(State::Live, "settled (frozen)");
    } else if (v == State::Live) {
        // A frozen world takes no new tracking origin: a host restart, VR session
        // change or recenter loses the view. While VR input is live (focused, head
        // valid) the world steps again until the origin is retaken (at most every
        // 5 s); while it is not (an overlay has focus, headset off) it just waits.
        // A film in front (Extras, a movie the player started) shows instead: no loss.
        const bool view = (levelActive() && menuViewFrame()) || menus::movieOnTop();
        // Single-frame misses are normal (a rig update in flight): log a loss only
        // once it has lasted 250 ms, once per episode, and count the brief ones.
        static bool lossLogged = false;
        static uint32_t briefLosses = 0;
        if (view) {
            if (viewLostSince && !lossLogged) ++briefLosses;
            viewLostSince = 0;
            lossLogged = false;
        } else if (!viewLostSince) viewLostSince = now;
        else if (!lossLogged && now - viewLostSince >= 250) {
            lossLogged = true;
            log("Backdrop view lost: vrInput=%d level=%d misses=0x%x (brief losses so far %u)", int(vrInputLive()), int(levelActive()), menuViewMisses(), briefLosses);
        }
        static uint64_t lastRecovery = 0;
        if (viewLostSince && vrInputLive() && now - viewLostSince >= ViewLostMs && now - lastRecovery >= 5000) {
            lastRecovery = now;
            ++recoveries;
            sessionSince = now;
            setState(State::Settling, "view lost: settling again");
        }
    }
}
bool active() noexcept { return session(); }
void restoreCvars() noexcept { hidePuppets(false); }
void setEnabled(bool on) noexcept {
    on = hooksReady && (on || labForced);
    if (enabled.exchange(on) == on) return;
    log("Backdrop %s", on ? "enabled" : "disabled");
}

bool initializeObservers(HMODULE samModule, HMODULE engine, RvaInstaller internal, ExportInstaller exported) {
    // Installed for every VR player (the VR options can turn it on at any time);
    // with the setting off every hook passes straight through.
    wchar_t v[2]{}, b[2]{};
    labForced = GetEnvironmentVariableW(L"SS2VR_LAB_BACKDROP", b, 2) == 1 && b[0] == L'1';
    const bool observe = GetEnvironmentVariableW(L"SS2VR_LAB_BACKDROP_OBSERVE", v, 2) == 1 && v[0] == L'1';
    if (!observe) lines = 400; // Without the observer log: only the backdrop's own lines.
    {
        wchar_t p[96]{};
        if (GetEnvironmentVariableW(L"SS2VR_LAB_BACKDROP_POSE", p, 96))
            swscanf(p, L"%f,%f,%f,%f", &pose[0], &pose[1], &pose[2], &pose[3]);
    }
    sam = reinterpret_cast<uintptr_t>(samModule);
    const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(sam);
    samEnd = sam + reinterpret_cast<const IMAGE_NT_HEADERS *>(sam + dos->e_lfanew)->OptionalHeader.SizeOfImage;
    started = GetTickCount64();
    activeProfile = reinterpret_cast<GetProfile>(sam + 0x222d20);
    gameGlobal = reinterpret_cast<void **>(sam + 0x403350);
    mainMenuVtable = reinterpret_cast<uintptr_t>(GetProcAddress(samModule, "??_7CMainMenu@SeriousEngine@@6B@"));
    const auto proc = [](HMODULE m, const char *name) { return reinterpret_cast<void *>(GetProcAddress(m, name)); };
    noPuppets = static_cast<int *>(proc(engine, "?ren_bNoPuppets@SeriousEngine@@3HA"));
    attractMode = reinterpret_cast<int *>(sam + 0x3fdfe0);
    unblockWorldStart = reinterpret_cast<ThisSim>(proc(engine, "?UnblockWorldStart@CSimulation@SeriousEngine@@QAEXXZ"));
    simIsLoading = reinterpret_cast<int(__cdecl *)()>(proc(engine, "?simIsLoading@SeriousEngine@@YAHXZ"));
    simAddNewSimulation = reinterpret_cast<void *(__cdecl *)()>(proc(engine, "?simAddNewSimulation@SeriousEngine@@YAPAVCSimulation@1@XZ"));
    simSetCurrent = reinterpret_cast<void(__cdecl *)(void *)>(proc(engine, "?simSetCurrent@SeriousEngine@@YAXPAVCSimulation@1@@Z"));
    bool ok = internal(samModule, 0x25d60, reinterpret_cast<void *>(localStart), reinterpret_cast<void **>(&oLocalStart)) &&
              internal(samModule, 0x24490, reinterpret_cast<void *>(stopGame), reinterpret_cast<void **>(&oStop)) &&
              internal(samModule, 0x21700, reinterpret_cast<void *>(closeMenus), reinterpret_cast<void **>(&oCloseMenus)) &&
              internal(samModule, 0x1fba0, reinterpret_cast<void *>(simStarted), reinterpret_cast<void **>(&oSimStarted)) &&
              internal(samModule, 0x221280, reinterpret_cast<void *>(saveProfile), reinterpret_cast<void **>(&oSaveProfile)) &&
              internal(samModule, 0x220d90, reinterpret_cast<void *>(writeProfile), reinterpret_cast<void **>(&oWriteProfile)) &&
              internal(samModule, 0x22e40, reinterpret_cast<void *>(saveGame), reinterpret_cast<void **>(&oSaveGame)) &&
              internal(samModule, 0xe5c40, reinterpret_cast<void *>(stats), reinterpret_cast<void **>(&oStats)) &&
              exported(samModule, "?PrepareChapterToStart@CWorldInfoEntity@SeriousEngine@@QAE?AW4ChapterBootType@2@AAPAVCChapterInfoEntity@2@@Z",
                       reinterpret_cast<void *>(prepareChapter), reinterpret_cast<void **>(&oPrepareChapter)) &&
              exported(samModule, "?MarkStarted@CChapterInfoEntity@SeriousEngine@@UAEXH@Z", reinterpret_cast<void *>(markStarted),
                       reinterpret_cast<void **>(&oMarkStarted)) &&
              exported(samModule, "?MarkFinished@CChapterInfoEntity@SeriousEngine@@UAEXXZ", reinterpret_cast<void *>(markFinished),
                       reinterpret_cast<void **>(&oMarkFinished)) &&
              exported(samModule, "?StoreFavoriteChapter@CWorldInfoEntity@SeriousEngine@@UAEXXZ", reinterpret_cast<void *>(favorite),
                       reinterpret_cast<void **>(&oFavorite)) &&
              exported(samModule, "?AwardAchievement@CGameInfoEntity@SeriousEngine@@QAEXPBD@Z", reinterpret_cast<void *>(award),
                       reinterpret_cast<void **>(&oAward)) &&
              exported(samModule, "?SetAchievementProgress@CGameInfoEntity@SeriousEngine@@QAEXPBDJJ@Z", reinterpret_cast<void *>(progress),
                       reinterpret_cast<void **>(&oProgress)) &&
              exported(engine, "?LocalPause@CSimulation@SeriousEngine@@QAEXXZ", reinterpret_cast<void *>(localPause),
                       reinterpret_cast<void **>(&oLocalPause)) &&
              exported(engine, "?LocalUnPause@CSimulation@SeriousEngine@@QAEXXZ", reinterpret_cast<void *>(localUnPause),
                       reinterpret_cast<void **>(&oLocalUnPause));
    hooksReady = ok && unblockWorldStart && mainMenuVtable && simAddNewSimulation && simSetCurrent && simIsLoading && noPuppets;
    enabled = hooksReady && labForced;
    log("Backdrop hooks installed=%d ready=%d observe=%d lab=%d mainMenuVtable=%08x pose=%.1f,%.1f,%.1f,%.2f", int(ok), int(hooksReady),
        int(observe), int(labForced), unsigned(mainMenuVtable), pose[0], pose[1], pose[2], pose[3]);
    return ok;
}
} // namespace ss2vr::game::backdrop
