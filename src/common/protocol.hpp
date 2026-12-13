#pragma once
#include <cstddef>
#include <cstdint>
#include <type_traits>
namespace ss2vr {
// MaxDimension only bounds sanity checks: images travel in pixel sections sized
// to the current canvas, which follows the runtime's recommended eye size.
constexpr uint32_t Magic = 0x32565253, Abi = 21, MaxDimension = 16384, WeaponCount = 17;
// Pixel sections: slot0 left/right, slot1 left/right, then the mono menu frame.
constexpr unsigned PixelBufferCount = 5, MenuPixelBuffer = 4;
constexpr unsigned slotPixelBuffer(unsigned slot, unsigned eye) { return slot * 2 + eye; }
constexpr uint64_t pixelBufferBytes(uint32_t width, uint32_t height) { return uint64_t(width) * height * 4; }
// One bit per boolean action (common/bindings.hpp: every control is a named
// OpenXR action the runtime can rebind). Wheel is the grab action (props, weapon
// wheel, steering wheel, flight stick) and nothing else. WheelOpen is the
// producer-gated hold-to-open weapon wheel. Recenter is its own action.
enum Button : uint32_t {
    Wheel = 1, Use = 2, Jump = 4, Menu = 8, Recenter = 16, Sprint = 32, Reload = 64, Netricsa = 128, WheelOpen = 256,
    Grenade = 512,      // Take or put away a grenade.
    Climb = 1024,       // Aircraft climb.
    Descend = 2048,     // Aircraft descend.
    MenuSelect = 4096,  // Menus: select (the game's A prompt), Netricsa page.
    MenuBack = 8192,    // Menus: back (B), Netricsa exit.
    MenuX = 16384,      // Menus: the X function (syscmdF1).
    MenuY = 32768,      // Menus: the Y function (syscmdF2), Netricsa page.
    SeeThrough = 65536  // Aircraft: the see-through cockpit window.
};
enum FramePresentation : uint32_t { NativeUiComplete = 1 };
enum class SlotState : uint32_t { Empty, Requested, Rendering, Ready };
#pragma pack(push, 8)
struct Vec3 {
    float x = 0, y = 0, z = 0;
};
struct Quat {
    float x = 0, y = 0, z = 0, w = 1;
};
struct Pose {
    Quat q;
    Vec3 p;
};
struct Fov {
    float left = 0, right = 0, up = 0, down = 0;
};
struct Input {
    uint64_t sequence = 0, tickMs = 0;
    uint32_t session = 0, reference = 0, focused = 0, headValid = 0;
    Pose head, hand[2];
    uint32_t handValid[2]{};
    float trigger[2]{}, axis[2][2]{};
    uint32_t buttons[2]{};
    Pose grip[2];
    uint32_t gripValid[2]{}, blockedWheels = 0;
    // Logical action provenance from the same xrSyncActions sample. An inactive
    // action is unavailable, not a physical release. No runtime paths cross IPC.
    uint32_t primaryActiveMask = 0, zoomActiveMask = 0, zoomDownMask = 0;
    uint32_t primaryInputGeneration[2]{}, zoomInputGeneration[2]{};
    // Per hand: the buttons bound to the same source as that hand's zoom action
    // (a sniper there takes the press; nothing else on it fires meanwhile).
    uint32_t zoomSharedButtons[2]{};
    // Producer release admission and durable cancellation identity for squeeze.
    // An unavailable action is not a release; skipped samples retain the epoch.
    uint32_t wheelAdmissionMask = 0, wheelInputEpoch[2]{};
    // ABI19 fingers (the empty vehicle hands, common/vehicle_hands.hpp), per hand:
    // the grip's analog curl (squeeze value; Index: its capacitive finger curl),
    // touches (FingerTouch bits) and, from tracked hand joints
    // (XR_EXT_hand_tracking), per-finger curl: thumb, index, middle, ring, pinky,
    // 0 open .. 1 closed. Active masks: an unbound or inactive source is unknown,
    // not released.
    float squeezeValue[2]{};
    uint32_t fingerTouch[2]{}, fingerTouchActive[2]{};
    uint32_t squeezeValueActiveMask = 0, fingerCurlValidMask = 0;
    float fingerCurl[2][5]{};
    // ABI21 (every control an action): per hand, the move and turn actions as
    // bound there (axis[h] is that hand's stick: whichever of the two is larger,
    // for wheel selection). Menu prompt glyphs and the controls' bound names for
    // text prompts (common/bindings.hpp; empty: unbound or unknown).
    float move[2][2]{}, turn[2][2]{};
    uint32_t promptGlyphs = 0;
    char bindingNames[7][40]{};
};
enum FingerTouch : uint32_t { ThumbTouch = 1, TriggerTouch = 2 };
// Input::promptGlyphs carries this bit once the host has read the bindings.
constexpr uint32_t PromptGlyphsKnown = 0x80000000u;
struct Request {
    uint64_t sequence = 0;
    int64_t predictedTime = 0;
    uint32_t session = 0, reference = 0, width = 0, height = 0;
    uint32_t trackingGeneration = 0, reserved = 0;
    Pose eye[2];
    Fov fov[2];
    Input input;
    // One host comfort anchor frozen with the actual requested eye poses.
    Pose uiPanel;
    float uiWidth = 0, uiHeight = 0;
    uint32_t uiRequested = 0;
    // ABI13 foveated readback: each eye returns a downsampled full view
    // (lowWidth x lowHeight) followed by a full-resolution insetWidth x
    // insetHeight crop centred at insetCentre (tangent space x right, y up).
    uint32_t foveated = 0, lowWidth = 0, lowHeight = 0, insetWidth = 0, insetHeight = 0, foveationReserved = 0;
    float insetCentre[2][2]{};
};
struct WheelUi {
    uint32_t open = 0, count = 0;
    int32_t hover = -1;
    int32_t weapon[WeaponCount]{};
    int32_t ammo[WeaponCount]{};
    // ABI15: a bit per native weapon id the game would fire now (CanBeUsedForFiring).
    uint32_t usable = 0;
};
// Ui::gameplay: tracked play with controls (On); a ride transition, the host holding the
// last world frame (Hold); a pause menu over a live level, the world rendered in stereo
// behind the menu with every control off (MenuView); the world rendered in stereo from the
// head with every control off and no panel (View: a co-op client between VR leases, a
// ride's mount animation), so the headset never falls back to the flat window.
enum GameplayState : uint32_t { GameplayOff = 0, GameplayOn = 1, GameplayHold = 2, GameplayMenuView = 3, GameplayView = 4 };
struct Ui {
    uint64_t tickMs = 0;
    uint32_t gameplay = 0, trackingGeneration = 0;
    int32_t health = 0, armor = 0, currentWeapon[2]{-1, -1}, currentAmmo[2]{};
    uint32_t fireSequence[2]{}, damageSequence = 0;
    WheelUi wheel[2];
};
enum class HeadClearanceMode : uint32_t { Disabled=0, Opaque=1, Clear=2 };
// Response-only receipt for the actual image pair. Units are OpenXR metres in
// this request's reference space; no native pointer or world handle crosses IPC.
struct HeadClearance {
    uint64_t tickMs=0;
    Vec3 centre{};
    float clearRadius=0,headRadius=0,nearZ=0;
    HeadClearanceMode mode=HeadClearanceMode::Disabled;
    uint32_t reserved=0;
};
static_assert(sizeof(HeadClearance)==40);
struct Slot {
    SlotState state = SlotState::Empty;
    uint32_t cancelled = 0;
    // Response capability belongs to the actual image pair, not its request.
    uint32_t presentation = 0, presentationReserved = 0;
    Request request;
    HeadClearance headClearance;
    // Pixel section generation holding this pair (see Shared::pixels).
    uint32_t pixelGeneration = 0, pixelReserved = 0;
    // Foveated pairs: the crop actually read back per eye (x, y, w, h pixels).
    int32_t insetRect[2][4]{};
    // ABI14 zero-copy pairs: the SharedImages generation the pair was rendered
    // into (0 = pixel sections). gpuReady becomes 1 once the game has observed
    // its GPU work on those images complete; pixel pairs are ready at once.
    uint32_t sharedImage = 0, gpuReady = 0;
};
// Explicitly mono menu/loading frame; never eligible for a projection layer.
struct MenuFrame {
    uint64_t sequence = 0, tickMs = 0;
    uint32_t visible = 0, width = 0, height = 0, interactionGeneration = 0;
    // overlay: MenuOverLevel (a pause menu or Netricsa over a level: the host
    // keeps the last world frame behind it) | MenuKeyed (its alpha is set: the
    // world was left out and black is transparent).
    uint32_t pixelGeneration = 0, overlay = 0;
};
// MenuAlpha: the image carries its own alpha (Netricsa's rounded frame).
enum MenuOverlay : uint32_t { MenuOverLevel = 1, MenuKeyed = 2, MenuAlpha = 4 };
// The game creates one section per buffer for its current canvas extent and
// publishes it here; readers reopen when the generation changes.
struct PixelSections {
    uint32_t generation = 0, width = 0, height = 0, reserved = 0;
};
// ABI14: eye images the game renders straight into, shared with the host as
// D3D9 (DXVK) KMT handles, one per slot and eye. The host opens a generation
// and acknowledges it in opened; until then pairs travel as pixel sections.
// A capture tool that needs pixels sets pixelRequestTick (GetTickCount); the
// game then sends pixel pairs for the next few seconds.
struct SharedImages {
    uint32_t generation = 0, width = 0, height = 0, opened = 0;
    uint32_t handle[2][2]{};
    uint32_t pixelRequestTick = 0, reserved = 0;
};
struct MenuPointer {
    uint64_t inputSequence = 0, tickMs = 0, menuSequence = 0;
    uint32_t session = 0, reference = 0, interactionGeneration = 0, active = 0, hand = 0;
    float u = 0, v = 0, trigger = 0;
    uint32_t primaryInputGeneration = 0;
};
// Host feedback for an actually successful native WORLD projection submission.
// Original input time is never renewed by resubmission of a cached pair.
struct WorldSubmission {
    uint64_t requestSequence=0,sourceTickMs=0;
    uint32_t producer=0,session=0,reference=0,trackingGeneration=0;
    uint32_t continuity=0,active=0;
};
// ABI16: a grip's velocity from the runtime (XrSpaceVelocity chained to the grip
// xrLocateSpace), in the reference space of the published input: m/s and rad/s.
enum HandVelocityValid : uint32_t { LinearVelocityValid = 1, AngularVelocityValid = 2 };
struct HandVelocity {
    Vec3 linear{}, angular{};
    uint32_t valid = 0, reserved = 0;
};
// ABI18: text entry. The game publishes a focused native text field (a menu's
// text gadget, the chat line, the mod's server password prompt); the host opens
// a system keyboard (SteamVR's, WayVR's) for it and sends the typed keys back
// through a ring the game drains one key per frame (text_entry.hpp packKey).
enum TextEntryKeyboard : uint32_t {
    TextKeyboardNone = 0, TextKeyboardSteamVR = 1, TextKeyboardWayVR = 2, TextKeyboardUnavailable = 3
};
constexpr uint32_t TextEntryRing = 32;
struct TextEntry {
    // Game -> host. focusGeneration advances for each newly focused field.
    uint32_t focusGeneration = 0, active = 0, password = 0, maxChars = 0;
    char description[64]{};
    // Host -> game. keyWrite counts every key ever written; the slot is keyWrite % TextEntryRing.
    uint32_t keyWrite = 0;
    uint32_t keys[TextEntryRing]{};
    // The keyboard the host shows for hostGeneration (a focusGeneration), or that
    // none could be shown (TextKeyboardUnavailable): the game then offers its own
    // key grid. closedGeneration: the user closed the keyboard for that field.
    uint32_t hostKeyboard = 0, hostGeneration = 0, closedGeneration = 0;
    // Game -> host: keys taken from the ring so far (the host waits for room).
    uint32_t keyRead = 0, reserved = 0;
};
// Shared::error: 0 none, HostErrorFailed, or HostErrorRuntimeStarting (the OpenXR
// runtime was still starting or had no headset yet: a new host may succeed).
constexpr uint32_t HostErrorFailed = 1, HostErrorRuntimeStarting = 2;
struct Shared {
    uint32_t magic = Magic, abi = Abi, bytes = sizeof(Shared), gamePid = 0;
    uint32_t hostPid = 0, width = 0, height = 0, shutdown = 0, rendererReady = 0, error = 0;
    // Win32 Interlocked publication; invalidation does not wait for the IPC mutex.
    uint32_t trackingGeneration = 0;
    Input latest;
    Ui ui;
    Slot slot[2];
    MenuFrame menu;
    MenuPointer pointer;
    // Appended ABI11 metadata. Grip generations accompany latest under the IPC
    // mutex; feedback can advance independently after xrEndFrame succeeds.
    uint32_t gripPoseGeneration[2]{};
    WorldSubmission worldSubmission;
    // ABI12: dynamically sized image sections and the runtime's recommended
    // per-eye image size (the larger of the two views), published by the host.
    PixelSections pixels;
    uint32_t recommendedWidth = 0, recommendedHeight = 0;
    SharedImages images;
    // ABI16: the predicted display time (XrTime, ns) the latest input's poses are
    // located at, and its grip velocities; published with it under the IPC mutex.
    int64_t latestTime = 0;
    HandVelocity gripVelocity[2];
    // Retain the old vibration slot for ABI layout compatibility.
    float reservedRideFeedback = 0;
    uint32_t rideImpactSequence = 0;
    TextEntry text;
    // ABI20: the eye gaze with `latest` (a unit direction in the same reference
    // space as its head pose), checked by the host (common/gaze.hpp); valid 0 when
    // there is no usable gaze (no eye tracker, untracked, stale or implausible).
    Vec3 latestGaze;
    uint32_t latestGazeValid = 0;
};
#pragma pack(pop)
static_assert(sizeof(Vec3) == 12 && sizeof(Quat) == 16 && sizeof(Pose) == 28);
static_assert(std::is_trivially_copyable_v<Request> && std::is_standard_layout_v<Shared>);
static_assert(offsetof(Shared, latest) == 48);
static_assert(sizeof(Input) == 664 && sizeof(Request) == 872);
static_assert(sizeof(MenuPointer) == 64);
static_assert(sizeof(WorldSubmission)==40 && sizeof(PixelSections)==16 && sizeof(SharedImages)==40);
static_assert(sizeof(HandVelocity) == 32 && sizeof(TextEntry) == 232);
static_assert(sizeof(Shared) == 3568 && offsetof(Shared, latestGaze) == 3552 && offsetof(Shared, text) == 3320 && offsetof(Shared, pixels) == 3176 && offsetof(Shared, images) == 3200 &&
              offsetof(Shared, latestTime) == 3240); // Same on x86 and x64.
} // namespace ss2vr
