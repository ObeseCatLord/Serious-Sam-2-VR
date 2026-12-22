#pragma once
#include "common/replay_math.hpp"
#include "common/ipc.hpp"
#include "common/math.hpp"
#include "common/ride_render_observation.hpp"
#include "common/ride_grip_frame.hpp"
#include <atomic>
#include <d3d9.h>
namespace ss2vr::game {
extern Channel channel;
extern std::atomic<bool> hooksReady;
void log(const char *fmt, ...);
HWND gameWindow() noexcept; // The game's focus window once its device exists.
bool attach(bool headless = false);
// Metadata only; reentered input boundaries contain GNU errors before crossing
// native frames. The enclosing simulation finally owns interval retirement.
void nativeInputFailed() noexcept;
bool nativeInputHealthy() noexcept;
bool supported(bool headless = false);
bool nativeModuleFingerprint(HMODULE,const char *);
// Explicit private-lab opt-in only. Install before the native online initializer;
// normal game/Steam behavior is untouched when the opt-in is absent.
void installLabOnlineIsolation();
void validateLabOnlineIsolation(bool gameplay);
bool labOnlineIsolationInstalled() noexcept;
// Lab (SS2VR_LAB_PROFILE=1): sampling profiler of every game thread, logged each 5 s.
void startLabProfiler() noexcept;
bool foregroundGame();
bool vrInputLive() noexcept;
void noteLoadingPrompt() noexcept;
// Direct3D 9Ex device: the game's managed resources live in the default pool (proxy).
inline std::atomic<bool> managedEmulation{false};
inline bool managedEmulated() noexcept { return managedEmulation.load(std::memory_order_relaxed); }
bool lowSpecActive() noexcept; // [Render] LowSpec in effect (ARM64 / emulated machines). // The loading screen asks to press a key (benchmark auto-continue).
// Native eye canvas at the runtime's recommended size (installed before the
// engine creates its window canvas; applied on the main thread's input poll).
void installEyeCanvas() noexcept;
// bridge.cpp: the front end's 16:9 aspect set as the main menu is created (once Sam2Game is loaded).
void installMainMenuLayout() noexcept;
// engine.cpp: the steering (-1..1, right positive) the hoverbike's/UFO's handles
// show and whether the rider holds them, for the ride drawn now.
void recordVehicleGrips(uint32_t ride,const Vec3 *centres,float angle) noexcept;
void recordVehicleConsole(uint32_t ride, RideHandleProfile profile, const Matrix34 &model) noexcept;
bool rideHandlePose(uint32_t ride, float &steer, bool &held) noexcept;
// engine.cpp, main thread: the zoom charge (0..1) of the sniper rifle zoomed in
// the given hand (CSniperWeaponEntity +0xF4), 0 when that hand holds no zoomed sniper.
float sniperZoomCharge(unsigned hand) noexcept;
// bridge.cpp: a level's 2D aspect ([Render] UiAspect).
void setLevelUiAspect(float aspect) noexcept;
// bridge.cpp: films on the 16:9 canvas ([Render] WidescreenFilms).
void setWidescreenFilms(bool enabled) noexcept;
// bridge.cpp: the headset never shows a flat game frame in place of the world ([Render] VrViewOnly).
void setVrViewOnly(bool enabled) noexcept;
void setStereoCameras(bool enabled) noexcept; // [Cutscenes] StereoCameras (bridge: a camera shot is not flat content).
// engine.cpp: a cinematic camera (WorldInfo +0x6C) renders the view instead of the player.
bool cinematicCameraActive() noexcept;
void setDesktopWorld(bool render) noexcept;
bool netricsaShown() noexcept; // engine.cpp: Netricsa is open (its controls are player commands).
bool levelActive() noexcept;
// engine.cpp: the local player's entity handle while it is live in a level, else 0.
uint32_t livePlayerHandle() noexcept;
bool teleportLocalPlayer(float x, float y, float z, float heading) noexcept;
// engine.cpp, main thread, a frame a menu hides the world: whether the world renders
// live in stereo behind it (a pause menu over a level in VR, controls off).
bool menuViewFrame() noexcept;
unsigned menuViewMisses() noexcept;
void restoreDrawDistance() noexcept; // engine.cpp: the configured draw-distance cvars back (before the game saves them).
bool liveMenuView() noexcept; // engine.cpp: a pause menu with the world live behind it (no side effects).
// bridge.cpp: the seated player's cockpit hull is being drawn (from inside): its
// translucent surfaces (the canopy glass) are left out, so the windows are clear from
// the seat. Counts: the hull's draws since the last call (blended, opaque).
void setCockpitHullDrawing(bool drawing) noexcept;
void cockpitHullDrawCounts(unsigned &blended, unsigned &opaque) noexcept;
void clearCanvasTarget() noexcept; // bridge.cpp: the current render target to black (a world-hidden menu frame).   // engine.cpp: a level with a live local player (else the front end or a load).
void setSinglePass(bool enabled) noexcept;
void setEyeReplay(bool enabled) noexcept;
void setSinglePassWorld(bool on, const Request *real = nullptr) noexcept;
bool singlePassChanges(const Request &real, const Request &centre, ss2vr::replay::EyeChange (&out)[2]) noexcept;
bool singlePassCaptureCentre(const Request &centre) noexcept;
bool singlePassAdoptEye(void *player, const Request &real, int i) noexcept;
bool singlePassEyeView(const Request &real, int i, float (&view)[12], float (&projection)[16]) noexcept;
bool replayCaptureEyeGeometry(ss2vr::replay::EyeChange &out) noexcept;
const ss2vr::replay::ViewState &replayRootState() noexcept;
bool replayAdoptEye(const ss2vr::replay::EyeChange &change) noexcept;
void replayVerifyEye(const ss2vr::replay::EyeChange &change) noexcept;
void setLabAutoContinue(bool enabled) noexcept;
void notePresentCall(LARGE_INTEGER start, LARGE_INTEGER end) noexcept;
// Diagnostics: time spent in mod sections (0 player update, 1 lasers, 2 wheels).
void notePerfSection(unsigned section, LARGE_INTEGER start) noexcept;
void monoPresentationWithoutRender(void *player);
void applyEyeCanvas() noexcept;
// bridge.cpp: the game's window is reported to the engine as the eye canvas (VR
// enabled and not given up for desktop play): the engine's mouse look is invalid.
bool eyeCanvasReported() noexcept;
// bridge.cpp: the engine must capture the mouse again (consumed per foreground poll).
bool cursorRecaptureDue() noexcept;
// Consumes a fresh weapon-wheel request to open the pause menu (one Back tap).
bool wheelMenuRequested(uint64_t now) noexcept;
void deviceReady(IDirect3DDevice9 *device);
void deviceCreated(IDirect3DDevice9 *device);
void deviceResetSucceeded(IDirect3DDevice9 *device);
void nativePresentationSucceeded(IDirect3DDevice9 *device, IDirect3DSwapChain9 *chain) noexcept;
bool nativeUiDeviceCurrent(IDirect3DDevice9 *device);
// Read-only presentation extent gate for a separately proven main-thread body owner.
bool nativePresentationIdleForBodyMove() noexcept;
void deviceLost();
void invalidateRenderer();
void present(IDirect3DDevice9 *device);
bool nativePresentationThreadCurrent() noexcept;
bool nativeRenderExtentCurrent() noexcept;
void presentChain(IDirect3DSwapChain9 *, uintptr_t caller, const RECT *, const RECT *, HWND,
                  const RGNDATA *, DWORD flags) noexcept;
void presentDevice(IDirect3DDevice9 *, uintptr_t caller, const RECT *, const RECT *, HWND,
                   const RGNDATA *) noexcept;
bool nativePresentationCaller(uintptr_t caller, bool chain) noexcept;
void nestedNativePresentation() noexcept;
void nativePresentationFailed(IDirect3DDevice9 *, IDirect3DSwapChain9 *) noexcept;
// Bounded read-only startup probe. Does not admit a canvas or start capture.
bool startupDeviceOwner(IDirect3DDevice9 *) noexcept;
bool presentationDeviceOwner(IDirect3DDevice9 *) noexcept;
uint32_t traceChainPresent(IDirect3DSwapChain9 *, uintptr_t caller, HWND overrideWindow) noexcept;
bool nativeUiProgramsCurrent(IDirect3DVertexShader9 *, IDirect3DPixelShader9 *);
bool copyExecutedUiProjection(void *player, const Request &, int index, Matrix44 &out);
// Value-only current root camera for a borrowed stereo vehicle draw. Mono,
// nested views, weapon passes and retired graphics owners decline.
bool copyExecutedRideCamera(uint32_t player,uint64_t generation,int eye,RideCameraCopy &out);
// Caller holds the native snapshot/bank owner. Value-copy only; no native getter.
void recordRideGripFrame(const RideGripFrame &);
bool nativeUiFrameCurrent(void *player, const Request &);
bool nativeUiOwnerCurrent(void *player);
// Fresh reciprocal ownership within the current original Render3D extent.
// No lifetime is retained by the copied result; only two pinned hover families.
bool copyNativeRideRenderIdentity(uint32_t expectedPlayer,RideRenderIdentity &out);
int nativeWorldEye() noexcept;
void nativeUiFault(const char *reason = "unspecified") noexcept;
bool nativeUiBeginOverlay(void *player, bool admitted);
void nativeUiEndOverlay(bool completed) noexcept;
bool nativeUiBeginFade();
void nativeUiEndFade(bool completed) noexcept;
void nativeUiFinishOwner();
void nativeUiEndOwner(bool aborted) noexcept;
using EyePostRender = bool (*)(void *, const Request &, int);
void stereo(void *puppet, void(__thiscall *original)(void *), EyePostRender postRender = nullptr);
void shutdown();
} // namespace ss2vr::game
