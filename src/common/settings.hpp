#pragma once
#include "ui.hpp"
#include "steering_wheel.hpp"
#include "flight_stick.hpp"
#include "cockpit.hpp"
#include "foveation.hpp"
#include "monke.hpp"
namespace ss2vr {
struct VrSettings {
    ComfortConfig comfort;
    float menuDistance = 2.2f, menuWidth = 2.2f;
    float fireHaptic = .35f, damageHaptic = .55f;
    bool lasers = true;
    float laserDistance = 100.f;
    bool quickGrenade = false; // [Grenades] QuickThrow: the grenade action throws a grenade at once.
    bool leftGrenade = false;  // [Grenades] LeftHand: the grenade action uses the left hand.
    bool ammoScreens = true; // [Weapons] AmmoScreens: ammo counts on the guns (ammo_screen.hpp).
    float renderScale = 1.f; // Multiplier on the runtime's recommended per-eye size.
    FoveationSettings foveation;
    bool snapTurn = false;                 // Smooth stick turning unless enabled.
    float smoothTurnRate = 150 * Pi / 180; // Radians per second at full deflection.
    float snapTurnDegrees = 30;            // [Comfort] SnapTurnDegrees: one snap turn.
    // [Comfort] MoveDirection: the left stick walks where 0 the head faces,
    // 1 the left controller points, 2 the right controller points.
    int moveDirection = 0;
    bool eyeReplay = false; // Right eye replayed from the left eye's recorded D3D9 calls.
    bool singlePass = true; // Both eyes from one world traversal (double-wide target).
    bool singlePassInstancing = false; // One instanced draw per world draw (lab: artifacts).
    bool singlePassLazyState = true;   // Half state kept on the device between consecutive pass draws.
    bool waterMirror = false; // Water reflects a mirrored render of the world (else the surroundings cube, the default).
    float waterMirrorScale = .5f; // That render's size, as a fraction of an eye's.
    int lensFlares = 1; // In VR: 0 none, 1 only the glow at the light, 2 the game's own (its rings follow the head).
    float lensFlareStrength = .5f; // In VR: the flares' brightness, 0 to 1 (1 = the game's own).
    int shadowRefreshFrames = 1; // A caster with an unchanged light projection is rendered anew every this many frames.
    bool shadowReuse = true; // Dynamic shadow images rendered once per frame and reused for the second eye.
    bool desktopWorld = false; // Also draw the world into the desktop window on VR frames (costs a third render).
    float uiAspect = 16.f / 9; // Aspect the game lays out its 2D view (menus, HUD, movies) at in VR.
    // [Render] VrViewOnly: a native VR game - once VR runs, the headset never shows the
    // game's flat frame in place of the world. Play off for a control reason only (a
    // co-op client between VR leases, a ride's mount animation, a third-person flag)
    // keeps the stereo world from the head with the controls off; any other moment in a
    // level without a stereo view (a death view, a stall) holds the last world frame.
    // Only what the game shows instead of its world (menus, films, Netricsa, cinematic
    // cameras, the front end) is shown, on a world-fixed panel. 0: the old flat frames.
    bool vrViewOnly = true;
    // [Render] WidescreenFilms: pre-rendered films are drawn on the 16:9 canvas (as on a
    // desktop screen) instead of stretched over the square eye canvas.
    bool widescreenFilms = true;
    // [Cutscenes] StereoCameras: a level script's camera shot (an in-engine cutscene) is
    // shown in 3D from the camera's place with the head tracked, like the engine's own
    // VR games. 0: on a flat screen in front of you, the world live behind it.
    bool stereoCameras = true;
    bool followCameraPitch = false; // [Cutscenes] FollowCameraPitch: also tilt with the shot (else the horizon stays level).
    bool cutFade = true;            // [Cutscenes] CutFade: each hard cut of a 3D shot fades in from black.
    // Low-spec profile (Steam Frame and other ARM64 machines running the game under
    // emulation): lower defaults and the game's costly effects off (see LowSpec).
    bool lowSpec = false;
    // The graphics settings the player chose in the game's own video options while
    // the low-spec profile was on (a bit each): the profile leaves those alone.
    int ownVideoOptions = 0;
    // A game slower than the display shows every image equally long (frame_cadence.hpp).
    bool evenFrames = false;
    // A request posted in the same display frame as a finished pair when the game is
    // behind the display (the game never idles a display frame waiting for work).
    bool eagerRequests = false;
    bool menuBackdrop = false;         // [Menu] LiveBackdrop (off; the old Backdrop key is ignored): a live Floaterra behind the VR main menu
    // [Menu] VrKeyboard: the keyboard a focused text field opens in VR (text_entry.hpp
    // KeyboardChoice): 0 none, 1 automatic (SteamVR's on SteamVR, WayVR's on Monado/WiVRn
    // when WayVR runs, else the game's own key grid), 2 SteamVR only, 3 WayVR only, 4 the grid.
    int vrKeyboard = 1;
    bool savePasswords = true; // [Menu] SavePasswords: server passwords kept in SS2VR.passwords.ini.
    bool renderScaleSet = false; // [Render] Scale chosen in SS2VR.user.ini (never adjusted).
    float refreshRate = 0; // Requested display refresh rate (Hz, XR_FB_display_refresh_rate); 0: the runtime's.
    float drawDistance = 2; // Multiplies the game's model detail and clutter distances (1 = as configured).
    float throwStrength = 2.5f; // Thrown objects' speed over the hand's (after the game's heavier gravity is matched).
    bool labWeaponAudit = false; // Private lab: cycle every weapon and log its hand references.
    int labWeaponAuditHand = 1;  // Hand whose selection the audit simulates.
    int labAuditSeconds = 5;     // Seconds each audited weapon is held.
    int labHoldWeapon = -1;      // With WeaponAudit: select this native weapon once and keep it.
    bool labFixedPose = false;   // Measurement only: untracked headset uses a fixed head pose.
    bool labAutoContinue = false; // Measurement only: confirm loading prompts/menus until gameplay.
    float scopeEyeRelief = .1f; // Optical presentation parameter, not native zoom timing.
    // [Scope] AlwaysLive: a held sniper's scope always shows the magnified view
    // (IdleMagnification while not zoomed; zooming uses the game's own zoom).
    bool scopeAlwaysLive = true;
    // [Scope] ZoomByEye: a sniper zooms (the native zoomed shot) while an eye is behind its
    // scope looking along it, not on the zoom button.
    bool scopeZoomByEye = true;
    float scopeIdleMagnification = 4;
    bool immersiveSwimming = false;
    // [Monke] Gorilla Tag style arm locomotion (monke.hpp): push the world with
    // your hands. Off by default. A server allows it for its clients with
    // AllowOnServer (sent to each client at join).
    bool monke = false;
    bool monkeAllowOnServer = true;
    float monkeStickSpeed = .2f; // Stick walking speed while Monke is on (1: normal).
    float monkeRigLower = 1.15f; // The rig is shown this much lower on foot (hands at your sides reach the floor).
    monke::Config monkeConfig;
    bool immersiveVehicleGrips = true;
    bool instantRides = true; // [Rides] InstantTransitions: mount and dismount without the animation.
    bool creatureHandAim = true; // [Rides] HandAimCreatures: dinosaurs aim where the hand that fires points.
    // [Audio] Spatial: the game's sound on OpenAL Soft with HRTF and the tracked
    // head as the listener; Occlusion: sounds behind walls are muffled.
    bool spatialAudio = true, audioOcclusion = true;
    // [Audio] FilmsSilenceMusic: a co-op level film (episode, intro, outro: played
    // over the running level) silences the level music, as single player plays
    // them with none; the music fades back in after the film.
    bool filmsSilenceMusic = true;
    // [HUD] Mode: 1 the game's HUD as watch faces on the wrists (health, armor,
    // lives, Netricsa left; ammo, grenades right; the rest head-mounted), 0 all
    // head-mounted. WristScale: metres the HUD's full width spans on a wrist.
    int hudMode = 1;
    float hudWristScale = .31f;
    // [HUD] WristOffsetCm: the wrist watch faces (and the microphone's sending
    // ring at the left hand) moved this far along the forearm, + toward the elbow.
    float hudWristOffset = 0;
    // [HUD] WristMic: your microphone's state (off, idle, open, no mic, hand to
    // mouth, talking) on the left forearm, past the watch face toward the elbow,
    // in multiplayer (single player: only while a voice session runs, i.e. the
    // voice lab's loopback). [HUD] WristPlayerList: the players
    // in a multiplayer game under it (Steam names, who is talking, who is down).
    // Both read like a watch: shown while the forearm faces you.
    // WristPanelOffsetCm moves them along the forearm, + toward the elbow.
    bool hudWristMic = true;
    bool hudWristPlayerList = true;
    float hudWristPanelOffset = 0;
    // [HUD] NativeWeaponList: the game's own weapon list (the row of weapon icons
    // along the top of the view) while VR input is live; off by default (the VR
    // weapon wheel replaces it, and in multiplayer it never timed out).
    bool nativeWeaponList = false;
    // [HUD] ColdEffect: while the player freezes (in place of the game's flat
    // "getting cold" frost, CFreezingHudElement), a faint frost rim at the edge
    // of the view, head-locked and the same for both eyes; it grows with the cold.
    // ColdEffectStrength: its opacity at the edge when frozen through (0..1).
    bool coldEffect = true;
    float coldEffectStrength = .35f;
    int hoverAim = 0; // [Rides] HovercraftAim (common/hover_aim.hpp): 0 with the vehicle, 1 head, 2 hand.
    bool headSteering = false; // [Rides] HeadSteering: hovering vehicles turn to where the head faces.
    bool rideHeadPitch = true; // [Rides] HeadPitchAim: a ride's guns pitch with the head.
    // [Vehicles] GripTurnRateDegrees: holding a ride's own controls turned turns
    // it at up to this rate (a control stick); 0 turns it with the hands 1:1.
    float gripTurnRateDegrees = 120;
    // [Voice] multiplayer voice chat with other SS2VR players (common/voice.hpp).
    struct Voice {
        bool receive = true;           // Receive: hear other players.
        int microphone = 1;            // Microphone: 0 off, 1 open mic (sends while you speak), 2 hand to mouth (push to talk).
        float sensitivity = 55;        // Sensitivity 0..100: how readily the voice gate opens.
        float inputGain = 1;           // InputGain 0..4
        float volume = 1;              // Volume 0..2
        float radioVolume = .45f;      // RadioVolume 0..1: distant (or unseen) players, centred.
        float spatialDistance = 24;    // SpatialDistanceMeters: beyond it a voice is all radio.
        bool indicators = true;        // Indicators: rings over talking players, a dot at your hand while sending.
        wchar_t device[64]{};          // InputDevice: capture device name; empty is the system default.
    } voice;
    SteeringWheelSettings steeringWheel;
    // [Vehicles] Cockpits / FlightStick / VehicleHands (common/cockpit.hpp,
    // flight_stick.hpp, vehicle_hands.hpp): a cockpit around the seat of aircraft
    // that have none, a grabbable flight stick in place of the steering wheel
    // there, and empty finger-tracked hands while driving. FingerTracking: the
    // hands' fingers follow tracked fingers (hand joints or the controller's
    // touch and curl sensors); 0 = trigger and grip only.
    CockpitSettings cockpit;
    FlightStickSettings flightStick;
    // [Vehicles] EyeAim: with eye tracking, vehicles (not turrets) aim where the eyes look.
    bool vehicleEyeAim = true;
    bool fullBody = false;
    bool emptyHands = true;
    bool vehicleHands = true;
    bool fingerTracking = true;
    bool roomscale = false; // Development gate until controller/replication completion.
    bool physicalMelee = false; // Unique-saw single-player integration gate.
    bool headFade = false;
    bool remoteHeadTracking = true;
    // [Multiplayer] Nametags: names over other players' heads, with a mic while they talk.
    bool nametags = true;
    // [Multiplayer] PoseStreamHz: co-op input stream rate (head, hands, buttons), 20..90.
    unsigned poseStreamHz = 60;
    float headRadius = .12f, headClearanceMargin = .05f;
    Pose gripOffset[WeaponCount];
    // Hand-held weapon model scale: [Weapons] Scale (0 = automatic, matching the
    // flat game's apparent weapon size) times the per-weapon [WeaponN] Scale.
    float weaponScale = 0.f, weaponScaleById[WeaponCount]{1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1};
};
inline Pose calibratedGrip(const Input &input, unsigned hand, int weapon, const VrSettings &settings) {
    Pose tracked = weaponTracking(input, hand);
    return weapon >= 0 && weapon < int(WeaponCount) ? compose(tracked, settings.gripOffset[weapon]) : tracked;
}
} // namespace ss2vr
