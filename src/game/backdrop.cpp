#include "backdrop.hpp"
#include "game.hpp"
#include "menu.hpp"
#include "multiplayer.hpp"
#include "native_memory.hpp"
#include <atomic>
#include <cstdint>
#include <cstdio>

// Menu backdrop (a live Floaterra behind the VR main menu). M1 (lab only,
// SS2VR_LAB_BACKDROP=1): a frozen Floaterra session started at the idle menu,
// kept under the main menu, with progression writes suppressed. M0:
// observers only. With SS2VR_LAB_BACKDROP_OBSERVE=1 the engine routines the
// backdrop will depend on are hooked and logged (caller, time, the active
// profile's stored level status at profile+0x84, the source of "Continue"),
// so the design rests on observed order and data rather than static reading.
// Nothing is changed: every hook calls its original with the same arguments.
// Sam2Game RVAs and conventions (fingerprinted build 2.224.00:747079):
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
// M1 state (main thread). Session = the backdrop's own Floaterra game.
enum class State { Off, Loading, Settling, Live, Failed };
std::atomic<State> state{State::Off};
bool enabled = false;           // SS2VR_LAB_BACKDROP=1 (lab only until M3)
void **gameGlobal = nullptr;    // Sam2Game+0x403350: the game object
int *skipMovies = nullptr;      // sam_bSkipMovies (Sam2Game+0x40334c, int)
int savedSkipMovies = 0;
bool skipForced = false;
bool starting = false;
int *noPuppets = nullptr;       // ren_bNoPuppets (Engine): no player body or weapons in the backdrop
int savedNoPuppets = 0;
bool puppetsHidden = false;          // Inside the backdrop's own local start (its first stop is ours).
uint64_t idleSince = 0, stateSince = 0;
unsigned settleFrames = 0;
float pose[4]{140.5f, 96.f, -442.8f, 0.f}; // Vantage: island rim over the chain (lab V1033).
const char *const World = "Content/SeriousSam2/Levels/05_Ellenier/5_6_SkyIslands/5_6_SkyIslands.wld";
using ThisSim = void(__fastcall *)(void *, void *);
ThisSim unblockWorldStart = nullptr;
bool session() noexcept { const State v = state.load(); return v == State::Loading || v == State::Settling || v == State::Live; }
const char *name(State v) {
    switch (v) { case State::Off: return "off"; case State::Loading: return "loading"; case State::Settling: return "settling";
                 case State::Live: return "live"; default: return "failed"; }
}
void setState(State v, const char *why) {
    log("Backdrop %s -> %s (%s) t=%llums", name(state.load()), name(v), why, static_cast<unsigned long long>(GetTickCount64() - stateSince));
    state = v;
    stateSince = GetTickCount64();
}
void restoreSkipMovies() {
    if (skipForced && skipMovies) *skipMovies = savedSkipMovies;
    skipForced = false;
}
void hidePuppets(bool hide) {
    if (!noPuppets || hide == puppetsHidden) return;
    if (hide) { savedNoPuppets = *noPuppets; *noPuppets = 1; } else *noPuppets = savedNoPuppets;
    puppetsHidden = hide;
}

using ThisVoid = void(__fastcall *)(void *, void *);
using ThisInt = int(__fastcall *)(void *, void *);
using ThisStr = int(__fastcall *)(void *, void *, const char *);
using ThisArgInt = void(__fastcall *)(void *, void *, int);
using ThisArgStr = void(__fastcall *)(void *, void *, const char *);
using ThisArgStrLL = void(__fastcall *)(void *, void *, const char *, long, long);
using CdeclProfile = int(__cdecl *)(void *, int);

ThisStr oLocalStart = nullptr, oSaveGame = nullptr;
ThisVoid oStop = nullptr, oCloseMenus = nullptr, oStats = nullptr, oMarkFinished = nullptr, oFavorite = nullptr;
ThisVoid oLocalPause = nullptr, oLocalUnPause = nullptr;
ThisInt oSimStarted = nullptr;
ThisArgInt oMarkStarted = nullptr;
ThisArgStr oAward = nullptr;
ThisArgStrLL oProgress = nullptr;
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
        restoreSkipMovies();
        hidePuppets(false);
        setState(State::Off, "game stopped");
        idleSince = 0;
    }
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
int __cdecl saveProfile(void *profile, int flag) {
    char detail[64];
    std::snprintf(detail, sizeof detail, "arg profile=%p flag=%d", profile, flag);
    note("save profile", __builtin_return_address(0), detail);
    return oSaveProfile(profile, flag);
}
int __cdecl writeProfile(void *profile, int flag) {
    char detail[64];
    std::snprintf(detail, sizeof detail, "arg profile=%p flag=%d", profile, flag);
    note(session() ? "write Profile.dat DURING BACKDROP (allowed, M1)" : "write Profile.dat", __builtin_return_address(0), detail);
    return oWriteProfile(profile, flag);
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
void startSession(void *game) {
    void *profile = activeProfile ? activeProfile() : nullptr;
    if (!profile || !readableMemory(static_cast<char *>(profile) + 0x84, 4, true)) { setState(State::Failed, "no active profile"); return; }
    // Continue: the local start deletes the profile's stored level status when a
    // level is named; detached for the call and attached again right after.
    void **slot = reinterpret_cast<void **>(static_cast<char *>(profile) + 0x84);
    void *continueStatus = *slot;
    *slot = nullptr;
    if (skipMovies && !skipForced) { savedSkipMovies = *skipMovies; *skipMovies = 1; skipForced = true; }
    setState(State::Loading, "start");
    log("Backdrop start world=%s profile=%p profile84=%p", World, profile, continueStatus);
    starting = true;
    oLocalStart(game, nullptr, World);
    starting = false;
    *slot = continueStatus;
    log("Backdrop local start returned; profile84 restored=%p", *slot);
}
} // namespace

void frame() noexcept {
    if (!enabled || !gameGlobal) return;
    void *game = *gameGlobal;
    if (!game) return;
    const uint64_t now = GetTickCount64();
    const State v = state.load();
    if (v == State::Off) {
        const bool idle = vrInputLive() && menus::interactiveMenu() && !menus::movieOnTop() && !multiplayer::server() &&
                          !multiplayer::remoteClient() && !levelActive() && !livePlayerHandle() && oSimStarted &&
                          !oSimStarted(game, nullptr) && activeProfile && activeProfile();
        if (!idle) { idleSince = 0; return; }
        if (!idleSince) idleSince = now;
        if (now - idleSince >= 1000) startSession(game);
        return;
    }
    if (v == State::Loading || v == State::Settling) {
        void *sim = readableMemory(static_cast<char *>(game) + 8, 4) ? *reinterpret_cast<void **>(static_cast<char *>(game) + 8) : nullptr;
        if (sim && unblockWorldStart) unblockWorldStart(sim, nullptr); // What the loading screen's OK does.
        if (now - stateSince > 20000) { setState(State::Failed, "no player within 20 s"); return; }
    }
    if (v == State::Loading && livePlayerHandle()) {
        const bool moved = teleportLocalPlayer(pose[0], pose[1], pose[2], pose[3]);
        log("Backdrop player %08x at the vantage %.1f,%.1f,%.1f heading %.2f teleport=%d", livePlayerHandle(), pose[0], pose[1], pose[2],
            pose[3], int(moved));
        settleFrames = 0;
        hidePuppets(true);
        setState(State::Settling, "player");
    } else if (v == State::Settling) {
        // The teleport hands the mod a new rider state (its snapshot restarts): the
        // world keeps stepping until the player's tracking origin is taken again
        // (levelActive) and has held for 1.5 s; only then is it left frozen.
        static uint64_t activeSince = 0;
        if (!levelActive()) activeSince = 0;
        else if (!activeSince) activeSince = now;
        if (activeSince && now - activeSince >= 1500) {
            activeSince = 0;
            restoreSkipMovies();
            setState(State::Live, "settled (frozen)");
        }
    }
}
bool active() noexcept { return session(); }

bool initializeObservers(HMODULE samModule, HMODULE engine, RvaInstaller internal, ExportInstaller exported) {
    wchar_t v[2]{}, b[2]{};
    enabled = GetEnvironmentVariableW(L"SS2VR_LAB_BACKDROP", b, 2) == 1 && b[0] == L'1';
    const bool observe = GetEnvironmentVariableW(L"SS2VR_LAB_BACKDROP_OBSERVE", v, 2) == 1 && v[0] == L'1';
    if (!observe && !enabled) return true;
    if (!observe) lines = 400; // Backdrop without the observer log: only its own lines.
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
    skipMovies = reinterpret_cast<int *>(sam + 0x40334c);
    noPuppets = reinterpret_cast<int *>(GetProcAddress(engine, "?ren_bNoPuppets@SeriousEngine@@3HA"));
    unblockWorldStart = reinterpret_cast<ThisSim>(reinterpret_cast<void *>(GetProcAddress(engine, "?UnblockWorldStart@CSimulation@SeriousEngine@@QAEXXZ")));
    bool ok = internal(samModule, 0x25d60, reinterpret_cast<void *>(localStart), reinterpret_cast<void **>(&oLocalStart)) &&
              internal(samModule, 0x24490, reinterpret_cast<void *>(stopGame), reinterpret_cast<void **>(&oStop)) &&
              internal(samModule, 0x21700, reinterpret_cast<void *>(closeMenus), reinterpret_cast<void **>(&oCloseMenus)) &&
              internal(samModule, 0x1fba0, reinterpret_cast<void *>(simStarted), reinterpret_cast<void **>(&oSimStarted)) &&
              internal(samModule, 0x221280, reinterpret_cast<void *>(saveProfile), reinterpret_cast<void **>(&oSaveProfile)) &&
              internal(samModule, 0x220d90, reinterpret_cast<void *>(writeProfile), reinterpret_cast<void **>(&oWriteProfile)) &&
              internal(samModule, 0x22e40, reinterpret_cast<void *>(saveGame), reinterpret_cast<void **>(&oSaveGame)) &&
              internal(samModule, 0xe5c40, reinterpret_cast<void *>(stats), reinterpret_cast<void **>(&oStats)) &&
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
    if (!ok || !unblockWorldStart) enabled = false;
    log("Backdrop hooks installed=%d observe=%d backdrop=%d pose=%.1f,%.1f,%.1f,%.2f", int(ok), int(observe), int(enabled), pose[0], pose[1],
        pose[2], pose[3]);
    return ok;
}
} // namespace ss2vr::game::backdrop
