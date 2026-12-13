#include "common/cockpit.hpp"
#include "common/flight_stick.hpp"
#include "common/private_cockpit.hpp"
#include <cassert>
#include <fstream>
#include <iterator>
#ifdef NDEBUG
#error Aircraft cabin checks require assertions
#endif
using namespace ss2vr;
int main(int argc, char **argv) {
    assert(argc == 2);
    assert(airFighterSize(4.f) && !airFighterSize(20.f) && !airFighterSize(NAN));
    assert(std::abs(airFighterPitch({0,0,0,1})) < .001f);
    for (float angle : {-.6f, .6f}) {
        const Quat tilt{std::sin(angle/2),0,0,std::cos(angle/2)};
        assert(std::abs(airFighterPitch(multiply(yaw(.7f),tilt))-angle) < .001f);
    }
    std::ifstream source(argv[1], std::ios::binary);
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(source)), {});
    PrivateCockpits pods;
    assert(parsePrivateCockpits(data.data(), data.size(), pods));
    for (auto &pod : pods.mesh) {
        assert(pod.present && pod.screens.size() == 3);
        size_t total = 0;
        for (auto &part : pod.parts) {
            assert(part.first == total);
            total += part.count;
        }
        assert(total == pod.vertices.size());
        for (auto &screen : pod.screens)
            assert(screen.right.x > 0 && screen.up.y > 0);
        for (unsigned i = 1; i < 3; ++i) {
            auto &a = pod.screens[i - 1], &b = pod.screens[i];
            assert(a.centre.x + a.right.x < b.centre.x - b.right.x);
        }
    }

    for (auto style : {CockpitStyle::Helicopter, CockpitStyle::Jet}) {
        const auto &mesh = pods.mesh[style == CockpitStyle::Jet ? 0 : 1];
        const Vec3 pilot{.12f, -.54f, .17f};
        const auto origin = cabinFrame(style, pilot).p;
        const auto local = [&](Vec3 p) { return origin + p * cabinScale(style) - pilot; };
        const Vec3 eye = local(cabinEye(style));
        assert(dot(eye, eye) < 1e-10f);
        FlightStickSettings stick;
        if (style == CockpitStyle::Jet) stick.pivot = stick.jetPivot;
        const auto grip = flightStickGrip(stick, {});
        assert(std::abs(grip.y + .28f) < .001f);
        for (float x : {-.034f, .034f})
            for (auto screen : mesh.screens) {
                const auto edge = local(screen.centre + screen.right + screen.up * -1.f);
                const float projected = x + (edge.x - x) * grip.z / edge.z;
                assert(projected + .035f < grip.x);
            }
        bool cushion = false, back = false;
        for (auto part : mesh.parts) {
            if (mesh.textures[part.texture] == "glass") continue;
            auto vertex = [&](unsigned n) {
                const auto &v = mesh.vertices[n];
                return local({v.x, v.y, v.z});
            };
            for (unsigned j = part.first; j < part.first + part.count; j += 3) {
                const auto a = vertex(j), e = vertex(j + 1) - a, f = vertex(j + 2) - a;
                if (mesh.textures[part.texture] == "seat" && std::abs(a.x) < .35f) {
                    cushion |= std::abs(a.y + .67f) < .09f && std::abs(a.z) < .3f;
                    back |= a.z > .10f && a.z < .45f && a.y > -.3f;
                }
                for (float x : {-.034f, .034f}) {
                    const Vec3 start{x, 0, 0};
                    auto clear = [&](Vec3 dest) {
                        const Vec3 d = dest - start, h = cross(d, f), t = start - a, q = cross(t, e);
                        const float det = dot(e, h);
                        if (std::abs(det) < 1e-8f) return true;
                        const float u = dot(t,h)/det, v = dot(d,q)/det, r = dot(f,q)/det;
                        return u < 0 || v < 0 || u+v > 1 || r <= 0 || r >= .999f;
                    };
                    assert(clear({x, 0, -10}));
                    for (auto screen : mesh.screens) assert(clear(local(screen.centre)));
                }
            }
        }
        assert(cushion && back);
    }
    const auto world = cabinWorldMount({yaw(Pi/2), {-244,13,-1184}}, {3,-2,-4});
    assert(std::abs(world.x + 248) < .001f && world.y == 11 && std::abs(world.z + 1187) < .001f);
    const Vec3 mount{2, -1, 0}, forward{0, 0, -1};
    const auto parallel = cabinLaunchVector({}, mount, forward, {0,0,-100}, 100);
    assert(parallel.x == 0 && parallel.y == 0 && parallel.z == -1);
    const auto locked = cabinLaunchVector({}, mount, forward, {3,4,-10}, 100);
    assert(locked.x == 1 && locked.y == 5 && locked.z == -10);
    assert(!parsePrivateCockpits(data.data(), data.size() - 1, pods));
    assert(!pods.mesh[0].present);
    CockpitSettings cfg;
    assert(!cfg.seeThrough && radarEnabled(cfg, CockpitStyle::Jet) && radarEnabled(cfg, CockpitStyle::Helicopter));
    cfg.seeThrough = true;
    cfg.bossRadar = false;
    assert(radarEnabled(cfg, CockpitStyle::Jet) && !radarEnabled(cfg, CockpitStyle::Helicopter));
    cfg.fighterRadar = false;
    cfg.bossRadar = true;
    assert(!radarEnabled(cfg, CockpitStyle::Jet) && radarEnabled(cfg, CockpitStyle::Helicopter));
    cfg.interiors = false;
    assert(!radarEnabled(cfg, CockpitStyle::Helicopter));
    for (float angle : {0.f, Pi / 2, -Pi / 2, Pi}) {
        const auto relative = rotate(yaw(angle), {3, 40, -4});
        const auto b = cockpitBearing(relative, angle);
        assert(b.valid && std::abs(b.right - .6f) < .001f && std::abs(b.forward - .8f) < .001f);
        assert(std::abs(b.metres - 5) < .001f);
    }
    assert(cockpitBearing({-1, 0, 2}, 0).forward < 0 && cockpitBearing({-1, 0, 2}, 0).right < 0);
    assert(!cockpitBearing({}, 0).valid && !cockpitBearing({NAN, 0, 0}, 0).valid);
    InstrumentValues v;
    char lines[4][24]{};
    assert(instrumentLines(v, 0, 3, lines) == 2 && std::string(lines[0]) == "AMMO --" &&
           std::string(lines[1]) == "RKT --");
    assert(instrumentLines(v, 1, 3, lines) == 1 && std::string(lines[0]) == "HULL --");
    v = {12, 100, 350, 0, 10, -2};
    assert(instrumentLines(v, 0, 3, lines) == 2 && std::string(lines[0]) == "AMMO 350" &&
           std::string(lines[1]) == "RKT 0");
    assert(instrumentLines(v, 1, 3, lines) == 1 && std::string(lines[0]) == "HULL 12%");
    assert(instrumentLines(v, 2, 3, lines) == 2 && std::string(lines[0]) == "KM/H 36" &&
           std::string(lines[1]) == "ALT -2");
    assert(mixFlightAxis(.6f, .8f) == 1 && mixFlightAxis(-.8f, -.6f) == -1);
    assert(mixFlightAxis(0, -.4f) == -.4f && mixFlightAxis(.6f, -.6f) == 0);
    FlightStickSettings f;
    assert(advanceFighterPitch(f, 0, 1, -1, .1f) == 0);
}
