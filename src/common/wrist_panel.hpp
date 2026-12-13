#pragma once
// The wrist watch frame and the left wrist's voice panel ([HUD] WristMic,
// WristPlayerList): placement, the watch-style fade and the microphone labels.
// Pure; used by the game DLL's world-space panel and the HUD layer's watch faces.
#include "math.hpp"
#include <cmath>
#include <cstdint>

namespace ss2vr::wrist_panel {

// A watch face on the back of a wrist, from that controller's aim pose (OpenXR:
// -Z points, +Y up, +Z runs back along the forearm toward the elbow). As
// EDuke32 VR places its wrist HUD: `along` metres behind the controller and
// 3.5 cm up, read like a watch with the arm across the chest: text runs along
// the forearm toward the hand, the face's top edge away from you, tilted 35
// degrees toward the eyes (mirrored per hand). Panel axes in the aim frame:
// left X=-Z Y=-X, right X=+Z Y=+X; normal +Y before the tilt.
inline Pose watchPose(const Pose &aim, unsigned side, float along) {
    const Quat q = normalize(aim.q);
    const Quat face = side == 0 ? Quat{-.5f, .5f, .5f, .5f} : Quat{-.5f, -.5f, -.5f, .5f};
    const float half = Pi * 35.f / 360.f;
    return {normalize(multiply(multiply(q, face), Quat{std::sin(half), 0, 0, std::cos(half)})),
            aim.p + rotate(q, Vec3{0, .035f, along})};
}
// The native watch face sits centred this far behind the controller (plus
// [HUD] WristOffsetCm).
constexpr float WatchAlong = .11f;
// Half the length of the native left watch face along the forearm: its widest
// element (the health bar) is about a third of the HUD canvas width.
inline float watchHalfLength(float wristScale) { return .5f * wristScale * .34f; }
// Where the voice panel's hand-side edge sits behind the controller: past the
// native face toward the elbow with a 1 cm gap, plus both offsets.
inline float panelEdge(float wristScale, float wristOffset, float panelOffset) {
    return WatchAlong + wristOffset + watchHalfLength(wristScale) + .01f + panelOffset;
}
// Watch-style visibility: 0 unless the face turns toward the eyes, 1 when it
// faces them. `facing` is the cosine between the face's normal and the
// direction to the head.
constexpr float FadeStart = .45f, FadeFull = .75f;
inline float watchFade(float facing) {
    if (!(facing > FadeStart)) return 0;
    if (facing >= FadeFull) return 1;
    const float t = (facing - FadeStart) / (FadeFull - FadeStart);
    return t * t * (3 - 2 * t);
}
// Not while aiming: a controller pointing away from the head (along the line
// from the head to the hand) hides the panel even when the forearm faces up
// at the eyes (aiming low). `pointing` is the cosine between the controller's
// pointing direction and the head-to-hand direction: about 0 or less reading
// a watch across the body, 0.6-0.8 aiming (lab V1085/V1086).
constexpr float AimFadeStart = .3f, AimHidden = .55f;
inline float aimFade(float pointing) { return 1 - watchFade(FadeStart + (pointing - AimFadeStart) * (FadeFull - FadeStart) / (AimHidden - AimFadeStart)); }
inline float pointing(const Pose &aim, Vec3 head) {
    const Vec3 forward = rotate(normalize(aim.q), Vec3{0, 0, -1});
    Vec3 to = aim.p - head;
    const float length = std::sqrt(dot(to, to));
    if (!(length > 1e-4f)) return 0;
    return dot(forward, to * (1 / length));
}
inline float facing(const Pose &watch, Vec3 head) {
    const Vec3 normal = rotate(normalize(watch.q), Vec3{0, 0, 1});
    Vec3 to = head - watch.p;
    const float length = std::sqrt(dot(to, to));
    if (!(length > 1e-4f)) return 0;
    to = to * (1 / length);
    return dot(normal, to);
}
// An RGBA (0xRRGGBBAA) or ARGB colour with its alpha scaled.
inline uint32_t fadeRgba(uint32_t rgba, float fade) {
    const float a = float(rgba & 0xffu) * (fade < 0 ? 0 : fade > 1 ? 1 : fade);
    return (rgba & 0xffffff00u) | uint32_t(std::lround(a));
}
inline uint32_t fadeArgb(uint32_t argb, float fade) {
    const float a = float(argb >> 24) * (fade < 0 ? 0 : fade > 1 ? 1 : fade);
    return (argb & 0x00ffffffu) | uint32_t(std::lround(a)) << 24;
}

// The local microphone, as voice chat's audio thread last saw it.
enum class Mic : uint8_t {
    Off,         // [Voice] Microphone=0.
    Idle,        // Nobody to talk to (no voice session): nothing is captured.
    Unavailable, // A session, but no microphone (none found, or it failed to open).
    Open,        // Open mic: listening, sends while you speak.
    Ready,       // Hand to mouth: listening, sends while a controller is at the mouth.
    Armed,       // Hand to mouth: a controller is at the mouth (sending once you speak).
    Sending,     // Transmitting.
};
inline const char *micLabel(Mic m) {
    switch (m) {
    case Mic::Off: return "Mic off";
    case Mic::Idle: return "Mic idle";
    case Mic::Unavailable: return "No mic";
    case Mic::Open: return "Mic open";
    case Mic::Ready: return "Hand to mouth";
    case Mic::Armed: return "Mic at mouth";
    case Mic::Sending: return "Talking";
    }
    return "";
}
// The state from the audio thread's view: `mode` [Voice] Microphone (0 off,
// 1 open mic, 2 hand to mouth); `session` someone to talk to; `capturing` a
// microphone (or the lab's synthetic talker) delivers; `atMouth` a controller
// held at the mouth; `sending` a talkspurt is going out.
inline Mic micState(int mode, bool session, bool capturing, bool atMouth, bool sending) {
    if (mode == 0) return Mic::Off;
    if (!session) return Mic::Idle;
    if (!capturing) return Mic::Unavailable;
    if (sending) return Mic::Sending;
    if (mode == 2) return atMouth ? Mic::Armed : Mic::Ready;
    return Mic::Open;
}

} // namespace ss2vr::wrist_panel
