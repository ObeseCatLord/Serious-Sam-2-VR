#include "multiplayer.hpp"
#include "common/winproc.hpp"
#include "common/presentation_identity.hpp"
#include "common/intent_boundary.hpp"
#include "common/voice.hpp"
#include "game.hpp"
#include "native_finally.hpp"
#include "native_memory.hpp"
#include <array>
#include <cstdio>
#include <atomic>
#include <bcrypt.h>
#include <cstdio>
#include <cstring>
#include <vector>
namespace ss2vr::game::multiplayer {
namespace {
using ThisVoid = void(__thiscall *)(void *);
using Rpc = void(__thiscall *)(void *, void *);
using Execute = void(__thiscall *)(void *, int, uint32_t, int, int, uint8_t *);
using SetAvatar = void(__thiscall *)(void *, uint32_t, int);
using Disconnect = void(__thiscall *)(void *, int, const char *);
using SetData = void(__thiscall *)(void *, int, uint32_t, int, void *);
using ReverseMap = uint32_t *(__thiscall *)(void *, uint32_t *, uint32_t);
using MemoryStream = void(__thiscall *)(void *, const void *, int);
using BrainGet = uint32_t *(__thiscall *)(void *, uint32_t *, int);
using GameGet = uint32_t *(__cdecl *)(uint32_t *);
static void *(__cdecl *resolve)(uint32_t) = nullptr;
static uint32_t(__cdecl *handleOf)(void *) = nullptr;
static int(__cdecl *isClient)() = nullptr, (__cdecl * isServer)() = nullptr;
static void *(__cdecl *currentNet)() = nullptr;
static void(__cdecl *sendNative)(void *) = nullptr, (__cdecl * sendToNative)(void *, int) = nullptr;
static ThisVoid streamCtor = nullptr, streamDtor = nullptr, reliableCtor = nullptr, reliableDtor = nullptr,
                unreliableCtor = nullptr, unreliableDtor = nullptr;
static MemoryStream createMemory = nullptr;
static SetData reliableData = nullptr, unreliableData = nullptr;
static ReverseMap reverseMap = nullptr;
static BrainGet getBrain = nullptr;
static GameGet getGame = nullptr;
static Rpc originalReliable = nullptr, originalUnreliable = nullptr;
static Execute originalClient = nullptr;
static Rpc originalClientReliable = nullptr, originalClientUnreliable = nullptr;
struct ClientContext {
    void *client;
    uint8_t *data;
    int length;
    ClientContext *previous;
};
static thread_local ClientContext *clientContext = nullptr;
static SetAvatar originalSetAvatar = nullptr;
static Disconnect originalDisconnect = nullptr;
static ThisVoid originalClose = nullptr;
static ThisVoid originalClientClose = nullptr;
static uintptr_t samBase = 0;
static SRWLOCK lock = SRWLOCK_INIT;
// Explicit ownership sits above the foreign finally frame. Preparation may
// call native getters while this metadata lock is held; GNU RAII alone does
// not release it when native MS SEH unwinds a MinGW frame.
template<bool exclusive = true, class Body> static bool withPeerLock(Body &&body) noexcept {
    bool held = false;
    return withNativeFinally([&] {
        if constexpr (exclusive)
            AcquireSRWLockExclusive(&lock);
        else
            AcquireSRWLockShared(&lock);
        held = true;
        body();
    }, [&](bool aborted) noexcept {
        if (held) {
            held = false;
            if constexpr (exclusive)
                ReleaseSRWLockExclusive(&lock);
            else
                ReleaseSRWLockShared(&lock);
        }
        if (aborted)
            nativeInputFailed();
    });
}
static void *activeServer = nullptr;
static uint32_t nextIncarnation = 0;
static uint64_t nextPresentationRevision = 0;
static uint64_t advancePresentationRevision() {
    if (nextPresentationRevision == UINT64_MAX)
        return 0; // Exhaustion cannot reuse an admitted identity.
    return ++nextPresentationRevision;
}
static bool compatiblePose(const network::PosePacket &a, const network::PosePacket &b) {
    return samePresentationIdentity(1, 1, a, 1, 1, b, true, true);
}
struct Peer : network::PeerInput {
    uint32_t brain = 0, avatar = 0, incarnation = 0;
    uint64_t frozenTick = 0, presentationRevision = 0;
    Sample frozen;
    uint64_t rateStart = 0, lastRelay = 0;
    unsigned rateCount = 0;
    // Lease heartbeat and intent epochs last sent to this client (completeTick).
    uint64_t lastAckMs = 0;
    uint32_t ackedEpoch[2]{};
    ss2vr::voice::Admission voice; // Per-source voice budget and duplicates.
    // Name tags: this peer's Identity (its Steam account), and the recipient
    // server nonce each other slot was last sent it under (IdentityRelay).
    network::Identity identity{};
    bool identified = false;
    uint64_t identitySerial = 0;
    std::array<uint64_t, 18> identitySentNonce{}, identitySentSerial{};
    uint64_t identitySentMs = 0;
    void resetForCapability(uint32_t nextBrain, uint32_t nextAvatar) noexcept {
        const bool owned = retainGameplayOwnership(brain, avatar, nextBrain, nextAvatar);
        *this = {};
        xrGameplayOwned = owned;
        brain = nextBrain;
        avatar = nextAvatar;
    }
};
static bool receivePeer(Peer &peer, const network::PosePacket &pose, uint64_t now, bool capacity = true) {
    const bool previouslyValid = peer.validation.fresh(now);
    const auto previous = peer.hasLatest ? peer.latest : peer.active;
    const bool accepted = peer.receive(pose, now, capacity);
    if (accepted && (!previouslyValid || !peer.presentationRevision || !compatiblePose(previous, pose)))
        peer.presentationRevision = advancePresentationRevision();
    return accepted;
}
static std::array<Peer, 18> peers;
// Diagnostics: message counts and the last relayed remote poses, summarised in
// the log every 5 s (reportDiagnostics) so a session's traffic is visible.
static std::atomic<unsigned> seenHello{0}, seenPose{0}, seenVoice{0}, seenAck{0}, seenRelay{0}, seenVoiceRelay{0},
    sentHello{0}, sentPose{0}, sentVoice{0};
// Server: time between accepted Poses from one slot (the client streams them at
// its input rate). The worst gap is reset per summary.
static std::array<uint64_t, 18> lastPoseArrival{};
static std::atomic<unsigned> poseGapsOver100{0}, poseGapsOverAuthority{0}, refusedPose{0};
// Rebuilt presses (fire, gesture) the server served, and those lost to a
// backlog cap or lack of admission are not counted: see PressEdges.
static std::atomic<unsigned> servedPresses{0}, sentAcks{0};
// Client: presses counted into the stream.
static std::atomic<unsigned> countedPresses{0};
static std::atomic<unsigned> poseStreamHz{network::InputStreamDefaultHz};
// Engine cli_iMaxOutBPS: the client's upload limit the stream must fit (raised
// at connect, bridge.cpp); unknown means the minimum rate.
static const int32_t *clientUploadLimit = nullptr;
static std::atomic<uint64_t> worstPoseGap{0};
static network::PosePacket lastRelayPose{};
static uint32_t lastRelayAvatar = 0;
// Voice path diagnostics (reportVoice): where packets go or are dropped.
// Client: relays heard, refused by nonce (capability changed since the server
// sent it), unmapped speakers, relays for another local brain; own packets
// sent, held for no capability, failed in transport. Server, per slot: voice
// accepted, refused by nonce, over budget or duplicate, relays sent and their
// failures, and accepted packets that had nobody to go to.
static std::atomic<unsigned> voiceRelayHeard{0}, voiceRelayNonce{0}, voiceRelayUnmapped{0}, voiceRelayForeign{0},
    voiceSendHeld{0}, voiceSendFailed{0};
struct SlotVoiceStats { std::atomic<unsigned> accepted{0}, nonce{0}, budget{0}, relayed{0}, relayFailed{0}, alone{0}; };
static std::array<SlotVoiceStats, 18> slotVoice;
static uint64_t tickSerial = 0;
static bool tickPrepared = false;
struct Local {
    void *net = nullptr;
    uint32_t brain = 0, avatar = 0;
    uint64_t clientNonce = 0, serverNonce = 0;
    uint64_t lastHello = 0, lastSent = 0, lastAck = 0;
    uint64_t lastSeen = 0; // Last submitted frame (stall-aware lease).
    // The lease lapsed at this tick (0: live or renegotiating). The capability is
    // kept and the stream goes on: the server's next Ack of it resumes play.
    uint64_t lapsedAt = 0;
    uint32_t sequence = 0;
    uint8_t lastFireMask = 0;
    // Cumulative admitted presses per slot under this capability (the stream's
    // pressSerial/gesturePressSerial).
    uint16_t pressSerial[2]{}, gesturePressSerial[2]{};
    network::LocalIntents pending;
    network::PosePacket latest;
    network::LocalPoseCapture capture;
    uint8_t lastGestureDownMask = 0;
    bool hasLatest = false;
    uint64_t inputSequence = 0;
    IntentInputBoundary intentBoundary[2];
    uint64_t identityServerNonce = 0, lastIdentity = 0; // Identity sent under this capability.
};
static Local local;
// Server: [Monke] AllowOnServer, sent on every Ack. Client: the newest Ack's.
static std::atomic<bool> monkeServerAllows{true}, monkeAckAllows{false};
// Existing Local/Pending owners only. Preserve all native consumption tokens;
// unusable coordinates revoke intent, never manufacture a release or an ACK.
static void rejectLocalCapture() {
    local.pending.requireNeutral();
    local.hasLatest = false;
    local.lastFireMask = 0;
    local.lastGestureDownMask = 0;
    network::invalidateWeaponIntents(local.latest, network::HandMask);
    for (auto &peer : peers)
        if (peer.avatar == local.avatar && peer.brain == local.brain && local.net == activeServer) {
            peer.validation.invalidateTracking();
            peer.frozen.valid = false;
            // Retire eligibility, not the already handed-off packet or token.
        }
}
// Caller holds the existing MP lock. No IPC lock is acquired on the ACK path.
static void installIntentEpochs(const uint32_t (&epochs)[2], uint64_t now) {
    for (unsigned hand = 0; hand != 2; ++hand)
        if (local.intentBoundary[hand].install(epochs[hand], local.inputSequence, now)) {
            const uint8_t bit = uint8_t(1u << hand);
            local.pending.requireNeutral(bit);
            network::invalidateWeaponIntents(local.latest, bit);
            local.latest.intentEpoch[hand] = 0; // Cached input is never restamped.
            local.lastFireMask &= uint8_t(~bit);
        }
}
static void stampInputEpochs(network::PosePacket &packet, uint64_t sequence, uint64_t tickMs, uint64_t now) {
    for (unsigned hand = 0; hand != 2; ++hand) {
        packet.intentEpoch[hand] = local.intentBoundary[hand].echo(sequence, tickMs, now);
        if (!packet.intentEpoch[hand])
            network::invalidateWeaponIntents(packet, uint8_t(1u << hand));
    }
}
struct Remote {
    uint32_t avatar = 0, incarnation = 0;
    Sample sample;
    network::ObserverGestureIntents gestures;
};
static std::array<Remote, 18> remotes;
// Client: other players' Identity (IdentityRelay), by local avatar handle.
struct Persona {
    uint32_t avatar = 0, incarnation = 0;
    network::Identity identity{};
};
static std::array<Persona, 18> personas;
static uint64_t nextIdentitySerial = 0;
// The local Steam account (steam_api.dll's SteamUser/SteamFriends, the same
// interfaces Engine.dll logs "Steam account" with at startup): SteamID64 via
// ISteamUser::GetSteamID (slot 2, sret) and ISteamFriends::GetPersonaName
// (slot 0). False without Steam.
static bool localSteamIdentity(network::Identity &out) {
    using SteamInterface = void *(__cdecl *)();
    static const auto steamUser = loadProc<SteamInterface>(GetModuleHandleW(L"steam_api.dll"), "SteamUser");
    static const auto steamFriends = loadProc<SteamInterface>(GetModuleHandleW(L"steam_api.dll"), "SteamFriends");
    void *user = steamUser ? steamUser() : nullptr;
    void *friends = steamFriends ? steamFriends() : nullptr;
    uint64_t id = 0;
    if (user && readableMemory(*static_cast<void **>(user), 12)) {
        using GetSteamId = uint64_t *(__thiscall *)(void *, uint64_t *);
        reinterpret_cast<GetSteamId>((*static_cast<void ***>(user))[2])(user, &id);
    }
    std::string name;
    if (friends && readableMemory(*static_cast<void **>(friends), 4)) {
        using GetPersonaName = const char *(__thiscall *)(void *);
        const char *text = reinterpret_cast<GetPersonaName>((*static_cast<void ***>(friends))[0])(friends);
        size_t n = 0;
        while (text && n < 256 && readableMemory(text + n, 1) && text[n]) ++n;
        if (text) name = sanitizePersona(std::string_view(text, n));
    }
    if (!id && name.empty()) return false;
    out.steamId = id;
    out.assign(name);
    return true;
}
static uint64_t nonce() {
    uint64_t result = 0;
    if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&result), sizeof(result),
                        BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
        return 0;
    return result;
}
static uint32_t read32(void *object, size_t offset) {
    uint32_t result;
    std::memcpy(&result, static_cast<uint8_t *>(object) + offset, sizeof(result));
    return result;
}
static uint32_t brainFor(int slot) {
    // Native GameInfo owns 17 handles at +24..+64; +68 is GameStats.
    // Network bookkeeping has spare capacity, not another native player slot.
    if (slot < 0 || slot >= 17)
        return 0;
    uint32_t game = 0, brain = 0;
    getGame(&game);
    if (auto p = resolve(game))
        getBrain(p, &brain, slot);
    return brain;
}
static uint32_t avatarFor(uint32_t brain) {
    auto p = resolve(brain);
    return p ? read32(p, 0x28) : 0;
}
static int slotFor(void *player) {
    uint32_t avatar = handleOf(player);
    for (int slot = 0; slot < 18; ++slot)
        if (avatar && avatarFor(brainFor(slot)) == avatar)
            return slot;
    return -1;
}
static bool bound(void *server, int slot, uint32_t brain) {
    if (!server || slot < 0 || slot >= 18 || !brain || brainFor(slot) != brain)
        return false;
    auto entry = static_cast<uint8_t *>(server) + 0xa70 + 0xa18 * slot;
    const uint32_t avatar = avatarFor(brain), recorded = read32(entry, 0x998);
    if (int32_t(read32(entry, 0)) < 0 || !avatar || !recorded)
        return false;
    if (avatar == recorded)
        return true;
    // A level change gives the slot's brain a new avatar with no SetAvatar: the entry
    // keeps the first level's handle (V968). It is stale while no slot's brain still
    // owns it; one that does belongs to another player.
    for (int other = 0; other < 18; ++other) // Every slot (18), the last one too.
        if (avatarFor(brainFor(other)) == recorded)
            return false;
    return true;
}
static int chatSelector() {
    auto descriptor = *reinterpret_cast<uint8_t **>(samBase + 0x40694c);
    return descriptor ? int(read32(descriptor, 0x54)) : -1;
}
static bool tagged(const uint8_t *data, int length) {
    return data && length >= int(2 + network::CarrierTag.size()) &&
           std::memcmp(data + 2, network::CarrierTag.data(), network::CarrierTag.size()) == 0;
}
static network::ParseResult decode(const uint8_t *data, int length, network::Message &message) {
    if (!tagged(data, length))
        return network::ParseResult::NotMod;
    uint16_t bytes;
    std::memcpy(&bytes, data, 2);
    if (length != int(bytes) + 2 || bytes > network::MaxCarrierAscii)
        return network::ParseResult::Malformed;
    return network::parse(std::string_view(reinterpret_cast<const char *>(data + 2), bytes), message);
}
static bool send(uint32_t brain, const network::Message &message, bool reliable, int slot = -1) {
    if (!brain || !currentNet())
        return false;
    const bool localSourceResolved = resolve(brain) != nullptr;
    if (!localSourceResolved)
        return false;
    if (slot >= 0 && (!isServer() || !bound(currentNet(), slot, brain)))
        return false;
    const int selector = chatSelector();
    std::string carrier;
    // Direct codec allocation failures are contained here (before native transport).
    try {
        if (selector < 0 || !network::encode(message, carrier))
            return false;
    } catch (...) {
        return false;
    }
    std::array<uint8_t, network::MaxCarrierAscii + 2> bytes{};
    uint16_t count = uint16_t(carrier.size());
    std::memcpy(bytes.data(), &count, 2);
    std::memcpy(bytes.data() + 2, carrier.data(), count);
    std::string{}.swap(carrier); // No C++ heap owner crosses a native call.
    uint32_t target = brain;
    if (slot < 0 && isClient()) {
        uint32_t mapped = 0;
        // Engine!ReverseMapEntityHandle (F10B0) is an sret thiscall: ECX is
        // CClientInterface, then (&serverWireHandle, localHandle), and ret 8.
        reverseMap(currentNet(), &mapped, brain);
        target = network::outboundTargetHandle(true, brain, mapped);
        // The mapped result is a server wire handle; VM ExecuteRPC_t consumes
        // it directly and it is not valid in this client's local handle table.
        if (!network::outboundHandlesValid(localSourceResolved, target))
            return false;
    }
    // Native VM SendRPC uses these exact stack objects. MemoryStream, SetData
    // and native Send each copy/clone before the corresponding destructor.
    alignas(4) std::array<uint8_t, 8> stream{};
    alignas(4) std::array<uint8_t, 0x28> rpc{};
    streamCtor(stream.data());
    createMemory(stream.data(), bytes.data(), int(count) + 2);
    (reliable ? reliableCtor : unreliableCtor)(rpc.data());
    (reliable ? reliableData : unreliableData)(rpc.data(), 0, target, selector, stream.data());
    if (slot < 0)
        sendNative(rpc.data());
    else
        sendToNative(rpc.data(), slot);
    (reliable ? reliableDtor : unreliableDtor)(rpc.data());
    streamDtor(stream.data());
    return true; // Native transport cloned the complete immutable RPC.
}
static void resetLocal() {
    local = {};
    remotes = {};
    personas = {};
}
static void resetPeer(int slot) {
    if (slot >= 0 && slot < int(peers.size()))
        peers[slot] = {};
    if (slot >= 0 && slot < int(lastPoseArrival.size()))
        lastPoseArrival[size_t(slot)] = 0; // A new player's first Pose is not a gap.
}
static bool sendPeerAck(void *server, int slot, uint32_t brain, uint32_t incarnation,
                        const network::Ack &token, bool reliable = true) {
    network::Ack ack = token;
    ack.intentEpoch[0] = ack.intentEpoch[1] = 0;
    bool current = false;
    if (!withPeerLock<false>([&] {
        current = hooksReady.load(std::memory_order_acquire) && activeServer == server &&
                             currentNet() == server && slot >= 0 && slot < int(peers.size()) &&
                             (peers[slot].brain == brain || (!peers[slot].brain && !incarnation)) &&
                             peers[slot].incarnation == incarnation;
        if (current && peers[slot].validation.clientNonce == token.clientNonce &&
            peers[slot].validation.serverNonce == token.serverNonce &&
            peers[slot].validation.intentEpoch[0] && peers[slot].validation.intentEpoch[1]) {
            ack.intentEpoch[0] = peers[slot].validation.intentEpoch[0];
            ack.intentEpoch[1] = peers[slot].validation.intentEpoch[1];
        }
    }) || !current)
        return false;
    ack.flags = monkeServerAllows.load(std::memory_order_relaxed) ? network::AckAllowMonke : 0;
    network::Message message{};
    message.kind = network::Kind::Ack;
    message.ack = ack;
    return send(brain, message, reliable, slot); // Also verifies the native slot binding.
}
static VoiceSink voiceSink = nullptr;
// The listen host's own voice names this capability incarnation (peers count up from 1).
constexpr uint32_t HostVoiceIncarnation = 0x80000001u;
struct VoiceRecipient { int slot; uint32_t brain; uint64_t clientNonce, serverNonce; };
// Caller holds the peer lock: every negotiated peer but the speaker.
static size_t voiceRecipients(uint32_t speaker, std::array<VoiceRecipient, 18> &out) {
    size_t count = 0;
    for (int slot = 0; slot < int(peers.size()); ++slot) {
        const auto &peer = peers[slot];
        if (peer.avatar && peer.avatar != speaker && peer.validation.serverNonce && peer.validation.clientNonce &&
            bound(activeServer, slot, peer.brain))
            out[count++] = {slot, peer.brain, peer.validation.clientNonce, peer.validation.serverNonce};
    }
    return count;
}
static void relayVoice(const network::VoicePacket &voice, uint32_t speaker, uint32_t incarnation,
                       const std::array<VoiceRecipient, 18> &to, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        network::Message forwarded{};
        forwarded.kind = network::Kind::VoiceRelay;
        forwarded.voiceRelay = {voice, speaker, incarnation};
        forwarded.voiceRelay.voice.clientNonce = to[i].clientNonce;
        forwarded.voiceRelay.voice.serverNonce = to[i].serverNonce;
        const bool sent = send(to[i].brain, forwarded, false, to[i].slot); // Unreliable: a loss is concealed.
        if (to[i].slot >= 0 && to[i].slot < int(slotVoice.size()))
            ++(sent ? slotVoice[size_t(to[i].slot)].relayed : slotVoice[size_t(to[i].slot)].relayFailed);
    }
}
static bool receiveServer(void *server, void *rpc) {
    if (!hooksReady.load(std::memory_order_acquire))
        return false;
    auto data = reinterpret_cast<uint8_t *>(uintptr_t(read32(rpc, 0x20)));
    int length = int(read32(rpc, 0x1c));
    if (!tagged(data, length))
        return false;
    network::Message message;
    auto parsed = decode(data, length, message);
    const int slot = int(read32(server, 0xc054));
    const uint32_t brain = read32(rpc, 0x14);
    if (parsed != network::ParseResult::Valid || read32(rpc, 0x24) != 0 ||
        int(read32(rpc, 0x18)) != chatSelector() || !bound(server, slot, brain)) {
        static unsigned traced = 0;
        if (traced++ < 32)
            log("Multiplayer server refused kind=%d parsed=%d slot=%d brain=%08x slotBrain=%08x bound=%d entry=%d,%08x "
                "avatar=%08x", parsed == network::ParseResult::Valid ? int(message.kind) : -1, int(parsed), slot,
                unsigned(brain), unsigned(brainFor(slot)), int(bound(server, slot, brain)),
                slot >= 0 && slot < 18 ? int(read32(static_cast<uint8_t *>(server) + 0xa70 + 0xa18 * slot, 0)) : -2,
                slot >= 0 && slot < 18 ? unsigned(read32(static_cast<uint8_t *>(server) + 0xa70 + 0xa18 * slot, 0x998)) : 0u,
                unsigned(avatarFor(brain)));
        return true;
    }
    const uint64_t now = GetTickCount64();
    network::Message ack{};
    ack.kind = network::Kind::Ack;
    uint32_t incarnation = 0;
    bool reply = false;
    std::array<VoiceRecipient, 18> voiceTo{};
    size_t voiceCount = 0;
    bool voiceAdmitted = false;
    uint32_t voiceSpeaker = 0;
    if (!withPeerLock([&] {
        if (activeServer != server) {
            peers = {};
            activeServer = server;
        }
        auto &peer = peers[slot];
        uint32_t avatar = avatarFor(brain);
        if (peer.avatar != avatar || peer.brain != brain)
            peer = {};
        if (message.kind == network::Kind::Hello) {
            ++seenHello;
            // At most two renegotiations a second per slot (the server is public: a
            // client spamming Hellos must not churn peer state or fill the log).
            static std::array<std::pair<uint64_t, unsigned>, 18> helloRate{};
            auto &rate = helloRate[size_t(slot) % helloRate.size()];
            if (now - rate.first >= 1000) rate = {now, 0};
            const bool admitted = ++rate.second <= 2;
            if (admitted && peer.validation.clientNonce != message.hello.nonce) {
                uint64_t serverNonce = nonce();
                if (serverNonce && nextIncarnation != UINT32_MAX) {
                    static unsigned negotiatedLogs = 0;
                    if (negotiatedLogs++ < 64)
                        log("Multiplayer VR client negotiated slot=%d brain=%08x avatar=%08x incarnation=%u", slot, brain, avatar,
                            nextIncarnation + 1);
                    peer.resetForCapability(brain, avatar);
                    peer.incarnation = ++nextIncarnation;
                    peer.validation.bindCapability(message.hello.nonce, serverNonce);
                }
            }
            reply = peer.validation.clientNonce == message.hello.nonce && peer.validation.serverNonce != 0;
        } else if (message.kind == network::Kind::Pose) {
            // The client's input stream (unreliable; the newest sequence wins).
            // Nothing is acknowledged per Pose: completeTick sends the lease.
            ++seenPose;
            if (now - peer.rateStart >= 1000) {
                peer.rateStart = now;
                peer.rateCount = 0;
            }
            if (receivePeer(peer, message.pose, now, ++peer.rateCount <= network::MaxPosesPerSecond)) {
                if (auto &last = lastPoseArrival[size_t(slot) % lastPoseArrival.size()]; last && now >= last) {
                    const uint64_t gap = now - last;
                    if (gap > 100) ++poseGapsOver100;
                    if (gap > network::AuthorityPoseAgeMs) ++poseGapsOverAuthority;
                    if (gap > worstPoseGap.load()) worstPoseGap.store(gap);
                }
                lastPoseArrival[size_t(slot) % lastPoseArrival.size()] = now;
            } else {
                ++refusedPose; // Late (reordered), another capability, malformed or over the rate.
            }
        } else if (message.kind == network::Kind::Identity && peer.validation.serverNonce &&
                   message.identity.clientNonce == peer.validation.clientNonce &&
                   message.identity.serverNonce == peer.validation.serverNonce) {
            if (!peer.identified || peer.identity.steamId != message.identity.steamId ||
                peer.identity.view() != message.identity.view()) {
                peer.identity = message.identity;
                peer.identified = true;
                peer.identitySerial = ++nextIdentitySerial; // Relayed again to everyone.
            }
        } else if (message.kind == network::Kind::Voice && peer.validation.serverNonce &&
                   message.voice.clientNonce == peer.validation.clientNonce &&
                   message.voice.serverNonce == peer.validation.serverNonce) {
            unsigned bytes = 30;
            for (unsigned i = 0; i < message.voice.frameCount; ++i) bytes += message.voice.frameBytes[i] + 1u;
            ++seenVoice;
            voiceAdmitted = peer.voice.admit(now, bytes, message.voice);
            if (voiceAdmitted) {
                voiceSpeaker = peer.avatar;
                voiceCount = voiceRecipients(peer.avatar, voiceTo);
                ++slotVoice[size_t(slot)].accepted;
                if (!voiceCount && !voiceSink) ++slotVoice[size_t(slot)].alone;
            } else {
                ++slotVoice[size_t(slot)].budget;
            }
        } else if (message.kind == network::Kind::Voice) {
            ++slotVoice[size_t(slot)].nonce; // Not (or no longer) this slot's capability.
        }
        if (message.kind == network::Kind::Hello)
            ack.ack = {peer.validation.clientNonce, peer.validation.serverNonce, 0};
        incarnation = peer.incarnation;
    }))
        return true; // Tagged mod input failed; never forward it as native chat.
    if (voiceAdmitted) {
        relayVoice(message.voice, voiceSpeaker, incarnation, voiceTo, voiceCount);
        if (voiceSink) voiceSink(voiceSpeaker, incarnation, message.voice); // The listen host hears it.
    }
    // The reply is unreliable like the Hello it answers (each repeat is answered).
    if (reply && !sendPeerAck(server, slot, brain, incarnation, ack.ack, false)) {
        static unsigned traced = 0;
        if (traced++ < 16)
            log("Multiplayer server reply failed kind=%d slot=%d brain=%08x incarnation=%u", int(message.kind), slot,
                unsigned(brain), incarnation);
    }
    return true;
}
static void dispatchServer(void *server, void *rpc, bool reliableTransport) noexcept {
    // Decode may allocate and native entity lookup can unwind. Each reentered
    // RPC boundary contains GNU errors locally; native SEH still propagates.
    withNativeFinally([&] {
        if (!receiveServer(server, rpc))
            (reliableTransport ? originalReliable : originalUnreliable)(server, rpc);
    }, [](bool aborted) noexcept {
        if (aborted)
            nativeInputFailed();
    });
}
static void __fastcall reliable(void *server, void *, void *rpc) {
    dispatchServer(server, rpc, true);
}
static void __fastcall unreliable(void *server, void *, void *rpc) {
    dispatchServer(server, rpc, false);
}
static void __fastcall setAvatar(void *server, void *, uint32_t avatar, int slot) {
    {
        static unsigned traced = 0;
        if (traced++ < 32) log("Multiplayer server SetAvatar slot=%d avatar=%08x", slot, unsigned(avatar));
    }
    if (!hooksReady.load(std::memory_order_acquire)) {
        originalSetAvatar(server, avatar, slot);
        return;
    }
    AcquireSRWLockExclusive(&lock);
    resetPeer(slot);
    ReleaseSRWLockExclusive(&lock);
    originalSetAvatar(server, avatar, slot);
}
static void __fastcall disconnect(void *server, void *, int slot, const char *reason) {
    if (!hooksReady.load(std::memory_order_acquire)) {
        originalDisconnect(server, slot, reason);
        return;
    }
    AcquireSRWLockExclusive(&lock);
    resetPeer(slot);
    ReleaseSRWLockExclusive(&lock);
    originalDisconnect(server, slot, reason);
}
static void __fastcall close(void *server, void *) {
    if (!hooksReady.load(std::memory_order_acquire)) {
        originalClose(server);
        return;
    }
    AcquireSRWLockExclusive(&lock);
    peers = {};
    activeServer = nullptr;
    resetLocal();
    ReleaseSRWLockExclusive(&lock);
    originalClose(server);
}
static void __fastcall closeClient(void *client, void *) {
    if (!hooksReady.load(std::memory_order_acquire)) {
        originalClientClose(client);
        return;
    }
    AcquireSRWLockExclusive(&lock);
    resetLocal();
    ReleaseSRWLockExclusive(&lock);
    originalClientClose(client);
}
// Client wrapper has already mapped the RPC target before this virtual call.
static void executeClientBody(void *unusedThis, int h, uint32_t brain, int j, int length,
                              uint8_t *data) {
    if (!hooksReady.load(std::memory_order_acquire)) {
        originalClient(unusedThis, h, brain, j, length, data);
        return;
    }
    network::Message message;
    auto parsed = decode(data, length, message);
    if (parsed == network::ParseResult::NotMod) {
        originalClient(unusedThis, h, brain, j, length, data);
        return;
    }
    if (parsed != network::ParseResult::Valid || h || j != chatSelector() || !clientContext ||
        clientContext->data != data || clientContext->length != length)
        return;
    void *client = clientContext->client;
    withPeerLock([&] {
        if (message.kind == network::Kind::Ack &&
            !(client == local.net && brain == local.brain && avatarFor(brain) == local.avatar)) {
            static unsigned traced = 0;
            if (traced++ < 16)
                log("Multiplayer client ack refused net=%d brain=%08x local=%08x avatar=%08x local=%08x",
                    int(client == local.net), unsigned(brain), unsigned(local.brain), unsigned(avatarFor(brain)),
                    unsigned(local.avatar));
        }
        if (message.kind == network::Kind::VoiceRelay &&
            !(client == local.net && brain == local.brain && avatarFor(brain) == local.avatar))
            ++voiceRelayForeign; // Arrived while this client's brain/avatar binding did not match.
        if (client == local.net && brain == local.brain && avatarFor(brain) == local.avatar) {
            if (message.kind == network::Kind::Ack) {
                ++seenAck;
                const uint64_t now = GetTickCount64();
                // Acks of this client's nonce only; zero epochs (a retired or
                // exhausted capability) never grant a lease. A Hello reply
                // (sequence 0) names the server nonce of a new capability; any
                // other Ack refreshes the lease of the live one (an expired lease
                // is renegotiated with a new nonce instead, in submitInput).
                const auto &a = message.ack;
                if (a.clientNonce == local.clientNonce && a.intentEpoch[0] && a.intentEpoch[1]) {
                    if (!a.acceptedSequence && local.serverNonce != a.serverNonce) {
                        local.pending.requireNeutral();
                        log("Multiplayer VR negotiated with the server (avatar=%08x)", local.avatar);
                        local.serverNonce = a.serverNonce;
                        local.lastAck = now;
                    }
                    if (local.serverNonce == a.serverNonce &&
                        (local.lastAck == now || local.lapsedAt || network::leaseLive(now, local.lastAck, local.lastSeen))) {
                        if (local.lapsedAt) {
                            log("Multiplayer VR lease resumed after %llu ms (avatar=%08x)",
                                static_cast<unsigned long long>(now - local.lapsedAt), local.avatar);
                            local.lapsedAt = 0;
                        }
                        local.lastAck = now;
                        installIntentEpochs(a.intentEpoch, now);
                        const bool allows = (a.flags & network::AckAllowMonke) != 0;
                        if (monkeAckAllows.exchange(allows, std::memory_order_relaxed) != allows)
                            log("Multiplayer server %s Monke", allows ? "allows" : "does not allow");
                    }
                }
            }
            if (message.kind == network::Kind::VoiceRelay) ++seenVoiceRelay;
            if (message.kind == network::Kind::VoiceRelay && local.serverNonce && voiceSink &&
                message.voiceRelay.voice.clientNonce == local.clientNonce &&
                message.voiceRelay.voice.serverNonce == local.serverNonce) {
                // The speaker's server handle, mapped as for pose relays.
                using MapEntity = int(__thiscall *)(void *, uint32_t, uint32_t *);
                auto table = *reinterpret_cast<void ***>(client);
                auto mapper = reinterpret_cast<MapEntity>(table[0xc8 / 4]);
                uint32_t mapped[3]{};
                if (mapper(client, message.voiceRelay.subjectAvatar, mapped) >= 0 && resolve(mapped[1]) &&
                    mapped[1] != local.avatar) {
                    ++voiceRelayHeard;
                    voiceSink(mapped[1], message.voiceRelay.subjectIncarnation, message.voiceRelay.voice);
                } else {
                    ++voiceRelayUnmapped;
                }
            } else if (message.kind == network::Kind::VoiceRelay) {
                ++voiceRelayNonce;
            }
            if (message.kind == network::Kind::IdentityRelay && local.serverNonce &&
                message.identityRelay.identity.clientNonce == local.clientNonce &&
                message.identityRelay.identity.serverNonce == local.serverNonce) {
                using MapEntity = int(__thiscall *)(void *, uint32_t, uint32_t *);
                auto table = *reinterpret_cast<void ***>(client);
                auto mapper = reinterpret_cast<MapEntity>(table[0xc8 / 4]);
                uint32_t mapped[3]{};
                if (mapper(client, message.identityRelay.subjectAvatar, mapped) >= 0 && resolve(mapped[1]) &&
                    mapped[1] != local.avatar) {
                    Persona *slot = nullptr;
                    for (auto &entry : personas)
                        if (entry.avatar == mapped[1]) { slot = &entry; break; }
                    for (auto &entry : personas)
                        if (!slot && (!entry.avatar || !resolve(entry.avatar))) slot = &entry;
                    if (slot) *slot = {mapped[1], message.identityRelay.subjectIncarnation, message.identityRelay.identity};
                }
            }
            if (message.kind == network::Kind::Relay) {
                ++seenRelay;
                lastRelayPose = message.relay.pose;
                lastRelayAvatar = message.relay.subjectAvatar;
            }
            if (message.kind == network::Kind::Relay && local.serverNonce &&
                message.relay.pose.clientNonce == local.clientNonce &&
                message.relay.pose.serverNonce == local.serverNonce) {
                // Same native mapper and stack order as ExecuteRRPC's target lookup.
                using MapEntity = int(__thiscall *)(void *, uint32_t, uint32_t *);
                auto table = *reinterpret_cast<void ***>(client);
                auto mapper = reinterpret_cast<MapEntity>(table[0xc8 / 4]);
                uint32_t mapped[3]{};
                if (mapper(client, message.relay.subjectAvatar, mapped) >= 0 && resolve(mapped[1])) {
                    bool player = false;
                    for (int slot = 0; slot < 18; ++slot)
                        player |= avatarFor(brainFor(slot)) == mapped[1];
                    if (player && mapped[1] != local.avatar) {
                        Remote *destination = nullptr;
                        for (auto &remote : remotes)
                            if (remote.avatar == mapped[1]) {
                                destination = &remote;
                                break;
                            }
                        if (!destination)
                            for (auto &remote : remotes)
                                if (!remote.avatar || GetTickCount64() - remote.sample.receivedMs > 1000) {
                                    destination = &remote;
                                    break;
                                }
                        if (destination) {
                            auto &remote = *destination;
                            const auto &relay = message.relay;
                            bool same =
                                remote.avatar == mapped[1] && remote.incarnation == relay.subjectIncarnation;
                            if ((!same && (!remote.avatar || remote.avatar != mapped[1] ||
                                           network::newer(relay.subjectIncarnation, remote.incarnation))) ||
                                (same && network::newer(relay.pose.sequence, remote.sample.pose.sequence))) {
                                if (!same) remote = {};
                                const uint64_t revision = same && remote.sample.valid &&
                                    compatiblePose(remote.sample.pose, relay.pose) ?
                                    remote.sample.presentationRevision : advancePresentationRevision();
                                remote.avatar = mapped[1];
                                remote.incarnation = relay.subjectIncarnation;
                                remote.sample = {
                                    true,      true, mapped[1], relay.subjectIncarnation, GetTickCount64(),
                                    relay.pose, {}, revision};
                            }
                            if (remote.avatar == mapped[1] && remote.incarnation == relay.subjectIncarnation)
                                remote.gestures.receive(remote.sample.pose, relay.pose, GetTickCount64());
                        }
                    }
                }
            }
        }
    });
}
static void __fastcall executeClient(void *unusedThis, void *, int h, uint32_t brain, int j, int length,
                                     uint8_t *data) {
    // Decode may allocate. Contain GNU failures in this reentered mod callback,
    // before they can cross the native ExecuteRPC frame. Native unwind remains
    // native; inner peer-lock ownership is retired by its own finally extent.
    withNativeFinally([&] {
        executeClientBody(unusedThis, h, brain, j, length, data);
    }, [](bool aborted) noexcept {
        if (aborted)
            nativeInputFailed();
    });
}
static void dispatchClient(void *client, void *rpc, Rpc original) {
    auto data = reinterpret_cast<uint8_t *>(uintptr_t(read32(rpc, 0x20)));
    int length = int(read32(rpc, 0x1c));
    ClientContext context{client, data, length, clientContext};
    // This stack record lives above the foreign finally frame. A native
    // exception must not leave TLS pointing into an unwound dispatch stack.
    withNativeFinally([&] {
        clientContext = &context;
        original(client, rpc); // Preserve native raw-to-local target remapping.
    }, [&](bool aborted) noexcept {
        clientContext = context.previous;
        if (aborted)
            nativeInputFailed();
    });
}
static void __fastcall clientReliable(void *client, void *, void *rpc) {
    dispatchClient(client, rpc, originalClientReliable);
}
static void __fastcall clientUnreliable(void *client, void *, void *rpc) {
    dispatchClient(client, rpc, originalClientUnreliable);
}
} // namespace
bool remoteClient() {
    return hooksReady.load(std::memory_order_acquire) && isClient && isClient();
}
bool server() {
    return hooksReady.load(std::memory_order_acquire) && isServer && isServer();
}
bool negotiatedLocal() {
    if (!hooksReady.load(std::memory_order_acquire) || !nativeInputHealthy())
        return false;
    bool result = false;
    withPeerLock<false>([&] {
        result = local.serverNonce && local.net == currentNet() &&
                 network::leaseLive(GetTickCount64(), local.lastAck, local.lastSeen);
    });
    return result;
}
void setMonkeAllowedOnServer(bool allowed) { monkeServerAllows.store(allowed, std::memory_order_relaxed); }
bool monkeAllowed() { return monkeAckAllows.load(std::memory_order_relaxed) && negotiatedLocal(); }
bool monkePermitted() { return monkeAckAllows.load(std::memory_order_relaxed); }
void setVoiceSink(VoiceSink sink) { voiceSink = sink; }
void setPoseStreamHz(unsigned hz) {
    poseStreamHz = hz; // Clamped and fitted to the upload limit by inputStreamHz.
}
bool voiceSession() {
    if (!hooksReady.load(std::memory_order_acquire) || !nativeInputHealthy() || !isServer || !isClient)
        return false;
    // A client's voice session lasts while its capability with this server
    // does (cleared on disconnect or a new capability), not only while pose
    // acknowledgements flow: cutscenes and intermissions send no poses.
    if (isClient()) {
        bool held = false;
        withPeerLock<false>([&] { held = local.serverNonce && local.clientNonce && local.net == currentNet(); });
        return held;
    }
    if (!isServer()) return false;
    bool any = false;
    withPeerLock<false>([&] {
        std::array<VoiceRecipient, 18> to{};
        any = activeServer == currentNet() && voiceRecipients(0, to) > 0;
    });
    return any;
}
bool sendVoice(void *localPlayer, network::VoicePacket voice) {
    if (!hooksReady.load(std::memory_order_acquire) || !nativeInputHealthy() || !localPlayer)
        return false;
    bool sent = false;
    withNativeFinally([&] {
        if (isClient && isClient()) {
            uint32_t brain = 0;
            withPeerLock<false>([&] {
                if (local.net == currentNet() && local.serverNonce && local.clientNonce && local.avatar == handleOf(localPlayer)) {
                    brain = local.brain;
                    voice.clientNonce = local.clientNonce;
                    voice.serverNonce = local.serverNonce;
                }
            });
            if (!brain) { ++voiceSendHeld; return; } // No capability (yet) for this player.
            network::Message message{};
            message.kind = network::Kind::Voice;
            ++sentVoice;
            message.voice = voice;
            sent = send(brain, message, false);
            if (!sent) ++voiceSendFailed;
        } else if (isServer && isServer()) {
            // The listen host: straight to every negotiated peer.
            const uint32_t speaker = handleOf(localPlayer);
            std::array<VoiceRecipient, 18> to{};
            size_t count = 0;
            withPeerLock<false>([&] {
                if (activeServer == currentNet()) count = voiceRecipients(speaker, to);
            });
            voice.clientNonce = voice.serverNonce = 1; // Replaced per recipient.
            relayVoice(voice, speaker, HostVoiceIncarnation, to, count);
            sent = count > 0;
        }
    }, [](bool aborted) noexcept {
        if (aborted) nativeInputFailed();
    });
    return sent;
}
bool knownVrAvatar(uint32_t avatar) noexcept {
    if (!avatar) return false;
    AcquireSRWLockShared(&lock);
    bool known = false;
    for (const auto &peer : peers)
        known |= peer.avatar == avatar && peer.gameplayOwned();
    ReleaseSRWLockShared(&lock);
    return known; // Local nonce/presentation replicas do not establish XR ownership.
}
// Counts the admitted presses (rising edges of the filtered fire and gesture
// levels) into the capability's cumulative serials and stamps them on the packet.
static uint8_t countPresses(network::PosePacket &packet) {
    const uint8_t pressed = packet.fireMask & ~local.lastFireMask;
    const uint8_t gesturePressed = packet.gestureDownMask & ~local.lastGestureDownMask;
    local.lastFireMask = packet.fireMask;
    local.lastGestureDownMask = packet.gestureDownMask;
    for (unsigned hand = 0; hand < 2; ++hand) {
        if (pressed & (1u << hand)) { ++local.pressSerial[hand]; ++countedPresses; }
        if (gesturePressed & (1u << hand)) ++local.gesturePressSerial[hand];
        packet.pressSerial[hand] = local.pressSerial[hand];
        packet.gesturePressSerial[hand] = local.gesturePressSerial[hand];
    }
    return uint8_t(pressed | gesturePressed);
}
static bool submitInput(void *player, network::PosePacket &admitted, const network::LocalPoseCapture &capture) {
    auto incoming = admitted;
    const auto inputSequence = capture.frame.sequence, inputTickMs = capture.frame.tickMs;
    network::invalidateWeaponIntents(admitted, network::HandMask);
    admitted.intentEpoch[0] = admitted.intentEpoch[1] = 0;
    if (!hooksReady.load(std::memory_order_acquire) || !player || !currentNet())
        return false;
    int slot = slotFor(player);
    {
        // A client's Hello state as it changes (a level change hands it a new player).
        static uint64_t traced = 0;
        static unsigned count = 0;
        const uint64_t key = uint64_t(uint32_t(slot)) << 32 | handleOf(player);
        if (isClient() && key != traced && count < 32) {
            traced = key; ++count;
            log("Multiplayer client player=%08x slot=%d brain=%08x net=%d", unsigned(handleOf(player)), slot,
                unsigned(slot >= 0 ? brainFor(slot) : 0), int(currentNet() != nullptr));
        }
    }
    if (slot < 0)
        return false;
    uint32_t brain = brainFor(slot), avatar = handleOf(player);
    uint64_t now = GetTickCount64();
    network::Message outgoing;
    bool ready = false, reliable = false, retained = false, accepted = false;
    network::Message identity{}; // Client: its Steam identity, once per capability and every 10 s.
    bool sendIdentity = false;
    if (!withPeerLock([&] {
        if (local.net != currentNet() || local.brain != brain || local.avatar != avatar) {
            resetLocal();
            local.net = currentNet();
            local.brain = brain;
            local.avatar = avatar;
            local.clientNonce = nonce();
        }
        const bool coordinatesReady = network::prepareLocalPose(incoming, capture, local.capture.frame, avatar, now);
        if (!coordinatesReady || (local.capture.frame.avatar &&
                                 !network::sameCaptureOwner(capture.frame, local.capture.frame)))
            rejectLocalCapture();
        if (coordinatesReady)
            local.capture = capture;
        // Hello and capability expiry must run even without usable tracking.
        // The first enabled remote-client source itself depends on that Hello.
        if (inputSequence > local.inputSequence)
            local.inputSequence = inputSequence;
        if (isServer()) {
            // Listen host: its own player's packet goes straight into its peer.
            if (bound(currentNet(), slot, brain)) {
                activeServer = currentNet();
                auto &peer = peers[slot];
                if (peer.avatar != avatar || peer.brain != brain || !peer.validation.intentEpoch[0] ||
                    !peer.validation.intentEpoch[1]) {
                    peer.resetForCapability(brain, avatar);
                    if (nextIncarnation != UINT32_MAX)
                        peer.incarnation = ++nextIncarnation;
                    peer.validation.bindCapability(local.clientNonce, nonce());
                    local.intentBoundary[0] = local.intentBoundary[1] = {};
                }
                installIntentEpochs(peer.validation.intentEpoch, now);
                auto packet = incoming;
                packet.clientNonce = peer.validation.clientNonce;
                packet.serverNonce = peer.validation.serverNonce;
                packet.sequence = ++local.sequence;
                stampInputEpochs(packet, inputSequence, inputTickMs, now);
                if (coordinatesReady)
                    local.pending.observeCapture(packet, capture, now);
                local.pending.filterPrimaryIntents(packet);
                countPresses(packet);
                local.latest = packet;
                local.hasLatest = true;
                accepted = receivePeer(peer, packet, now);
                peer.validation.filterWeaponIntents(packet);
                admitted = packet;
            }
        } else if (isClient()) {
            local.lastAck = network::settleClientStall(now, local.lastAck, local.lastSeen);
            local.lastSeen = now;
            if (local.serverNonce && !network::leaseLive(now, local.lastAck, local.lastSeen) && !local.lapsedAt) {
                // The server went quiet (a network hitch): play off, the capability
                // kept and the stream going on, so the server's heartbeat resumes it
                // the moment packets flow again. Renegotiating at once (a new nonce,
                // a reliable Hello and reply) took 2-8 s behind the hitch's backlog
                // with controls off (ObeseCatLord 2026-11-30: four stops in 1_1).
                local.lapsedAt = now;
                local.pending.requireNeutral();
                local.intentBoundary[0] = local.intentBoundary[1] = {};
                log("Multiplayer VR lease lapsed (avatar=%08x); stream kept for the server's next Ack", local.avatar);
            }
            if (local.serverNonce && local.lapsedAt && now - local.lapsedAt >= network::LeaseResumeWindowMs) {
                // Still no Ack of this capability: the server dropped it. Renegotiate.
                log("Multiplayer VR lease expired (avatar=%08x, %llu ms without an Ack); negotiating again", local.avatar,
                    static_cast<unsigned long long>(now - local.lapsedAt));
                local.lapsedAt = 0;
                local.serverNonce = 0;
                local.lastHello = 0;
                local.lastAck = 0;
                local.sequence = 0;
                local.lastFireMask = 0;
                local.lastGestureDownMask = 0;
                local.pressSerial[0] = local.pressSerial[1] = 0;
                local.gesturePressSerial[0] = local.gesturePressSerial[1] = 0;
                local.pending = {};
                local.pending.requireNeutral();
                local.intentBoundary[0] = local.intentBoundary[1] = {};
                local.clientNonce = nonce();
            }
            if (!local.clientNonce)
                local.clientNonce = nonce();
            auto packet = incoming;
            packet.clientNonce = local.clientNonce;
            packet.serverNonce = local.serverNonce;
            stampInputEpochs(packet, inputSequence, inputTickMs, now);
            if (coordinatesReady)
                local.pending.observeCapture(packet, capture, now);
            local.pending.filterPrimaryIntents(packet);
            // A change of the admitted fire or gesture level (press or release)
            // goes out at once; anything else waits for the stream period.
            const uint8_t priorFire = local.lastFireMask, priorGesture = local.lastGestureDownMask;
            countPresses(packet);
            const bool levelChanged = packet.fireMask != priorFire || packet.gestureDownMask != priorGesture;
            local.latest = packet;
            local.hasLatest = true;
            admitted = packet;
            retained = true;
            if (!local.serverNonce) {
                // Unanswered Hellos repeat under the same nonce (the server
                // answers a repeat with the same capability).
                if (local.clientNonce && (!local.lastHello || now - local.lastHello >= 500)) {
                    outgoing.kind = network::Kind::Hello;
                    ++sentHello;
                    outgoing.hello.nonce = local.clientNonce;
                    // Unreliable: it repeats every 500 ms, and a reliable one queued
                    // behind a hitch's resends for seconds.
                    ready = true;
                    reliable = false;
                    local.lastHello = now;
                    static unsigned traced = 0;
                    if (traced++ < 32)
                        log("Multiplayer client hello brain=%08x avatar=%08x", unsigned(brain), unsigned(avatar));
                }
            } else if (const unsigned hz = network::inputStreamHz(poseStreamHz.load(std::memory_order_relaxed),
                                                                  clientUploadLimit ? *clientUploadLimit : 0);
                       local.sequence < UINT32_MAX &&
                       (now - local.lastSent >= 1000 / hz || (levelChanged && now - local.lastSent >= 4))) {
                // The input stream: the newest Pose at the stream rate, and at
                // once on a button edge. Unreliable: the next one supersedes it.
                outgoing.kind = network::Kind::Pose;
                outgoing.pose = local.latest;
                outgoing.pose.sequence = ++local.sequence;
                if (!network::validatePose(outgoing.pose)) {
                    rejectLocalCapture();
                    network::invalidateWeaponIntents(admitted, network::HandMask);
                    admitted.intentEpoch[0] = admitted.intentEpoch[1] = 0;
                    retained = false;
                    return;
                }
                ++sentPose;
                ready = true;
                local.lastSent = now;
            }
            if (local.serverNonce && local.clientNonce &&
                (local.identityServerNonce != local.serverNonce || now - local.lastIdentity >= 10000)) {
                local.identityServerNonce = local.serverNonce;
                local.lastIdentity = now;
                identity.kind = network::Kind::Identity;
                identity.identity.clientNonce = local.clientNonce;
                identity.identity.serverNonce = local.serverNonce;
                sendIdentity = true;
            }
        }
    }))
        return false;
    if (ready)
        accepted = send(brain, outgoing, reliable);
    if (sendIdentity && localSteamIdentity(identity.identity)) {
        static unsigned traced = 0;
        if (traced++ < 4)
            log("Multiplayer client identity sent (SteamID %s, name %u bytes)",
                identity.identity.steamId ? "known" : "unknown", unsigned(identity.identity.nameBytes));
        send(brain, identity, true);
    }
    return accepted || retained;
}
bool submit(void *player, network::PosePacket &admitted, bool, const network::LocalPoseCapture &capture) {
    bool result = false;
    withNativeFinally([&] {
        if (nativeInputHealthy())
            result = submitInput(player, admitted, capture);
    }, [&](bool aborted) noexcept {
        if (aborted) {
            result = false;
            nativeInputFailed();
        }
        if (!nativeInputHealthy()) {
            network::invalidateWeaponIntents(admitted, network::HandMask);
            admitted.intentEpoch[0] = admitted.intentEpoch[1] = 0;
        }
    });
    return result;
}
bool localPrimaryAllowed(void *player, unsigned hand, uint32_t intentEpoch,
                         uint32_t primaryGeneration, uint64_t inputSequence, bool requireFire) {
    if (hand >= 2 || !intentEpoch || !primaryGeneration ||
        !hooksReady.load(std::memory_order_acquire) || !player || !isClient || !isClient())
        return false;
    const auto avatar = handleOf(player);
    auto *net = currentNet();
    const auto now = GetTickCount64();
    AcquireSRWLockShared(&lock);
    const bool allowed = net && local.net == net && avatar && local.avatar == avatar &&
        local.clientNonce && local.serverNonce && network::leaseLive(now, local.lastAck, local.lastSeen) && local.hasLatest && local.inputSequence == inputSequence &&
        local.intentBoundary[hand].epoch == intentEpoch &&
        local.pending.currentPrimaryIntent(local.latest, hand, intentEpoch, primaryGeneration, requireFire);
    ReleaseSRWLockShared(&lock);
    return allowed;
}
bool localGestureAllowed(void *player, unsigned hand, uint32_t intentEpoch,
                         uint32_t gestureGeneration, uint64_t gestureSequence,
                         uint64_t inputSequence, bool requireDown) {
    if (hand >= 2 || !intentEpoch || !gestureGeneration || !gestureSequence || !player ||
        !hooksReady.load(std::memory_order_acquire) || !isClient || !isClient()) return false;
    const auto avatar = handleOf(player);
    auto *net = currentNet();
    const auto now = GetTickCount64();
    AcquireSRWLockShared(&lock);
    const bool allowed = net && local.net == net && avatar && local.avatar == avatar &&
        local.clientNonce && local.serverNonce && network::leaseLive(now, local.lastAck, local.lastSeen) && local.hasLatest && local.inputSequence == inputSequence &&
        local.intentBoundary[hand].epoch == intentEpoch &&
        local.pending.currentGestureIntent(local.latest, hand, intentEpoch, gestureGeneration,
                                           gestureSequence, requireDown);
    ReleaseSRWLockShared(&lock);
    return allowed;
}
bool localZoomAllowed(void *player,unsigned hand,uint32_t intentEpoch,
                      uint32_t zoomGeneration,uint64_t inputSequence) {
    if(hand>=2 || !intentEpoch || !zoomGeneration || !player || !isClient || !isClient() ||
        !hooksReady.load(std::memory_order_acquire)) return false;
    const auto avatar=handleOf(player);
    auto *net=currentNet();const auto now=GetTickCount64();
    AcquireSRWLockShared(&lock);
    const uint8_t bit=uint8_t(1u<<hand);
    const bool allowed=net && local.net==net && avatar && local.avatar==avatar &&
        local.clientNonce && local.serverNonce && network::leaseLive(now, local.lastAck, local.lastSeen) && local.hasLatest && local.inputSequence==inputSequence &&
        local.intentBoundary[hand].epoch==intentEpoch &&
        network::matchesIntentEpoch(local.latest,hand,intentEpoch) &&
        local.latest.zoomInputGeneration[hand]==zoomGeneration &&
        (local.latest.zoomSampleEligibleMask&bit) && !(local.latest.wheelOrEquipBlockedMask&bit);
    ReleaseSRWLockShared(&lock);
    return allowed;
}
static Sample freezeInput(void *player) {
    Sample result;
    uint32_t avatar = handleOf(player);
    uint64_t now = GetTickCount64();
    struct Recipient { int slot; uint32_t brain; uint64_t clientNonce, serverNonce; };
    std::array<Recipient, 18> recipients{};
    size_t recipientCount = 0;
    network::PosePacket relayPose{};
    uint32_t relayAvatar = 0, relayIncarnation = 0;
    if (!withPeerLock([&] {
        if (!tickPrepared)
            return;
        for (auto &peer : peers) {
            if (peer.avatar != avatar || !peer.validation.serverNonce)
                continue;
            if (tickPrepared && peer.frozenTick == tickSerial) {
                result = peer.frozen;
                break;
            }
            result.negotiated = peer.gameplayOwned();
            result.avatar = avatar;
            result.incarnation = peer.incarnation;
            const uint8_t before = peer.frozen.valid ? peer.frozen.pose.fireMask : 0;
            result.valid = peer.freeze(now, result.pose, &relayPose);
            for (unsigned hand = 0; hand < 2; ++hand)
                if (result.pose.fireMask & ~before & (1u << hand)) ++servedPresses;
            result.receivedMs = peer.activeReceivedMs;
            result.presentationRevision = peer.presentationRevision;
            peer.frozen = result;
            if (tickPrepared)
                peer.frozenTick = tickSerial;
            if (result.valid && (relayPose.pulseMask || relayPose.gesturePulseMask ||
                                 !peer.lastRelay || now - peer.lastRelay >= 50)) {
                peer.lastRelay = now;
                relayAvatar = peer.avatar;
                relayIncarnation = peer.incarnation;
                for (int destination = 0; destination < int(peers.size()); ++destination) {
                    auto &recipient = peers[destination];
                    if (recipient.avatar != avatar && recipient.relayRecipientReady(now) &&
                        bound(activeServer, destination, recipient.brain))
                        recipients[recipientCount++] = {destination, recipient.brain,
                            recipient.validation.clientNonce, recipient.validation.serverNonce};
                }
            }
            break;
        }
    }))
        return {};
    for (size_t index = 0; index < recipientCount; ++index) {
        const auto &recipient = recipients[index];
        network::Message forwarded{};
        forwarded.kind = network::Kind::Relay;
        forwarded.relay = {relayPose, relayAvatar, relayIncarnation};
        forwarded.relay.pose.clientNonce = recipient.clientNonce;
        forwarded.relay.pose.serverNonce = recipient.serverNonce;
        send(recipient.brain, forwarded, (relayPose.pulseMask | relayPose.gesturePulseMask) != 0, recipient.slot);
    }
    return result;
}
Sample freeze(void *player) {
    Sample result;
    withNativeFinally([&] {
        if (nativeInputHealthy())
            result = freezeInput(player);
    }, [&](bool aborted) noexcept {
        if (aborted) {
            result = {};
            nativeInputFailed();
        }
    });
    return result;
}
std::array<void *, 18> activePlayers() {
    std::array<void *, 18> result{};
    if (!hooksReady.load(std::memory_order_acquire))
        return result;
    for (int slot = 0; slot < int(result.size()); ++slot)
        if (uint32_t brain = brainFor(slot))
            if (uint32_t avatar = avatarFor(brain))
                result[slot] = resolve(avatar);
    return result;
}
// Voice path summary, logged with the 5 s diagnostics only when it changed.
static void reportVoice(bool isSrv) noexcept {
    char line[768];
    int n = 0;
    if (isSrv) {
        n = std::snprintf(line, sizeof line, "Multiplayer voice server:");
        bool any = false;
        for (size_t slot = 0; slot < slotVoice.size() && n > 0 && n < int(sizeof line) - 96; ++slot) {
            const auto &v = slotVoice[slot];
            const unsigned a = v.accepted, no = v.nonce, b = v.budget, r = v.relayed, f = v.relayFailed, al = v.alone;
            if (!(a | no | b | r | f | al)) continue;
            any = true;
            n += std::snprintf(line + n, sizeof line - size_t(n), " slot%u accepted=%u nonce=%u budget=%u alone=%u relayedTo=%u relayFailed=%u",
                               unsigned(slot), a, no, b, al, r, f);
        }
        if (!any) return;
    } else {
        n = std::snprintf(line, sizeof line,
                          "Multiplayer voice client: sent=%u held=%u failed=%u relays heard=%u nonce=%u unmapped=%u foreign=%u",
                          sentVoice.load(), voiceSendHeld.load(), voiceSendFailed.load(), voiceRelayHeard.load(),
                          voiceRelayNonce.load(), voiceRelayUnmapped.load(), voiceRelayForeign.load());
        if (!(sentVoice.load() | voiceSendHeld.load() | voiceSendFailed.load() | seenVoiceRelay.load())) return;
    }
    if (n <= 0) return;
    static char last[768];
    if (!std::strcmp(last, line)) return;
    std::memcpy(last, line, sizeof last);
    log("%s", line);
}
void reportDiagnostics() noexcept {
    static uint64_t next = 0;
    const uint64_t now = GetTickCount64();
    if (now < next || !hooksReady.load(std::memory_order_acquire)) return;
    next = now + 5000;
    const bool isSrv = isServer && isServer(), isCli = isClient && isClient();
    if (!isSrv && !isCli) return;
    unsigned negotiated = 0;
    for (const auto &peer : peers) negotiated += peer.validation.serverNonce != 0;
    const auto &r = lastRelayPose;
    char line[512];
    std::snprintf(line, sizeof line, "Multiplayer %s: in hello=%u pose=%u voice=%u ack=%u relay=%u voiceRelay=%u out hello=%u pose=%u voice=%u "
        "peers=%u negotiated=%d relayAvatar=%08x head=%.2f,%.2f,%.2f grip0=%.2f,%.2f,%.2f grip1=%.2f,%.2f,%.2f",
        isSrv ? "server" : "client", seenHello.load(), seenPose.load(), seenVoice.load(), seenAck.load(), seenRelay.load(),
        seenVoiceRelay.load(), sentHello.load(), sentPose.load(), sentVoice.load(), negotiated, int(local.serverNonce != 0),
        lastRelayAvatar, double(r.head.p.x), double(r.head.p.y), double(r.head.p.z), double(r.grip[0].p.x),
        double(r.grip[0].p.y), double(r.grip[0].p.z), double(r.grip[1].p.x), double(r.grip[1].p.y), double(r.grip[1].p.z));
    // An idle server repeats nothing: its log grew 100 MB of the same line.
    static char shown[512];
    if (std::strcmp(shown, line)) { std::memcpy(shown, line, sizeof shown); log("%s", line); }
    static unsigned refusedShown = 0;
    const unsigned refused = refusedPose.load();
    if (const uint64_t worst = worstPoseGap.exchange(0); isSrv && (worst || refused != refusedShown)) {
        refusedShown = refused;
        log("Multiplayer server input: gaps over100ms=%u overAuthority=%u worst=%llums (authority %llums) refused=%u "
            "presses served=%u acks=%u", poseGapsOver100.load(), poseGapsOverAuthority.load(), (unsigned long long)worst,
            (unsigned long long)network::AuthorityPoseAgeMs, refused, servedPresses.load(), sentAcks.load());
    }
    if (isCli && sentPose.load())
        log("Multiplayer client input: stream rate=%uHz (upload limit %d) presses counted=%u", network::inputStreamHz(
            poseStreamHz.load(), clientUploadLimit ? *clientUploadLimit : 0), clientUploadLimit ? int(*clientUploadLimit) : -1,
            countedPresses.load());
    reportVoice(isSrv);
}
// Lab (SS2VR_LAB_NET_TRACE=1, server): how long each connected client has been
// silent, as the server's own timeout check sees it (Engine 100FC920: now minus
// the client entry's last-receive time at +0x18, in 2^-32 s, against
// net_fProblemsTimeout for states 3 and 5+), once a second while any client has
// been silent for 2 s or more (a level load, a stall).
void traceClientSilence() noexcept {
    static const bool enabled = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_NET_TRACE", v, 2) == 1 && v[0] == L'1'; }();
    static void *(__cdecl *uptime)(int64_t *) = [] {
        const HMODULE core = GetModuleHandleW(L"Core.dll");
        return core ? reinterpret_cast<void *(__cdecl *)(int64_t *)>(GetProcAddress(core, "?timUptimeNow@SeriousEngine@@YA?AVTime@1@XZ")) : nullptr;
    }();
    static uint64_t lastLog = 0;
    static unsigned logs = 0;
    if (!enabled || !uptime || !hooksReady.load(std::memory_order_acquire) || !isServer || !isServer() || logs >= 400) return;
    auto *server = static_cast<uint8_t *>(currentNet ? currentNet() : nullptr);
    if (!server) return;
    int64_t now = 0;
    uptime(&now);
    char line[400];
    int used = 0;
    double worst = 0;
    for (int slot = 0; slot < 18; ++slot) {
        const uint8_t *entry = server + 0xa70 + 0xa18 * slot;
        const int32_t state = int32_t(read32(server, 0xa70 + 0xa18 * size_t(slot)));
        if (state < 3) continue;
        int64_t last = 0;
        std::memcpy(&last, entry + 0x18, 8);
        const double age = double(now - last) / 4294967296.0;
        if (age > worst) worst = age;
        if (used < int(sizeof line) - 40)
            used += std::snprintf(line + used, sizeof line - size_t(used), " slot%d state=%d silent=%.2fs", slot, int(state), age);
    }
    const uint64_t tick = GetTickCount64();
    if (worst < 2 || tick - lastLog < 1000) return;
    lastLog = tick;
    ++logs;
    log("Lab net silence:%s", used ? line : " none");
}
bool beginTick() {
    if (!hooksReady.load(std::memory_order_acquire) || !isServer || !isServer())
        return false;
    AcquireSRWLockExclusive(&lock);
    if (tickPrepared) {
        ReleaseSRWLockExclusive(&lock);
        return false;
    }
    if (tickSerial == UINT64_MAX) {
        tickSerial = 1;
        for (auto &peer : peers)
            peer.frozenTick = 0;
    } else {
        ++tickSerial;
    }
    tickPrepared = true;
    ReleaseSRWLockExclusive(&lock);
    return true;
}
namespace {
struct PeerAckOwner { int slot; uint32_t brain, incarnation; network::Ack ack; bool reliable; };
static void abortPeerInterval(Peer &peer) noexcept {
    if (peer.hasActive)
        peer.abortInterval();
    else
        peer.validation.invalidateTracking();
    peer.frozen.valid = false;
    network::invalidateWeaponIntents(peer.frozen.pose, network::HandMask);
    network::cancelWeaponRequests(peer.frozen.pose, network::HandMask);
    peer.presentationRevision = advancePresentationRevision();
    if (local.avatar == peer.avatar && local.net == activeServer)
        installIntentEpochs(peer.validation.intentEpoch, GetTickCount64());
}
} // namespace
// Server: forwards each peer's Identity to every other negotiated peer, under
// that recipient's nonces, once per (recipient capability, identity change)
// and again every 20 s; reliable transport. Bounded by 18 x 17 small messages.
static void relayIdentities() {
    struct Pending { int slot; uint32_t brain; network::IdentityRelay relay; };
    static std::array<Pending, 18 * 17> pending{};
    size_t count = 0;
    const uint64_t now = GetTickCount64();
    if (!withPeerLock([&] {
    for (int subjectSlot = 0; subjectSlot < int(peers.size()); ++subjectSlot) {
        auto &subject = peers[subjectSlot];
        if (!subject.identified || !subject.avatar || !subject.incarnation || !subject.validation.serverNonce)
            continue;
        const bool refresh = now - subject.identitySentMs >= 20000;
        if (refresh) subject.identitySentMs = now;
        for (int slot = 0; slot < int(peers.size()); ++slot) {
            const auto &recipient = peers[slot];
            if (slot == subjectSlot || !recipient.avatar || recipient.avatar == subject.avatar ||
                !recipient.validation.serverNonce || !recipient.validation.clientNonce ||
                !bound(activeServer, slot, recipient.brain) || count >= pending.size())
                continue;
            if (!refresh && subject.identitySentNonce[slot] == recipient.validation.serverNonce &&
                subject.identitySentSerial[slot] == subject.identitySerial)
                continue;
            subject.identitySentNonce[slot] = recipient.validation.serverNonce;
            subject.identitySentSerial[slot] = subject.identitySerial;
            auto &entry = pending[count++];
            entry = {slot, recipient.brain, {subject.identity, subject.avatar, subject.incarnation}};
            entry.relay.identity.clientNonce = recipient.validation.clientNonce;
            entry.relay.identity.serverNonce = recipient.validation.serverNonce;
        }
    }
    }))
        return;
    for (size_t i = 0; i < count; ++i) {
        network::Message message{};
        message.kind = network::Kind::IdentityRelay;
        message.identityRelay = pending[i].relay;
        send(pending[i].brain, message, true, pending[i].slot);
    }
}
// After each server interval: the lease heartbeat (every LeaseHeartbeatMs to a
// client whose stream is live, unreliable) and, at once and reliably, the new
// intent epochs after a weapon change. The listen host's own player installs
// its epochs directly.
void completeTick() {
    std::array<PeerAckOwner, 18> due{};
    size_t count = 0, next = 0;
    void *server = nullptr;
    withNativeFinally([&] {
        const uint64_t now = GetTickCount64();
        if (!withPeerLock([&] {
            if (!tickPrepared)
                return;
            for (int index = 0; index < int(peers.size()); ++index) {
                auto &peer = peers[index];
                const auto &v = peer.validation;
                if (!peer.brain || !v.clientNonce || !v.serverNonce || !v.intentEpoch[0] || !v.intentEpoch[1] ||
                    (local.avatar == peer.avatar && local.net == activeServer))
                    continue;
                const bool epochs = peer.ackedEpoch[0] != v.intentEpoch[0] || peer.ackedEpoch[1] != v.intentEpoch[1];
                if (!network::ackDue(epochs, v.fresh(now), now, peer.lastAckMs))
                    continue;
                peer.lastAckMs = now;
                peer.ackedEpoch[0] = v.intentEpoch[0];
                peer.ackedEpoch[1] = v.intentEpoch[1];
                due[count++] = {index, peer.brain, peer.incarnation, {v.clientNonce, v.serverNonce, v.lastSequence}, epochs};
            }
            server = activeServer;
            tickPrepared = false;
        }))
            return;
        for (; next < count; ++next) {
            const auto &entry = due[next];
            if (sendPeerAck(server, entry.slot, entry.brain, entry.incarnation, entry.ack, entry.reliable)) {
                ++sentAcks;
                continue;
            }
            // Not sent: the epochs go again at the next interval.
            AcquireSRWLockExclusive(&lock);
            auto &peer = peers[entry.slot];
            if (peer.brain == entry.brain && peer.incarnation == entry.incarnation)
                peer.ackedEpoch[0] = peer.ackedEpoch[1] = 0;
            ReleaseSRWLockExclusive(&lock);
        }
        if (server) relayIdentities();
    }, [&](bool aborted) noexcept {
        if (aborted)
            nativeInputFailed();
        for (; next < count; ++next) {
            AcquireSRWLockExclusive(&lock);
            auto &peer = peers[due[next].slot];
            if (peer.brain == due[next].brain && peer.incarnation == due[next].incarnation)
                peer.ackedEpoch[0] = peer.ackedEpoch[1] = 0;
            ReleaseSRWLockExclusive(&lock);
        }
    });
}
void abortTick() noexcept {
    AcquireSRWLockExclusive(&lock);
    if (tickPrepared) {
        for (auto &peer : peers)
            if (peer.frozenTick == tickSerial)
                abortPeerInterval(peer);
        tickPrepared = false;
    }
    ReleaseSRWLockExclusive(&lock);
}
Sample authority(void *player) {
    Sample result;
    uint32_t avatar = handleOf(player);
    AcquireSRWLockShared(&lock);
    for (auto &peer : peers)
        if (peer.avatar == avatar && peer.validation.serverNonce) {
            result = peer.frozen;
            // A transport nonce alone cannot take over desktop gameplay. An
            // admitted XR owner remains recognized through tracking loss.
            result.avatar = peer.avatar;
            result.incarnation = peer.incarnation;
            result.negotiated = peer.gameplayOwned();
            result.liveIntentEpoch[0] = peer.validation.intentEpoch[0];
            result.liveIntentEpoch[1] = peer.validation.intentEpoch[1];
            peer.validation.filterWeaponIntents(result.pose);
            if (GetTickCount64() - result.receivedMs > network::AuthorityPoseAgeMs)
                result.valid = false;
            break;
        }
    ReleaseSRWLockShared(&lock);
    return result;
}
Sample presentation(void *player) {
    if (server())
        return authority(player);
    Sample result;
    uint32_t avatar = handleOf(player);
    AcquireSRWLockShared(&lock);
    for (const auto &remote : remotes)
        if (remote.avatar == avatar) {
            result = remote.sample;
            if (GetTickCount64() - result.receivedMs > network::MaxPoseAgeMs)
                result.valid = false;
            break;
        }
    ReleaseSRWLockShared(&lock);
    return result;
}
ObserverGestureSample observerGestures(uint32_t avatar) {
    ObserverGestureSample result;
    if (server()) return result;
    const auto now = GetTickCount64();
    void *net = currentNet();
    AcquireSRWLockExclusive(&lock);
    if (local.net && local.net == net && local.clientNonce && local.serverNonce)
        for (auto &remote : remotes)
            if (remote.avatar == avatar && remote.sample.valid &&
                remote.sample.pose.clientNonce == local.clientNonce &&
                remote.sample.pose.serverNonce == local.serverNonce &&
                now >= remote.sample.receivedMs && now - remote.sample.receivedMs <= network::MaxPoseAgeMs) {
                result.latest = remote.sample;
                for (unsigned h = 0; h < 2; ++h)
                    remote.gestures.sample(remote.sample.pose, h, now, result.pulse[h], result.receipt[h]);
                break;
            }
    ReleaseSRWLockExclusive(&lock);
    return result;
}
bool observerGesturesCurrent(const ObserverGestureSample &captured, unsigned hand) {
    if (hand >= 2 || !captured.latest.valid) return false;
    const auto live = observerGestures(captured.latest.avatar);
    const auto &a = captured.latest; const auto &b = live.latest;
    if (!b.valid || a.incarnation != b.incarnation || a.presentationRevision != b.presentationRevision ||
        a.pose.sequence != b.pose.sequence || a.pose.clientNonce != b.pose.clientNonce ||
        a.pose.serverNonce != b.pose.serverNonce || a.pose.trackingGeneration != b.pose.trackingGeneration ||
        a.pose.intentEpoch[hand] != b.pose.intentEpoch[hand] ||
        a.pose.nativeWeaponId[hand] != b.pose.nativeWeaponId[hand]) return false;
    if (captured.receipt[hand].hand != hand) return true; // Current held latest, no retained edge.
    const auto now = GetTickCount64();
    bool result = false;
    AcquireSRWLockShared(&lock);
    for (const auto &remote : remotes)
        if (remote.avatar == a.avatar && remote.incarnation == a.incarnation &&
            remote.sample.pose.sequence == a.pose.sequence &&
            remote.sample.presentationRevision == a.presentationRevision &&
            remote.sample.pose.clientNonce == local.clientNonce &&
            remote.sample.pose.serverNonce == local.serverNonce) {
            result = remote.gestures.current(remote.sample.pose, captured.receipt[hand], now); break;
        }
    ReleaseSRWLockShared(&lock);
    return result;
}
bool finishObserverGesture(const ObserverGestureSample &captured, unsigned hand) {
    if (hand >= 2 || captured.receipt[hand].hand != hand) return false;
    bool result = false;
    AcquireSRWLockExclusive(&lock);
    if (local.clientNonce == captured.latest.pose.clientNonce &&
        local.serverNonce == captured.latest.pose.serverNonce)
        for (auto &remote : remotes)
            if (remote.avatar == captured.latest.avatar && remote.incarnation == captured.latest.incarnation &&
                remote.sample.pose.clientNonce == local.clientNonce &&
                remote.sample.pose.serverNonce == local.serverNonce) {
                result = remote.gestures.finish(captured.receipt[hand]); break;
            }
    ReleaseSRWLockExclusive(&lock);
    return result;
}
PresentationReadGuard::PresentationReadGuard(bool acquireNow) : server_(server()) {
    if (acquireNow) acquire();
}
void PresentationReadGuard::acquire() noexcept {
    if (!held_) {
        AcquireSRWLockShared(&lock);
        held_ = true;
    }
}
PresentationReadGuard::~PresentationReadGuard() {
    release();
}
void PresentationReadGuard::release() noexcept {
    if (held_) {
        held_ = false;
        ReleaseSRWLockShared(&lock);
    }
}
Sample PresentationReadGuard::sample(uint32_t avatar) const {
    if (server_) {
        for (const auto &peer : peers)
            if (peer.avatar == avatar && peer.validation.serverNonce) {
                Sample result = peer.frozen;
                result.negotiated = peer.gameplayOwned();
                result.valid = result.valid &&
                    validFrozenPresentationRevision(result.presentationRevision, peer.presentationRevision);
                return result;
            }
    } else if (local.net && local.net == currentNet() && local.clientNonce && local.serverNonce) {
        for (const auto &remote : remotes)
            if (remote.avatar == avatar && remote.sample.pose.clientNonce == local.clientNonce &&
                remote.sample.pose.serverNonce == local.serverNonce)
                return remote.sample;
    }
    return {};
}
void invalidatePlayer(void *player) {
    const uint32_t avatar = handleOf(player);
    AcquireSRWLockExclusive(&lock);
    for (auto &peer : peers)
        if (peer.avatar == avatar)
            abortPeerInterval(peer);
    for (auto &remote : remotes)
        if (remote.avatar == avatar)
            remote = {};
    if (local.avatar == avatar)
        resetLocal();
    ReleaseSRWLockExclusive(&lock);
}
void invalidateWeapons(void *player, uint32_t generation, uint8_t handMask) {
    uint32_t avatar = handleOf(player);
    AcquireSRWLockExclusive(&lock);
    for (auto &remote : remotes)
        if (remote.avatar == avatar) {
            remote.gestures.cancel(handMask);
            network::invalidateWeaponIntents(remote.sample.pose, handMask);
            remote.sample.presentationRevision = advancePresentationRevision();
        }
    for (auto &peer : peers)
        if (peer.avatar == avatar) {
            peer.validation.invalidateWeaponGeneration(generation, handMask);
            if (local.avatar == avatar && local.net == activeServer)
                installIntentEpochs(peer.validation.intentEpoch, GetTickCount64());
            peer.presentationRevision = advancePresentationRevision();
            network::invalidateWeaponIntents(peer.frozen.pose, handMask);
            network::invalidateWeaponIntents(peer.latest, handMask);
            network::invalidateWeaponIntents(peer.active, handMask);
            network::cancelWeaponRequests(peer.frozen.pose, handMask);
            network::cancelWeaponRequests(peer.latest, handMask);
            network::cancelWeaponRequests(peer.active, handMask);
        }
    ReleaseSRWLockExclusive(&lock);
}
bool initialize(HMODULE engine, HMODULE core, HMODULE sam, HookInstaller install) {
    samBase = reinterpret_cast<uintptr_t>(sam);
    bool ok = true;
    clientUploadLimit = reinterpret_cast<const int32_t *>(GetProcAddress(engine, "?cli_iMaxOutBPS@SeriousEngine@@3JA"));
#define S(m, name, out)                                                                                      \
    out = loadProc<decltype(out)>(m, name);                                                                  \
    ok = bool(out) && ok
    S(core, "?hvHandleToPointer@SeriousEngine@@YAPAXK@Z", resolve);
    S(core, "?hvPointerToHandle@SeriousEngine@@YAKPAX@Z", handleOf);
    S(core, "??0CStream@SeriousEngine@@QAE@XZ", streamCtor);
    S(core, "??1CStream@SeriousEngine@@QAE@XZ", streamDtor);
    S(core, "?CreateMemoryStream_t@CStream@SeriousEngine@@QAEXPBXJ@Z", createMemory);
    S(engine, "?netIsClient@SeriousEngine@@YAHXZ", isClient);
    S(engine, "?netIsServer@SeriousEngine@@YAHXZ", isServer);
    S(engine, "?netGetCurrent@SeriousEngine@@YAPAVCNetworkInterface@1@XZ", currentNet);
    S(engine, "?netSendMessage@SeriousEngine@@YAXAAVCNetworkMessage@1@@Z", sendNative);
    S(engine, "?netSendMessageTo@SeriousEngine@@YAXAAVCNetworkMessage@1@J@Z", sendToNative);
    S(engine,
      "?ReverseMapEntityHandle@CClientInterface@SeriousEngine@@QAE?AV?$Handle@VCEntity@SeriousEngine@@@2@V32@@Z",
      reverseMap);
    S(sam, "?samGetGameInfoEntity@SeriousEngine@@YA?AV?$Handle@VCGameInfoEntity@SeriousEngine@@@1@XZ",
      getGame);
    S(sam,
      "?GetPlayerBrain@CGameInfoEntity@SeriousEngine@@UAE?AV?$Handle@VCPlayerBrainEntity@SeriousEngine@@@2@J@"
      "Z",
      getBrain);
    S(engine, "??0CNMReliableRPC@SeriousEngine@@QAE@XZ", reliableCtor);
    S(engine, "??1CNMReliableRPC@SeriousEngine@@UAE@XZ", reliableDtor);
    S(engine, "??0CNMUnreliableRPC@SeriousEngine@@QAE@XZ", unreliableCtor);
    S(engine, "??1CNMUnreliableRPC@SeriousEngine@@UAE@XZ", unreliableDtor);
    S(engine,
      "?SetData@CNMReliableRPC@SeriousEngine@@QAEXHV?$Handle@VCEntity@SeriousEngine@@@2@JAAVCStream@2@@Z",
      reliableData);
    S(engine,
      "?SetData@CNMUnreliableRPC@SeriousEngine@@QAEXHV?$Handle@VCEntity@SeriousEngine@@@2@JAAVCStream@2@@Z",
      unreliableData);
#undef S
    if (!ok)
        return false;
#define H(name, fn, original)                                                                                \
    ok = install(engine, name, reinterpret_cast<void *>(fn), reinterpret_cast<void **>(&original)) && ok
    H("?ExecuteRRPC@CServerInterface@SeriousEngine@@AAEXPAVCNMReliableRPC@2@@Z", reliable, originalReliable);
    H("?ExecuteURPC@CServerInterface@SeriousEngine@@AAEXPAVCNMUnreliableRPC@2@@Z", unreliable,
      originalUnreliable);
    H("?ExecuteRPC@CClientInterface@SeriousEngine@@MAEXHV?$Handle@VCEntity@SeriousEngine@@@2@JJPAE@Z",
      executeClient, originalClient);
    H("?ExecuteRRPC@CClientInterface@SeriousEngine@@MAEXPAVCNMReliableRPC@2@@Z", clientReliable,
      originalClientReliable);
    H("?ExecuteURPC@CClientInterface@SeriousEngine@@MAEXPAVCNMUnreliableRPC@2@@Z", clientUnreliable,
      originalClientUnreliable);
    H("?SetAvatar@CServerInterface@SeriousEngine@@UAEXV?$Handle@VCEntity@SeriousEngine@@@2@J@Z", setAvatar,
      originalSetAvatar);
    H("?DisconnectClient@CServerInterface@SeriousEngine@@QAEXJPBD@Z", disconnect, originalDisconnect);
    H("?Close@CServerInterface@SeriousEngine@@UAEXXZ", close, originalClose);
    H("?Close@CClientInterface@SeriousEngine@@UAEXXZ", closeClient, originalClientClose);
#undef H
    return ok;
}
bool localPersonaName(char *out, size_t size) {
    if (!out || !size) return false;
    out[0] = 0;
    // Asked once a minute at most (a Steam call); the name rarely changes.
    static std::string cached;
    static uint64_t askedAt = 0;
    const uint64_t now = GetTickCount64();
    if (!askedAt || now - askedAt > 60000) {
        askedAt = now;
        network::Identity identity{};
        if (localSteamIdentity(identity)) cached = std::string(identity.view());
    }
    if (cached.empty()) return false;
    const size_t n = cached.size() < size ? cached.size() : size - 1;
    std::memcpy(out, cached.data(), n);
    out[n] = 0;
    return true;
}
bool personaName(uint32_t avatar, char *out, size_t size) {
    if (!out || !size || !avatar || !hooksReady.load(std::memory_order_acquire)) return false;
    out[0] = 0;
    bool found = false;
    withPeerLock<false>([&] {
        const auto take = [&](const network::Identity &identity) {
            const auto name = identity.view();
            if (name.empty()) return;
            const size_t n = name.size() < size ? name.size() : size - 1;
            std::memcpy(out, name.data(), n);
            out[n] = 0;
            found = true;
        };
        if (activeServer && activeServer == currentNet()) {
            for (const auto &peer : peers)
                if (peer.avatar == avatar && peer.identified && peer.validation.serverNonce) { take(peer.identity); break; }
        } else if (local.net && local.net == currentNet() && local.serverNonce) {
            for (const auto &entry : personas)
                if (entry.avatar == avatar) {
                    // A newer pose capability under this handle is someone else (or a rejoin) until relayed again.
                    bool stale = false;
                    for (const auto &remote : remotes)
                        stale |= remote.avatar == avatar && remote.incarnation && remote.incarnation != entry.incarnation;
                    if (!stale) take(entry.identity);
                    break;
                }
        }
    });
    return found;
}
} // namespace ss2vr::game::multiplayer
