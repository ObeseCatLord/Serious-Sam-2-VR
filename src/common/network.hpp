#pragma once

// Portable SS2 VR multiplayer payloads.  The native adapter owns CString framing,
// Engine RPC delivery, player lifecycle, inventory, cadence, and server authority.
#include "math.hpp"
#include "persona.hpp"
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

namespace ss2vr::network {

constexpr std::string_view CarrierTag = "~SS2VR1~";
constexpr size_t MaxCarrierAscii = 512;
constexpr uint8_t WireVersion = 13;
constexpr uint8_t HandMask = 0x03;
constexpr uint8_t PoseValidMask = 0x07; // bit 0: head, bits 1/2: left/right grip.
// Presentation and gesture freshness: a remote body or a gesture observation
// older than this is stale.
constexpr uint64_t MaxPoseAgeMs = 200;
// Input transport (wire 8; wire 9 adds Monke). A client streams its newest Pose (head, hands and
// every button level) unreliably at a fixed rate; the server applies the newest
// by sequence. Presses and releases need no acknowledgement: each Pose carries
// cumulative per-hand press counters (pressSerial, gesturePressSerial) that the
// server diffs once per simulation interval (PeerInput::freeze), so a lost or
// coalesced Pose can neither drop nor repeat a press. Acks only carry the
// capability (Hello reply), the intent epochs and a lease heartbeat.
//
// The client keeps its capability (and predicts its own fire) while the server's
// Acks keep coming (heartbeat LeaseHeartbeatMs); the server keeps a client's
// newest Pose as authority (fire, hand aim) for AuthorityPoseAgeMs after it
// arrived: several stream periods, so a burst of lost packets does not drop a
// held trigger, but short enough that a stalled client stops firing.
constexpr uint64_t CapabilityLeaseMs = 1000;
constexpr uint64_t AuthorityPoseAgeMs = 500;
constexpr uint64_t LeaseHeartbeatMs = 250;
// A lapsed lease (no Ack for CapabilityLeaseMs) keeps its capability this long
// for the server's next Ack to resume it, before renegotiating under a new nonce.
constexpr uint64_t LeaseResumeWindowMs = 3000;
// New intent epochs go out at once, but at most this often per client: a dead
// player's interval is aborted (new epochs) every server tick.
constexpr uint64_t EpochAckMinMs = 100;
// Server, after each interval: whether a client is due an Ack (new epochs, or
// the heartbeat while its stream is live).
inline bool ackDue(bool epochsChanged, bool streamLive, uint64_t now, uint64_t lastAckMs) {
    const uint64_t since = now >= lastAckMs ? now - lastAckMs : 0;
    return (epochsChanged && (!lastAckMs || since >= EpochAckMinMs)) || (streamLive && since >= LeaseHeartbeatMs);
}
// A client frame gap longer than this is the client's own stall (level load,
// hitch): it does not count against the lease, which times the server's silence.
constexpr uint64_t ClientStallMs = 250;
// At most this much of a stall is forgiven: a level load or a long cutscene still
// expires the lease, as before (the next level hands the client a new player).
constexpr uint64_t MaxForgivenStallMs = 2000;
// Stream rate ([Multiplayer] PoseStreamHz), fitted to the client's upload limit
// (cli_iMaxOutBPS) beside controls and voice, never below the minimum: the
// stream is the only input path, so it is never off.
constexpr unsigned InputStreamDefaultHz = 60, InputStreamMinHz = 20, InputStreamMaxHz = 90;
// Upload reserved beside the stream (controls, voice) and one Pose on the wire
// (carrier ASCII, length prefix, RPC framing).
constexpr unsigned StreamReserveBytesPerSecond = 9000, InputPoseWireBytes = 316;
// The server accepts at most this many Poses per second from one client (the
// stream plus Poses sent at once on a button edge).
constexpr unsigned MaxPosesPerSecond = 2 * InputStreamMaxHz;
inline unsigned inputStreamHz(unsigned requested, int32_t uploadBytesPerSecond) {
    unsigned hz = requested < InputStreamMinHz ? InputStreamMinHz : requested > InputStreamMaxHz ? InputStreamMaxHz : requested;
    const unsigned room = uploadBytesPerSecond > int32_t(StreamReserveBytesPerSecond) ?
        (unsigned(uploadBytesPerSecond) - StreamReserveBytesPerSecond) / InputPoseWireBytes : 0;
    if (room < hz) hz = room;
    return hz < InputStreamMinHz ? InputStreamMinHz : hz;
}
// The client's capability lease: the time since the server's last ACK, minus
// the client's own stall still in progress (no frame since lastSeen for longer
// than ClientStallMs). Without that, a 0.6 s local hitch expired the lease on
// the wall clock and turned VR play off although the server never went quiet.
inline bool leaseLive(uint64_t now, uint64_t lastAck, uint64_t lastSeen) {
    if (!lastAck || now < lastAck) return false;
    uint64_t age = now - lastAck;
    if (lastSeen && now >= lastSeen && now - lastSeen > ClientStallMs) {
        const uint64_t stall = now - lastSeen < MaxForgivenStallMs ? now - lastSeen : MaxForgivenStallMs;
        age = age > stall ? age - stall : 0;
    }
    return age <= CapabilityLeaseMs;
}
// At the first frame after a stall: the ACK time moved past the stall, as
// leaseLive already counted it (never later than now).
inline uint64_t settleClientStall(uint64_t now, uint64_t lastAck, uint64_t lastSeen) {
    if (!lastAck || !lastSeen || now < lastSeen || now - lastSeen <= ClientStallMs) return lastAck;
    const uint64_t stall = now - lastSeen < MaxForgivenStallMs ? now - lastSeen : MaxForgivenStallMs;
    const uint64_t moved = lastAck + stall;
    return moved < now ? moved : now;
}
// Cumulative counters compare modulo 2^16 (a backlog never comes near 2^15).
inline int serialAdvance(uint16_t value, uint16_t previous) {
    return int(int16_t(uint16_t(value - previous)));
}

enum class Kind : uint8_t { Hello = 1, Ack = 2, Pose = 3, Relay = 4, Voice = 5, VoiceRelay = 6, Identity = 7,
                            IdentityRelay = 8 };
enum class ParseResult : uint8_t { NotMod, Malformed, Valid };

struct Hello {
    uint64_t nonce = 0;
};
// Server to client: sequence 0 answers a Hello (it names the server nonce of the
// new capability); otherwise the newest Pose sequence the server accepted. Every
// Ack refreshes the client's lease and carries the current per-hand intent
// epochs (zero on a retired capability: no lease, no intent).
struct Ack {
    uint64_t clientNonce = 0;
    uint64_t serverNonce = 0;
    uint32_t acceptedSequence = 0;
    uint32_t intentEpoch[2]{};
    uint8_t flags = 0; // AckFlags: what this server allows (wire 9).
};
enum AckFlags : uint8_t { AckAllowMonke = 1 };
// Monke arm locomotion (wire 9). The client runs the hand solver against its
// own world and predicted body. While a hand is planted it sends where its
// predicted body is (monkeBody, world metres) and how fast the hands move it
// (monkeVelocity, without gravity); the server steers the authority body to
// that position each of its ticks while the Pose is fresh, capped. Steering to
// a position, not replaying a rate, converges whatever the two tick rates are.
// A release fling is counted (monkeFlingSerial) and carried for a while, so a
// lost Pose neither drops nor repeats it.
enum MonkeMask : uint8_t { MonkeHold = 1, MonkeFling = 2 };
// Co-op grip pickup (wire 10). A client has no authority over props: its grab
// scan finds one and the Pose carries the request, the hand whose grip holds it
// (carryMask), a count of requests (carrySerial: a new one is taken once) and
// where the prop is (carryTarget, world metres). The server takes the prop
// nearest that point for the client's player and drops it when the mask clears.
// Thrown by a co-op client's hand (wire 11): the client's own throw, repeated in
// the Pose for a while and counted, so a lost Pose neither drops nor repeats it.
// ThrowCarried: the carried prop leaves with throwVelocity (world, m/s).
// ThrowGrenade: the native grenade throw starts at grenadeFrom (world metres)
// along grenadeDirection (unit), which the authority's avatar cannot know.
// RideAim (wire 12): where a riding client's laser rests (rideTarget, world
// metres). The replicated look is only an angle from the ride's eye; the shot
// leaves the muzzle beside it and has to meet the laser's end.
// SkipRideAnimation (wire 13): the client's Instant rides option; the server owns
// the enter and exit sequence and skips it for that client. No payload.
enum ThrowMask : uint8_t { ThrowCarried = 1, ThrowGrenade = 2, RideAim = 4, SkipRideAnimation = 8 };
constexpr float ThrowWireMaxSpeed = 60;     // m/s: anything faster is malformed.
constexpr unsigned ThrowExtraWireBytes = 60; // Over InputPoseWireBytes at most, only while a throw repeats.
constexpr uint64_t GrenadePressMs = 200;    // A client's throw command is held this long.
constexpr uint64_t ThrowRepeatMs = 500;     // A client repeats its newest throw this long.
constexpr uint64_t GrenadeRepeatMs = 1000;  // The grenade's command and its aim travel separately.
constexpr float GrenadeReach = 2.5f;        // The grenade starts within an arm's reach of the avatar's eyes.
constexpr float CarryWireMaxCoordinate = 1e6f;
constexpr float MonkeWireMaxSpeed = 20;    // m/s: anything faster is malformed.
constexpr uint64_t MonkeHoldAgeMs = 100;   // A hold older than this is not applied.
constexpr uint64_t MonkeFlingCarryMs = 300; // A client repeats its newest fling this long.
// All positions are metres relative to the player's body.  Grip orientations are
// runtime aim orientations; their positions are the calibrated physical grips.
struct PosePacket {
    uint64_t clientNonce = 0;
    uint64_t serverNonce = 0;
    uint32_t sequence = 0;
    uint32_t trackingGeneration = 0;
    Pose head{};
    Pose grip[2]{};
    uint8_t validMask = 0;
    uint8_t physicalDownMask = 0;
    uint8_t fireMask = 0;
    // Interval pulses: a press the server rebuilt from the press counters for
    // one native simulation interval (a tap, or a press coalesced with its
    // release) without turning the released level into a held fire state. Set
    // only by the server (PeerInput::freeze) and in its relays; a client's are
    // ignored.
    uint8_t pulseMask = 0;
    uint8_t wheelOrEquipBlockedMask = 0;
    // Current held zoom intent, separate from historical primary-fire pulses.
    uint8_t zoomMask = 0;
    uint8_t pulseZoomMask = 0;
    // Raw action state is distinct from filtered intent.  In particular, an
    // inactive OpenXR action cannot be mistaken for an up/neutral sample.
    uint8_t zoomPhysicalDownMask = 0, zoomSampleEligibleMask = 0, primarySampleEligibleMask = 0;
    // This sample was actually observed below the raw release threshold. A
    // clear hysteresis latch or cumulative release serial alone is insufficient.
    uint8_t primaryNeutralSampleMask = 0;
    uint32_t intentEpoch[2]{};
    uint32_t releasedSerial[2]{}, primaryInputGeneration[2]{};
    uint32_t zoomReleasedSerial[2]{}, zoomInputGeneration[2]{};
    // Canonical 0..16 weapon IDs only.  These are never native weapon handles.
    int16_t requestedWeapon[2]{-1, -1};
    int16_t nativeWeaponId[2]{-1, -1};
    // Physical gesture observations are never manual trigger/history evidence.
    // Quiet identifies a persistent witness in this stream, not a repeat bit.
    uint8_t gestureEligibleMask = 0, gestureDownMask = 0, gestureQuietMask = 0, gesturePulseMask = 0;
    uint32_t gestureGeneration[2]{};
    uint64_t gestureSequence[2]{}, gestureTickMs[2]{};
    uint64_t gestureQuietSequence[2]{}, gestureQuietTickMs[2]{};
    // Cumulative admitted presses per slot since the capability began: fire
    // (fireMask rising edges) and gesture (gestureDownMask rising edges).
    uint16_t pressSerial[2]{}, gesturePressSerial[2]{};
    // Monke (MonkeMask): the body velocity to hold while planted, and the
    // newest release fling with its count.
    uint8_t monkeMask = 0;
    uint16_t monkeFlingSerial = 0;
    Vec3 monkeVelocity{}, monkeFling{}, monkeBody{};
    // Grip pickup (wire 10): see CarryWireMaxCoordinate.
    uint8_t carryMask = 0;
    uint16_t carrySerial = 0;
    Vec3 carryTarget{};
    // Throws (wire 11): see ThrowMask.
    uint8_t throwMask = 0;
    uint16_t throwSerial = 0, grenadeSerial = 0;
    Vec3 throwVelocity{}, grenadeFrom{}, grenadeDirection{};
    Vec3 rideTarget{}; // Wire 12: see RideAim.
};
// The direction from a muzzle to that laser end, when it lies ahead of the look the
// server itself has (at least `cosine` of it) and not on the ride's own body.
inline bool rideAimDirection(const PosePacket &p, Vec3 from, Vec3 look, float cosine, Vec3 &out) {
    if (!(p.throwMask & RideAim)) return false;
    const Vec3 d = p.rideTarget - from;
    const float n = std::sqrt(dot(d, d));
    if (!std::isfinite(n) || n <= 4 || !(dot(d, look) > cosine * n)) return false;
    out = d * (1 / n);
    return true;
}
inline bool monkeSpeedValid(Vec3 v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) &&
           v.x * v.x + v.y * v.y + v.z * v.z <= MonkeWireMaxSpeed * MonkeWireMaxSpeed;
}
inline uint8_t intervalZoomMask(const PosePacket &pose) {
    // An UNZOOMED historical shot must override a newer zoomed held level too.
    return uint8_t((pose.zoomMask & ~pose.pulseMask) | pose.pulseZoomMask);
}
inline bool matchesIntentEpoch(const PosePacket &pose, unsigned hand, uint32_t liveEpoch) {
    return hand < 2 && liveEpoch && pose.intentEpoch[hand] == liveEpoch;
}
inline bool currentIntentSample(const PosePacket &captured, const PosePacket &live,
                                unsigned hand, uint32_t liveEpoch) {
    return matchesIntentEpoch(captured, hand, liveEpoch) && matchesIntentEpoch(live, hand, liveEpoch) &&
           captured.clientNonce == live.clientNonce && captured.serverNonce == live.serverNonce &&
           captured.sequence == live.sequence && captured.trackingGeneration == live.trackingGeneration;
}
inline void invalidateGestureIntents(PosePacket &pose, uint8_t hands) {
    const auto keep = uint8_t(~(hands & HandMask));
    pose.gestureEligibleMask &= keep; pose.gestureDownMask &= keep;
    pose.gestureQuietMask &= keep; pose.gesturePulseMask &= keep;
    for (unsigned hand = 0; hand < 2; ++hand)
        if (hands & (1u << hand)) {
            pose.gestureGeneration[hand] = 0;
            pose.gestureSequence[hand] = pose.gestureTickMs[hand] = 0;
            pose.gestureQuietSequence[hand] = pose.gestureQuietTickMs[hand] = 0;
        }
}
inline void invalidateWeaponIntents(PosePacket &pose, uint8_t hands) {
    const auto keep = uint8_t(~(hands & HandMask));
    pose.fireMask &= keep;
    pose.pulseMask &= keep;
    pose.zoomMask &= keep;
    pose.pulseZoomMask &= keep;
    invalidateGestureIntents(pose, hands);
    // Physical held/release witnesses stay native input, not synthetic releases.
}
inline void cancelWeaponRequests(PosePacket &pose, uint8_t hands) {
    for (unsigned hand = 0; hand < 2; ++hand)
        if (hands & (1u << hand))
            pose.requestedWeapon[hand] = -1;
}
struct Relay {
    PosePacket pose{};
    uint32_t subjectAvatar = 0;
    uint32_t subjectIncarnation = 0;
};
// Voice chat: Opus frames of one talk spurt. A client sends its own to the
// server (Voice); the server forwards each to every other negotiated mod peer
// (VoiceRelay, naming the speaker's avatar). Nonces bind both to the sender's
// or recipient's negotiated capability, as for poses. Unreliable transport:
// a lost packet is concealed by the receiver's decoder.
constexpr unsigned MaxVoiceFrames = 4, MaxVoiceFrameBytes = 120;
// START: the first packet of a talk spurt; END: its last (may carry no frames).
constexpr uint8_t VoiceStart = 1, VoiceEnd = 2;
struct VoicePacket {
    uint64_t clientNonce = 0, serverNonce = 0;
    uint32_t firstFrame = 0; // Sender's 20 ms frame counter of frames[0]; frame i is firstFrame + i.
    uint8_t talkspurt = 0;   // Per talk spurt, never 0.
    uint8_t flags = 0, frameCount = 0;
    uint8_t frameBytes[MaxVoiceFrames]{};
    uint8_t frames[MaxVoiceFrames][MaxVoiceFrameBytes]{};
};
struct VoiceRelay {
    VoicePacket voice{};
    uint32_t subjectAvatar = 0;
    uint32_t subjectIncarnation = 0;
};
// Name tags: a client names its Steam account (Identity, bound to its
// negotiated capability by both nonces); the server forwards each to every
// other negotiated peer (IdentityRelay, recipient's nonces, naming the
// subject's avatar). Added without a wire version change: builds before these
// kinds parse them as malformed and drop them (a server logs the first 32),
// so mixed versions keep working and show game names.
struct Identity {
    uint64_t clientNonce = 0, serverNonce = 0;
    uint64_t steamId = 0;     // SteamID64; 0 when unknown.
    uint8_t nameBytes = 0;    // sanitizePersona UTF-8 (fixed storage: no heap
    char name[MaxPersonaBytes]{}; // owner in messages that cross native calls).
    std::string_view view() const { return {name, nameBytes <= MaxPersonaBytes ? nameBytes : 0u}; }
    void assign(std::string_view text) {
        nameBytes = uint8_t(text.size() <= MaxPersonaBytes ? text.size() : 0);
        std::memcpy(name, text.data(), nameBytes);
    }
};
struct IdentityRelay {
    Identity identity{};
    uint32_t subjectAvatar = 0;
    uint32_t subjectIncarnation = 0;
};
inline bool validateIdentity(const Identity &v) {
    return v.clientNonce && v.serverNonce && v.nameBytes <= MaxPersonaBytes && (v.steamId || v.nameBytes) &&
           sanitizePersona(v.view()) == v.view();
}
inline bool validateVoice(const VoicePacket &v) {
    if (!v.clientNonce || !v.serverNonce || !v.talkspurt || v.frameCount > MaxVoiceFrames ||
        (v.flags & ~(VoiceStart | VoiceEnd)))
        return false;
    if (!v.frameCount && !(v.flags & VoiceEnd))
        return false;
    for (unsigned i = 0; i < v.frameCount; ++i)
        if (!v.frameBytes[i] || v.frameBytes[i] > MaxVoiceFrameBytes)
            return false;
    return true;
}
struct Message {
    Kind kind = Kind::Hello;
    Hello hello{};
    Ack ack{};
    PosePacket pose{};
    Relay relay{};
    VoicePacket voice{};
    VoiceRelay voiceRelay{};
    Identity identity{};
    IdentityRelay identityRelay{};
};

inline bool validWeaponId(int16_t id) {
    return id >= -1 && id <= 16 && id != 14;
}
inline bool finite(float f) {
    return std::isfinite(f);
}
inline bool finitePose(const Pose &p) {
    return finite(p.p.x) && finite(p.p.y) && finite(p.p.z) && finite(p.q.x) && finite(p.q.y) &&
           finite(p.q.z) && finite(p.q.w);
}
inline bool normalizeWirePose(Pose &p, float maximumTranslation) {
    if (!finitePose(p))
        return false;
    const float translation2 = p.p.x * p.p.x + p.p.y * p.p.y + p.p.z * p.p.z;
    if (!finite(translation2) || translation2 > maximumTranslation * maximumTranslation)
        return false;
    const float length2 = p.q.x * p.q.x + p.q.y * p.q.y + p.q.z * p.q.z + p.q.w * p.q.w;
    if (!finite(length2))
        return false;
    const float length = std::sqrt(length2);
    // Permit normal floating point drift, but do not turn arbitrary data into a pose.
    if (length < .95f || length > 1.05f)
        return false;
    p.q.x /= length;
    p.q.y /= length;
    p.q.z /= length;
    p.q.w /= length;
    return true;
}
// Shared by the wire validator and local raw-capture composition. This does not
// validate transport identity or grant input; it only checks the existing volume.
inline bool validatePoseCoordinates(PosePacket &p) {
    if (!normalizeWirePose(p.head, MaximumHeadTranslation + TrackingBoundsSlack) ||
        !normalizeWirePose(p.grip[0], MaximumHandTranslation + TrackingBoundsSlack) ||
        !normalizeWirePose(p.grip[1], MaximumHandTranslation + TrackingBoundsSlack) ||
        !headTranslationValid(p.head.p))
        return false;
    for (unsigned hand = 0; hand != 2; ++hand)
        if ((p.validMask & (2u << hand)) ? !handTranslationInVolume(p.grip[hand].p)
                                       : !handTranslationValid(p.head.p, p.grip[hand].p))
            return false;
    return true;
}
inline bool validGestureHand(const PosePacket &p, unsigned hand) {
    if (hand >= 2) return false;
    const uint8_t bit = uint8_t(1u << hand);
    const bool eligible = (p.gestureEligibleMask & bit) != 0, quiet = (p.gestureQuietMask & bit) != 0;
    if (!eligible)
        return !((p.gestureDownMask | p.gestureQuietMask | p.gesturePulseMask) & bit) &&
            !p.gestureGeneration[hand] && !p.gestureSequence[hand] && !p.gestureTickMs[hand] &&
            !p.gestureQuietSequence[hand] && !p.gestureQuietTickMs[hand];
    if (!(p.validMask & 1) || !(p.validMask & (bit << 1)) || (p.wheelOrEquipBlockedMask & bit) ||
        p.nativeWeaponId[hand] != 0 || p.requestedWeapon[hand] >= 0 ||
        !p.gestureGeneration[hand] || !p.gestureSequence[hand] || !p.gestureTickMs[hand]) return false;
    if (!quiet) return !p.gestureQuietSequence[hand] && !p.gestureQuietTickMs[hand];
    return p.gestureQuietSequence[hand] && p.gestureQuietTickMs[hand] &&
        p.gestureQuietSequence[hand] <= p.gestureSequence[hand] &&
        p.gestureQuietTickMs[hand] <= p.gestureTickMs[hand] &&
        ((p.gestureQuietSequence[hand] == p.gestureSequence[hand]) ==
         (p.gestureQuietTickMs[hand] == p.gestureTickMs[hand])) &&
        (!(p.gestureDownMask & bit) || p.gestureQuietSequence[hand] < p.gestureSequence[hand]);
}
inline bool validatePose(PosePacket &p) {
    if (!p.clientNonce || !p.serverNonce || !p.sequence || !p.trackingGeneration ||
        (p.validMask & ~PoseValidMask) || (p.physicalDownMask & ~HandMask) || (p.fireMask & ~HandMask) ||
        (p.pulseMask & ~HandMask) || (p.wheelOrEquipBlockedMask & ~HandMask) ||
        (p.zoomMask & ~HandMask) || (p.pulseZoomMask & ~p.pulseMask) ||
        (p.zoomPhysicalDownMask & ~HandMask) || (p.zoomSampleEligibleMask & ~HandMask) ||
        (p.primarySampleEligibleMask & ~HandMask) || (p.primaryNeutralSampleMask & ~HandMask) ||
        (p.primaryNeutralSampleMask & ~p.primarySampleEligibleMask) ||
        (p.primaryNeutralSampleMask & p.physicalDownMask) ||
        ((p.gestureEligibleMask | p.gestureDownMask | p.gestureQuietMask | p.gesturePulseMask) & ~HandMask))
        return false;
    if ((p.fireMask && !(p.validMask & 1)) || (p.fireMask & ~(p.validMask >> 1)) ||
        (p.fireMask & ~p.physicalDownMask) || (p.fireMask & p.wheelOrEquipBlockedMask))
        return false;
    if ((p.pulseMask && !(p.validMask & 1)) || (p.pulseMask & ~(p.validMask >> 1)) ||
        (p.pulseMask & p.wheelOrEquipBlockedMask))
        return false;
    if ((p.zoomMask && !(p.validMask & 1)) || (p.zoomMask & ~(p.validMask >> 1)) ||
        (p.zoomMask & p.wheelOrEquipBlockedMask) ||
        (p.zoomMask & ~(p.zoomPhysicalDownMask & p.zoomSampleEligibleMask)))
        return false;
    if (!validatePoseCoordinates(p))
        return false;
    if ((p.monkeMask & ~(MonkeHold | MonkeFling)) ||
        ((p.monkeMask & MonkeHold) ? !monkeSpeedValid(p.monkeVelocity) || !std::isfinite(p.monkeBody.x) ||
                                     !std::isfinite(p.monkeBody.y) || !std::isfinite(p.monkeBody.z) ||
                                     std::abs(p.monkeBody.x) > 1e6f || std::abs(p.monkeBody.y) > 1e6f || std::abs(p.monkeBody.z) > 1e6f
                                   : (p.monkeVelocity.x || p.monkeVelocity.y || p.monkeVelocity.z ||
                                      p.monkeBody.x || p.monkeBody.y || p.monkeBody.z)) ||
        ((p.monkeMask & MonkeFling) ? !monkeSpeedValid(p.monkeFling) || !p.monkeFlingSerial
                                    : (p.monkeFling.x || p.monkeFling.y || p.monkeFling.z)))
        return false;
    if ((p.carryMask & ~HandMask) || (p.carryMask & (p.carryMask - 1)) ||
        (p.carryMask ? !(std::isfinite(p.carryTarget.x) && std::isfinite(p.carryTarget.y) &&
                         std::isfinite(p.carryTarget.z) && std::abs(p.carryTarget.x) <= CarryWireMaxCoordinate &&
                         std::abs(p.carryTarget.y) <= CarryWireMaxCoordinate &&
                         std::abs(p.carryTarget.z) <= CarryWireMaxCoordinate)
                     : (p.carryTarget.x || p.carryTarget.y || p.carryTarget.z)))
        return false;
    const auto within = [](Vec3 v, float limit) {
        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) && std::abs(v.x) <= limit &&
               std::abs(v.y) <= limit && std::abs(v.z) <= limit;
    };
    const auto none = [](Vec3 v) { return !v.x && !v.y && !v.z; };
    if ((p.throwMask & ~(ThrowCarried | ThrowGrenade | RideAim | SkipRideAnimation)) ||
        ((p.throwMask & RideAim) ? !within(p.rideTarget, CarryWireMaxCoordinate) : !none(p.rideTarget)) ||
        ((p.throwMask & ThrowCarried) ? !p.throwSerial || !within(p.throwVelocity, ThrowWireMaxSpeed)
                                      : p.throwSerial || !none(p.throwVelocity)) ||
        ((p.throwMask & ThrowGrenade)
             ? !p.grenadeSerial || !within(p.grenadeFrom, CarryWireMaxCoordinate) || !within(p.grenadeDirection, 1.01f) ||
                   dot(p.grenadeDirection, p.grenadeDirection) < .9f
             : p.grenadeSerial || !none(p.grenadeFrom) || !none(p.grenadeDirection)))
        return false;
    for (unsigned hand = 0; hand != 2; ++hand) {
        if (!validGestureHand(p, hand)) return false;
        if (!validWeaponId(p.requestedWeapon[hand]) || !validWeaponId(p.nativeWeaponId[hand]))
            return false;
        if (((p.zoomMask | p.pulseZoomMask) & (1u << hand)) &&
            (p.nativeWeaponId[hand] != 13 || p.requestedWeapon[hand] >= 0))
            return false;
    }
    return true;
}
// ReverseMapEntityHandle converts the local client handle to the server wire
// handle used by the VM.  The wire handle is intentionally not locally
// resolvable.
inline uint32_t outboundTargetHandle(bool client, uint32_t localHandle, uint32_t serverWireHandle) {
    return client ? serverWireHandle : localHandle;
}
inline bool outboundHandlesValid(bool localSourceResolved, uint32_t wireHandle) {
    return localSourceResolved && wireHandle != 0;
}

// Local-only provenance. Never serialized or treated as a movement receipt.
// origin/turn are the CURRENT source rig when submitted; head/grips below are
// raw calibrated tracking-space poses, before any tracking-volume clamp.
struct LocalCaptureFrame {
    Pose origin{};
    float turn = 0;
    uint32_t avatar = 0, producer = 0, session = 0, reference = 0;
    uint32_t trackingEpoch = 0, trackingGeneration = 0;
    uint64_t sequence = 0, tickMs = 0;
};
struct LocalPoseCapture {
    LocalCaptureFrame frame;
    Pose head{}, grip[2]{};
};
inline bool sameCaptureOwner(const LocalCaptureFrame &a, const LocalCaptureFrame &b) {
    return a.avatar == b.avatar && a.producer == b.producer && a.session == b.session &&
           a.reference == b.reference && a.trackingEpoch == b.trackingEpoch &&
           a.trackingGeneration == b.trackingGeneration;
}
inline bool captureNotOlder(const LocalCaptureFrame &current, const LocalCaptureFrame &previous) {
    return current.sequence >= previous.sequence && current.tickMs >= previous.tickMs &&
           (current.sequence != previous.sequence || current.tickMs == previous.tickMs);
}
inline bool validRawCapturePose(const Pose &pose) {
    if (!finitePose(pose)) return false;
    const auto q = pose.q;
    const double norm = double(q.x)*q.x + double(q.y)*q.y + double(q.z)*q.z + double(q.w)*q.w;
    return std::abs(norm - 1.0) <= 32 * std::numeric_limits<float>::epsilon();
}
inline bool validLocalCapture(const LocalPoseCapture &capture, uint32_t trackingGeneration, uint64_t now,
                              uint8_t activeHands) {
    const auto &f = capture.frame;
    if (!(f.avatar && f.producer && f.session && f.reference && f.trackingEpoch &&
           f.trackingGeneration && f.trackingGeneration == trackingGeneration && f.sequence &&
           f.tickMs && now >= f.tickMs && now - f.tickMs < MaxPoseAgeMs &&
           std::isfinite(f.turn) && validRawCapturePose(f.origin) &&
           validRawCapturePose(capture.head)) || (activeHands & ~HandMask)) return false;
    for (unsigned hand = 0; hand < 2; ++hand)
        if ((activeHands & (1u << hand)) && !validRawCapturePose(capture.grip[hand])) return false;
    return true;
}
inline bool relativeCapturedHead(const LocalCaptureFrame &current, const Pose &rawHead, Pose &head) {
    head = relativeTracking(current.origin, rawHead);
    return finitePose(head) &&
        std::isfinite(dot(Vec3{head.p.x, 0, head.p.z}, Vec3{head.p.x, 0, head.p.z}));
}
inline bool composeCapturedHand(const LocalCaptureFrame &current, const Pose &rawHead,
                                const Pose &rawGrip, Pose &result) {
    // Reject overflowing intermediates before the clamps could hide them.
    Pose head;
    if (!relativeCapturedHead(current, rawHead, head)) return false;
    const auto grip = relativeTracking(current.origin, rawGrip);
    const auto reach = grip.p - head.p;
    if (!finitePose(grip) ||
        !std::isfinite(dot(reach, reach)))
        return false;
    result = bodyHandTracking(current.origin, current.turn, rawHead, rawGrip);
    return finitePose(result);
}
inline bool composeLocalPose(PosePacket &pose, const LocalPoseCapture &capture, uint64_t now) {
    if (!validLocalCapture(capture, pose.trackingGeneration, now, uint8_t(pose.validMask >> 1))) return false;
    Pose head;
    if (!relativeCapturedHead(capture.frame, capture.head, head)) return false;
    auto composed = pose;
    composed.head = bodyHeadTracking(capture.frame.origin, capture.frame.turn, capture.head);
    for (unsigned hand = 0; hand != 2; ++hand) {
        // Inactive hands retain the existing canonical current-head position.
        if (!(pose.validMask & (2u << hand))) composed.grip[hand] = Pose{{}, composed.head.p};
        else if (!composeCapturedHand(capture.frame, capture.head, capture.grip[hand], composed.grip[hand]))
            return false;
    }
    if (!validatePoseCoordinates(composed)) return false;
    pose = composed;
    return true;
}
// Ignore a missing tracking sample without treating it as a release.
inline bool carryInputLive(const PosePacket &p, bool fresh) {
    return fresh && (p.validMask & 1) && (!p.carryMask || ((p.validMask >> 1) & p.carryMask));
}
enum class CarryStep { Wait, Drop, Take };
inline CarryStep carryStep(const PosePacket &p, uint16_t serial, bool carrying, bool ownsProp,
                           uint64_t now, uint64_t lastTake) {
    // A new request also proves the previous grip was released, even if
    // the intermediate neutral pose was coalesced by the transport.
    if (ownsProp && (!p.carryMask || p.carrySerial != serial)) return CarryStep::Drop;
    if (!p.carryMask || p.carrySerial == serial || carrying ||
        (lastTake && (now < lastTake || now - lastTake < 250))) return CarryStep::Wait;
    return CarryStep::Take;
}
inline bool monkeInputLive(const PosePacket &p, uint64_t age) {
    return (p.validMask & 1) && (p.validMask & 6) && age <= MonkeHoldAgeMs;
}
// Coordinate rejection does not reject the connection. An inactive snapshot
// still carries native capability/retirement metadata, never an invented release.
inline bool prepareLocalPose(PosePacket &pose, const LocalPoseCapture &capture,
                             const LocalCaptureFrame &previous, uint32_t avatar, uint64_t now) {
    if ((pose.validMask & 1) && capture.frame.avatar == avatar &&
        (!previous.avatar || !sameCaptureOwner(capture.frame, previous) ||
         captureNotOlder(capture.frame, previous)) && composeLocalPose(pose, capture, now))
        return true;
    pose.validMask = 0;
    pose.head = pose.grip[0] = pose.grip[1] = {};
    invalidateWeaponIntents(pose, HandMask);
    cancelWeaponRequests(pose, HandMask);
    pose.wheelOrEquipBlockedMask |= HandMask;
    pose.primarySampleEligibleMask = pose.primaryNeutralSampleMask = pose.zoomSampleEligibleMask = 0;
    return false;
}

// Shared provenance admission inside the existing local/peer owners. This is
// transport quiet/rearm only: it cannot establish native consumed-low.
struct GestureAdmission {
    // Monotonic stream generation within a capability, including producer and
    // binding replacement. A new generation may restart its source sequence.
    uint32_t generation = 0;
    uint64_t sequence = 0, tickMs = 0, quietSequence = 0, quietTickMs = 0, receivedMs = 0;
    uint64_t afterSequence = 0, afterTickMs = 0;
    bool armed = false, down = false;
    void requireQuiet() {
        armed = false; afterSequence = sequence; afterTickMs = tickMs;
    }
    bool observe(const PosePacket &p, unsigned hand, uint64_t now) {
        if (hand >= 2) return false;
        const auto bit = uint8_t(1u << hand);
        if (!(p.gestureEligibleMask & bit) || !validGestureHand(p, hand)) {
            requireQuiet(); return false;
        }
        if (p.gestureGeneration[hand] < generation) return false;
        if (p.gestureGeneration[hand] != generation) {
            *this = {}; generation = p.gestureGeneration[hand];
        }
        if (p.gestureSequence[hand] < sequence || p.gestureTickMs[hand] < tickMs ||
            ((p.gestureSequence[hand] == sequence) != (p.gestureTickMs[hand] == tickMs))) return false;
        if (sequence && (now < receivedMs || now - receivedMs > MaxPoseAgeMs)) requireQuiet();
        if (p.gestureSequence[hand] == sequence)
            return quietSequence == p.gestureQuietSequence[hand] && quietTickMs == p.gestureQuietTickMs[hand] &&
                down == bool(p.gestureDownMask & bit);
        if (p.gestureQuietSequence[hand] < quietSequence || p.gestureQuietTickMs[hand] < quietTickMs ||
            ((p.gestureQuietSequence[hand] == quietSequence) != (p.gestureQuietTickMs[hand] == quietTickMs)))
            return false;
        sequence = p.gestureSequence[hand]; tickMs = p.gestureTickMs[hand]; receivedMs = now;
        quietSequence = p.gestureQuietSequence[hand]; quietTickMs = p.gestureQuietTickMs[hand];
        down = (p.gestureDownMask & bit) != 0;
        if ((p.gestureQuietMask & bit) && quietSequence > afterSequence && quietTickMs > afterTickMs)
            armed = true;
        return true;
    }
    bool current(const PosePacket &p, unsigned hand, uint64_t now = 0) const {
        return hand < 2 && armed && (p.gestureEligibleMask & (1u << hand)) && validGestureHand(p, hand) &&
            p.gestureGeneration[hand] == generation && p.gestureSequence[hand] == sequence &&
            p.gestureTickMs[hand] == tickMs && p.gestureQuietSequence[hand] == quietSequence &&
            p.gestureQuietTickMs[hand] == quietTickMs && down == bool(p.gestureDownMask & (1u << hand)) &&
            (!now || (now >= receivedMs && now - receivedMs <= MaxPoseAgeMs));
    }
};

// Client-side input admission. A hand whose intent context changed (tracking
// generation, intent epoch, input stream, lost coordinates, wheel/equip block)
// fires again only after an eligible neutral sample; gestures need a fresh quiet
// witness. Presses themselves are counted by the caller (pressSerial) and
// reach the server through the stream, so nothing here retains or expires them.
class LocalIntents {
  public:
    void requireNeutral(uint8_t handMask = HandMask) {
        requirePrimaryNeutral(handMask);
        for (unsigned hand = 0; hand < 2; ++hand)
            if (handMask & (1u << hand)) gesture_[hand].requireQuiet();
    }
    bool primaryAllowed(unsigned hand) const {
        return hand < 2 && !(neutralRequired_ & (1u << hand));
    }
    bool gestureAllowed(unsigned hand) const {
        return hand < 2 && gesture_[hand].armed;
    }
    bool currentPrimaryIntent(const PosePacket &latest, unsigned hand, uint32_t capturedEpoch,
                              uint32_t capturedPrimaryGeneration, bool requireFire = true) const {
        return primaryAllowed(hand) && matchesIntentEpoch(latest, hand, capturedEpoch) &&
               capturedPrimaryGeneration && latest.primaryInputGeneration[hand] == capturedPrimaryGeneration &&
               (latest.primarySampleEligibleMask & (1u << hand)) &&
               (!requireFire || (latest.fireMask & (1u << hand)));
    }
    void filterPrimaryIntents(PosePacket &pose) const {
        for (unsigned hand = 0; hand < 2; ++hand) {
            if (!primaryAllowed(hand)) {
                const auto keep = uint8_t(~(1u << hand));
                pose.fireMask &= keep;
                pose.pulseMask &= keep;
                pose.pulseZoomMask &= keep;
            }
            if (!gesture_[hand].current(pose, hand)) invalidateGestureIntents(pose, uint8_t(1u << hand));
        }
    }
    bool currentGestureIntent(const PosePacket &pose, unsigned hand, uint32_t epoch,
                              uint32_t generation, uint64_t sequence, bool requireDown = true) const {
        return hand < 2 && matchesIntentEpoch(pose, hand, epoch) &&
            gesture_[hand].current(pose, hand) && pose.gestureGeneration[hand] == generation &&
            pose.gestureSequence[hand] == sequence && (!requireDown || (pose.gestureDownMask & (1u << hand)));
    }
    void observeSnapshot(const PosePacket &pose, uint64_t now = 0) {
        if (trackingGeneration_ && pose.trackingGeneration != trackingGeneration_)
            requireNeutral();
        trackingGeneration_ = pose.trackingGeneration;
        for (unsigned hand = 0; hand != 2; ++hand) {
            const uint8_t bit = uint8_t(1u << hand);
            if (lastIntentEpoch_[hand] && lastIntentEpoch_[hand] != pose.intentEpoch[hand])
                requireNeutral(bit);
            if (lastPrimaryInputGeneration_[hand] &&
                lastPrimaryInputGeneration_[hand] != pose.primaryInputGeneration[hand])
                requirePrimaryNeutral(bit);
            lastIntentEpoch_[hand] = pose.intentEpoch[hand];
            lastPrimaryInputGeneration_[hand] = pose.primaryInputGeneration[hand];
            if (!pose.intentEpoch[hand]) gesture_[hand].requireQuiet();
            else gesture_[hand].observe(pose, hand, now);
            if (!(pose.validMask & 1) || !(pose.validMask & (bit << 1)) ||
                (pose.wheelOrEquipBlockedMask & bit) || !(pose.primarySampleEligibleMask & bit) ||
                !pose.primaryInputGeneration[hand] || !pose.intentEpoch[hand]) {
                requirePrimaryNeutral(bit);
                continue;
            }
            if ((neutralRequired_ & bit) && (pose.primaryNeutralSampleMask & bit) &&
                !(pose.physicalDownMask & bit) && !(pose.fireMask & bit))
                neutralRequired_ &= uint8_t(~bit);
        }
    }
    // A capture that is invalid for this pose (other owner, stale, nonfinite)
    // requires neutral; gesture observations newer than the capture or older
    // than MaxPoseAgeMs are not admitted.
    bool observeCapture(const PosePacket &pose, const LocalPoseCapture &capture, uint64_t now) {
        if (!validLocalCapture(capture, pose.trackingGeneration, now, uint8_t(pose.validMask >> 1))) {
            requireNeutral();
            return false;
        }
        auto admitted = pose;
        for (unsigned hand = 0; hand < 2; ++hand)
            if ((pose.gestureEligibleMask & (1u << hand)) &&
                (pose.gestureSequence[hand] > capture.frame.sequence || pose.gestureTickMs[hand] > capture.frame.tickMs ||
                 now < pose.gestureTickMs[hand] || now - pose.gestureTickMs[hand] > MaxPoseAgeMs))
                invalidateGestureIntents(admitted, uint8_t(1u << hand));
        observeSnapshot(admitted, now);
        return true;
    }

  private:
    void requirePrimaryNeutral(uint8_t hands) { neutralRequired_ |= hands & HandMask; }
    GestureAdmission gesture_[2];
    uint8_t neutralRequired_ = 0;
    uint32_t trackingGeneration_ = 0;
    uint32_t lastIntentEpoch_[2]{}, lastPrimaryInputGeneration_[2]{};
};

namespace detail {
inline void put8(std::vector<uint8_t> &out, uint8_t value) {
    out.push_back(value);
}
inline void put16(std::vector<uint8_t> &out, uint16_t value) {
    out.push_back(uint8_t(value));
    out.push_back(uint8_t(value >> 8));
}
inline void put32(std::vector<uint8_t> &out, uint32_t value) {
    for (unsigned i = 0; i != 4; ++i)
        out.push_back(uint8_t(value >> (i * 8)));
}
inline void put64(std::vector<uint8_t> &out, uint64_t value) {
    for (unsigned i = 0; i != 8; ++i)
        out.push_back(uint8_t(value >> (i * 8)));
}
inline void putFloat(std::vector<uint8_t> &out, float value) {
    uint32_t bits = 0;
    static_assert(sizeof bits == sizeof value);
    std::memcpy(&bits, &value, sizeof bits);
    put32(out, bits);
}
class Reader {
  public:
    explicit Reader(const std::vector<uint8_t> &bytes) : bytes_(bytes) {}
    bool u8(uint8_t &out) {
        if (position_ == bytes_.size())
            return false;
        out = bytes_[position_++];
        return true;
    }
    bool u16(uint16_t &out) {
        uint8_t a, b;
        if (!u8(a) || !u8(b))
            return false;
        out = uint16_t(a) | (uint16_t(b) << 8);
        return true;
    }
    bool u32(uint32_t &out) {
        uint8_t v[4];
        for (auto &x : v)
            if (!u8(x))
                return false;
        out = uint32_t(v[0]) | (uint32_t(v[1]) << 8) | (uint32_t(v[2]) << 16) | (uint32_t(v[3]) << 24);
        return true;
    }
    bool u64(uint64_t &out) {
        uint8_t v[8];
        for (auto &x : v)
            if (!u8(x))
                return false;
        out = 0;
        for (unsigned i = 0; i != 8; ++i)
            out |= uint64_t(v[i]) << (i * 8);
        return true;
    }
    bool i16(int16_t &out) {
        uint16_t v;
        if (!u16(v))
            return false;
        out = static_cast<int16_t>(v);
        return true;
    }
    bool number(float &out) {
        uint32_t bits;
        if (!u32(bits))
            return false;
        std::memcpy(&out, &bits, sizeof out);
        return true;
    }
    bool pose(Pose &out) {
        return number(out.p.x) && number(out.p.y) && number(out.p.z) && number(out.q.x) && number(out.q.y) &&
               number(out.q.z) && number(out.q.w);
    }
    bool done() const {
        return position_ == bytes_.size();
    }

  private:
    const std::vector<uint8_t> &bytes_;
    size_t position_ = 0;
};
// Wire 8 Pose layout (little endian): nonces, sequence, tracking generation;
// head and grips as float positions and int16 quaternions (normalized again by
// validatePose); every 2-bit mask packed into one word; epochs, serials and
// generations; int8 weapon ids; the 16-bit press counters; then, only for a
// hand whose gesture is eligible, its gesture stamps (all zero otherwise, as
// validGestureHand requires); wire 9 then adds the Monke mask and fling count,
// and the hold (velocity, body) and fling velocity only when present; wire 10
// the carry mask and count, and the carry target only while a grip holds one.
// About 153 bytes before base64 (wire 7: 247), 39 more while Monke holds and
// flings, 12 more while a grip carries.
constexpr uint16_t WireNonfiniteQuat = 0x8000;
inline void putQuatComponent(std::vector<uint8_t> &out, float v) {
    if (!std::isfinite(v)) { put16(out, WireNonfiniteQuat); return; }
    const float c = v < -1.f ? -1.f : v > 1.f ? 1.f : v;
    put16(out, uint16_t(int16_t(std::lround(c * 32767.f))));
}
inline void putWirePose(std::vector<uint8_t> &out, const Pose &p) {
    putFloat(out, p.p.x); putFloat(out, p.p.y); putFloat(out, p.p.z);
    putQuatComponent(out, p.q.x); putQuatComponent(out, p.q.y);
    putQuatComponent(out, p.q.z); putQuatComponent(out, p.q.w);
}
inline bool readQuatComponent(Reader &r, float &v) {
    uint16_t bits = 0;
    if (!r.u16(bits)) return false;
    v = bits == WireNonfiniteQuat ? std::numeric_limits<float>::quiet_NaN() : float(int16_t(bits)) / 32767.f;
    return true;
}
inline bool readWirePose(Reader &r, Pose &p) {
    return r.number(p.p.x) && r.number(p.p.y) && r.number(p.p.z) && readQuatComponent(r, p.q.x) &&
           readQuatComponent(r, p.q.y) && readQuatComponent(r, p.q.z) && readQuatComponent(r, p.q.w);
}
// Bit positions of the packed masks: validMask (3 bits) at 0, then 2 bits each.
enum : unsigned { MaskPhysicalDown = 3, MaskFire = 5, MaskPulse = 7, MaskPulseZoom = 9, MaskBlocked = 11,
                  MaskZoom = 13, MaskZoomPhysical = 15, MaskZoomEligible = 17, MaskPrimaryEligible = 19,
                  MaskPrimaryNeutral = 21, MaskGestureEligible = 23, MaskGestureDown = 25, MaskGestureQuiet = 27,
                  MaskGesturePulse = 29, MaskUnused = 31 };
inline bool readPosePacket(Reader &r, PosePacket &p) {
    uint32_t bits = 0;
    if (!(r.u64(p.clientNonce) && r.u64(p.serverNonce) && r.u32(p.sequence) && r.u32(p.trackingGeneration) &&
          readWirePose(r, p.head) && readWirePose(r, p.grip[0]) && readWirePose(r, p.grip[1]) && r.u32(bits)) ||
        (bits >> MaskUnused))
        return false;
    const auto mask = [&](unsigned at) { return uint8_t((bits >> at) & HandMask); };
    p.validMask = uint8_t(bits & PoseValidMask);
    p.physicalDownMask = mask(MaskPhysicalDown); p.fireMask = mask(MaskFire);
    p.pulseMask = mask(MaskPulse); p.pulseZoomMask = mask(MaskPulseZoom);
    p.wheelOrEquipBlockedMask = mask(MaskBlocked); p.zoomMask = mask(MaskZoom);
    p.zoomPhysicalDownMask = mask(MaskZoomPhysical); p.zoomSampleEligibleMask = mask(MaskZoomEligible);
    p.primarySampleEligibleMask = mask(MaskPrimaryEligible); p.primaryNeutralSampleMask = mask(MaskPrimaryNeutral);
    p.gestureEligibleMask = mask(MaskGestureEligible); p.gestureDownMask = mask(MaskGestureDown);
    p.gestureQuietMask = mask(MaskGestureQuiet); p.gesturePulseMask = mask(MaskGesturePulse);
    uint8_t weapon[4]{};
    if (!(r.u32(p.intentEpoch[0]) && r.u32(p.intentEpoch[1]) && r.u32(p.releasedSerial[0]) &&
          r.u32(p.releasedSerial[1]) && r.u32(p.primaryInputGeneration[0]) &&
          r.u32(p.primaryInputGeneration[1]) && r.u32(p.zoomReleasedSerial[0]) &&
          r.u32(p.zoomReleasedSerial[1]) && r.u32(p.zoomInputGeneration[0]) && r.u32(p.zoomInputGeneration[1]) &&
          r.u8(weapon[0]) && r.u8(weapon[1]) && r.u8(weapon[2]) && r.u8(weapon[3]) &&
          r.u16(p.pressSerial[0]) && r.u16(p.pressSerial[1]) && r.u16(p.gesturePressSerial[0]) &&
          r.u16(p.gesturePressSerial[1])))
        return false;
    p.requestedWeapon[0] = int8_t(weapon[0]); p.requestedWeapon[1] = int8_t(weapon[1]);
    p.nativeWeaponId[0] = int8_t(weapon[2]); p.nativeWeaponId[1] = int8_t(weapon[3]);
    for (unsigned hand = 0; hand < 2; ++hand)
        if ((p.gestureEligibleMask & (1u << hand)) &&
            !(r.u32(p.gestureGeneration[hand]) && r.u64(p.gestureSequence[hand]) && r.u64(p.gestureTickMs[hand]) &&
              r.u64(p.gestureQuietSequence[hand]) && r.u64(p.gestureQuietTickMs[hand])))
            return false;
    if (!r.u8(p.monkeMask) || !r.u16(p.monkeFlingSerial)) return false;
    const auto vector = [&](Vec3 &v) { return r.number(v.x) && r.number(v.y) && r.number(v.z); };
    if ((p.monkeMask & MonkeHold) && !(vector(p.monkeVelocity) && vector(p.monkeBody))) return false;
    if ((p.monkeMask & MonkeFling) && !vector(p.monkeFling)) return false;
    if (!r.u8(p.carryMask) || !r.u16(p.carrySerial)) return false;
    if (p.carryMask && !vector(p.carryTarget)) return false;
    if (!r.u8(p.throwMask)) return false;
    if ((p.throwMask & ThrowCarried) && !(r.u16(p.throwSerial) && vector(p.throwVelocity))) return false;
    if ((p.throwMask & ThrowGrenade) &&
        !(r.u16(p.grenadeSerial) && vector(p.grenadeFrom) && vector(p.grenadeDirection)))
        return false;
    if ((p.throwMask & RideAim) && !vector(p.rideTarget)) return false;
    return true;
}
inline void writePosePacket(std::vector<uint8_t> &out, const PosePacket &p) {
    put64(out, p.clientNonce);
    put64(out, p.serverNonce);
    put32(out, p.sequence);
    put32(out, p.trackingGeneration);
    putWirePose(out, p.head);
    putWirePose(out, p.grip[0]);
    putWirePose(out, p.grip[1]);
    const auto mask = [](uint8_t value, unsigned at) { return uint32_t(value & HandMask) << at; };
    put32(out, uint32_t(p.validMask & PoseValidMask) | mask(p.physicalDownMask, MaskPhysicalDown) |
                   mask(p.fireMask, MaskFire) | mask(p.pulseMask, MaskPulse) | mask(p.pulseZoomMask, MaskPulseZoom) |
                   mask(p.wheelOrEquipBlockedMask, MaskBlocked) | mask(p.zoomMask, MaskZoom) |
                   mask(p.zoomPhysicalDownMask, MaskZoomPhysical) | mask(p.zoomSampleEligibleMask, MaskZoomEligible) |
                   mask(p.primarySampleEligibleMask, MaskPrimaryEligible) |
                   mask(p.primaryNeutralSampleMask, MaskPrimaryNeutral) |
                   mask(p.gestureEligibleMask, MaskGestureEligible) | mask(p.gestureDownMask, MaskGestureDown) |
                   mask(p.gestureQuietMask, MaskGestureQuiet) | mask(p.gesturePulseMask, MaskGesturePulse));
    put32(out, p.intentEpoch[0]);
    put32(out, p.intentEpoch[1]);
    put32(out, p.releasedSerial[0]);
    put32(out, p.releasedSerial[1]);
    put32(out, p.primaryInputGeneration[0]);
    put32(out, p.primaryInputGeneration[1]);
    put32(out, p.zoomReleasedSerial[0]);
    put32(out, p.zoomReleasedSerial[1]);
    put32(out, p.zoomInputGeneration[0]);
    put32(out, p.zoomInputGeneration[1]);
    put8(out, uint8_t(int8_t(p.requestedWeapon[0])));
    put8(out, uint8_t(int8_t(p.requestedWeapon[1])));
    put8(out, uint8_t(int8_t(p.nativeWeaponId[0])));
    put8(out, uint8_t(int8_t(p.nativeWeaponId[1])));
    put16(out, p.pressSerial[0]);
    put16(out, p.pressSerial[1]);
    put16(out, p.gesturePressSerial[0]);
    put16(out, p.gesturePressSerial[1]);
    for (unsigned hand = 0; hand < 2; ++hand)
        if (p.gestureEligibleMask & (1u << hand)) {
            put32(out, p.gestureGeneration[hand]);
            put64(out, p.gestureSequence[hand]); put64(out, p.gestureTickMs[hand]);
            put64(out, p.gestureQuietSequence[hand]); put64(out, p.gestureQuietTickMs[hand]);
        }
    put8(out, p.monkeMask);
    put16(out, p.monkeFlingSerial);
    if (p.monkeMask & MonkeHold) {
        putFloat(out, p.monkeVelocity.x); putFloat(out, p.monkeVelocity.y); putFloat(out, p.monkeVelocity.z);
        putFloat(out, p.monkeBody.x); putFloat(out, p.monkeBody.y); putFloat(out, p.monkeBody.z);
    }
    if (p.monkeMask & MonkeFling) { putFloat(out, p.monkeFling.x); putFloat(out, p.monkeFling.y); putFloat(out, p.monkeFling.z); }
    put8(out, p.carryMask);
    put16(out, p.carrySerial);
    const auto vector = [&](Vec3 v) { putFloat(out, v.x); putFloat(out, v.y); putFloat(out, v.z); };
    if (p.carryMask) vector(p.carryTarget);
    put8(out, p.throwMask);
    if (p.throwMask & ThrowCarried) { put16(out, p.throwSerial); vector(p.throwVelocity); }
    if (p.throwMask & ThrowGrenade) { put16(out, p.grenadeSerial); vector(p.grenadeFrom); vector(p.grenadeDirection); }
    if (p.throwMask & RideAim) vector(p.rideTarget);
}
inline const char Base64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
inline int base64Value(char c) {
    if (c >= 'A' && c <= 'Z')
        return c - 'A';
    if (c >= 'a' && c <= 'z')
        return c - 'a' + 26;
    if (c >= '0' && c <= '9')
        return c - '0' + 52;
    if (c == '+')
        return 62;
    if (c == '/')
        return 63;
    return -1;
}
inline std::string base64(const std::vector<uint8_t> &in) {
    std::string out;
    out.reserve((in.size() + 2) / 3 * 4);
    for (size_t i = 0; i < in.size(); i += 3) {
        const size_t left = in.size() - i;
        const uint32_t v = uint32_t(in[i]) << 16 | (left > 1 ? uint32_t(in[i + 1]) << 8 : 0) |
                           (left > 2 ? uint32_t(in[i + 2]) : 0);
        out += Base64[(v >> 18) & 63];
        out += Base64[(v >> 12) & 63];
        out += left > 1 ? Base64[(v >> 6) & 63] : '=';
        out += left > 2 ? Base64[v & 63] : '=';
    }
    return out;
}
inline bool unbase64(std::string_view in, std::vector<uint8_t> &out) {
    if (in.empty() || in.size() % 4 || in.size() > MaxCarrierAscii - CarrierTag.size())
        return false;
    out.clear();
    out.reserve(in.size() / 4 * 3);
    for (size_t i = 0; i < in.size(); i += 4) {
        const bool last = i + 4 == in.size();
        const int a = base64Value(in[i]), b = base64Value(in[i + 1]);
        const int c = in[i + 2] == '=' ? -2 : base64Value(in[i + 2]);
        const int d = in[i + 3] == '=' ? -2 : base64Value(in[i + 3]);
        if (a < 0 || b < 0 || c == -1 || d == -1 || (!last && (c == -2 || d == -2)))
            return false;
        if (c == -2 && d != -2)
            return false;
        if (c == -2 && (b & 15))
            return false;
        if (d == -2 && c >= 0 && (c & 3))
            return false;
        const uint32_t v =
            uint32_t(a) << 18 | uint32_t(b) << 12 | uint32_t(c < 0 ? 0 : c) << 6 | uint32_t(d < 0 ? 0 : d);
        out.push_back(uint8_t(v >> 16));
        if (c != -2)
            out.push_back(uint8_t(v >> 8));
        if (d != -2)
            out.push_back(uint8_t(v));
    }
    return true;
}
inline void writeVoice(std::vector<uint8_t> &out, const VoicePacket &v) {
    put64(out, v.clientNonce);
    put64(out, v.serverNonce);
    put32(out, v.firstFrame);
    put8(out, v.talkspurt);
    put8(out, v.flags);
    put8(out, v.frameCount);
    for (unsigned i = 0; i < v.frameCount; ++i) {
        put8(out, v.frameBytes[i]);
        out.insert(out.end(), v.frames[i], v.frames[i] + v.frameBytes[i]);
    }
}
inline bool readVoice(Reader &r, VoicePacket &v) {
    if (!r.u64(v.clientNonce) || !r.u64(v.serverNonce) || !r.u32(v.firstFrame) || !r.u8(v.talkspurt) || !r.u8(v.flags) ||
        !r.u8(v.frameCount) || v.frameCount > MaxVoiceFrames)
        return false;
    for (unsigned i = 0; i < v.frameCount; ++i) {
        if (!r.u8(v.frameBytes[i]) || !v.frameBytes[i] || v.frameBytes[i] > MaxVoiceFrameBytes)
            return false;
        for (unsigned b = 0; b < v.frameBytes[i]; ++b)
            if (!r.u8(v.frames[i][b]))
                return false;
    }
    return true;
}
inline void writeIdentity(std::vector<uint8_t> &out, const Identity &v) {
    put64(out, v.clientNonce);
    put64(out, v.serverNonce);
    put64(out, v.steamId);
    put8(out, v.nameBytes);
    out.insert(out.end(), v.name, v.name + v.nameBytes);
}
inline bool readIdentity(Reader &r, Identity &v) {
    uint8_t length = 0;
    if (!r.u64(v.clientNonce) || !r.u64(v.serverNonce) || !r.u64(v.steamId) || !r.u8(length) ||
        length > MaxPersonaBytes)
        return false;
    v.nameBytes = length;
    for (unsigned i = 0; i < length; ++i) {
        uint8_t c = 0;
        if (!r.u8(c)) return false;
        v.name[i] = char(c);
    }
    return true;
}
} // namespace detail

inline bool encode(const Message &message, std::string &carrier) {
    Message copy = message;
    std::vector<uint8_t> bytes;
    bytes.reserve(224);
    detail::put8(bytes, WireVersion);
    detail::put8(bytes, static_cast<uint8_t>(copy.kind));
    detail::put16(bytes, 0);
    switch (copy.kind) {
    case Kind::Hello:
        if (!copy.hello.nonce)
            return false;
        detail::put64(bytes, copy.hello.nonce);
        break;
    case Kind::Ack:
        if (!copy.ack.clientNonce || !copy.ack.serverNonce)
            return false;
        detail::put64(bytes, copy.ack.clientNonce);
        detail::put64(bytes, copy.ack.serverNonce);
        detail::put32(bytes, copy.ack.acceptedSequence);
        detail::put32(bytes, copy.ack.intentEpoch[0]);
        detail::put32(bytes, copy.ack.intentEpoch[1]);
        detail::put8(bytes, copy.ack.flags);
        break;
    case Kind::Pose:
        if (!validatePose(copy.pose))
            return false;
        detail::writePosePacket(bytes, copy.pose);
        break;
    case Kind::Relay:
        if (!copy.relay.subjectAvatar || !copy.relay.subjectIncarnation || !validatePose(copy.relay.pose))
            return false;
        detail::writePosePacket(bytes, copy.relay.pose);
        detail::put32(bytes, copy.relay.subjectAvatar);
        detail::put32(bytes, copy.relay.subjectIncarnation);
        break;
    case Kind::Voice:
        if (!validateVoice(copy.voice))
            return false;
        detail::writeVoice(bytes, copy.voice);
        break;
    case Kind::VoiceRelay:
        if (!copy.voiceRelay.subjectAvatar || !copy.voiceRelay.subjectIncarnation || !validateVoice(copy.voiceRelay.voice))
            return false;
        detail::writeVoice(bytes, copy.voiceRelay.voice);
        detail::put32(bytes, copy.voiceRelay.subjectAvatar);
        detail::put32(bytes, copy.voiceRelay.subjectIncarnation);
        break;
    case Kind::Identity:
        if (!validateIdentity(copy.identity))
            return false;
        detail::writeIdentity(bytes, copy.identity);
        break;
    case Kind::IdentityRelay:
        if (!copy.identityRelay.subjectAvatar || !copy.identityRelay.subjectIncarnation ||
            !validateIdentity(copy.identityRelay.identity))
            return false;
        detail::writeIdentity(bytes, copy.identityRelay.identity);
        detail::put32(bytes, copy.identityRelay.subjectAvatar);
        detail::put32(bytes, copy.identityRelay.subjectIncarnation);
        break;
    default:
        return false;
    }
    carrier = std::string(CarrierTag) + detail::base64(bytes);
    return carrier.size() <= MaxCarrierAscii;
}

inline ParseResult parse(std::string_view carrier, Message &message) {
    if (!carrier.starts_with(CarrierTag))
        return ParseResult::NotMod;
    if (carrier.size() > MaxCarrierAscii)
        return ParseResult::Malformed;
    for (char c : carrier)
        if (static_cast<unsigned char>(c) > 0x7f)
            return ParseResult::Malformed;
    std::vector<uint8_t> bytes;
    if (!detail::unbase64(carrier.substr(CarrierTag.size()), bytes))
        return ParseResult::Malformed;
    detail::Reader r(bytes);
    uint8_t version = 0, kind = 0;
    uint16_t reserved = 0;
    if (!r.u8(version) || !r.u8(kind) || !r.u16(reserved) || version != WireVersion || reserved != 0)
        return ParseResult::Malformed;
    Message parsed{};
    switch (static_cast<Kind>(kind)) {
    case Kind::Hello:
        parsed.kind = Kind::Hello;
        if (!r.u64(parsed.hello.nonce) || !parsed.hello.nonce)
            return ParseResult::Malformed;
        break;
    case Kind::Ack:
        parsed.kind = Kind::Ack;
        if (!r.u64(parsed.ack.clientNonce) || !r.u64(parsed.ack.serverNonce) ||
            !r.u32(parsed.ack.acceptedSequence) || !r.u32(parsed.ack.intentEpoch[0]) ||
            !r.u32(parsed.ack.intentEpoch[1]) || !r.u8(parsed.ack.flags) || (parsed.ack.flags & ~AckAllowMonke) ||
            !parsed.ack.clientNonce || !parsed.ack.serverNonce)
            return ParseResult::Malformed;
        break;
    case Kind::Pose:
        parsed.kind = Kind::Pose;
        if (!detail::readPosePacket(r, parsed.pose) || !validatePose(parsed.pose))
            return ParseResult::Malformed;
        break;
    case Kind::Relay:
        parsed.kind = Kind::Relay;
        if (!detail::readPosePacket(r, parsed.relay.pose) || !r.u32(parsed.relay.subjectAvatar) ||
            !r.u32(parsed.relay.subjectIncarnation) || !parsed.relay.subjectAvatar ||
            !parsed.relay.subjectIncarnation || !validatePose(parsed.relay.pose))
            return ParseResult::Malformed;
        break;
    case Kind::Voice:
        parsed.kind = Kind::Voice;
        if (!detail::readVoice(r, parsed.voice) || !validateVoice(parsed.voice))
            return ParseResult::Malformed;
        break;
    case Kind::VoiceRelay:
        parsed.kind = Kind::VoiceRelay;
        if (!detail::readVoice(r, parsed.voiceRelay.voice) || !r.u32(parsed.voiceRelay.subjectAvatar) ||
            !r.u32(parsed.voiceRelay.subjectIncarnation) || !parsed.voiceRelay.subjectAvatar ||
            !parsed.voiceRelay.subjectIncarnation || !validateVoice(parsed.voiceRelay.voice))
            return ParseResult::Malformed;
        break;
    case Kind::Identity:
        parsed.kind = Kind::Identity;
        if (!detail::readIdentity(r, parsed.identity) || !validateIdentity(parsed.identity))
            return ParseResult::Malformed;
        break;
    case Kind::IdentityRelay:
        parsed.kind = Kind::IdentityRelay;
        if (!detail::readIdentity(r, parsed.identityRelay.identity) || !r.u32(parsed.identityRelay.subjectAvatar) ||
            !r.u32(parsed.identityRelay.subjectIncarnation) || !parsed.identityRelay.subjectAvatar ||
            !parsed.identityRelay.subjectIncarnation || !validateIdentity(parsed.identityRelay.identity))
            return ParseResult::Malformed;
        break;
    default:
        return ParseResult::Malformed;
    }
    if (!r.done())
        return ParseResult::Malformed;
    message = parsed;
    return ParseResult::Valid;
}

inline bool newer(uint32_t value, uint32_t previous) {
    return int32_t(value - previous) > 0;
}

// Stores only peer-provided codec state.  Its caller owns player identity,
// incarnation, authority, and when a weapon/inventory generation changes.
struct PeerState {
    uint64_t clientNonce = 0;
    uint64_t serverNonce = 0;
    uint32_t lastSequence = 0;
    uint32_t trackingGeneration = 0;
    uint32_t weaponGeneration = 0;
    uint64_t lastPoseLocalTick = 0;
    uint32_t observedReleasedSerial[2]{};
    uint32_t observedPrimaryInputGeneration[2]{};
    uint32_t observedZoomReleasedSerial[2]{};
    uint32_t observedZoomInputGeneration[2]{};
    uint32_t intentEpoch[2]{};
    bool physicalReleaseObserved[2]{};
    bool zoomReleaseObserved[2]{};
    GestureAdmission gesture[2];
    bool hasPose = false;

    void resetCapability() {
        clientNonce = serverNonce = 0;
        lastSequence = trackingGeneration = weaponGeneration = 0;
        lastPoseLocalTick = 0;
        observedReleasedSerial[0] = observedReleasedSerial[1] = 0;
        observedPrimaryInputGeneration[0] = observedPrimaryInputGeneration[1] = 0;
        observedZoomReleasedSerial[0] = observedZoomReleasedSerial[1] = 0;
        observedZoomInputGeneration[0] = observedZoomInputGeneration[1] = 0;
        intentEpoch[0] = intentEpoch[1] = 0;
        physicalReleaseObserved[0] = physicalReleaseObserved[1] = false;
        zoomReleaseObserved[0] = zoomReleaseObserved[1] = false;
        gesture[0] = gesture[1] = {};
        hasPose = false;
    }
    bool bindCapability(uint64_t client, uint64_t server) {
        if (!client || !server)
            return false;
        resetCapability();
        clientNonce = client;
        serverNonce = server;
        intentEpoch[0] = intentEpoch[1] = 1;
        return true;
    }
    uint8_t lastHeld = 0;
    uint16_t lastHeldPress[2]{};
    void invalidateTracking() {
        lastHeld = 0;
        // Sequence is connection-wide, not a tracking-generation counter. Retain
        // it across tracking loss so an old generation cannot revive old input.
        lastPoseLocalTick = 0;
        hasPose = false;
        physicalReleaseObserved[0] = physicalReleaseObserved[1] = false;
        zoomReleaseObserved[0] = zoomReleaseObserved[1] = false;
        for (auto &hand : gesture) hand.requireQuiet();
    }
    void invalidateWeaponGeneration(uint32_t generation, uint8_t handMask = HandMask) {
        weaponGeneration = generation;
        for (unsigned hand = 0; hand < 2; ++hand)
            if (handMask & (1u << hand)) {
                // UINT32_MAX has no successor in this capability: fail closed
                // rather than reusing epoch 1 after wrap.
                if (intentEpoch[hand] == UINT32_MAX)
                    intentEpoch[hand] = 0;
                else if (intentEpoch[hand])
                    ++intentEpoch[hand];
                physicalReleaseObserved[hand] = false;
                zoomReleaseObserved[hand] = false;
                gesture[hand].requireQuiet();
            }
    }
    // Clears filtered weapon intent, preserving raw action state for the next
    // genuinely eligible neutral sample.  It is deliberately safe at receive,
    // freeze, and use boundaries.
    void filterWeaponIntents(PosePacket &pose, uint64_t now = 0) const {
        for (unsigned hand = 0; hand != 2; ++hand) {
            const uint8_t bit = uint8_t(1u << hand);
            if (!matchesIntentEpoch(pose, hand, intentEpoch[hand])) {
                invalidateWeaponIntents(pose, bit);
                cancelWeaponRequests(pose, bit);
                continue;
            }
            if (!gesture[hand].current(pose, hand, now)) invalidateGestureIntents(pose, bit);
            if (!physicalReleaseObserved[hand] ||
                pose.primaryInputGeneration[hand] != observedPrimaryInputGeneration[hand]) {
                pose.fireMask &= uint8_t(~bit);
                pose.pulseMask &= uint8_t(~bit);
                pose.pulseZoomMask &= uint8_t(~bit);
            }
            if (!zoomReleaseObserved[hand] ||
                pose.zoomInputGeneration[hand] != observedZoomInputGeneration[hand]) {
                pose.zoomMask &= uint8_t(~bit);
                if (pose.pulseZoomMask & bit) {
                    pose.fireMask &= uint8_t(~bit);
                    pose.pulseMask &= uint8_t(~bit);
                    pose.pulseZoomMask &= uint8_t(~bit);
                }
            }
        }
    }
    bool acceptPose(PosePacket &pose, uint64_t localTick) {
        if (pose.clientNonce != clientNonce || pose.serverNonce != serverNonce || !validatePose(pose))
            return false;
        if (lastSequence && !newer(pose.sequence, lastSequence))
            return false;
        if (trackingGeneration && pose.trackingGeneration != trackingGeneration &&
            !newer(pose.trackingGeneration, trackingGeneration))
            return false;
        if (trackingGeneration != pose.trackingGeneration || (hasPose && !fresh(localTick))) {
            // Expired samples still cannot drive a tick. A fresh, continuous
            // physical hold can resume inside the same capability lease.
            bool resume[2]{};
            if (hasPose && trackingGeneration == pose.trackingGeneration && localTick >= lastPoseLocalTick &&
                localTick - lastPoseLocalTick <= CapabilityLeaseMs) {
                for (unsigned h = 0; h < 2; ++h)
                    resume[h] = physicalReleaseObserved[h] && (lastHeld & pose.fireMask & pose.physicalDownMask & (1u << h)) &&
                        pose.primaryInputGeneration[h] == observedPrimaryInputGeneration[h] &&
                        pose.pressSerial[h] == lastHeldPress[h] && pose.releasedSerial[h] == observedReleasedSerial[h] &&
                        pose.intentEpoch[h] == intentEpoch[h];
            }
            invalidateTracking();
            for (unsigned h = 0; h < 2; ++h) physicalReleaseObserved[h] = resume[h];
        }
        trackingGeneration = pose.trackingGeneration;
        // Stale/zero epochs cannot advance either raw release baseline.
        for (unsigned hand = 0; hand != 2; ++hand)
            if (!intentEpoch[hand] || pose.intentEpoch[hand] != intentEpoch[hand])
                invalidateWeaponIntents(pose, uint8_t(1u << hand));
        lastSequence = pose.sequence;
        lastPoseLocalTick = localTick;
        hasPose = true;
        for (unsigned hand = 0; hand != 2; ++hand) {
            if (!intentEpoch[hand] || pose.intentEpoch[hand] != intentEpoch[hand])
                continue;
            updatePrimaryAdmission(pose, hand);
            updateZoomAdmission(pose, hand);
            if (!gesture[hand].observe(pose, hand, localTick))
                invalidateGestureIntents(pose, uint8_t(1u << hand));
        }
        filterWeaponIntents(pose);
        lastHeld = pose.fireMask & pose.physicalDownMask;
        for (unsigned h = 0; h < 2; ++h) lastHeldPress[h] = pose.pressSerial[h];
        return true;
    }
    bool fresh(uint64_t localTick) const {
        return hasPose && localTick >= lastPoseLocalTick && localTick - lastPoseLocalTick <= AuthorityPoseAgeMs;
    }
    bool physicalFireAllowed(unsigned hand) const {
        return hand < 2 && physicalReleaseObserved[hand];
    }
    bool zoomAllowed(unsigned hand) const {
        return hand < 2 && zoomReleaseObserved[hand];
    }

  private:
    void updatePrimaryAdmission(const PosePacket &pose, unsigned hand) {
        const uint8_t bit = uint8_t(1u << hand);
        const uint32_t generation = pose.primaryInputGeneration[hand];
        if (generation && generation < observedPrimaryInputGeneration[hand])
            return; // A retired stream cannot relabel or poison current witnesses.
        if (generation && generation != observedPrimaryInputGeneration[hand]) {
            observedPrimaryInputGeneration[hand] = generation;
            observedReleasedSerial[hand] = 0;
            physicalReleaseObserved[hand] = false;
        }
        if (!(pose.primarySampleEligibleMask & bit) || !generation || !(pose.validMask & 1) ||
            !(pose.validMask & (bit << 1)) || (pose.wheelOrEquipBlockedMask & bit)) {
            physicalReleaseObserved[hand] = false;
            return;
        }
        const bool serialAdvanced = pose.releasedSerial[hand] > observedReleasedSerial[hand];
        if (serialAdvanced)
            observedReleasedSerial[hand] = pose.releasedSerial[hand];
        if ((pose.primaryNeutralSampleMask & bit) && !(pose.physicalDownMask & bit) && serialAdvanced)
            physicalReleaseObserved[hand] = true;
    }
    void updateZoomAdmission(const PosePacket &pose, unsigned hand) {
        const uint8_t bit = uint8_t(1u << hand);
        const uint32_t generation = pose.zoomInputGeneration[hand];
        if (generation && generation < observedZoomInputGeneration[hand])
            return;
        if (generation && generation != observedZoomInputGeneration[hand]) {
            observedZoomInputGeneration[hand] = generation;
            observedZoomReleasedSerial[hand] = 0;
            zoomReleaseObserved[hand] = false;
        }
        if (!(pose.zoomSampleEligibleMask & bit) || !generation || !(pose.validMask & 1) ||
            !(pose.validMask & (bit << 1)) || (pose.wheelOrEquipBlockedMask & bit)) {
            zoomReleaseObserved[hand] = false;
            return;
        }
        const bool serialAdvanced = pose.zoomReleasedSerial[hand] > observedZoomReleasedSerial[hand];
        if (serialAdvanced)
            observedZoomReleasedSerial[hand] = pose.zoomReleasedSerial[hand];
        if (!(pose.zoomPhysicalDownMask & bit) && serialAdvanced)
            zoomReleaseObserved[hand] = true;
    }
};

// Server: rebuilds one hand's presses for each native simulation interval from
// a cumulative press counter and the held level. A press the interval has not
// seen yet is served high for one interval; a further press (a quick second tap)
// waits for one low interval first, so a semi-automatic weapon sees a new edge.
// At most MaxQueued presses wait: a long stall does not replay old shots. Any
// loss of admission (no fresh pose, hand not tracked or blocked, no release
// witness, a new intent epoch) drops the backlog and takes the counter as the
// new baseline: presses from before it never fire.
struct PressEdges {
    static constexpr uint8_t MaxQueued = 2;
    uint16_t seen = 0;
    uint8_t queued = 0;
    bool baseline = false, high = false;
    uint32_t epoch = 0;
    // Returns this interval's level; queuedHigh: high only because of a press
    // the held level no longer shows (a tap).
    bool step(uint16_t serial, bool admitted, uint32_t intentEpoch, bool held, bool &queuedHigh) {
        queuedHigh = false;
        if (!admitted) {
            *this = {};
            return false;
        }
        if (!baseline || epoch != intentEpoch) {
            baseline = true;
            epoch = intentEpoch;
            seen = serial;
            queued = 0;
        }
        const int advance = serialAdvance(serial, seen);
        seen = serial;
        if (advance < 0) queued = 0;
        else if (advance > 0) queued = uint8_t(queued + advance > MaxQueued ? MaxQueued : queued + advance);
        bool level = held;
        if (queued) {
            if (high) level = false; // The gap before the next press.
            else {
                level = true;
                --queued;
                queuedHigh = !held;
            }
        }
        high = level;
        return level;
    }
};

// Server: one client's input stream. Every Pose arrives on its own (unreliable,
// newest wins); receive() validates it against the capability and keeps the
// newest. freeze() runs once per native simulation interval: it takes the newest
// Pose as that interval's sample (everything that reads authority during the
// interval sees the same one) and rebuilds fire and gesture presses from the
// counters (PressEdges). Nothing is acknowledged per Pose.
struct PeerInput {
    PeerState validation;
    PosePacket latest, active;
    bool hasLatest = false, hasActive = false;
    // Transport negotiation is also used by headset-free mod clients. Only a
    // validated, accepted tracked head can transfer native gameplay ownership.
    // Tracking loss retires intent, not ownership; the native avatar lifecycle
    // must reset this fact before a different pawn can claim it.
    bool xrGameplayOwned = false;
    uint64_t latestReceivedMs = 0, activeReceivedMs = 0;
    PressEdges press[2], gesturePress[2];

    bool gameplayOwned() const noexcept {
        return xrGameplayOwned && validation.serverNonce != 0;
    }
    bool relayRecipientReady(uint64_t now) const noexcept {
        // Desktop participants still receive tracked peers' presentation.
        return validation.serverNonce && validation.fresh(now);
    }
    bool retainGameplayOwnership(uint32_t oldBrain, uint32_t oldAvatar,
                                 uint32_t newBrain, uint32_t newAvatar) const noexcept {
        return xrGameplayOwned && oldBrain && oldAvatar &&
               oldBrain == newBrain && oldAvatar == newAvatar;
    }
    // False: refused (other capability, malformed, not newer, rate limit).
    bool receive(const PosePacket &incoming, uint64_t now, bool permitted = true) {
        PosePacket pose = incoming;
        pose.pulseMask = pose.pulseZoomMask = pose.gesturePulseMask = 0; // Server-built only.
        if (!permitted || !validation.acceptPose(pose, now))
            return false;
        if (pose.validMask & 1u)
            xrGameplayOwned = true;
        latest = pose;
        latestReceivedMs = now;
        hasLatest = true;
        return true;
    }
    bool freeze(uint64_t now, PosePacket &sample, PosePacket *relay = nullptr) {
        if (hasLatest) {
            active = latest;
            activeReceivedMs = latestReceivedMs;
            hasActive = true;
            hasLatest = false;
        }
        validation.filterWeaponIntents(active, now);
        const bool valid = hasActive && validation.fresh(now) && now >= activeReceivedMs &&
                           now - activeReceivedMs <= AuthorityPoseAgeMs;
        sample = active;
        sample.fireMask = sample.pulseMask = sample.pulseZoomMask = sample.gesturePulseMask = 0;
        uint8_t held = 0;
        for (unsigned hand = 0; hand != 2; ++hand) {
            const uint8_t bit = uint8_t(1u << hand);
            const bool tracked = valid && (active.validMask & 1) && (active.validMask & (bit << 1)) &&
                !(active.wheelOrEquipBlockedMask & bit) &&
                matchesIntentEpoch(active, hand, validation.intentEpoch[hand]);
            bool tap = false;
            const bool down = tracked && validation.physicalFireAllowed(hand) && (active.fireMask & bit);
            if (press[hand].step(active.pressSerial[hand], tracked && validation.physicalFireAllowed(hand),
                                 validation.intentEpoch[hand], down, tap))
                sample.fireMask |= bit;
            if (tap) sample.pulseMask |= bit;
            if (down) held |= bit;
            const bool gestureAdmitted = tracked && (active.gestureEligibleMask & bit);
            tap = false;
            gesturePress[hand].step(active.gesturePressSerial[hand], gestureAdmitted, validation.intentEpoch[hand],
                                    gestureAdmitted && (active.gestureDownMask & bit), tap);
            if (tap) sample.gesturePulseMask |= bit;
        }
        // A rebuilt shot keeps the zoom it is fired with.
        sample.pulseZoomMask = uint8_t(sample.pulseMask & sample.zoomMask);
        if (relay) {
            // The wire keeps a rebuilt press distinct from live physical-down fire.
            *relay = valid ? sample : PosePacket{};
            relay->fireMask &= held;
        }
        return valid;
    }
    // Native simulation did not finish this interval: neither its intent nor a
    // pre-interruption release witness may survive it.
    void abortInterval() noexcept {
        validation.invalidateTracking();
        validation.invalidateWeaponGeneration(validation.weaponGeneration);
        hasActive = hasLatest = false;
        invalidateWeaponIntents(active, HandMask);
        cancelWeaponRequests(active, HandMask);
        press[0] = press[1] = gesturePress[0] = gesturePress[1] = {};
    }
};

} // namespace ss2vr::network
