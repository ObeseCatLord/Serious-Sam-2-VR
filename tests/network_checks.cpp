#include "common/network.hpp"
#include "common/observer_gesture_intents.hpp"
#include "common/controls.hpp"
#include "common/intent_boundary.hpp"
#include "common/native_primary_projection.hpp"
#include <cstdlib>
#include <iostream>
#include <limits>
using namespace ss2vr;
using namespace ss2vr::network;

static void check(bool value, const char *what) {
    if (!value) {
        std::cerr << what << '\n';
        std::exit(1);
    }
}
static Pose pose(float x, float y, float z) {
    return {{0, 0, 0, 1}, {x, y, z}};
}
static PosePacket validPose(uint32_t sequence = 1, uint32_t generation = 1) {
    PosePacket p{};
    p.clientNonce = 11;
    p.serverNonce = 22;
    p.sequence = sequence;
    p.trackingGeneration = generation;
    p.head = pose(.1f, .2f, .3f);
    p.grip[0] = pose(.4f, 0, 0);
    p.grip[1] = pose(-.4f, 0, 0);
    p.validMask = 7;
    p.primarySampleEligibleMask = HandMask;
    p.primaryNeutralSampleMask = HandMask;
    p.zoomSampleEligibleMask = HandMask;
    p.intentEpoch[0] = p.intentEpoch[1] = 1;
    p.primaryInputGeneration[0] = p.primaryInputGeneration[1] = 1;
    p.zoomInputGeneration[0] = p.zoomInputGeneration[1] = 1;
    p.releasedSerial[0] = p.releasedSerial[1] = 1;
    p.zoomReleasedSerial[0] = p.zoomReleasedSerial[1] = 1;
    p.requestedWeapon[0] = -1;
    p.requestedWeapon[1] = -1;
    p.nativeWeaponId[0] = 2;
    p.nativeWeaponId[1] = -1;
    return p;
}
static std::string encodePose(const PosePacket &p) {
    Message m{};
    m.kind = Kind::Pose;
    m.pose = p;
    std::string wire;
    check(encode(m, wire), "valid pose encodes");
    return wire;
}
// Fixtures describe poses in an identity tracking
// frame. Only tests synthesize that frame; production has no capture-free API.
static LocalPoseCapture fixtureCapture(const PosePacket &p, uint64_t now) {
    LocalPoseCapture c;
    c.frame.avatar = 99;
    c.frame.producer = 7;
    c.frame.session = c.frame.reference = 1;
    c.frame.trackingEpoch = c.frame.trackingGeneration = p.trackingGeneration;
    c.frame.sequence = c.frame.tickMs = now;
    c.head = p.head;
    c.grip[0] = p.grip[0];
    c.grip[1] = p.grip[1];
    return c;
}
static bool nearPose(const Pose &a, const Pose &b) {
    const auto d = a.p - b.p;
    return dot(d, d) < 1e-10f && std::abs(a.q.x-b.q.x) < 1e-5f &&
           std::abs(a.q.y-b.q.y) < 1e-5f && std::abs(a.q.z-b.q.z) < 1e-5f &&
           std::abs(a.q.w-b.q.w) < 1e-5f;
}
static PosePacket gesturePose(uint64_t sample, uint8_t down = HandMask, uint64_t quiet = 900,
                              uint32_t generation = 1) {
    auto p = validPose(uint32_t(sample));
    p.primarySampleEligibleMask = p.primaryNeutralSampleMask = 0;
    p.gestureEligibleMask = HandMask;
    p.gestureDownMask = down;
    p.gestureQuietMask = quiet ? HandMask : 0;
    for (unsigned hand = 0; hand < 2; ++hand) {
        p.nativeWeaponId[hand] = 0;
        p.gestureGeneration[hand] = generation;
        p.gestureSequence[hand] = p.gestureTickMs[hand] = sample;
        p.gestureQuietSequence[hand] = p.gestureQuietTickMs[hand] = quiet;
    }
    return p;
}
static void observerGestureChecks() {
    // A replacement intent context may arrive within the same receiver clock
    // millisecond, still describing the same physical source observation.
    // An old native callback must not consume that replacement's retained edge.
    for (unsigned hand = 0; hand < 2; ++hand) {
        ObserverGestureIntents replaced;
        auto old = gesturePose(1000); old.gesturePulseMask = HandMask;
        check(validatePose(old), "receipt replacement starts with a valid decoded pose");
        replaced.receive(old, old, 5000);
        PosePacket source;
        ObserverGestureIntents::Receipt before, other, after;
        check(replaced.sample(old, hand, 5000, source, before) &&
              replaced.sample(old, 1 - hand, 5000, source, other),
              "both hands capture receipts before replacement");
        auto next = old; ++next.sequence; ++next.intentEpoch[hand];
        check(validatePose(next), "replacement keeps a valid physical observation in a new intent epoch");
        replaced.receive(next, next, 5000);
        check(!replaced.current(next, before, 5000),
              "old receipt cannot validate a same-millisecond replacement context");
        check(!replaced.finish(before),
              "old completion cannot consume a same-millisecond replacement context");
        check(replaced.current(next, other, 5000) && replaced.finish(other),
              "replacement preserves the opposite hand's exact receipt");
        check(replaced.sample(next, hand, 5000, source, after) && replaced.finish(after) &&
              replaced.current(next, after, 5000) && !replaced.finish(after),
              "replacement receipt consumes once and retains its admitted interval");
    }
    for (unsigned change = 0; change < 3; ++change) {
        ObserverGestureIntents replaced;
        auto old = gesturePose(1000); old.gesturePulseMask = HandMask;
        replaced.receive(old, old, 5000);
        PosePacket source;
        ObserverGestureIntents::Receipt before[2];
        for (unsigned hand = 0; hand < 2; ++hand)
            check(replaced.sample(old, hand, 5000, source, before[hand]),
                  "both hands capture before global context replacement");
        auto next = old; ++next.sequence;
        if (change == 0) ++next.trackingGeneration;
        else if (change == 1) ++next.clientNonce;
        else ++next.serverNonce;
        check(validatePose(next), "global replacement pulse is a valid decoded pose");
        replaced.receive(next, next, 5000);
        for (unsigned hand = 0; hand < 2; ++hand) {
            check(!replaced.current(next, before[hand], 5000) && !replaced.finish(before[hand]),
                  "global replacement rejects old receipts despite identical physical stamps and local time");
            ObserverGestureIntents::Receipt after;
            check(replaced.sample(next, hand, 5000, source, after) &&
                  replaced.current(next, after, 5000) && replaced.finish(after) &&
                  replaced.current(next, after, 5000) && !replaced.finish(after),
                  "each global replacement receipt has independent consumption and interval ownership");
        }
    }
    {
        ObserverGestureIntents single;
        auto released = gesturePose(1000, 0); released.gesturePulseMask = 1;
        single.receive(released, released, 5000);
        PosePacket source; ObserverGestureIntents::Receipt receipt;
        check(single.sample(released, 0, 5000, source, receipt) &&
            ObserverGestureIntents::level(source, 0, true), "released retained observer edge enters one interval");
        check(single.finish(receipt) && single.current(released, receipt, 5001) &&
            ObserverGestureIntents::level(source, 0, true), "completed edge survives its admitted native interval");
        for (unsigned tick = 1; tick <= 3; ++tick)
            check(!single.sample(released, 0, 5000 + tick, source, receipt) &&
                !ObserverGestureIntents::level(released, 0, false), "consumed pulse cannot extend latest held level");
    }
    ObserverGestureIntents pending;
    auto pulse = gesturePose(1000); pulse.gesturePulseMask = HandMask;
    auto low = gesturePose(1001, 0, 1001);
    pending.receive(pulse, pulse, 5000);
    pending.receive(low, low, 5001);
    PosePacket held; ObserverGestureIntents::Receipt first, right;
    check(pending.sample(low, 0, 5002, held, first) && held.gestureSequence[0] == 1000 &&
          pending.sample(low, 1, 5002, held, right), "newer low retains both observer pulses");
    check(pending.finish(first) && pending.current(low, first, 5003) && !pending.finish(first) &&
          pending.sample(low, 1, 5003, held, right), "native completion is per-hand and receipt-conditional");
    pending.cancel(1);
    check(!pending.current(low, first, 5003), "cancellation revokes even a completed frozen edge");
    pending.receive(low, pulse, 5004);
    check(!pending.sample(low, 0, 5004, held, first), "duplicate consumed relay cannot replay");
    check(pending.finish(right), "other hand completes independently");
    ObserverGestureIntents delayed;
    delayed.receive(low, low, 5000); delayed.receive(low, pulse, 5001);
    check(delayed.sample(low, 0, 5002, held, first), "out-of-order reliable pulse survives newer low");
    check(!pending.finish(first), "receipt cannot consume another Remote owner");
    auto second = gesturePose(1002); second.gesturePulseMask = 1;
    delayed.receive(second, second, 5003);
    check(delayed.finish(first), "capacity discard preserves the older exact pending receipt");
    delayed.receive(second, second, 5004);
    check(!delayed.sample(second, 0, 5005, held, first), "capacity-discarded edge never becomes debt");
    ObserverGestureIntents stale;
    stale.receive(pulse, pulse, 5000);
    check(!stale.sample(low, 0, 5201, held, first), "observer pulse expires using local receive age");
    stale.receive(low, pulse, 5202);
    check(!stale.sample(low, 0, 5203, held, first), "expired pulse cannot be replayed by duplicate delivery");
    ObserverGestureIntents replaced;
    replaced.receive(pulse, pulse, 5000);
    check(replaced.sample(pulse, 0, 5000, held, first), "capture before native owner replacement");
    auto context = low; ++context.intentEpoch[0];
    replaced.receive(context, context, 5001);
    check(!replaced.finish(first) && !replaced.sample(context, 0, 5002, held, first),
          "intent epoch replacement cancels old observer receipt");
    replaced.receive(context, pulse, 5003);
    check(!replaced.sample(context, 0, 5004, held, first), "old-context delayed pulse rejected");
    auto blocked = pulse; blocked.wheelOrEquipBlockedMask = 1;
    ObserverGestureIntents unavailable; unavailable.receive(pulse, pulse, 5000);
    unavailable.receive(blocked, blocked, 5001);
    check(!unavailable.sample(blocked, 0, 5002, held, first) &&
          unavailable.sample(blocked, 1, 5002, held, right), "wheel loss cancels only affected observer hand");
}
static void manualDown(PosePacket &p, uint8_t hands) {
    p.physicalDownMask = p.fireMask = hands;
    p.primarySampleEligibleMask = HandMask;
    p.primaryNeutralSampleMask = uint8_t(HandMask & ~hands);
}
static void gestureWireChecks() {
    auto p = gesturePose(UINT64_MAX, HandMask, UINT64_MAX - 1, UINT32_MAX);
    p.gesturePulseMask = HandMask;
    manualDown(p, HandMask);
    Message m{}, decoded{};
    m.kind = Kind::Relay; m.relay = {p, UINT32_MAX, UINT32_MAX};
    std::string wire;
    check(encode(m, wire) && wire.size() <= 320 && wire.size() <= MaxCarrierAscii,
          "wire8 largest gesture relay stays well within the ASCII carrier budget");
    check(parse(wire, decoded) == ParseResult::Valid && decoded.relay.pose.gesturePulseMask == 3 &&
              decoded.relay.pose.gestureDownMask == 3 && decoded.relay.pose.fireMask == 3 &&
              decoded.relay.pose.gestureGeneration[1] == UINT32_MAX &&
              decoded.relay.pose.gestureSequence[0] == UINT64_MAX &&
              decoded.relay.pose.gestureTickMs[1] == UINT64_MAX &&
              decoded.relay.pose.gestureQuietSequence[1] == UINT64_MAX - 1 &&
              decoded.relay.pose.gestureQuietTickMs[0] == UINT64_MAX - 1,
          "gesture stamps and independent manual levels round trip for both hands without truncation");
    std::vector<uint8_t> bytes;
    check(detail::unbase64(std::string_view(wire).substr(CarrierTag.size()), bytes), "gesture relay decodes");
    bytes[0] = 7;
    check(parse(std::string(CarrierTag) + detail::base64(bytes), decoded) == ParseResult::Malformed,
          "wire7 peers are refused (server and clients deploy together)");
    bytes[0] = WireVersion; bytes.pop_back();
    check(parse(std::string(CarrierTag) + detail::base64(bytes), decoded) == ParseResult::Malformed,
          "truncated gesture stamp is rejected");
    for (unsigned field = 0; field < 21; ++field) {
        auto bad = gesturePose(1000);
        switch (field) {
        case 0: bad.gestureEligibleMask |= 4; break;
        case 1: bad.gestureDownMask |= 4; break;
        case 2: bad.gestureQuietMask |= 4; break;
        case 3: bad.gesturePulseMask |= 4; break;
        case 4: bad.gestureEligibleMask &= ~1; break;
        case 5: bad.gestureGeneration[0] = 0; break;
        case 6: bad.gestureSequence[0] = 0; break;
        case 7: bad.gestureTickMs[0] = 0; break;
        case 8: bad.gestureQuietSequence[0] = 0; break;
        case 9: bad.gestureQuietTickMs[0] = 0; break;
        case 10: bad.gestureQuietMask &= ~1; break;
        case 11: bad.gestureQuietSequence[0] = 1001; break;
        case 12: bad.gestureQuietTickMs[0] = 1001; break;
        case 13: bad.gestureQuietSequence[0] = 1000; break;
        case 14: bad.gestureQuietSequence[0] = bad.gestureQuietTickMs[0] = 1000; break;
        case 15: bad.nativeWeaponId[0] = 1; break;
        case 16: bad.requestedWeapon[0] = 0; break;
        case 17: bad.wheelOrEquipBlockedMask = 1; break;
        case 18: bad.validMask &= ~2; break;
        case 19: bad.validMask &= ~1; break;
        case 20: bad.grip[0].p.x = std::numeric_limits<float>::infinity(); break;
        }
        m.kind = Kind::Pose; m.pose = bad;
        check(!encode(m, wire), "malformed gesture state cannot be encoded");
        if (field <= 3) continue; // Bits outside the hand mask have no place in the packed wire word.
        bytes.clear(); detail::put8(bytes, WireVersion); detail::put8(bytes, uint8_t(Kind::Pose));
        detail::put16(bytes, 0); detail::writePosePacket(bytes, bad);
        check(parse(std::string(CarrierTag) + detail::base64(bytes), decoded) == ParseResult::Malformed,
              "untrusted malformed gesture state is rejected by the actual parser");
    }
    auto inactive = validPose();
    inactive.gestureSequence[0] = 1;
    check(!validatePose(inactive), "ineligible gesture cannot smuggle orphan source metadata");
    auto quiet = gesturePose(1000, 0, 1000);
    check(validatePose(quiet), "a current quiet sample may be low");
    auto unarmed = gesturePose(1000, 3, 0);
    check(validatePose(unarmed), "valid unarmed observation is distinct from transport admission");
    invalidateWeaponIntents(p, 1);
    check(!p.gestureSequence[0] && !p.gestureGeneration[0] && p.gestureEligibleMask == 2 &&
              p.gestureDownMask == 2 && p.gesturePulseMask == 2 && p.gestureQuietMask == 2 &&
              p.physicalDownMask == 3 && p.fireMask == 2,
          "hand-local intent invalidation clears G provenance without inventing manual releases");
}
static void gestureAdmissionChecks() {
    LocalIntents pending;
    pending.requireNeutral();
    auto rawNeutral = validPose();
    pending.observeSnapshot(rawNeutral, 990);
    check(pending.primaryAllowed(0) && !pending.gestureAllowed(0),
          "actual manual neutral cannot manufacture a quiet gesture witness");
    auto high = gesturePose(1000, 3, 0);
    check(pending.observeCapture(high, fixtureCapture(high, 1000), 1000) && !pending.gestureAllowed(0),
          "first gesture high without quiet remains unarmed");
    auto quiet = gesturePose(1010, 0, 1010);
    check(pending.observeCapture(quiet, fixtureCapture(quiet, 1010), 1010) &&
              pending.gestureAllowed(0) && !pending.primaryAllowed(0),
          "fresh quiet arms G while unavailable raw manual action remains unarmed");
    auto throttled = gesturePose(1050, 3, 1010);
    check(pending.observeCapture(throttled, fixtureCapture(throttled, 1050), 1050) &&
              pending.currentGestureIntent(throttled, 0, 1, 1, 1050) &&
              !pending.currentGestureIntent(throttled, 0, 2, 1, 1050) &&
              !pending.currentGestureIntent(throttled, 0, 1, 2, 1050) &&
              !pending.currentGestureIntent(throttled, 0, 1, 1, 1049),
          "quiet survives throttle and currentGestureIntent checks epoch, stream and source sample");
    pending.requireNeutral(1);
    auto after = gesturePose(1060, 3, 1010);
    pending.observeCapture(after, fixtureCapture(after, 1060), 1060);
    check(!pending.gestureAllowed(0) && pending.gestureAllowed(1),
          "a cached quiet witness cannot rearm an interrupted hand or interrupt the other hand");
    auto recovered = gesturePose(1070, 0, 1070);
    pending.observeCapture(recovered, fixtureCapture(recovered, 1070), 1070);
    check(pending.currentGestureIntent(recovered, 0, 1, 1, 1070, false) &&
              !pending.currentGestureIntent(recovered, 0, 1, 1, 1070),
          "new quiet recovers independently and does not pretend to be held");
    auto inconsistent = recovered; inconsistent.gestureDownMask = 1;
    pending.observeSnapshot(inconsistent, 1071);
    pending.filterPrimaryIntents(inconsistent);
    check(!(inconsistent.gestureEligibleMask & 1), "same source sample cannot change low into high");

    PeerState peer; check(peer.bindCapability(11, 22), "gesture peer binds existing capability");
    auto remote = gesturePose(900000, 3, 899999); remote.sequence = 1;
    check(peer.acceptPose(remote, 10) && remote.gestureDownMask == 3 && !remote.fireMask &&
              !peer.physicalFireAllowed(0),
          "sender clocks may differ from receiver clock; persistent quiet is not manual release");
    auto repeated = remote; repeated.sequence = 2;
    check(peer.acceptPose(repeated, 211) && !repeated.gestureEligibleMask,
          "outer packet progress cannot refresh a stale repeated gesture source");
    auto next = gesturePose(900010, 0, 900010); next.sequence = 3;
    check(peer.acceptPose(next, 212) && next.gestureEligibleMask == 3,
          "new source quiet recovers after timeout without comparing clocks across peers");
    auto replacement = gesturePose(900020, 3, 900019, 2); replacement.sequence = 4;
    check(peer.acceptPose(replacement, 213) && replacement.gestureDownMask == 3, "new gesture stream accepted");
    auto stale = gesturePose(900030, 3, 900029, 1); stale.sequence = 5;
    check(peer.acceptPose(stale, 214) && !stale.gestureEligibleMask && peer.gesture[0].generation == 2,
          "retired gesture generation neither grants intent nor rewrites the newer stream");
    auto rewind = replacement; rewind.sequence = 6; rewind.gestureSequence[0]--; rewind.gestureTickMs[0]--;
    rewind.gestureQuietSequence[0]--; rewind.gestureQuietTickMs[0]--;
    check(peer.acceptPose(rewind, 215) && rewind.gestureEligibleMask == 2,
          "source sequence rollback is rejected independently per hand");
    peer.invalidateWeaponGeneration(1, 1);
    auto rebound = gesturePose(900040, 3, 900019, 2); rebound.sequence = 7; rebound.intentEpoch[0] = 2;
    check(peer.acceptPose(rebound, 216) && rebound.gestureEligibleMask == 2,
          "new weapon epoch cannot reuse a pre-replacement quiet witness");
    auto rearmed = gesturePose(900050, 0, 900050, 2); rearmed.sequence = 8; rearmed.intentEpoch[0] = 2;
    check(peer.acceptPose(rearmed, 217) && rearmed.gestureEligibleMask == 3,
          "current epoch plus new quiet recovers the replaced hand");
    auto relabeled = gesturePose(900070, 3, 900060, 2); relabeled.sequence = 9; relabeled.intentEpoch[0] = 2;
    relabeled.gestureQuietTickMs[0] = 900050;
    check(peer.acceptPose(relabeled, 218) && relabeled.gestureEligibleMask == 2,
          "quiet source identity cannot advance its sequence while reusing an older witness tick");
}
static void identityChecks() {
    // Sanitizing: markup, control characters and invalid UTF-8 go; 32 code points.
    check(sanitizePersona("^cff0000Red^r Sam") == "Red Sam", "colour and style markup stripped");
    check(sanitizePersona("a^^b") == "a^b", "a doubled caret is one caret");
    check(sanitizePersona("  tab\tbed\n  x  ") == "tabbed x", "control characters stripped, spaces trimmed");
    check(sanitizePersona("ok\xff\xc0\x80zz") == "okzz", "invalid and overlong UTF-8 dropped");
    check(sanitizePersona("\xe2\x80\x8bzw\xc2\x85j") == "zwj", "format and C1 control characters dropped");
    const std::string longName(40, 'x');
    check(sanitizePersona(longName).size() == MaxPersonaCodePoints, "cut to 32 code points");
    std::string kana;
    for (int i = 0; i < 40; ++i) kana += "\xe3\x82\xab";
    const auto cut = sanitizePersona(kana);
    check(cut.size() == 3 * MaxPersonaCodePoints && sanitizePersona(cut) == cut, "UTF-8 cut on code points");
    check(tagText("Caf\xc3\xa9 Sam", 31) == "Caf? Sam" && tagText("\xe3\x82\xab\xe3\x82\xab", 31).empty(),
          "tag text is printable ASCII, empty without a letter or digit");
    // Wire: both kinds round trip; malformed names are refused.
    Message message{}, decoded{};
    message.kind = Kind::Identity;
    message.identity.clientNonce = 1;
    message.identity.serverNonce = 2;
    message.identity.steamId = 76561197960287930ull;
    message.identity.assign("Sam \xc3\xa9");
    std::string bytes;
    check(encode(message, bytes) && parse(bytes, decoded) == ParseResult::Valid && decoded.kind == Kind::Identity &&
              decoded.identity.steamId == 76561197960287930ull && decoded.identity.view() == "Sam \xc3\xa9",
          "identity round trip");
    message.kind = Kind::IdentityRelay;
    message.identityRelay = {message.identity, 0x1234, 3};
    check(encode(message, bytes) && parse(bytes, decoded) == ParseResult::Valid &&
              decoded.kind == Kind::IdentityRelay && decoded.identityRelay.subjectAvatar == 0x1234 &&
              decoded.identityRelay.identity.view() == "Sam \xc3\xa9",
          "identity relay round trip");
    message.kind = Kind::Identity;
    message.identity.assign("bad\nname");
    check(!encode(message, bytes), "unsanitized names are not sent");
    message.identity.assign({});
    message.identity.steamId = 0;
    check(!encode(message, bytes), "an empty identity is not sent");
    // An older parser (same wire version, unknown kind) sees these as malformed
    // and drops them: emulate by checking the kind byte is new.
    check(uint8_t(Kind::Identity) > uint8_t(Kind::VoiceRelay), "identity kinds are new kinds, not a wire version change");
}

// The client's press counting as multiplayer.cpp does it, for the scenarios.
struct ClientCounter {
    uint8_t lastFire = 0;
    uint16_t serial[2]{};
    void stamp(PosePacket &p) {
        const uint8_t pressed = p.fireMask & ~lastFire;
        lastFire = p.fireMask;
        for (unsigned hand = 0; hand < 2; ++hand) {
            if (pressed & (1u << hand)) ++serial[hand];
            p.pressSerial[hand] = serial[hand];
        }
    }
};
static PosePacket streamPose(uint32_t sequence, bool down, uint32_t released) {
    auto p = validPose(sequence);
    p.releasedSerial[0] = released;
    if (down) manualDown(p, 1);
    return p;
}
static void captureBootstrapChecks() {
    for (unsigned unavailable = 0; unavailable != 5; ++unavailable) {
        auto inactive = validPose();
        inactive.physicalDownMask = inactive.fireMask = 1;
        inactive.primaryNeutralSampleMask = 2;
        inactive.requestedWeapon[0] = 2;
        auto capture = fixtureCapture(inactive, 1000);
        capture.head = pose(2, 1.5f, -.5f);
        switch (unavailable) {
        case 0: capture = {}; break;
        case 1: inactive.validMask = 0; break;
        case 2: capture.head.p.x = std::numeric_limits<float>::quiet_NaN(); break;
        case 3: ++capture.frame.avatar; break;
        case 4: ++capture.frame.trackingGeneration; break;
        }
        const auto rawHeld = inactive.physicalDownMask;
        const auto release = inactive.releasedSerial[0];
        LocalIntents pending;
        const bool coordinatesReady = prepareLocalPose(inactive, capture, {}, 99, 1000);
        if (!coordinatesReady) pending.requireNeutral();
        check(!coordinatesReady && !pending.primaryAllowed(0) && !inactive.validMask &&
                  !inactive.fireMask && !inactive.zoomMask && !inactive.pulseMask &&
                  !inactive.primaryNeutralSampleMask && !inactive.primarySampleEligibleMask &&
                  !inactive.zoomSampleEligibleMask && inactive.requestedWeapon[0] == -1 &&
                  inactive.physicalDownMask == rawHeld && inactive.releasedSerial[0] == release &&
                  nearPose(inactive.head, Pose{}),
              "unknown/inactive/mismatched capture excludes all intent without fabricating raw release");
        PeerInput peer;
        PosePacket observed;
        check(peer.validation.bindCapability(11, 22) && peer.receive(inactive, 1002) &&
                  peer.freeze(1002, observed) && !observed.validMask && !observed.fireMask &&
                  !peer.validation.physicalFireAllowed(0) && !peer.gameplayOwned(),
              "an inactive pose keeps the capability fresh without arming input or claiming gameplay");
        auto active = validPose(2);
        active.physicalDownMask = active.fireMask = 1;
        active.primaryNeutralSampleMask = 2;
        auto fresh = fixtureCapture(active, 1003);
        check(prepareLocalPose(active, fresh, {}, 99, 1003) && pending.observeCapture(active, fresh, 1003),
              "enabled tracking enters the local capture path");
        pending.filterPrimaryIntents(active);
        check(!active.fireMask && !pending.primaryAllowed(0), "held input across bootstrap needs a real neutral");
        active = validPose(3);
        active.releasedSerial[0] = 2;
        fresh = fixtureCapture(active, 1004);
        check(prepareLocalPose(active, fresh, {}, 99, 1004) && pending.observeCapture(active, fresh, 1004) &&
                  pending.primaryAllowed(0) && peer.receive(active, 1004) && peer.validation.physicalFireAllowed(0),
              "an eligible neutral rearms on both ends");
    }
}
static void rawCaptureChecks() {
    static_assert(WireVersion == 14);
    for (unsigned active = 0; active < 2; ++active) {
        auto packet = validPose();
        packet.validMask = uint8_t(1u | (2u << active));
        packet.physicalDownMask = packet.fireMask = uint8_t(1u << active);
        packet.primaryNeutralSampleMask = 0;
        packet.nativeWeaponId[active] = 2;
        auto capture = fixtureCapture(packet, 1000);
        capture.grip[1-active].p.x = std::numeric_limits<float>::quiet_NaN();
        capture.grip[1-active].q = {0, 0, 0, 0};
        check(composeLocalPose(packet, capture, 1000) && validatePose(packet),
              "an unavailable invalid offhand cannot reject the valid hand or tracked head");
        check(nearPose(packet.grip[1-active], Pose{{}, packet.head.p}),
              "unavailable hand geometry is canonical without reading its invalid raw pose");
    }
    auto first = validPose();
    first.nativeWeaponId[1] = 2;
    auto left = fixtureCapture(first, 1000);
    left.head = pose(HeadHorizontalLimit + .45f, -HeadDownLimit - .4f, 0);
    left.grip[0] = pose(HeadHorizontalLimit + .45f + 1.8f, -HeadDownLimit - .4f, 0);
    left.grip[1] = pose(HeadHorizontalLimit + .45f, -HeadDownLimit - .4f, 0);
    check(composeLocalPose(first, left, 1000), "raw clamp fixture composes through current rig");
    check(nearPose(first.head, pose(HeadHorizontalLimit, -HeadDownLimit, 0)) &&
              nearPose(first.grip[0], pose(HeadHorizontalLimit + HandReachLimit, -HeadDownLimit, 0)),
          "raw head and reach clamps use the existing production limits");
    auto wire = encodePose(first);
    Message decoded{};
    check(parse(wire, decoded) == ParseResult::Valid, "a pose clamped to the reach limit survives the int16 quaternions");
    for (unsigned invalid = 0; invalid != 15; ++invalid) {
        auto bad = left;
        bad.frame.sequence = bad.frame.tickMs = 1010;
        const auto nan = std::numeric_limits<float>::quiet_NaN();
        const auto inf = std::numeric_limits<float>::infinity();
        switch (invalid) {
        case 0: bad.head.p.x = nan; break;
        case 1: bad.grip[0].p.z = inf; break;
        case 2: bad.grip[1].q.w = nan; break;
        case 3: bad.frame.origin.p.y = inf; break;
        case 4: bad.frame.turn = nan; break;
        case 5: bad.frame.origin.q = {0,0,0,0}; break;
        case 6: bad.frame.avatar = 0; break;
        case 7: bad.frame.producer = 0; break;
        case 8: bad.frame.session = 0; break;
        case 9: bad.frame.reference = 0; break;
        case 10: bad.frame.trackingEpoch = 0; break;
        case 11: bad.frame.sequence = 0; break;
        case 12: bad.frame.tickMs = 1011; break;
        case 13: bad.frame.tickMs = 810; break;
        case 14: ++bad.frame.trackingGeneration; break;
        }
        auto packet = first;
        const auto untouched = encodePose(packet);
        check(!composeLocalPose(packet, bad, 1010) && encodePose(packet) == untouched,
              "invalid/nonfinite/stale frame cannot partially replace outgoing coordinates");
        LocalIntents guarded;
        check(!guarded.observeCapture(packet, bad, 1010) && !guarded.primaryAllowed(0),
              "unusable current provenance requires neutral");
    }
    auto huge = left;
    huge.head.p.x = std::numeric_limits<float>::max();
    auto hugePacket = first;
    check(!composeLocalPose(hugePacket, huge, 1000), "finite raw overflow cannot be hidden by a clamp");
}
static void mixedGameplayOwnershipChecks() {
    PeerInput peer;
    check(peer.validation.bindCapability(11, 22) && !peer.gameplayOwned(), "Hello capability never claims desktop gameplay");
    auto neutral = validPose();
    neutral.validMask = 0;
    neutral.head = neutral.grip[0] = neutral.grip[1] = Pose{};
    neutral.primarySampleEligibleMask = neutral.primaryNeutralSampleMask = 0;
    neutral.zoomSampleEligibleMask = 0;
    PosePacket sample, relay;
    check(peer.receive(neutral, 1000) && peer.freeze(1000, sample, &relay) && !peer.gameplayOwned() &&
              peer.relayRecipientReady(1000),
          "accepted desktop heartbeat grants relay freshness without VR control");
    int pawn = 0;
    NativePrimaryInvocation desktop{&pawn, peer.gameplayOwned() ? NativePrimaryValue::neutral() : NativePrimaryValue{},
                                    nullptr, false};
    for (unsigned held = 0; held != 2; ++held) {
        desktop.held = held != 0;
        for (unsigned kind = 0; kind != 5; ++kind)
            for (uint32_t byte = 0; byte != 256; ++byte) {
                const uint32_t raw = 0xabcd1200u | byte;
                check(nativePrimaryRead(raw, &pawn, kind, &desktop) == raw,
                      "desktop primary down/press/release/history/held remain untouched");
            }
    }
    check(!peer.relayRecipientReady(1000 + AuthorityPoseAgeMs + 1), "desktop relay recipient must remain fresh");
    auto tracked = validPose(2);
    auto invalid = tracked;
    invalid.head.q.w = std::numeric_limits<float>::quiet_NaN();
    check(!peer.receive(invalid, 1001) && !peer.gameplayOwned(), "rejected malformed head cannot claim gameplay");
    invalid = tracked; invalid.serverNonce = 99;
    check(!peer.receive(invalid, 1001) && !peer.gameplayOwned(), "rejected foreign capability cannot claim gameplay");
    check(!peer.receive(tracked, 1001, false) && !peer.gameplayOwned(), "rate rejection cannot claim gameplay");
    invalid = tracked; invalid.sequence = 1;
    check(!peer.receive(invalid, 1001) && !peer.gameplayOwned(), "replayed tracked packet cannot claim gameplay");
    check(peer.receive(tracked, 1001) && peer.gameplayOwned() && peer.freeze(1001, sample, &relay),
          "only an accepted tracked head claims gameplay");
    neutral.sequence = 3;
    check(peer.receive(neutral, 1002) && peer.freeze(1002, sample) && !sample.validMask && peer.gameplayOwned(),
          "tracking loss keeps established XR ownership with no valid pose");
    peer.validation.invalidateTracking();
    check(peer.gameplayOwned() && !peer.freeze(1003, sample), "tracking invalidation cannot release XR ownership");
    NativePrimaryInvocation lost{&pawn, peer.gameplayOwned() ? NativePrimaryValue::neutral() : NativePrimaryValue{},
                                 nullptr, true};
    check(nativePrimaryRead(0xabcd1203u, &pawn, 4, &lost) == 0xabcd1200u,
          "established XR tracking loss suppresses both native fire bits");
    check(peer.retainGameplayOwnership(10, 20, 10, 20) && !peer.retainGameplayOwnership(10, 20, 10, 21) &&
              !peer.retainGameplayOwnership(10, 20, 11, 20) && !peer.retainGameplayOwnership(0, 20, 0, 20) &&
              !peer.retainGameplayOwnership(10, 0, 10, 0),
          "same native owner can retain ownership on capability renewal; replacement cannot");
    PeerInput sender;
    check(sender.validation.bindCapability(11, 22) && sender.receive(tracked, 2000) && sender.freeze(2000, sample, &relay),
          "VR source freezes presentation for transport");
    Message message{}, decoded{};
    message.kind = Kind::Relay;
    message.relay = {relay, 99, 1};
    message.relay.pose.clientNonce = 55;
    message.relay.pose.serverNonce = 66;
    std::string bytes;
    check(encode(message, bytes) && parse(bytes, decoded) == ParseResult::Valid && decoded.kind == Kind::Relay &&
              decoded.relay.pose.validMask == 7 && decoded.relay.pose.clientNonce == 55,
          "relay wire carries VR presentation to the desktop capability");
}
static void gestureIntervalChecks() {
    for (uint8_t held : {uint8_t(0), uint8_t(3)}) {
        PeerInput server;
        server.validation.bindCapability(11, 22);
        auto first = gesturePose(1000, 0, 1000); first.sequence = 1;
        PosePacket sample, relay;
        check(server.receive(first, 10) && server.freeze(11, sample) && !sample.gesturePulseMask,
              "the first gesture pose is the counter baseline");
        auto swing = gesturePose(1010, held, 1000); swing.sequence = 2;
        swing.gesturePressSerial[0] = swing.gesturePressSerial[1] = 1;
        check(server.receive(swing, 20) && server.freeze(21, sample, &relay) &&
                  sample.gesturePulseMask == (held ? 0 : 3) && sample.gestureDownMask == held && !sample.fireMask &&
                  validatePose(relay),
              "a gesture press between intervals is a one-interval pulse; a held one is its level");
        check(server.freeze(22, sample) && !sample.gesturePulseMask && sample.gestureDownMask == held,
              "a gesture press is served once");
    }
}
static void streamChecks() {
    // Taps between intervals, lost packets, quick double taps.
    PeerInput peer;
    check(peer.validation.bindCapability(11, 22), "stream peer binds");
    ClientCounter client;
    PosePacket sample{}, relay{};
    auto send = [&](uint32_t sequence, bool down, uint32_t released, uint64_t now) {
        auto p = streamPose(sequence, down, released);
        client.stamp(p);
        return peer.receive(p, now);
    };
    check(send(1, false, 1, 1000) && peer.freeze(1001, sample) && !sample.fireMask, "neutral baseline");
    // A tap pressed and released between two intervals; the press packet is lost.
    auto lost = streamPose(2, true, 1); client.stamp(lost);
    check(send(3, false, 2, 1020) && peer.freeze(1030, sample, &relay) && sample.fireMask == 1 &&
              sample.pulseMask == 1 && !relay.fireMask && relay.pulseMask == 1 && validatePose(relay),
          "a tap whose packets were lost still fires for one interval");
    check(peer.freeze(1050, sample) && !sample.fireMask, "the tap is served once, not repeated");
    // A reordered (older) packet is refused and cannot replay the press.
    check(!peer.receive(lost, 1051) && peer.freeze(1060, sample) && !sample.fireMask, "late packets are refused");
    // Two quick taps between intervals: high, gap, high.
    send(4, true, 2, 1070); send(5, false, 3, 1075); send(6, true, 3, 1080); send(7, false, 4, 1085);
    check(peer.freeze(1090, sample) && sample.fireMask == 1, "first of two coalesced taps");
    check(peer.freeze(1110, sample) && !sample.fireMask, "a low interval separates them");
    check(peer.freeze(1130, sample) && sample.fireMask == 1, "second coalesced tap");
    check(peer.freeze(1150, sample) && !sample.fireMask, "then neutral");
    // A held trigger: one press, held across intervals and a lost packet burst.
    send(8, true, 4, 1160);
    check(peer.freeze(1170, sample) && sample.fireMask == 1 && !sample.pulseMask, "held press fires as a level");
    check(peer.freeze(1170 + AuthorityPoseAgeMs - 10, sample) && sample.fireMask == 1,
          "the held level survives lost packets within the authority window");
    check(!peer.freeze(1161 + AuthorityPoseAgeMs, sample) && !sample.fireMask, "a silent client stops firing");
    // A backlog is capped.
    PeerInput burst;
    burst.validation.bindCapability(11, 22);
    auto base = streamPose(1, false, 1);
    check(burst.receive(base, 2000) && burst.freeze(2000, sample), "burst baseline");
    auto many = streamPose(2, false, 9); many.pressSerial[0] = 9;
    check(burst.receive(many, 2010), "nine presses arrive at once");
    unsigned edges = 0; bool previous = false;
    PeerInput replay; replay.validation.bindCapability(11, 22);
    replay.receive(base, 3000); replay.freeze(3000, sample); replay.receive(many, 3010);
    for (uint64_t t = 3010; t < 3200; t += 10) {
        replay.freeze(t, sample);
        const bool high = sample.fireMask & 1;
        edges += high && !previous;
        previous = high;
    }
    check(edges == PressEdges::MaxQueued, "a long backlog replays at most MaxQueued presses");
    // A weapon change (new intent epoch) drops the backlog: presses before it never fire.
    PeerInput epoch;
    epoch.validation.bindCapability(11, 22);
    check(epoch.receive(base, 4000) && epoch.freeze(4000, sample), "epoch baseline");
    auto before = streamPose(2, false, 2); before.pressSerial[0] = 1;
    check(epoch.receive(before, 4010), "a press before the weapon change arrives");
    epoch.validation.invalidateWeaponGeneration(1, 1);
    check(epoch.freeze(4020, sample) && !sample.fireMask, "the old epoch's press does not fire the new weapon");
    auto after = streamPose(3, false, 3); after.intentEpoch[0] = 2; after.pressSerial[0] = 2;
    check(epoch.receive(after, 4030) && epoch.freeze(4040, sample) && !sample.fireMask,
          "the first pose of the new epoch is a baseline");
    auto next = streamPose(4, false, 4); next.intentEpoch[0] = 2; next.pressSerial[0] = 3;
    check(epoch.receive(next, 4050) && epoch.freeze(4060, sample) && sample.fireMask == 1,
          "a press in the new epoch fires");
    check(serialAdvance(2, 65535) == 3 && serialAdvance(65535, 2) == -3, "counters compare modulo 2^16");
    // Client lease.
    check(leaseLive(1500, 1000, 1490) && !leaseLive(2100, 1000, 2090), "lease times the server's silence");
    check(leaseLive(2100, 1000, 1100), "a client stall in progress does not expire the lease");
    check(settleClientStall(2100, 1000, 1100) == 2000 && leaseLive(2100, 2000, 2100),
          "the first frame after a stall moves the ACK time past it");
    check(settleClientStall(1200, 1000, 1100) == 1000, "an ordinary frame gap is not a stall");
    static_assert(LeaseHeartbeatMs * 3 <= CapabilityLeaseMs, "several heartbeats fit in one lease");
    check(ackDue(true, false, 1000, 0) && !ackDue(false, false, 5000, 1000) && ackDue(false, true, 1250, 1000) &&
              !ackDue(false, true, 1249, 1000),
          "first epochs at once; heartbeat only while the stream is live");
    unsigned epochAcks = 0;
    uint64_t last = 0;
    for (uint64_t t = 10000; t < 11000; t += 16) // Epochs change every tick (a dead player's aborted intervals).
        if (ackDue(true, true, t, last)) { ++epochAcks; last = t; }
    check(epochAcks <= 1000 / EpochAckMinMs + 1, "epoch churn sends at most 10 Acks per second");
    // Rate.
    check(inputStreamHz(60, 48000) == 60, "the raised upload limit carries 60 Hz");
    check(inputStreamHz(60, 7500) == InputStreamMinHz && inputStreamHz(0, 48000) == InputStreamMinHz,
          "the stream is never off: the minimum rate at the stock limit or 0");
    check(inputStreamHz(200, 1000000) == InputStreamMaxHz && inputStreamHz(60, 20000) == 34, "clamped and fitted");
    // Size.
    auto full = validPose();
    full.nativeWeaponId[0] = 13;
    const auto bytes = encodePose(full);
    check(bytes.size() + 2 + 30 <= InputPoseWireBytes && bytes.size() <= 220,
          "a stream Pose is about 200 ASCII bytes (wire 7: 332)");
}
// Eight independent streams, 60-ish Hz with varying latency, a burst
// outage on one slot, dropped frames and out-of-order delivery.
static void interruptedStreamChecks() {
    PeerInput peers[8]{};
    ClientCounter clients[8]{};
    PosePacket packets[8][100]{};
    for (unsigned i=0; i<8; ++i) {
        peers[i].validation.bindCapability(11,22);
        for (unsigned n=0; n<100; ++n) {
            auto &p = packets[i][n];
            p = streamPose(n+1,n >= 3 && i%2 == 0,1);
            clients[i].stamp(p);
        }
    }
    for (unsigned t=0; t<100; ++t) {
        for (unsigned i=0; i<8; ++i) {
            const uint64_t now = 1000+17*t;
            for (unsigned n=0; n<=t; ++n) {
                if (n > 4 && (n%9 == 0 || (!i && n>=15 && n<52))) continue;
                const unsigned delay = n<5 ? 0 : 1+((n*7+i)%5);
                if (n+delay == t) peers[i].receive(packets[i][n],now);
            }
            PosePacket out{};
            bool fresh = peers[i].freeze(now,out);
            check(!out.pulseMask,"delayed poses cannot duplicate a continuous press");
            check(bool(out.fireMask)==(fresh && t>=3 && i%2==0),"independent held state under loss");
            if (!i && t==51) check(!fresh,"burst expires only the affected stream");
            if (i || t>=57) check(fresh,"unaffected peers and recovered stream remain live");
        }
    }
}
int main() {
    interruptedStreamChecks();
    for (unsigned gap : {499u, 500u, 501u, 580u, 990u, 1001u, 4579u}) {
        PeerInput peer;
        peer.validation.bindCapability(11,22);
        ClientCounter client;
        PosePacket out{};
        auto tick = [&](unsigned seq, bool held, unsigned time) {
            auto p = streamPose(seq, held, 1);
            client.stamp(p);
            check(peer.receive(p,time) && peer.freeze(time,out), "accepted fresh input");
        };
        tick(1,false,1000);
        tick(2,true,1020);
        if (gap > AuthorityPoseAgeMs)
            check(!peer.freeze(1521,out) && !out.fireMask, "no stale fire");
        tick(8,true,1020+gap);
        check(bool(out.fireMask) == (gap <= CapabilityLeaseMs) && !out.pulseMask, "continuous hold only inside lease");
        auto old = streamPose(4,false,2);
        check(!peer.receive(old,1021+gap), "late release cannot overwrite current input");
        out.carryMask = 1;
        check(!carryInputLive(out,false), "stale carry");
        out.validMask = 5;
        check(!carryInputLive(out,true), "untracked carry hand");
        out.validMask = 7;
        check(carryInputLive(out,true), "tracked carry");
        out.carrySerial = 2;
        check(carryStep(out,1,true,true,1100,1000)==CarryStep::Drop, "coalesced release drops own prop");
        check(carryStep(out,1,true,false,1100,1000)==CarryStep::Wait, "never release another prop");
        check(carryStep(out,1,false,false,1249,1000)==CarryStep::Wait, "cooldown defers regrab");
        check(carryStep(out,1,false,false,1250,1000)==CarryStep::Take, "unchanged serial retries");
        check(carryStep(out,2,true,true,1300,1000)==CarryStep::Wait, "renegotiated carry remains held");
        out.carryMask = 0;
        check(carryStep(out,2,true,true,1300,1000)==CarryStep::Drop, "renegotiated release");
        check(monkeInputLive(out,100) && !monkeInputLive(out,101), "movement age bound");
        out.validMask = 0;
        check(!monkeInputLive(out,0), "invalid capture cannot apply movement");
    }
    streamChecks();
    identityChecks();
    mixedGameplayOwnershipChecks();
    observerGestureChecks();
    gestureWireChecks();
    gestureAdmissionChecks();
    gestureIntervalChecks();
    rawCaptureChecks();
    captureBootstrapChecks();
    Message hello{};
    hello.kind = Kind::Hello;
    hello.hello.nonce = 0x1122334455667788ull;
    std::string wire;
    check(encode(hello, wire) && wire.starts_with(CarrierTag) && wire.size() <= MaxCarrierAscii,
          "hello carrier is bounded and tagged");
    Message decoded{};
    check(parse(wire, decoded) == ParseResult::Valid && decoded.kind == Kind::Hello &&
              decoded.hello.nonce == hello.hello.nonce,
          "little-endian hello round trips");
    std::vector<uint8_t> oldVersion;
    check(detail::unbase64(std::string_view(wire).substr(CarrierTag.size()), oldVersion),
          "valid hello has a native wire payload");
    oldVersion[0] = 4;
    check(parse(std::string(CarrierTag) + detail::base64(oldVersion), decoded) == ParseResult::Malformed,
          "older wire versions are refused");
    auto p = validPose();
    p.physicalDownMask = 1;
    p.primaryNeutralSampleMask = uint8_t(HandMask & ~p.physicalDownMask & p.primarySampleEligibleMask);
    p.fireMask = 1;
    p.releasedSerial[0] = 4;
    wire = encodePose(p);
    check(parse(wire, decoded) == ParseResult::Valid && decoded.pose.sequence == 1 &&
              decoded.pose.grip[0].p.x == .4f && decoded.pose.fireMask == 1,
          "pose round trips through base64");
    Ack epochAck{11, 22, 7, {3, 9}};
    Message ackMessage{};
    ackMessage.kind = Kind::Ack;
    ackMessage.ack = epochAck;
    check(encode(ackMessage, wire) && parse(wire, decoded) == ParseResult::Valid &&
              decoded.ack.intentEpoch[0] == 3 && decoded.ack.intentEpoch[1] == 9,
          "ack epochs round trip without changing its credit token");
    {
        // Wire 9: the server's Monke permission rides on every Ack.
        Ack allow{11, 22, 7, {3, 9}, AckAllowMonke};
        ackMessage.ack = allow;
        check(encode(ackMessage, wire) && parse(wire, decoded) == ParseResult::Valid &&
                  decoded.ack.flags == AckAllowMonke,
              "ack carries the Monke permission");
        std::vector<uint8_t> raw;
        check(detail::unbase64(std::string_view(wire).substr(CarrierTag.size()), raw), "ack payload");
        raw.back() = 0x80;
        check(parse(std::string(CarrierTag) + detail::base64(raw), decoded) == ParseResult::Malformed,
              "unknown ack flags are refused");
        // Monke hold and fling round trip; absent ones cost three bytes.
        auto m = validPose();
        const auto plain = encodePose(m);
        m.monkeMask = MonkeHold | MonkeFling;
        m.monkeVelocity = {1.5f, .5f, -2};
        m.monkeBody = {263.25f, -1.5f, -241.75f};
        m.monkeFling = {0, 6.5f, -1};
        m.monkeFlingSerial = 3;
        const auto monke = encodePose(m);
        check(parse(monke, decoded) == ParseResult::Valid && decoded.pose.monkeMask == (MonkeHold | MonkeFling) &&
                  decoded.pose.monkeVelocity.z == -2 && decoded.pose.monkeFling.y == 6.5f &&
                  decoded.pose.monkeBody.x == 263.25f && decoded.pose.monkeBody.z == -241.75f &&
                  decoded.pose.monkeFlingSerial == 3,
              "monke hold and fling round trip");
        check(monke.size() > plain.size() && monke.size() + 2 + 30 <= InputPoseWireBytes,
              "a holding and flinging Pose still fits the stream budget");
        {
            // Wire 10: a grip pickup request round trips; none costs three bytes.
            auto c = m;
            c.carryMask = 2;
            c.carrySerial = 7;
            c.carryTarget = {-52.25f, -3.5f, 247.75f};
            const auto carry = encodePose(c);
            check(parse(carry, decoded) == ParseResult::Valid && decoded.pose.carryMask == 2 &&
                      decoded.pose.carrySerial == 7 && decoded.pose.carryTarget.x == -52.25f &&
                      decoded.pose.carryTarget.z == 247.75f,
                  "a carry request round trips");
            check(carry.size() + 2 + 30 <= InputPoseWireBytes, "a Pose with Monke and a carry fits the stream budget");
            auto badCarry = c;
            badCarry.carryMask = 3;
            check(!validatePose(badCarry), "a carry request names one hand");
            badCarry = c;
            badCarry.carryMask = 0;
            check(!validatePose(badCarry), "a carry target without its hand is refused");
            badCarry = c;
            badCarry.carryTarget.y = std::numeric_limits<float>::infinity();
            check(!validatePose(badCarry), "a non-finite carry target is refused");
            // Wire 11: a client's own throws, with everything else in the Pose.
            auto t = c;
            t.throwMask = ThrowCarried | ThrowGrenade;
            t.throwSerial = 3;
            t.grenadeSerial = 9;
            t.throwVelocity = {4.5f, 6.25f, -12};
            t.grenadeFrom = {-51, -2.5f, 246};
            t.grenadeDirection = {0, .6f, -.8f};
            const auto thrown = encodePose(t);
            check(parse(thrown, decoded) == ParseResult::Valid && decoded.pose.throwMask == t.throwMask &&
                      decoded.pose.throwSerial == 3 && decoded.pose.grenadeSerial == 9 && decoded.pose.throwVelocity.z == -12 &&
                      decoded.pose.grenadeFrom.x == -51 && decoded.pose.grenadeDirection.y == .6f && decoded.pose.carrySerial == 7,
                  "a carried throw and a grenade throw round trip");
            check(thrown.size() + 2 + 30 <= InputPoseWireBytes + ThrowExtraWireBytes, "a throw costs little while it repeats");
            auto ride = m; // Wire 12: a riding client's laser end.
            ride.throwMask = RideAim;
            ride.rideTarget = {22.5f, 4.5f, -125.5f};
            const auto rode = encodePose(ride);
            check(parse(rode, decoded) == ParseResult::Valid && decoded.pose.throwMask == RideAim &&
                      decoded.pose.rideTarget.x == 22.5f && decoded.pose.rideTarget.z == -125.5f,
                  "a ride's aim point round trips");
            check(rode.size() + 2 + 30 <= InputPoseWireBytes, "a ride's aim point fits the stream budget");
            auto seated = m; // Wire 13: the client's Instant rides option, no payload.
            seated.throwMask = SkipRideAnimation;
            const auto skipped = encodePose(seated);
            check(parse(skipped, decoded) == ParseResult::Valid && decoded.pose.throwMask == SkipRideAnimation &&
                      skipped.size() == encodePose(m).size(), "the instant rides wish round trips and costs nothing");
            seated.throwMask = 16;
            check(!validatePose(seated), "an unknown throw bit is refused");
            Vec3 to;
            const Vec3 muzzle{12.5f, 1.75f, -92}, look{.24f, .11f, -.965f};
            check(rideAimDirection(ride, muzzle, look, .5f, to) && std::abs(muzzle.x + to.x / to.z * -33.5f - 22.5f) < .01f &&
                      std::abs(dot(to, to) - 1) < 1e-4f,
                  "the shot meets the laser's end from the muzzle");
            check(!rideAimDirection(ride, muzzle, {0, 0, 1}, .5f, to), "an aim point behind the look is ignored");
            check(!rideAimDirection(ride, {22.5f, 4.5f, -123}, look, .5f, to), "an aim point on the ride itself is ignored");
            check(!rideAimDirection(m, muzzle, look, .5f, to), "no aim point, no direction");
            auto badRide = ride;
            badRide.rideTarget.y = std::numeric_limits<float>::infinity();
            check(!validatePose(badRide), "a ride's aim point must be finite");
            badRide = ride;
            badRide.throwMask = 0;
            check(!validatePose(badRide), "an aim point without its flag is refused");
            auto badThrow = t;
            badThrow.throwVelocity.x = 61;
            check(!validatePose(badThrow), "a throw over the wire cap is refused");
            badThrow = t;
            badThrow.throwMask = ThrowGrenade;
            badThrow.throwSerial = 0;
            check(!validatePose(badThrow), "a throw velocity without its flag is refused");
            badThrow = t;
            badThrow.grenadeDirection = {};
            check(!validatePose(badThrow), "a grenade without a direction is refused");
            badThrow = t;
            badThrow.throwSerial = 0;
            check(!validatePose(badThrow), "a throw is counted");
        }
        auto bad = m;
        bad.monkeVelocity = {30, 0, 0};
        check(!validatePose(bad), "a monke speed over the wire cap is refused");
        bad = m;
        bad.monkeMask = MonkeFling;
        bad.monkeVelocity = {};
        check(!validatePose(bad), "a hold body without its flag is refused");
        bad = m;
        bad.monkeMask = MonkeHold;
        check(!validatePose(bad), "a fling velocity without its flag is refused");
        bad = m;
        bad.monkeFlingSerial = 0;
        check(!validatePose(bad), "a fling without a count is refused");
        bad = m;
        bad.monkeMask = 4;
        check(!validatePose(bad), "unknown monke bits are refused");
    }
    Relay relay{p, 99, 7};
    Message relayMessage{};
    relayMessage.kind = Kind::Relay;
    relayMessage.relay = relay;
    check(encode(relayMessage, wire) && parse(wire, decoded) == ParseResult::Valid &&
              decoded.relay.subjectAvatar == 99 && decoded.relay.subjectIncarnation == 7,
          "relay adds server subject identity");
    p.pulseMask = 1;
    wire = encodePose(p);
    check(parse(wire, decoded) == ParseResult::Valid && decoded.pose.pulseMask == 1,
          "a server-built pulse round trips in a relay");
    p = validPose();
    p.pulseMask = 1;
    wire = encodePose(p);
    check(parse(wire, decoded) == ParseResult::Valid && !decoded.pose.fireMask && decoded.pose.pulseMask == 1,
          "released short tap remains a pulse rather than a held fire level");
    check(outboundTargetHandle(true, 37, 91) == 91 && outboundTargetHandle(false, 37, 91) == 37,
          "client outbound policy keeps the mapped server wire handle even though it is not local");
    check(!outboundHandlesValid(false, 91) && outboundHandlesValid(true, 91),
          "failed local source resolve rejects send without resolving the mapped server handle");
    check(parse("ordinary engine chat", decoded) == ParseResult::NotMod, "untagged chat is not consumed");
    check(parse("~SS2VR1~not-base64", decoded) == ParseResult::Malformed,
          "tagged invalid base64 is consumed as malformed");
    check(parse(std::string(CarrierTag) + "AQEAAAAA", decoded) == ParseResult::Malformed,
          "truncated tagged payload is malformed");
    auto oversized = std::string(CarrierTag) + std::string(MaxCarrierAscii, 'A');
    check(parse(oversized, decoded) == ParseResult::Malformed, "oversized tagged carrier is rejected");
    p = validPose();
    p.fireMask = 1;
    p.physicalDownMask = 0;
    p.primaryNeutralSampleMask = uint8_t(HandMask & ~p.physicalDownMask & p.primarySampleEligibleMask);
    Message invalid{};
    invalid.kind = Kind::Pose;
    invalid.pose = p;
    check(!encode(invalid, wire), "fire requires a physical down witness");
    p = validPose();
    p.primarySampleEligibleMask = 4;
    invalid.pose = p;
    check(!encode(invalid, wire), "unknown primary eligibility bits are malformed");
    p = validPose();
    p.zoomSampleEligibleMask = 4;
    invalid.pose = p;
    check(!encode(invalid, wire), "unknown zoom eligibility bits are malformed");
    p = validPose();
    p.primaryNeutralSampleMask = 4;
    invalid.pose = p;
    check(!encode(invalid, wire), "unknown primary neutral bits are malformed");
    p = validPose();
    p.physicalDownMask = 1;
    invalid.pose = p;
    check(!encode(invalid, wire), "a raw neutral witness cannot also be physically held");
    p = validPose();
    p.primarySampleEligibleMask = 2;
    invalid.pose = p;
    check(!encode(invalid, wire), "an inactive primary action cannot contribute neutral evidence");
    p = validPose();
    p.nativeWeaponId[0] = 13;
    p.zoomMask = p.zoomPhysicalDownMask = 1;
    p.intentEpoch[0] = 7;
    p.intentEpoch[1] = 8;
    p.releasedSerial[0] = 17;
    p.primaryInputGeneration[0] = 19;
    p.zoomReleasedSerial[0] = 23;
    p.zoomInputGeneration[0] = 29;
    wire = encodePose(p);
    check(parse(wire, decoded) == ParseResult::Valid && decoded.pose.intentEpoch[0] == 7 &&
              decoded.pose.primaryInputGeneration[0] == 19 && decoded.pose.zoomReleasedSerial[0] == 23 &&
              decoded.pose.zoomInputGeneration[0] == 29 && decoded.pose.zoomPhysicalDownMask == 1 &&
              decoded.pose.zoomSampleEligibleMask == HandMask && decoded.pose.primarySampleEligibleMask == HandMask &&
              decoded.pose.primaryNeutralSampleMask == HandMask,
          "wire6 preserves raw action eligibility, streams, serials, and epochs");
    std::vector<uint8_t> truncatedPose;
    check(detail::unbase64(std::string_view(wire).substr(CarrierTag.size()), truncatedPose),
          "wire6 pose has a decodable payload");
    truncatedPose.pop_back();
    check(parse(std::string(CarrierTag) + detail::base64(truncatedPose), decoded) == ParseResult::Malformed,
          "codec loss in wire6 action fields is malformed rather than defaulted");
    p.zoomPhysicalDownMask = 0;
    invalid.pose = p;
    check(!encode(invalid, wire), "held zoom requires active raw-down evidence in the transport original");
    p = validPose();
    p.head.p.x = HeadHorizontalLimit + .001f;
    invalid.pose = p;
    check(!encode(invalid, wire), "head body-relative translation is bounded");
    p = validPose();
    p.head.p = {.2f, -1.1f, .3f};
    p.grip[0].p = p.head.p + Vec3{-.4f, -.4f, -.5f};
    p.grip[1].p = p.head.p + Vec3{.4f, -.4f, -.5f};
    wire = encodePose(p);
    check(parse(wire, decoded) == ParseResult::Valid && decoded.pose.head.p.y == -1.1f &&
              decoded.pose.grip[0].p.y == -1.5f,
          "Deep crouch and head-relative controller poses survive multiplayer replication");
    p.head.p.y = -HeadDownLimit - .01f;
    invalid.pose = p;
    check(!encode(invalid, wire), "Headset vertical travel remains bounded independently of horizontal lean");
    p = validPose();
    p.grip[0].p = {HeadHorizontalLimit + HandReachLimit + .01f, 0, 0};
    invalid.pose = p;
    check(!encode(invalid, wire),
          "Server rejects grips outside the reachable head volume even inside the outer sphere");
    p = validPose();
    p.validMask = 1;
    p.grip[0].p = p.head.p + Vec3{HandReachLimit + .01f, 0, 0};
    invalid.pose = p;
    check(!encode(invalid, wire), "Inactive hands retain the tighter current-head bound");
    p = validPose();
    p.grip[0].p = {HeadHorizontalLimit + .93f, -HeadDownLimit - .93f, 0};
    invalid.pose = p;
    check(!encode(invalid, wire), "Envelope corner distance rejects excessive diagonal reach");
    p = validPose();
    p.head.p = {HeadHorizontalLimit, -HeadDownLimit, 0};
    p.grip[0].p = p.head.p + Vec3{0, -HandReachLimit, 0};
    p.grip[1].p = p.head.p;
    wire = encodePose(p);
    check(parse(wire, decoded) == ParseResult::Valid, "Valid poses at the full crouch/reach boundary encode");
    p.validMask = 1;
    p.grip[0].p = p.grip[1].p = p.head.p;
    wire = encodePose(p);
    check(parse(wire, decoded) == ParseResult::Valid,
          "Canonical inactive hands do not discard deep head tracking");
    for (float nonfinite :
         {std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity()}) {
        p = validPose();
        p.grip[0].p.z = nonfinite;
        invalid.pose = p;
        check(!encode(invalid, wire), "Nonfinite controller positions cannot enter the tracking envelope");
    }
    p = validPose();
    const Pose calibration{yaw(.63f), {2, 1, -4}};
    const Pose limitHead{
        normalize(multiply(yaw(.7f), Quat{.2f, 0, .1f, .97f})),
        {HeadHorizontalLimit * std::sqrt(.5f), -HeadDownLimit, HeadHorizontalLimit * std::sqrt(.5f)}};
    for (float turn : {-.7f, 1.6f, Pi}) {
        p = validPose();
        p.head = bodyHeadTracking(calibration, turn, compose(calibration, limitHead));
        for (unsigned hand = 0; hand != 2; ++hand) {
            Pose grip = limitHead;
            grip.p.x += hand ? HandReachLimit : -HandReachLimit;
            p.grip[hand] = bodyHandTracking(calibration, turn, compose(calibration, limitHead),
                                            compose(calibration, grip));
        }
        wire = encodePose(p);
        check(
            parse(wire, decoded) == ParseResult::Valid,
            "Production rig transforms survive turn/recenter rounding at simultaneous head and reach limits");
    }
    p = validPose();
    p.grip[0].q.w = .8f;
    invalid.pose = p;
    check(!encode(invalid, wire), "out of range quaternion is rejected");
    p = validPose();
    p.grip[0].q.w = 1.01f;
    wire = encodePose(p);
    check(parse(wire, decoded) == ParseResult::Valid && decoded.pose.grip[0].q.w == 1.0f,
          "small quaternion drift is normalized");
    p = validPose();
    p.requestedWeapon[0] = 14;
    invalid.pose = p;
    check(!encode(invalid, wire), "reserved weapon id is rejected");
    PeerState peer{};
    check(peer.bindCapability(11, 22), "peer binds nonzero handshake capability");
    p = validPose(1);
    p.validMask = 7;
    p.physicalDownMask = 1;
    p.primaryNeutralSampleMask = uint8_t(HandMask & ~p.physicalDownMask & p.primarySampleEligibleMask);
    p.fireMask = 1;
    p.releasedSerial[0] = 5;
    check(peer.acceptPose(p, 1000) && !peer.physicalFireAllowed(0),
          "held state cannot arm after capability bind");
    p = validPose(2);
    p.validMask = 7;
    p.releasedSerial[0] = 6;
    check(peer.acceptPose(p, 1010) && peer.physicalFireAllowed(0),
          "new serial while physically released arms hand");
    check(!peer.acceptPose(p, 1020), "sequence is monotonic within a generation");
    check(peer.fresh(1010 + AuthorityPoseAgeMs) && !peer.fresh(1011 + AuthorityPoseAgeMs),
          "caller supplied local tick enforces the authority freshness window");
    {
        // A burst of lost stream packets shorter than the authority window keeps
        // the held trigger.
        PeerState held{};
        check(held.bindCapability(11, 22), "held-trigger peer binds");
        auto released = validPose(1);
        released.releasedSerial[0] = 6;
        check(held.acceptPose(released, 1000) && held.physicalFireAllowed(0), "release arms the hand");
        auto down = validPose(2);
        down.releasedSerial[0] = 6;
        manualDown(down, 1);
        check(held.acceptPose(down, 1150) && (down.fireMask & 1), "press after release fires");
        auto late = validPose(3);
        late.releasedSerial[0] = 6;
        manualDown(late, 1);
        check(held.acceptPose(late, 1400) && (late.fireMask & 1) && held.physicalFireAllowed(0),
              "a 250 ms pose gap keeps the held trigger");
        static_assert(AuthorityPoseAgeMs >= 250, "a few lost stream periods never drop a held trigger");
        auto stalled = validPose(4);
        stalled.releasedSerial[0] = 6;
        manualDown(stalled, 1);
        check(held.acceptPose(stalled, 1401 + CapabilityLeaseMs) && !(stalled.fireMask & 1) &&
                  !held.physicalFireAllowed(0),
              "a stall beyond the lease still needs a new release");
    }
    static_assert(AuthorityPoseAgeMs <= CapabilityLeaseMs,
                  "server authority never outlives the client's own fire lease");
    peer.invalidateTracking();
    p = validPose(3, 2);
    p.validMask = 5;
    p.releasedSerial[0] = 7; // hand invalid: not a release.
    check(peer.acceptPose(p, 1300) && !peer.physicalFireAllowed(0),
          "tracking invalidity cannot arm physical release");
    p = validPose(4, 2);
    p.validMask = 7;
    p.releasedSerial[0] = 8;
    check(peer.acceptPose(p, 1310) && peer.physicalFireAllowed(0),
          "valid physical release re-arms after tracking invalidation");
    peer.invalidateWeaponGeneration(9);
    p = validPose(5, 2);
    p.intentEpoch[0] = 2;
    p.validMask = 7;
    p.wheelOrEquipBlockedMask = 1;
    p.releasedSerial[0] = 8;
    check(peer.acceptPose(p, 1320) && !peer.physicalFireAllowed(0),
          "wheel/equipment gating is not a release witness");
    p = validPose(6, 2);
    p.intentEpoch[0] = 2;
    p.validMask = 7;
    p.releasedSerial[0] = 9;
    check(peer.acceptPose(p, 1330) && peer.physicalFireAllowed(0),
          "new released serial re-arms after weapon generation change");
    p = validPose(7, 1);
    check(!peer.acceptPose(p, 1340), "old generation cannot replace current tracking");
    p = validPose(6, 3);
    check(!peer.acceptPose(p, 1340), "new generation cannot bypass sequence ordering");
    p = validPose(7, 2);
    p.intentEpoch[0] = 2;
    p.physicalDownMask = p.fireMask = 1;
    p.primaryNeutralSampleMask = uint8_t(HandMask & ~p.physicalDownMask & p.primarySampleEligibleMask);
    p.releasedSerial[0] = 9;
    check(peer.acceptPose(p, 1331 + AuthorityPoseAgeMs) && !peer.physicalFireAllowed(0),
          "expired stream requires new physical release");

    // Action activity is not inferred from hand tracking. An inactive sample
    // may be coalesced out of transport, so its next active held sample cannot
    // establish a release without a new active raw-up witness.
    PeerState actions{};
    check(actions.bindCapability(11, 22), "action-admission peer binds capability epochs");
    auto action = validPose(1);
    action.releasedSerial[0] = action.zoomReleasedSerial[0] = 1;
    check(actions.acceptPose(action, 1800) && actions.physicalFireAllowed(0) && actions.zoomAllowed(0),
          "independent active raw-up samples arm primary and zoom");
    action = validPose(2);
    action.physicalDownMask = action.fireMask = action.zoomPhysicalDownMask = 1;
    action.primaryNeutralSampleMask = uint8_t(HandMask & ~action.physicalDownMask & action.primarySampleEligibleMask);
    action.primarySampleEligibleMask &= uint8_t(~1u);
    action.primaryNeutralSampleMask &= uint8_t(~1u);
    action.zoomSampleEligibleMask &= uint8_t(~1u);
    ++action.primaryInputGeneration[0];
    ++action.zoomInputGeneration[0];
    check(actions.acceptPose(action, 1810) && !action.fireMask && !actions.physicalFireAllowed(0) &&
              !actions.zoomAllowed(0),
          "inactive raw-held actions revoke admission without fabricating a release");
    action = validPose(3);
    action.primaryInputGeneration[0] = 2;
    action.zoomInputGeneration[0] = 2;
    action.physicalDownMask = action.fireMask = action.zoomPhysicalDownMask = action.zoomMask = 1;
    action.primaryNeutralSampleMask = uint8_t(HandMask & ~action.physicalDownMask & action.primarySampleEligibleMask);
    action.nativeWeaponId[0] = 13;
    check(actions.acceptPose(action, 1820) && !action.fireMask && !action.zoomMask,
          "coalesced inactive-to-active held samples remain blocked until a real neutral");
    action = validPose(4);
    action.primaryInputGeneration[0] = 2;
    action.zoomInputGeneration[0] = 2;
    action.releasedSerial[0] = action.zoomReleasedSerial[0] = 2;
    check(actions.acceptPose(action, 1830) && actions.physicalFireAllowed(0) && actions.zoomAllowed(0),
          "new active raw-up serials establish each action's own neutral");
    action = validPose(5);
    action.primaryInputGeneration[0] = 2;
    action.zoomInputGeneration[0] = 2;
    action.releasedSerial[0] = action.zoomReleasedSerial[0] = 2;
    action.physicalDownMask = action.fireMask = action.zoomPhysicalDownMask = action.zoomMask = 1;
    action.primaryNeutralSampleMask = uint8_t(HandMask & ~action.physicalDownMask & action.primarySampleEligibleMask);
    action.nativeWeaponId[0] = 13;
    check(actions.acceptPose(action, 1840) && action.fireMask == 1 && action.zoomMask == 1,
          "admitted primary and zoom held levels remain independent after neutral");
    action = validPose(6);
    action.primaryInputGeneration[0] = 2;
    action.zoomInputGeneration[0] = 3;
    action.releasedSerial[0] = 2;
    action.zoomReleasedSerial[0] = 2;
    action.physicalDownMask = action.fireMask = action.zoomPhysicalDownMask = action.zoomMask = 1;
    action.primaryNeutralSampleMask = uint8_t(HandMask & ~action.physicalDownMask & action.primarySampleEligibleMask);
    action.nativeWeaponId[0] = 13;
    check(actions.acceptPose(action, 1850) && action.fireMask == 1 && !action.zoomMask &&
              actions.physicalFireAllowed(0) && !actions.zoomAllowed(0),
          "a zoom stream change revokes only zoom admission while primary remains live");

    PeerState epochs{};
    check(epochs.bindCapability(11, 22) && epochs.intentEpoch[0] == 1 && epochs.intentEpoch[1] == 1,
          "successful bind starts nonzero per-hand epochs");
    epochs.invalidateWeaponGeneration(9, 1);
    epochs.invalidateWeaponGeneration(9, 1);
    check(epochs.intentEpoch[0] == 3 && epochs.intentEpoch[1] == 1,
          "repeated same-generation invalidations advance only their affected hand");
    epochs.intentEpoch[0] = UINT32_MAX;
    epochs.invalidateWeaponGeneration(9, 1);
    epochs.invalidateWeaponGeneration(9, 1);
    check(!epochs.intentEpoch[0], "epoch exhaustion fails closed without reusing a value");
    PeerState staleEpoch{};
    check(staleEpoch.bindCapability(11, 22), "stale-epoch trace binds capability");
    auto zeroEpoch = validPose(1);
    zeroEpoch.intentEpoch[0] = 0;
    zeroEpoch.releasedSerial[0] = 99;
    zeroEpoch.zoomReleasedSerial[0] = 99;
    check(staleEpoch.acceptPose(zeroEpoch, 1860) && !staleEpoch.physicalFireAllowed(0) &&
              !staleEpoch.zoomAllowed(0) && !staleEpoch.observedReleasedSerial[0] &&
              !staleEpoch.observedZoomReleasedSerial[0],
          "zero epoch filters all intents before it can poison either release baseline");
    auto currentEpoch = validPose(2);
    currentEpoch.releasedSerial[0] = currentEpoch.zoomReleasedSerial[0] = 1;
    check(staleEpoch.acceptPose(currentEpoch, 1870) && staleEpoch.physicalFireAllowed(0) &&
              staleEpoch.zoomAllowed(0),
          "current epoch establishes neutral after discarded stale raw input");
    std::cout << "Portable SS2 VR network codec, input stream and peer checks passed\n";
}
