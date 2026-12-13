#pragma once
// "Monke" arm locomotion: the open-source Gorilla Tag locomotion (as Ancient
// Dungeon VR ships it), ported to a world sphere-cast interface. A hand that
// touches world geometry stays planted where it touched; the body is pushed by
// (planted - tracked hand), so you move yourself by pushing the world with your
// hands. Releasing while the body moves flings it with the recent average speed.
//
// Pure math. The caller supplies world positions (head, hands, body anchor) once
// per simulation tick, a sphere cast, and applies the result through native
// physics (SS2VR sets the body's velocity, see engine.cpp). Units are metres.
//
// Deviation from the per-render-frame original: SS2VR runs once per simulation
// tick, so the per-frame constants are time based (velocity window, teleport
// guard as a speed) and the original's 90 Hz probe drop is kept as a distance.
#include "math.hpp"
#include <array>
#include <cmath>

namespace ss2vr::monke {
struct Config {
    float maxArmLength = 1.75f;   // A hand is held within this of the head.
    float unStickDistance = 1.f;  // A planted hand pulled this far from its contact lets go.
    float velocityLimit = .05f;   // m/s: slower bodies are not flung on release.
    float maxJumpSpeed = 7.f;     // m/s: fling cap.
    float jumpMultiplier = 1.25f; // Fling = recent average body velocity x this.
    float handRadius = .05f;      // The hand's collision sphere (original minimumRaycastDistance).
    float headRadius = .1f;       // The head's collision sphere (the body move is checked with it).
    float slideFactor = .02f;     // Head slide along what it hits.
    float precision = .995f;
    float velocityWindow = 6.f / 90; // Seconds of body velocity averaged for the fling (original: 6 frames at 90 Hz).
    float maxHandSpeed = 18;         // m/s: a faster hand or body step is a teleport (original: .2 m in a 90 Hz frame).
    float probeDrop = 2 * 9.8f / (90.f * 90.f); // Hands probe this far down each step (original: 2 g dt^2 at 90 Hz).
    // A planted hand lets go only once it has come this far off its surface.
    // The original moves the body exactly in the same frame, so a planted hand
    // never drifts off; driven by physics a tick later, the body over- or
    // undershoots by a centimetre or two, which would otherwise let go at once
    // and flicker the contact (lab V1205).
    float releaseDistance = .03f;
};

struct Hit {
    float distance = 0; // How far the sphere's centre travelled along the direction to the contact.
    Vec3 normal{0, 1, 0};
};
// Cast: bool(Vec3 start, float radius, Vec3 unitDirection, float maxDistance, Hit &hit).
// Radius 0 is a ray. True with the first contact within maxDistance.

struct Frame {
    Vec3 head{}, body{};
    Vec3 hand[2]{};
    bool handValid[2]{};
    float dt = 0; // Seconds since the previous step.
};
struct Output {
    Vec3 move{};          // Body displacement wanted over the next step (zero when not touching).
    bool touching[2]{};   // Each hand is planted on world geometry.
    Vec3 contact[2]{};    // Where each hand is held (the planted point, or the tracked hand).
    bool anyTouching = false;
    bool released = false;   // No hand touches since this step, after one did.
    bool fling = false;      // On release: launch the body with flingVelocity.
    Vec3 flingVelocity{};
    bool teleported = false; // A jump in tracking or body: nothing moved this step.
};

inline float length(Vec3 v) { return std::sqrt(dot(v, v)); }
inline Vec3 unit(Vec3 v) {
    const float n = length(v);
    return n > 1e-9f ? v * (1 / n) : Vec3{};
}
inline Vec3 projectOnPlane(Vec3 v, Vec3 normal) { return v - normal * dot(v, normal); }
inline bool finiteVec(Vec3 v) { return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z); }

class Solver {
  public:
    Config config;
    explicit Solver(Config c = {}) : config(c) {}
    bool seeded() const { return seeded_; }
    bool touching(unsigned h) const { return h < 2 && wasTouching_[h]; }
    Vec3 lastHand(unsigned h) const { return h < 2 ? lastHand_[h] : Vec3{}; }
    void reset() {
        seeded_ = false;
        wasTouching_[0] = wasTouching_[1] = false;
        historyCount_ = 0; historyNext_ = 0;
        pendingFling_ = {}; pendingFlingValid_ = false;
    }
    // The whole rig turned by yaw radians about pivot (snap or smooth turning):
    // planted points and the velocity history turn with it, so a turn with a
    // hand planted does not push the body.
    void turn(Vec3 pivot, float radians) {
        if (!seeded_ || !std::isfinite(radians) || radians == 0) return;
        const Quat q = yaw(radians);
        for (auto &p : lastHand_) p = pivot + rotate(q, p - pivot);
        lastHead_ = pivot + rotate(q, lastHead_ - pivot);
        for (auto &h : history_) h.v = rotate(q, h.v);
        pendingFling_ = rotate(q, pendingFling_);
    }
    template <class Cast> Output step(const Frame &in, Cast &&cast) {
        Output out;
        if (!finiteVec(in.head) || !finiteVec(in.body) || !std::isfinite(in.dt) || in.dt <= 0 || in.dt > .5f) {
            reset();
            return out;
        }
        Vec3 current[2];
        for (unsigned h = 0; h < 2; ++h) current[h] = in.handValid[h] && finiteVec(in.hand[h]) ? clampArm(in.head, in.hand[h]) : in.head;
        if (!seeded_) {
            seed(in, current);
            for (unsigned h = 0; h < 2; ++h) out.contact[h] = current[h];
            return out;
        }
        --teleportGuard_;
        const float maxStep = config.maxHandSpeed * in.dt;
        bool touching[2]{};
        Vec3 push[2]{};
        for (unsigned h = 0; h < 2; ++h) {
            if (!in.handValid[h]) { lastHand_[h] = current[h]; wasTouching_[h] = false; continue; }
            Vec3 movement = current[h] - lastHand_[h] + Vec3{0, -config.probeDrop, 0};
            if (length(movement) > maxStep) { movement = {}; teleportGuard_ = 2; out.teleported = true; }
            // Still on its surface (within releaseDistance of it): stays planted.
            if (wasTouching_[h] && length(movement) > 0 &&
                dot(current[h] - lastHand_[h], contactNormal_[h]) < config.releaseDistance) {
                push[h] = lastHand_[h] - current[h];
                touching[h] = true;
                continue;
            }
            Vec3 end;
            if (iterativeCast(cast, lastHand_[h], config.handRadius, movement, end, true, &contactNormal_[h])) {
                push[h] = wasTouching_[h] ? lastHand_[h] - current[h] : end - current[h];
                touching[h] = true;
            }
        }
        const bool oneFree = (!touching[0] && !wasTouching_[0]) || (!touching[1] && !wasTouching_[1]);
        Vec3 move = oneFree ? push[0] + push[1] : (push[0] + push[1]) * .5f;
        // The head (not the body) checks the push: it cannot be pushed through
        // what it would hit; it stops there, sliding slightly along it.
        if (length(move) > 0) {
            Vec3 end;
            if (iterativeCast(cast, in.head, config.headRadius, move, end, false)) {
                move = end - in.head;
                Hit hit;
                const Vec3 rest = move;
                if (length(rest) < maxStep && length(rest) > 0 &&
                    cast(in.head, 0.f, unit(rest), length(rest) + config.headRadius * config.precision * .999f, hit))
                    move = {};
            }
        }
        if (length(move) > maxStep) { move = {}; teleportGuard_ = 2; out.teleported = true; }
        const bool moving = teleportGuard_ < 0;
        const Vec3 applied = moving ? move : Vec3{};
        out.move = applied;
        lastHead_ = in.head + applied;
        // The hands as they will be after the move: a planted hand stays where it is.
        for (unsigned h = 0; h < 2; ++h) {
            if (!in.handValid[h]) continue;
            const Vec3 after = current[h] + applied;
            Vec3 end;
            Vec3 normal = contactNormal_[h];
            if (iterativeCast(cast, lastHand_[h], config.handRadius, after - lastHand_[h], end, oneFree, &normal)) {
                lastHand_[h] = end;
                if (!touching[h]) contactNormal_[h] = normal;
                touching[h] = true;
            } else if (!touching[h] || length(after - lastHand_[h]) > config.releaseDistance)
                lastHand_[h] = after;
        }
        // Body velocity history (the body's actual motion between steps).
        const Vec3 velocity = (in.body - lastBody_) * (1 / in.dt);
        lastBody_ = in.body;
        if (moving && finiteVec(velocity)) store(velocity, in.dt);
        const Vec3 average = averageVelocity(in.dt);
        const bool any = touching[0] || touching[1];
        if (any && moving) {
            const float speed = length(average);
            if (speed > config.velocityLimit) {
                pendingFling_ = speed * config.jumpMultiplier > config.maxJumpSpeed ? unit(average) * config.maxJumpSpeed
                                                                                     : average * config.jumpMultiplier;
                pendingFlingValid_ = true;
            } else
                pendingFlingValid_ = false;
        }
        // A planted hand pulled far from its contact, with nothing between head and hand, lets go.
        for (unsigned h = 0; h < 2; ++h) {
            if (!touching[h] || !in.handValid[h]) continue;
            const Vec3 after = current[h] + applied;
            if (length(after - lastHand_[h]) <= config.unStickDistance) continue;
            const Vec3 reach = after - lastHead_;
            Hit hit;
            if (!cast(lastHead_, config.handRadius * config.precision, unit(reach),
                      std::max(0.f, length(reach) - config.handRadius), hit)) {
                lastHand_[h] = after;
                touching[h] = false;
            }
        }
        const bool wasAny = wasTouching_[0] || wasTouching_[1];
        const bool anyNow = touching[0] || touching[1];
        out.released = wasAny && !anyNow;
        if (out.released && pendingFlingValid_ && moving) {
            out.fling = true;
            out.flingVelocity = pendingFling_;
        }
        if (out.released) pendingFlingValid_ = false;
        for (unsigned h = 0; h < 2; ++h) {
            wasTouching_[h] = touching[h];
            out.touching[h] = touching[h];
            out.contact[h] = lastHand_[h];
        }
        out.anyTouching = anyNow;
        if (!anyNow) out.move = {};
        return out;
    }

  private:
    struct Sample { Vec3 v{}; float dt = 0; };
    static constexpr unsigned HistoryCapacity = 32;
    bool seeded_ = false;
    Vec3 lastHand_[2]{}, lastHead_{}, lastBody_{};
    bool wasTouching_[2]{};
    Vec3 contactNormal_[2]{{0, 1, 0}, {0, 1, 0}};
    int teleportGuard_ = 0;
    std::array<Sample, HistoryCapacity> history_{};
    unsigned historyCount_ = 0, historyNext_ = 0;
    Vec3 pendingFling_{};
    bool pendingFlingValid_ = false;

    void seed(const Frame &in, const Vec3 (&current)[2]) {
        for (unsigned h = 0; h < 2; ++h) { lastHand_[h] = current[h]; wasTouching_[h] = false; }
        lastHead_ = in.head;
        lastBody_ = in.body;
        historyCount_ = historyNext_ = 0;
        teleportGuard_ = 0;
        pendingFlingValid_ = false;
        seeded_ = true;
    }
    Vec3 clampArm(Vec3 head, Vec3 hand) const {
        const Vec3 reach = hand - head;
        const float n = length(reach);
        return n < config.maxArmLength ? hand : head + reach * (config.maxArmLength / n);
    }
    void store(Vec3 v, float dt) {
        history_[historyNext_] = {v, dt};
        historyNext_ = (historyNext_ + 1) % HistoryCapacity;
        if (historyCount_ < HistoryCapacity) ++historyCount_;
    }
    // Time-weighted mean over the newest samples covering the window (at least one).
    Vec3 averageVelocity(float) const {
        Vec3 sum{};
        float time = 0;
        for (unsigned i = 0; i < historyCount_; ++i) {
            const auto &s = history_[(historyNext_ + HistoryCapacity - 1 - i) % HistoryCapacity];
            sum = sum + s.v * s.dt;
            time += s.dt;
            if (time >= config.velocityWindow) break;
        }
        return time > 0 ? sum * (1 / time) : Vec3{};
    }
    // Unity's SphereCast / Raycast pair as the original uses them.
    template <class Cast>
    bool collisions(Cast &cast, Vec3 start, float radius, Vec3 movement, float precision, Vec3 &final, Hit &hit) {
        const float distance = length(movement);
        const Vec3 direction = unit(movement);
        if (distance > 0 && cast(start, radius * precision, direction, distance + radius * (1 - precision), hit)) {
            // Centre at contact (cast with radius*precision), backed off to the full radius.
            final = start + direction * hit.distance + hit.normal * (radius * (1 - precision));
            const Vec3 toFinal = final - start;
            const float reach = length(toFinal);
            Hit second;
            if (reach > 0 && cast(start, radius * precision * precision, unit(toFinal),
                                  reach + radius * (1 - precision * precision), second)) {
                final = start + unit(toFinal) * std::max(0.f, hit.distance - radius * (1 - precision * precision));
                hit = second;
            } else if (reach > 0 && cast(start, 0.f, unit(toFinal), reach + radius * precision * precision * .999f, second)) {
                final = start;
                hit = second;
            }
            return true;
        }
        if (distance > 0 && cast(start, 0.f, direction, distance + radius * precision * .999f, hit)) {
            final = start;
            return true;
        }
        final = {};
        return false;
    }
    template <class Cast>
    bool iterativeCast(Cast &cast, Vec3 start, float radius, Vec3 movement, Vec3 &end, bool singleHand,
                       Vec3 *normal = nullptr) {
        const float precision = config.precision;
        Hit hit;
        if (collisions(cast, start, radius * precision, movement, precision, end, hit)) {
            if (normal) *normal = hit.normal;
            const Vec3 first = end;
            const float slide = singleHand ? .001f : config.slideFactor;
            const Vec3 along = projectOnPlane(start + movement - first, hit.normal) * slide;
            if (collisions(cast, end, radius, along, precision * precision, end, hit)) return true;
            if (collisions(cast, along + first, radius, start + movement - (along + first), precision * precision * precision, end, hit))
                return true;
            end = first;
            return true;
        }
        const float distance = length(movement);
        if (distance > 0 &&
            collisions(cast, start, radius * precision * .66f, unit(movement) * (distance + radius * precision * .34f),
                       precision * .66f, end, hit)) {
            if (normal) *normal = hit.normal;
            end = start;
            return true;
        }
        end = {};
        return false;
    }
};
} // namespace ss2vr::monke
