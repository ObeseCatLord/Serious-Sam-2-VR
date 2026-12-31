#include "hook_memory.hpp"
#include "single_pass.hpp"
#include "common/shader_patch.hpp"
#include "common/screen_grab.hpp"
#include "common/water_reflection.hpp"
#include "common/water_mirror.hpp"
#include "water_mirror.hpp"
#include "common/env_probe.hpp"
#include "env_probe.hpp"
#include "game.hpp"
#include <MinHook.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cstdio>
#include <unordered_map>
#include <vector>

namespace ss2vr::game::single_pass {
using namespace ss2vr::replay;
namespace sp = ss2vr::shader_patch;
namespace env_probe_math = ss2vr::env_probe;
namespace {
using SetVertexShaderF = HRESULT(WINAPI *)(IDirect3DDevice9 *, IDirect3DVertexShader9 *);
using SetDeclarationF = HRESULT(WINAPI *)(IDirect3DDevice9 *, IDirect3DVertexDeclaration9 *);
using SetFvfF = HRESULT(WINAPI *)(IDirect3DDevice9 *, DWORD);
using SetViewportF = HRESULT(WINAPI *)(IDirect3DDevice9 *, const D3DVIEWPORT9 *);
using SetScissorF = HRESULT(WINAPI *)(IDirect3DDevice9 *, const RECT *);
using SetClipPlaneF = HRESULT(WINAPI *)(IDirect3DDevice9 *, DWORD, const float *);
using GetClipPlaneF = HRESULT(WINAPI *)(IDirect3DDevice9 *, DWORD, float *);
using SetRenderStateF = HRESULT(WINAPI *)(IDirect3DDevice9 *, D3DRENDERSTATETYPE, DWORD);
using SetPixelShaderF = HRESULT(WINAPI *)(IDirect3DDevice9 *, IDirect3DPixelShader9 *);
SetVertexShaderF oSetVertexShader = nullptr;
SetDeclarationF oSetDeclaration = nullptr;
SetFvfF oSetFvf = nullptr;
SetViewportF oSetViewport = nullptr;
SetScissorF oSetScissor = nullptr;
SetClipPlaneF oSetClipPlane = nullptr;
GetClipPlaneF oGetClipPlane = nullptr;
SetRenderStateF oSetRenderState = nullptr;
SetPixelShaderF oSetPixelShader = nullptr;
Originals bridge;
bool hooked = false, hookFailed = false;
// Instanced draws (one two-instance draw with a texkill per half) match the
// per-half issue pixel for pixel in the lab (same-frame mirror, SS2VR_LAB_SP_MIRROR=1)
// but saved only ~0.1 ms of render-thread time, so they stay opt-in
// ([Render] SinglePassInstancing). Earlier artifacts (sky, smoke, waterfall,
// seam column) came from the engine reading back the wide viewport, the seam
// pixel centre and the eye test reaching texcoord sets pixel programs read.
bool instancingEnabled = false;
// [Render] SinglePassLazyState: the state applied for the halves (whole-target
// viewport, forced scissor test, region scissor, instancing frequency, pixel
// variant) stays on the device between consecutive pass draws and is put back
// only when something other than a pass draw could see it (a clear, a render
// target change, a draw the pass does not split, the pass's end). The engine's
// own reads of that state are answered from the tracked values either way (the
// Get hooks). On native Direct3D 9 each engine draw otherwise costs five more
// state calls (viewport twice, scissor test twice, scissor rectangle) and a
// viewport change the driver revalidates.
bool lazyState = false;
uint64_t drawTotal = 0;
const float *engineAdjusted = nullptr, *engineProjection = nullptr, *engineView = nullptr;

// Engine-side binding state, tracked on every call.
IDirect3DVertexShader9 *engineShader = nullptr;
IDirect3DVertexDeclaration9 *engineDeclaration = nullptr; // Null while an FVF is in use.
IDirect3DPixelShader9 *enginePixelShader = nullptr;
D3DVIEWPORT9 engineViewport{};
RECT engineScissor{};
bool scissorEnabled = false;
DWORD colorWrites = 0xf;
// User clip planes: D3D9 applies them to the vertex program's clip-space output,
// and the engine sets them for the centre camera's clip space; each eye region
// gets them transformed by the inverse of its clip-space map.
float enginePlanes[6][4]{};
DWORD clipPlanes = 0;           // D3DRS_CLIPPLANEENABLE as set by the engine.
bool planesApplied = false;     // The device holds transformed planes.

// Pass state.
bool active = false;
// Per-eye pixel constants and instancing suspension (setEyePixelConstants).
const float *eyePixel[2]{};
UINT eyePixelStart = 0, eyePixelCount = 0;
bool instancingSuspended = false;
IDirect3DSurface9 *wideTarget = nullptr;
UINT eyeWidth = 0, eyeHeight = 0;
Layout layout;      // Regions of the target the eyes are drawn into.
bool wideLayout = true; // The plain double-wide layout (instancing possible).
EyeChange changes[2];
Stats stats;

// Stereo variants, keyed by the engine's objects (one reference held on each key
// so a pointer cannot be reused for a different object while mapped).
std::unordered_map<IDirect3DVertexShader9 *, IDirect3DVertexShader9 *> shaderVariants;
std::unordered_map<IDirect3DVertexShader9 *, uint32_t> shaderTexcoords; // oT sets the original writes.
// Water programs whose variant looks the reflection up by each eye's reflected
// view direction (water_reflection.hpp): eye position in c30, dome scale in c31,
// set for each half around their draws.
constexpr unsigned WaterConstant = 30;
// Lab (SS2VR_LAB_WATER_NOPATCH=1): water keeps the engine's screen-mapped reflection.
bool labWaterUnpatched() {
    static const bool off = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_WATER_NOPATCH", v, 2) == 1 && v[0] == L'1'; }();
    return off;
}
std::unordered_map<IDirect3DVertexShader9 *, bool> shaderEyeClip;
// Water programs' environment-cube variants (common/env_probe.hpp): the vertex
// variant writing the world reflection direction (model -> world rows in
// c32..c34, from the program's model -> clip rows), the pixel variant sampling
// the cube on the reflection image's sampler.
struct ProbeVertex { IDirect3DVertexShader9 *variant = nullptr, *mirror = nullptr; unsigned clipMatrix = 0;
                     IDirect3DVertexShader9 *perPixel = nullptr; // perPixel: the reflection found per pixel,
                     int fresnel = -1; };                        // its fresnel factors' constant (applied per pixel).
// The mirror variants ([Render] WaterMirror): model -> mirror camera clip in
// c35..c38; the pixel program keeps its projective lookup, then the gain.
constexpr unsigned MirrorConstant = 35;
constexpr unsigned CubeAnchorConstant = 35; // Cube variant: the cube's world anchor in model space (shader_patch probe).
std::unordered_map<IDirect3DVertexShader9 *, ProbeVertex> shaderProbe;
// Programs reflecting or lighting by the view position (object space): the
// position, and the object-to-absolute rows or else the model -> clip rows
// (shader_patch reflectionViewConstant), so it can be set per eye.
struct ReflectionView { unsigned view = 0, matrix = sp::NoMatrix, clip = sp::NoMatrix; };
std::unordered_map<IDirect3DVertexShader9 *, ReflectionView> shaderReflectionView;
struct ProbePixel { IDirect3DPixelShader9 *variant = nullptr, *mirror = nullptr, *perPixel = nullptr; unsigned sampler = 0; };
std::unordered_map<IDirect3DPixelShader9 *, ProbePixel> pixelProbe;
// The cube holds the scene's own brightness; the water program scales its
// painted image (dark) up by 8.
float waterGain() {
    static const float gain = [] { wchar_t v[16]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_WATER_GAIN", v, 16) ? float(_wtof(v)) : .45f; }();
    return gain;
}
// Lab (SS2VR_LAB_DUMP_VS=1): the bytecode of every program the game sets and of every
// one made from it, to Temp/SS2VR/<kind>-<n>.bin (tools/shader_runtime_check.cpp creates
// them on Windows' own Direct3D 9). `kind`: vs, ps (the game's), else the variant's name.
void labDumpProgram(const char *kind, const uint32_t *words, size_t count) noexcept {
    static const bool dump = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_DUMP_VS", v, 2) == 1 && v[0] == L'1'; }();
    static unsigned dumped = 0;
    if (!dump || dumped >= 4000) return;
    char name[96];
    std::snprintf(name, sizeof name, "Temp\\SS2VR\\%s-%04u.bin", kind, dumped++);
    for (char *c = name; *c; ++c) if (*c == ' ') *c = '_';
    if (FILE *f = std::fopen(name, "wb")) { std::fwrite(words, 4, count, f); std::fclose(f); }
}
template<class Program> void labDumpOriginal(Program *s, const char *kind, UINT bytes) noexcept {
    std::vector<uint32_t> words(bytes / 4);
    if (bytes >= 8 && SUCCEEDED(s->GetFunction(words.data(), &bytes))) labDumpProgram(kind, words.data(), words.size());
}
// Creates a patched pixel program; one Windows would refuse, or that is refused, is logged (bounded).
HRESULT createPatchedPixel(IDirect3DDevice9 *d, const char *what, const void *of, const std::vector<uint32_t> &words, IDirect3DPixelShader9 **out) noexcept {
    labDumpProgram(what, words.data(), words.size());
    const HRESULT hr = d->CreatePixelShader(reinterpret_cast<const DWORD *>(words.data()), out);
    static unsigned logged = 0;
    const char *broken = sp::pixelRuleBroken(words.data(), words.size());
    if ((broken || FAILED(hr)) && logged < 48) {
        ++logged;
        log("Single pass: %s variant of pixel program %p: %s (%zu words, version %08x), created=%08lx", what, of,
            broken ? broken : "keeps the rules", words.size(), words.empty() ? 0u : words[0], static_cast<unsigned long>(hr));
    }
    return hr;
}
ProbePixel probePixelOf(IDirect3DDevice9 *d, IDirect3DPixelShader9 *s) noexcept {
    if (!s) return {};
    if (const auto it = pixelProbe.find(s); it != pixelProbe.end()) return it->second;
    ProbePixel probe;
    UINT bytes = 0;
    if (SUCCEEDED(s->GetFunction(nullptr, &bytes)) && bytes >= 8 && bytes % 4 == 0) {
        std::vector<uint32_t> words(bytes / 4), patched;
        UINT got = bytes;
        if (SUCCEEDED(s->GetFunction(words.data(), &got)) &&
            sp::patchWaterPixelShader(words.data(), words.size(), patched, probe.sampler, waterGain()) &&
            FAILED(createPatchedPixel(d, "ps water cube", s, patched, &probe.variant)))
            probe.variant = nullptr;
        unsigned sampler = 0;
        if (probe.variant && sp::patchWaterPixelShader(words.data(), words.size(), patched, sampler, waterGain(), true) &&
            (sampler != probe.sampler || FAILED(createPatchedPixel(d, "ps water mirror", s, patched, &probe.mirror))))
            probe.mirror = nullptr;
        if (probe.variant && sp::patchWaterPixelShader(words.data(), words.size(), patched, sampler, waterGain(), false, true) &&
            (sampler != probe.sampler || FAILED(createPatchedPixel(d, "ps water per-pixel", s, patched, &probe.perPixel))))
            probe.perPixel = nullptr;
    }
    s->AddRef();
    pixelProbe.emplace(s, probe);
    log("Single pass: water pixel program %p %s%s", static_cast<void *>(s), probe.variant ? "samples the environment cube" : "keeps its image",
        probe.perPixel ? ", per pixel" : "");
    return probe;
}
// Reflection off (water_reflection.hpp): whenever a VR water draw cannot reflect
// world-fixed, its reflection image is replaced by a neutral one. For programs
// without the cube variants (and outside the pass) the image is found from the
// programs themselves: the texcoord set the vertex program writes its
// reflection lookup to (-1: not a water program), and the samplers the pixel
// program looks that set up with. Keys are held (AddRef) like the variants'.
std::unordered_map<IDirect3DVertexShader9 *, int> shaderWaterSet;
int waterSetOf(IDirect3DVertexShader9 *s) noexcept {
    if (!s) return -1;
    if (const auto it = shaderWaterSet.find(s); it != shaderWaterSet.end()) return it->second;
    int set = -1;
    UINT bytes = 0;
    if (SUCCEEDED(s->GetFunction(nullptr, &bytes)) && bytes >= 8 && bytes % 4 == 0) {
        std::vector<uint32_t> words(bytes / 4);
        UINT got = bytes;
        if (SUCCEEDED(s->GetFunction(words.data(), &got))) set = sp::waterLookupSet(words.data(), words.size());
    }
    s->AddRef();
    shaderWaterSet.emplace(s, set);
    return set;
}
struct WaterImages { int set = -1; uint32_t samplers = 0; };
std::unordered_map<IDirect3DPixelShader9 *, WaterImages> pixelWaterImages;
uint32_t waterImagesOf(IDirect3DPixelShader9 *s, int set) noexcept {
    if (!s || set < 0) return 0;
    const auto [it, fresh] = pixelWaterImages.try_emplace(s);
    if (fresh) s->AddRef();
    if (it->second.set != set) {
        it->second = {set, 0};
        UINT bytes = 0;
        if (SUCCEEDED(s->GetFunction(nullptr, &bytes)) && bytes >= 8 && bytes % 4 == 0) {
            std::vector<uint32_t> words(bytes / 4);
            UINT got = bytes;
            if (SUCCEEDED(s->GetFunction(words.data(), &got)))
                it->second.samplers = sp::samplersOfTexcoord(words.data(), words.size(), unsigned(set));
        }
    }
    return it->second.samplers;
}
// The neutral image (a neutral cube where the program looks a cube up) on those
// samplers for one draw, under whatever programs are bound; then as it was.
struct NeutralImages {
    DWORD stage[4]{}, srgb[4]{};
    IDirect3DBaseTexture9 *saved[4]{};
    unsigned count = 0;
    bool bind(IDirect3DDevice9 *d, uint32_t samplers) noexcept {
        for (DWORD at = 0; at < 16 && count < 4; ++at) {
            if (!(samplers & (1u << at))) continue;
            IDirect3DBaseTexture9 *bound = nullptr, *neutral = nullptr;
            if (FAILED(d->GetTexture(at, &bound)) || !bound) continue;
            const auto type = bound->GetType();
            if (type == D3DRTYPE_TEXTURE) neutral = env_probe::neutralImage(d, waterGain());
            else if (type == D3DRTYPE_CUBETEXTURE) neutral = env_probe::neutralCube(d);
            if (!neutral) { bound->Release(); continue; }
            stage[count] = at; saved[count] = bound;
            d->GetSamplerState(at, D3DSAMP_SRGBTEXTURE, &srgb[count]);
            d->SetTexture(at, neutral);
            d->SetSamplerState(at, D3DSAMP_SRGBTEXTURE, FALSE);
            ++count;
        }
        return count != 0;
    }
    void restore(IDirect3DDevice9 *d) noexcept {
        for (unsigned i = 0; i < count; ++i) {
            d->SetSamplerState(stage[i], D3DSAMP_SRGBTEXTURE, srgb[i]);
            d->SetTexture(stage[i], saved[i]);
            saved[i]->Release();
        }
        count = 0;
    }
};
// What water draws reflect, and why not the world-fixed cube (bounded, on change):
// a lab run proves from these lines that no draw kept the engine's image.
void traceWaterReflection(const char *where, ss2vr::water::Reflection chosen, unsigned why, uint32_t samplers,
                          IDirect3DPixelShader9 *ps = nullptr) noexcept {
    // Each distinct outcome once, and the changes between them while the budget lasts.
    static unsigned traced = 0, previous = ~0u, seen[16]{}, seenCount = 0;
    const unsigned key = why | unsigned(chosen) << 12 | unsigned(where[0] == 'o') << 16;
    if (key == previous) return;
    previous = key;
    const bool known = std::find(seen, seen + seenCount, key) != seen + seenCount;
    if (!known && seenCount < std::size(seen)) seen[seenCount++] = key;
    else if (traced >= 32) return;
    ++traced;
    static const char *const names[]{"world-fixed cube", "neutral (cube variants)", "neutral (image replaced)", "ENGINE IMAGE KEPT"};
    log("Water reflection %s: %s reasons=%x samplers=%x (1 no cube, 2 no rotation, 4 lab, 8 no variant, 16 no camera, 32 no anchor, "
        "64 no pixel variant, 128 no sampler, 256 no stereo)", where, names[unsigned(chosen) & 3], why, samplers);
    // The program whose reflection lookup was not found (its bytecode hash and version), to identify it.
    if (chosen == ss2vr::water::Reflection::Engine && !(why & ss2vr::water::reason::Lab) && ps) {
        UINT bytes = 0;
        std::vector<uint32_t> words;
        if (SUCCEEDED(ps->GetFunction(nullptr, &bytes)) && bytes >= 4 && bytes % 4 == 0) {
            words.resize(bytes / 4);
            UINT got = bytes;
            if (FAILED(ps->GetFunction(words.data(), &got))) words.clear();
        }
        uint32_t hash = 2166136261u;
        for (uint32_t w : words) { hash ^= w; hash *= 16777619u; }
        log("Water reflection %s: pixel program %p hash=%08x version=%08x words=%zu has no reflection lookup that could be found",
            where, static_cast<void *>(ps), hash, words.empty() ? 0u : words[0], words.size());
    }
}
std::unordered_map<IDirect3DVertexDeclaration9 *, IDirect3DVertexDeclaration9 *> declarationVariants;

// Creates a patched vertex program. One that breaks a vs_1_1 rule (and so is
// refused by Windows, though not by DXVK) or is refused is logged, so a lab run
// under Proton shows what Windows would do. Bounded.
HRESULT createPatched(IDirect3DDevice9 *d, const char *what, const void *of, const std::vector<uint32_t> &words, IDirect3DVertexShader9 **out) noexcept {
    unsigned slots = 0;
    const char *broken = sp::vertexRuleBroken(words.data(), words.size(), &slots);
    char kind[48];
    std::snprintf(kind, sizeof kind, "vs %s", what);
    labDumpProgram(kind, words.data(), words.size());
    const HRESULT hr = d->CreateVertexShader(reinterpret_cast<const DWORD *>(words.data()), out);
    static unsigned logged = 0, most = 0;
    if ((broken || FAILED(hr)) && logged < 48) {
        ++logged;
        log("Single pass: %s variant of vertex program %p: %s, %u of %u slots, created=%08lx", what, of, broken ? broken : "keeps the rules",
            slots, sp::VsMaxSlots, static_cast<unsigned long>(hr));
    } else if (slots > most) { most = slots; log("Single pass: longest vertex program so far %u of %u slots (%s)", slots, sp::VsMaxSlots, what); }
    return hr;
}

IDirect3DVertexShader9 *variantOf(IDirect3DDevice9 *d, IDirect3DVertexShader9 *s) noexcept {
    if (!s) return nullptr;
    if (const auto it = shaderVariants.find(s); it != shaderVariants.end()) return it->second;
    IDirect3DVertexShader9 *variant = nullptr;
    sp::VertexInfo info;
    UINT bytes = 0;
    if (SUCCEEDED(s->GetFunction(nullptr, &bytes)) && bytes >= 8 && bytes % 4 == 0) {
        std::vector<uint32_t> words(bytes / 4), patched;
        UINT got = bytes;
        if (SUCCEEDED(s->GetFunction(words.data(), &got)) &&
            sp::patchVertexShader(words.data(), words.size(), patched, &info, labWaterUnpatched() ? 0 : WaterConstant) &&
            FAILED(createPatched(d, "stereo", s, patched, &variant)))
            variant = nullptr;
        // Lab (SS2VR_LAB_REFUSE_WATER=1): the water variants are refused, as Windows did up to 1.0.4;
        // =2: also the plain one below (the picture those versions gave there).
        static const int refuse = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_REFUSE_WATER", v, 2) == 1 ? int(v[0] - L'0') : 0; }();
        if (variant && info.eyeClip && refuse) { variant->Release(); variant = nullptr; }
        // Refused with the per-eye reflection lookup: without it at least the surface is
        // right in each eye. The unpatched program draws both from the centre camera, which
        // puts the surface at another depth and height in each eye.
        if (!variant && info.eyeClip && refuse != 2) {
            sp::VertexInfo plain;
            if (sp::patchVertexShader(words.data(), words.size(), patched, &plain) &&
                SUCCEEDED(createPatched(d, "plain stereo", s, patched, &variant))) {
                info = plain;
                log("Single pass: vertex program %p keeps its own reflection lookup", static_cast<void *>(s));
            } else variant = nullptr;
        }
    }
    labDumpOriginal(s, "vs", bytes);
    s->AddRef();
    shaderVariants.emplace(s, variant);
    shaderTexcoords.emplace(s, info.texcoordsWritten);
    shaderEyeClip.emplace(s, variant && info.eyeClip);
    if (!(variant && info.eyeClip)) {
        std::vector<uint32_t> words(bytes / 4);
        UINT got = bytes;
        unsigned matrix = sp::NoMatrix, clip = sp::NoMatrix;
        const int view = bytes >= 8 && SUCCEEDED(s->GetFunction(words.data(), &got))
            ? sp::reflectionViewConstant(words.data(), words.size(), matrix, &clip) : -1;
        if (view >= 0 && view < 96 && (matrix == sp::NoMatrix || matrix + 3 <= 96) && (clip == sp::NoMatrix || clip + 4 <= 96)) {
            shaderReflectionView.emplace(s, ReflectionView{unsigned(view), matrix, clip});
            static unsigned traced = 0;
            if (traced < 48) {
                ++traced;
                log("Single pass: view-lit program %p views from c%d (rows c%d, clip c%d), set per eye", static_cast<void *>(s), view,
                    matrix == sp::NoMatrix ? -1 : int(matrix), clip == sp::NoMatrix ? -1 : int(clip));
            }
        }
    }
    if (variant && info.eyeClip) {
        ProbeVertex probe{nullptr, nullptr, info.clipMatrix, nullptr};
        std::vector<uint32_t> words(bytes / 4), patched;
        UINT got = bytes;
        sp::VertexInfo probeInfo;
        if (SUCCEEDED(s->GetFunction(words.data(), &got)) &&
            sp::patchVertexShader(words.data(), words.size(), patched, &probeInfo, WaterConstant, true) && probeInfo.eyeClip &&
            FAILED(createPatched(d, "water cube", s, patched, &probe.variant)))
            probe.variant = nullptr;
        if (!probe.variant) log("Single pass: water vertex program %p has no environment-cube variant (%zu words)",
                                static_cast<void *>(s), patched.size());
        sp::VertexInfo perPixelInfo;
        if (probe.variant && SUCCEEDED(s->GetFunction(words.data(), &got)) &&
            sp::patchVertexShader(words.data(), words.size(), patched, &perPixelInfo, WaterConstant, true, 0, true) &&
            perPixelInfo.eyeClip && FAILED(createPatched(d, "water per-pixel", s, patched, &probe.perPixel)))
            probe.perPixel = nullptr;
        if (probe.perPixel) probe.fresnel = perPixelInfo.fresnel;
        sp::VertexInfo mirrorInfo;
        if (SUCCEEDED(s->GetFunction(words.data(), &got)) &&
            sp::patchVertexShader(words.data(), words.size(), patched, &mirrorInfo, WaterConstant, false, MirrorConstant) &&
            mirrorInfo.eyeClip && FAILED(createPatched(d, "water mirror", s, patched, &probe.mirror)))
            probe.mirror = nullptr;
        shaderProbe.emplace(s, probe);
    }
    if (variant && info.eyeClip) log("Single pass: water vertex program %p looks its reflection up per eye", static_cast<void *>(s));
    if (variant) ++stats.variants; else ++stats.failedVariants;
    static unsigned logged = 0;
    if (!variant && logged < 16) { ++logged; log("Single pass: vertex program %p not patched (%u bytes)", static_cast<void *>(s), bytes); }
    return variant;
}
IDirect3DVertexDeclaration9 *variantOf(IDirect3DDevice9 *d, IDirect3DVertexDeclaration9 *v) noexcept {
    if (!v) return nullptr;
    if (const auto it = declarationVariants.find(v); it != declarationVariants.end()) return it->second;
    IDirect3DVertexDeclaration9 *variant = nullptr;
    D3DVERTEXELEMENT9 elements[MAXD3DDECLLENGTH + 1]{};
    UINT count = MAXD3DDECLLENGTH + 1;
    if (SUCCEEDED(v->GetDeclaration(elements, &count)) && count >= 1) {
        std::vector<D3DVERTEXELEMENT9> out;
        bool conflict = false;
        for (UINT i = 0; i < count && elements[i].Stream != 0xff; ++i) {
            const auto &e = elements[i];
            conflict = conflict || e.Stream == 15 ||
                (e.Usage == D3DDECLUSAGE_TEXCOORD && e.UsageIndex >= sp::FirstStereoInput);
            out.push_back(e);
        }
        if (!conflict && out.size() + sp::StereoInputCount < MAXD3DDECLLENGTH) {
            for (unsigned k = 0; k < sp::StereoInputCount; ++k)
                out.push_back({15, WORD(k * 16), D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD,
                               BYTE(sp::FirstStereoInput + k)});
            out.push_back(D3DDECL_END());
            if (FAILED(d->CreateVertexDeclaration(out.data(), &variant))) variant = nullptr;
        }
    }
    v->AddRef();
    declarationVariants.emplace(v, variant);
    return variant;
}
// Pixel programs with a texkill on texcoord set k, per (program, k).
struct PixelInfo { uint32_t sets = 0, hash = 0; bool known = false, sm2 = false; IDirect3DPixelShader9 *variants[8]{}; bool tried[8]{}; std::vector<uint32_t> words; };
std::unordered_map<IDirect3DPixelShader9 *, PixelInfo> pixelInfos;
PixelInfo &pixelInfo(IDirect3DPixelShader9 *ps) noexcept {
    auto [it, fresh] = pixelInfos.try_emplace(ps);
    if (fresh && ps) {
        ps->AddRef();
        UINT bytes = 0;
        if (SUCCEEDED(ps->GetFunction(nullptr, &bytes)) && bytes >= 8 && bytes % 4 == 0) {
            it->second.words.resize(bytes / 4);
            UINT got = bytes;
            if (SUCCEEDED(ps->GetFunction(it->second.words.data(), &got)))
                it->second.known = sp::pixelTexcoords(it->second.words.data(), it->second.words.size(), it->second.sets);
            it->second.sm2 = it->second.known && it->second.words[0] == sp::PsVersion20;
            uint32_t h = 2166136261u;
            for (uint32_t w : it->second.words) { h ^= w; h *= 16777619u; }
            it->second.hash = h;
            labDumpProgram("ps", it->second.words.data(), it->second.words.size());
            // Lab (SS2VR_LAB_SP_DUMPPS=hash[,hash...]): those pixel programs' bytecode as Bin/ps-<hash>.bin.
            static const std::wstring dumpList = [] { wchar_t v[128]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_SP_DUMPPS", v, 128) ? std::wstring(v) : std::wstring(); }();
            wchar_t hex[16];
            std::swprintf(hex, 16, L"%08x", h);
            if (!dumpList.empty() && dumpList.find(hex) != std::wstring::npos) {
                wchar_t path[MAX_PATH]{};
                DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
                while (n && path[n - 1] != L'\\' && path[n - 1] != L'/') --n;
                path[n] = 0;
                if (FILE *f = _wfopen((std::wstring(path) + L"ps-" + hex + L".bin").c_str(), L"wb")) {
                    std::fwrite(it->second.words.data(), 4, it->second.words.size(), f);
                    std::fclose(f);
                    log("Lab pixel program %08x dumped (%zu words)", h, it->second.words.size());
                }
            }
        }
    }
    return it->second;
}
IDirect3DPixelShader9 *pixelVariant(IDirect3DDevice9 *d, PixelInfo &info, unsigned k) noexcept {
    if (k >= 8) return nullptr;
    if (!info.tried[k]) {
        info.tried[k] = true;
        std::vector<uint32_t> patched;
        if (info.known && sp::patchPixelShader(info.words.data(), info.words.size(), k, patched) &&
            FAILED(createPatchedPixel(d, "ps half", &info, patched, &info.variants[k])))
            info.variants[k] = nullptr;
    }
    return info.variants[k];
}
// Per-eye records for the current engine matrices, written to a ring on stream 15.
IDirect3DVertexBuffer9 *ring = nullptr;
constexpr UINT RingRecords = 2048, RecordBytes = sizeof(sp::EyeRecord);
UINT ringNext = 0, eyeOffset[2]{}, instancedOffset = 0, regionOffset = 0;
float cachedAdjusted[16]{}, cachedProjection[16]{}, cachedView[12]{};
D3DVIEWPORT9 cachedViewport{};
// Eye pixel x/y to the region's target pixels.
float regionX(const Region &g, float x) noexcept {
    const float ndc = g.sx * (2.f * x / float(eyeWidth) - 1.f) + g.ox;
    return float(g.rect.left) + (ndc + 1.f) * .5f * float(g.rect.right - g.rect.left);
}
float regionY(const Region &g, float y) noexcept {
    const float ndc = g.sy * (1.f - 2.f * y / float(eyeHeight)) + g.oy;
    return float(g.rect.top) + (1.f - ndc) * .5f * float(g.rect.bottom - g.rect.top);
}
// An eye pixel rectangle in the region, clipped to it.
RECT regionRect(const Region &g, LONG left, LONG top, LONG right, LONG bottom) noexcept {
    RECT r{LONG(std::lround(regionX(g, float(left)))), LONG(std::lround(regionY(g, float(top)))),
           LONG(std::lround(regionX(g, float(right)))), LONG(std::lround(regionY(g, float(bottom))))};
    r.left = std::clamp(r.left, g.rect.left, g.rect.right); r.right = std::clamp(r.right, g.rect.left, g.rect.right);
    r.top = std::clamp(r.top, g.rect.top, g.rect.bottom); r.bottom = std::clamp(r.bottom, g.rect.top, g.rect.bottom);
    return r;
}
double inverseMap[2 + MaxRegions][16]{};
bool inverseValid[2 + MaxRegions]{};
bool invert4(const double *m, double *out) noexcept {
    double inv[16];
    inv[0] = m[5]*m[10]*m[15]-m[5]*m[11]*m[14]-m[9]*m[6]*m[15]+m[9]*m[7]*m[14]+m[13]*m[6]*m[11]-m[13]*m[7]*m[10];
    inv[4] = -m[4]*m[10]*m[15]+m[4]*m[11]*m[14]+m[8]*m[6]*m[15]-m[8]*m[7]*m[14]-m[12]*m[6]*m[11]+m[12]*m[7]*m[10];
    inv[8] = m[4]*m[9]*m[15]-m[4]*m[11]*m[13]-m[8]*m[5]*m[15]+m[8]*m[7]*m[13]+m[12]*m[5]*m[11]-m[12]*m[7]*m[9];
    inv[12] = -m[4]*m[9]*m[14]+m[4]*m[10]*m[13]+m[8]*m[5]*m[14]-m[8]*m[6]*m[13]-m[12]*m[5]*m[10]+m[12]*m[6]*m[9];
    inv[1] = -m[1]*m[10]*m[15]+m[1]*m[11]*m[14]+m[9]*m[2]*m[15]-m[9]*m[3]*m[14]-m[13]*m[2]*m[11]+m[13]*m[3]*m[10];
    inv[5] = m[0]*m[10]*m[15]-m[0]*m[11]*m[14]-m[8]*m[2]*m[15]+m[8]*m[3]*m[14]+m[12]*m[2]*m[11]-m[12]*m[3]*m[10];
    inv[9] = -m[0]*m[9]*m[15]+m[0]*m[11]*m[13]+m[8]*m[1]*m[15]-m[8]*m[3]*m[13]-m[12]*m[1]*m[11]+m[12]*m[3]*m[9];
    inv[13] = m[0]*m[9]*m[14]-m[0]*m[10]*m[13]-m[8]*m[1]*m[14]+m[8]*m[2]*m[13]+m[12]*m[1]*m[10]-m[12]*m[2]*m[9];
    inv[2] = m[1]*m[6]*m[15]-m[1]*m[7]*m[14]-m[5]*m[2]*m[15]+m[5]*m[3]*m[14]+m[13]*m[2]*m[7]-m[13]*m[3]*m[6];
    inv[6] = -m[0]*m[6]*m[15]+m[0]*m[7]*m[14]+m[4]*m[2]*m[15]-m[4]*m[3]*m[14]-m[12]*m[2]*m[7]+m[12]*m[3]*m[6];
    inv[10] = m[0]*m[5]*m[15]-m[0]*m[7]*m[13]-m[4]*m[1]*m[15]+m[4]*m[3]*m[13]+m[12]*m[1]*m[7]-m[12]*m[3]*m[5];
    inv[14] = -m[0]*m[5]*m[14]+m[0]*m[6]*m[13]+m[4]*m[1]*m[14]-m[4]*m[2]*m[13]-m[12]*m[1]*m[6]+m[12]*m[2]*m[5];
    inv[3] = -m[1]*m[6]*m[11]+m[1]*m[7]*m[10]+m[5]*m[2]*m[11]-m[5]*m[3]*m[10]-m[9]*m[2]*m[7]+m[9]*m[3]*m[6];
    inv[7] = m[0]*m[6]*m[11]-m[0]*m[7]*m[10]-m[4]*m[2]*m[11]+m[4]*m[3]*m[10]+m[8]*m[2]*m[7]-m[8]*m[3]*m[6];
    inv[11] = -m[0]*m[5]*m[11]+m[0]*m[7]*m[9]+m[4]*m[1]*m[11]-m[4]*m[3]*m[9]-m[8]*m[1]*m[7]+m[8]*m[3]*m[5];
    inv[15] = m[0]*m[5]*m[10]-m[0]*m[6]*m[9]-m[4]*m[1]*m[10]+m[4]*m[2]*m[9]+m[8]*m[1]*m[6]-m[8]*m[2]*m[5];
    const double det = m[0]*inv[0]+m[1]*inv[4]+m[2]*inv[8]+m[3]*inv[12];
    if (!(std::abs(det) > 1e-30) || !std::isfinite(det)) return false;
    for (unsigned i = 0; i < 16; ++i) out[i] = inv[i] / det;
    return true;
}
bool fullEye(const D3DVIEWPORT9 &v) noexcept { return !v.X && !v.Y && v.Width == eyeWidth && v.Height == eyeHeight; }
bool recordsValid = false;
unsigned labPassCount = 0; // Stereo passes since start (lab draw logs).
unsigned labWaterTraced = 0; // Water draws logged since start or the last lab teleport.
bool recordsOrtho = false; // The current matrices are not a perspective view (fills, 2D).
bool screenLocked = false; // Records built for the centre view in every eye.
bool engineScreenLock = false; // setScreenLocked: inside a camera-attached effect.
float mainCamera[3]{};
bool mainCameraValid = false;
// A perspective view whose camera is more than 1 m from the root view's: the
// sky's background viewer (V490: its camera sat 4.5 km below the world, so it
// was treated as a world view and the sky got 1-5 px of parallax, 10-40 m).
bool backgroundViewer(const float *v, const float *p) noexcept {
    if (!mainCameraValid || !v || !p || p[15] != 0) return false;
    const float c[3]{-(v[0] * v[3] + v[4] * v[7] + v[8] * v[11]), -(v[1] * v[3] + v[5] * v[7] + v[9] * v[11]),
                     -(v[2] * v[3] + v[6] * v[7] + v[10] * v[11])};
    const float d[3]{c[0] - mainCamera[0], c[1] - mainCamera[1], c[2] - mainCamera[2]};
    return d[0] * d[0] + d[1] * d[1] + d[2] * d[2] > 1.f;
}
// Each eye's clip map (records 0/1: centre clip -> eye clip), for scissors.
M4 eyeClip[2]{};
// The engine's scissor (portals and other partial-screen draws) is a rectangle
// of the centre camera; each eye sees through its own frustum, so the same
// pixels clipped a different part of the scene in each eye (the far end of the
// swamp's start differed between the eyes). Mapped per eye from 1 m out; the
// whole viewport when a corner falls behind a camera.
RECT eyeScissor(unsigned eye, const RECT &centre) noexcept {
    const D3DVIEWPORT9 &v = engineViewport;
    const RECT full{LONG(v.X), LONG(v.Y), LONG(v.X + v.Width), LONG(v.Y + v.Height)};
    if (!engineAdjusted || eye > 1) return full;
    double rect[4] = {double(centre.left), double(centre.top), double(centre.right), double(centre.bottom)};
    if (!mapScissor(eyeClip[eye], m4(engineAdjusted, 4), v.X, v.Y, v.Width, v.Height, rect)) return full;
    RECT out{LONG(std::max(rect[0], double(full.left))), LONG(std::max(rect[1], double(full.top))),
             LONG(std::min(rect[2], double(full.right))), LONG(std::min(rect[3], double(full.bottom)))};
    if (out.right < out.left) out.right = out.left;
    if (out.bottom < out.top) out.bottom = out.top;
    return out;
}
bool writeRecords(IDirect3DDevice9 *d) noexcept {
    static bool lockedRecords = false;
    if (lockedRecords != screenLocked) { recordsValid = false; lockedRecords = screenLocked; }
    if (recordsValid && !std::memcmp(cachedAdjusted, engineAdjusted, sizeof(cachedAdjusted)) &&
        !std::memcmp(cachedProjection, engineProjection, sizeof(cachedProjection)) &&
        !std::memcmp(cachedView, engineView, sizeof(cachedView)) &&
        cachedViewport.X == engineViewport.X && cachedViewport.Y == engineViewport.Y &&
        cachedViewport.Width == engineViewport.Width && cachedViewport.Height == engineViewport.Height)
        return true;
    cachedViewport = engineViewport;
    std::memcpy(cachedAdjusted, engineAdjusted, sizeof(cachedAdjusted));
    std::memcpy(cachedProjection, engineProjection, sizeof(cachedProjection));
    std::memcpy(cachedView, engineView, sizeof(cachedView));
    {
        // Lab (SS2VR_LAB_SP_VIEWS=1): every distinct view state of the first passes.
        static const bool views = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_SP_VIEWS", v, 2) == 1 && v[0] == L'1'; }();
        static unsigned logged = 0;
        if (views && logged < 120 && stats.passes > 200 && stats.passes < 204) {
            ++logged;
            const float *v = engineView, *p = engineProjection;
            // Camera position: -R^T t.
            const float cx = -(v[0] * v[3] + v[4] * v[7] + v[8] * v[11]), cy = -(v[1] * v[3] + v[5] * v[7] + v[9] * v[11]),
                        cz = -(v[2] * v[3] + v[6] * v[7] + v[10] * v[11]);
            log("Lab SP view pass=%u t=%.3f,%.3f,%.3f camera=%.2f,%.2f,%.2f fwd=%.3f,%.3f,%.3f p14=%.4f p15=%.4f p0=%.3f vp=%lux%lu",
                unsigned(stats.passes), v[3], v[7], v[11], cx, cy, cz, -v[8], -v[9], -v[10], p[14], p[15], p[0],
                engineViewport.Width, engineViewport.Height);
        }
    }
    ViewState state;
    std::memcpy(state.adjusted.data(), engineAdjusted, sizeof(cachedAdjusted));
    std::memcpy(state.projection.data(), engineProjection, sizeof(cachedProjection));
    std::memcpy(state.view.data(), engineView, sizeof(cachedView));
    // Records 0/1: each eye in its own viewport (per-half issue). Records 2/3:
    // the same, mapped into the eye's half of the wide viewport (x'' = x/2 -/+ w/2),
    // with the kill row -x'' (left) / +x'' (right), less half a pixel, for the pixel program.
    sp::EyeRecord records[4 + MaxRegions];
    recordsOrtho = false;
    const bool background = backgroundViewer(engineView, engineProjection);
    for (unsigned i = 0; i < 2; ++i) {
        EyeChange change = changes[i];
        if (background) change.view = change.rotation; // Rotation only, like the sky's own child view.
        Rewrite r = rewrite(state, change);
        if (screenLocked) r.identity = true;
        recordsOrtho = recordsOrtho || !r.valid || r.identity;
        // Canted displays: the far plane along this eye's axis covers the centre frustum.
        static const bool labFarOff = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_FAR_EXTEND", v, 2) == 1 && v[0] == L'0'; }();
        if (r.valid && !r.identity && !labFarOff && extendFar(r.clip, m4(engineAdjusted, 4), change.view)) ++stats.farExtended;
        for (unsigned row = 0; row < 4; ++row)
            for (unsigned c = 0; c < 4; ++c)
                records[i].r[row][c] = r.valid && !r.identity ? float(r.clip[4 * row + c]) : (row == c ? 1.f : 0.f);
        for (unsigned k = 0; k < 16; ++k) eyeClip[i][k] = records[i].r[k / 4][k % 4];
        auto &wide = records[2 + i];
        std::memcpy(wide.r, records[i].r, sizeof(wide.r));
        const float side = i ? .5f : -.5f;
        for (unsigned c = 0; c < 4; ++c) {
            wide.r[0][c] = .5f * records[i].r[0][c] + side * records[i].r[3][c];
            // D3D9 pixel centres lie on integer coordinates, so the seam column's
            // centre is exactly x'' = 0 (which texkill keeps): split half a pixel
            // (1/W of wide NDC per pixel) left of it.
            const float half = .5f / float(eyeWidth ? eyeWidth : 1) * records[i].r[3][c];
            wide.kill[c] = i ? wide.r[0][c] + half : -wide.r[0][c] - half;
        }
    }
    // Records 4..: per region, the eye's clip space for the engine viewport mapped
    // into the region of the whole target (the region path's issue; x_target =
    // Ax x + Bx w, y_target = Ay y + By w). The plain wide layout with a full-eye
    // viewport reuses the instanced rows, so both issue modes agree bit for bit.
    const D3DVIEWPORT9 &v = engineViewport;
    const float W = float(eyeWidth), H = float(eyeHeight), AW = float(layout.width), AH = float(layout.height);
    const float av = float(v.Width) / W, bv = (2.f * float(v.X) + float(v.Width)) / W - 1.f;
    const float cv = float(v.Height) / H, dv = 1.f - (2.f * float(v.Y) + float(v.Height)) / H;
    for (unsigned j = 0; j < layout.count; ++j) {
        const Region &g = layout.region[j];
        auto &out = records[4 + j];
        const auto &eye = records[g.eye];
        std::memcpy(out.r, eye.r, sizeof(out.r));
        if (wideLayout && fullEye(v)) { std::memcpy(out.r[0], records[2 + g.eye].r[0], sizeof(out.r[0])); continue; }
        const float rw = float(g.rect.right - g.rect.left) / AW, rh = float(g.rect.bottom - g.rect.top) / AH;
        const float ax = rw * g.sx * av, bx = rw * (g.sx * bv + g.ox) + (2.f * float(g.rect.left)) / AW + rw - 1.f;
        const float ay = rh * g.sy * cv, by = rh * (g.sy * dv + g.oy) + 1.f - (2.f * float(g.rect.top)) / AH - rh;
        for (unsigned c = 0; c < 4; ++c) {
            out.r[0][c] = ax * eye.r[0][c] + bx * eye.r[3][c];
            out.r[1][c] = ay * eye.r[1][c] + by * eye.r[3][c];
        }
    }
    // Inverse clip maps for transforming clip planes (eye records, then regions).
    for (unsigned k = 0; k < 2 + layout.count; ++k) {
        const auto &rec = records[k < 2 ? k : 4 + (k - 2)];
        double m[16];
        for (unsigned row = 0; row < 4; ++row)
            for (unsigned c = 0; c < 4; ++c) m[4 * row + c] = rec.r[row][c];
        inverseValid[k] = invert4(m, inverseMap[k]);
    }
    const UINT count = 4 + layout.count;
    if (!ring && FAILED(d->CreateVertexBuffer(RingRecords * RecordBytes, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, 0,
                                              D3DPOOL_DEFAULT, &ring, nullptr)))
        return ring = nullptr, false;
    DWORD flags = D3DLOCK_NOOVERWRITE;
    if (ringNext + count > RingRecords) { ringNext = 0; flags = D3DLOCK_DISCARD; }
    void *mapped = nullptr;
    if (FAILED(ring->Lock(ringNext * RecordBytes, count * RecordBytes, &mapped, flags)) || !mapped) return false;
    std::memcpy(mapped, records, count * RecordBytes);
    ring->Unlock();
    eyeOffset[0] = ringNext * RecordBytes; eyeOffset[1] = (ringNext + 1) * RecordBytes;
    instancedOffset = (ringNext + 2) * RecordBytes;
    regionOffset = (ringNext + 4) * RecordBytes;
    ringNext += count;
    recordsValid = true;
    ++stats.stateChanges;
    return true;
}
void bindVariants(IDirect3DDevice9 *d) noexcept {
    IDirect3DVertexShader9 *vs = engineShader ? variantOf(d, engineShader) : nullptr;
    IDirect3DVertexDeclaration9 *decl = engineDeclaration ? variantOf(d, engineDeclaration) : nullptr;
    // A patched program needs the stereo declaration; otherwise both stay original.
    if (!vs || !decl) { vs = engineShader; decl = engineDeclaration; }
    if (decl) oSetDeclaration(d, decl);
    oSetVertexShader(d, vs);
}
bool stereoBound() noexcept {
    return engineShader && engineDeclaration && shaderVariants.count(engineShader) && shaderVariants[engineShader] &&
           declarationVariants.count(engineDeclaration) && declarationVariants[engineDeclaration];
}

bool suspended = false; // The engine is rendering to another target during the pass.
HRESULT WINAPI hSetVertexShader(IDirect3DDevice9 *d, IDirect3DVertexShader9 *s) {
    engineShader = s;
    if (!active || suspended) return oSetVertexShader(d, s);
    IDirect3DVertexShader9 *variant = variantOf(d, s);
    IDirect3DVertexDeclaration9 *decl = engineDeclaration ? variantOf(d, engineDeclaration) : nullptr;
    if (variant && decl) { oSetDeclaration(d, decl); return oSetVertexShader(d, variant); }
    if (engineDeclaration) oSetDeclaration(d, engineDeclaration);
    return oSetVertexShader(d, s);
}
HRESULT WINAPI hSetDeclaration(IDirect3DDevice9 *d, IDirect3DVertexDeclaration9 *v) {
    engineDeclaration = v;
    if (!active || suspended) return oSetDeclaration(d, v);
    const HRESULT hr = oSetDeclaration(d, v);
    bindVariants(d);
    return hr;
}
HRESULT WINAPI hSetFvf(IDirect3DDevice9 *d, DWORD f) {
    if (f) engineDeclaration = nullptr;
    const HRESULT hr = oSetFvf(d, f);
    if (active && !suspended && f) oSetVertexShader(d, engineShader); // FVF draws keep the original program.
    return hr;
}
// Device state as applied during the pass (lazily switched between draw modes):
// the whole-target viewport, a scissor rectangle other than the engine's, and
// the scissor test enabled by us while the engine has it off.
bool appliedWide = false, appliedInstances = false;
bool forcedScissor = false;
bool scissorApplied = false; // The device scissor is `appliedScissor`, not the engine's.
RECT appliedScissor{};
IDirect3DPixelShader9 *appliedPixelShader = nullptr;
void applyScissor(IDirect3DDevice9 *d, const RECT &r) noexcept {
    // Lazy state: always set (a render target bound and restored past the pass's
    // hooks resets the device rectangle without this cache knowing).
    if (!lazyState && scissorApplied && !std::memcmp(&appliedScissor, &r, sizeof(r))) return;
    oSetScissor(d, &r);
    appliedScissor = r; scissorApplied = true;
}
void engineScissorBack(IDirect3DDevice9 *d) noexcept {
    if (!scissorApplied) return;
    oSetScissor(d, &engineScissor);
    scissorApplied = false;
}
void forceScissor(IDirect3DDevice9 *d, bool on) noexcept {
    if (forcedScissor == on) return;
    if (!scissorEnabled) oSetRenderState(d, D3DRS_SCISSORTESTENABLE, on ? TRUE : FALSE);
    forcedScissor = on;
}
// The whole target as the viewport (the engine's depth range).
void applyWide(IDirect3DDevice9 *d) noexcept {
    if (appliedWide) return;
    D3DVIEWPORT9 wide{0, 0, layout.width, layout.height, engineViewport.MinZ, engineViewport.MaxZ};
    oSetViewport(d, &wide);
    appliedWide = true;
}
HRESULT WINAPI hSetViewport(IDirect3DDevice9 *d, const D3DVIEWPORT9 *v) {
    if (v) engineViewport = *v;
    appliedWide = false;
    return oSetViewport(d, v);
}
HRESULT WINAPI hSetPixelShader(IDirect3DDevice9 *d, IDirect3DPixelShader9 *s) {
    enginePixelShader = s;
    appliedPixelShader = s;
    return oSetPixelShader(d, s);
}
void applyPlanes(IDirect3DDevice9 *d, int k) noexcept;
HRESULT WINAPI hSetClipPlane(IDirect3DDevice9 *d, DWORD index, const float *plane) {
    // Lazy state: the other planes still hold a region's transformed values.
    if (lazyState && planesApplied) applyPlanes(d, -1);
    if (index < 6 && plane) std::memcpy(enginePlanes[index], plane, sizeof(enginePlanes[index]));
    planesApplied = false;
    return oSetClipPlane(d, index, plane);
}
// Transformed planes for the map with inverse slot `k` (P_k = inverse^T P), or the engine's.
void applyPlanes(IDirect3DDevice9 *d, int k) noexcept {
    if (!clipPlanes) return;
    for (DWORD i = 0; i < 6; ++i) {
        if (!(clipPlanes & (1u << i))) continue;
        if (k < 0 || !inverseValid[k]) { oSetClipPlane(d, i, enginePlanes[i]); continue; }
        const double *n = inverseMap[k];
        float plane[4];
        for (unsigned c = 0; c < 4; ++c)
            plane[c] = float(n[c] * enginePlanes[i][0] + n[4 + c] * enginePlanes[i][1] + n[8 + c] * enginePlanes[i][2] +
                             n[12 + c] * enginePlanes[i][3]);
        oSetClipPlane(d, i, plane);
    }
    planesApplied = k >= 0;
}
HRESULT WINAPI hSetScissor(IDirect3DDevice9 *d, const RECT *r) {
    if (r) engineScissor = *r;
    scissorApplied = false;
    return oSetScissor(d, r);
}
HRESULT WINAPI hSetRenderState(IDirect3DDevice9 *d, D3DRENDERSTATETYPE s, DWORD v) {
    if (s == D3DRS_COLORWRITEENABLE) colorWrites = v;
    if (s == D3DRS_CLIPPLANEENABLE) {
        if (lazyState && planesApplied) applyPlanes(d, -1); // Under the mask they were applied for.
        clipPlanes = v & 0x3f;
    }
    if (s == D3DRS_SCISSORTESTENABLE) {
        scissorEnabled = v != 0;
        forcedScissor = false;
    }
    return oSetRenderState(d, s, v);
}
// The engine reads state back mid-pass (the viewport, at least): it sees its own
// values, not the wide or per-eye state applied lazily for the draws.
using GetViewportF = HRESULT(WINAPI *)(IDirect3DDevice9 *, D3DVIEWPORT9 *);
using GetScissorF = HRESULT(WINAPI *)(IDirect3DDevice9 *, RECT *);
using GetRenderStateF = HRESULT(WINAPI *)(IDirect3DDevice9 *, D3DRENDERSTATETYPE, DWORD *);
using GetVertexShaderF = HRESULT(WINAPI *)(IDirect3DDevice9 *, IDirect3DVertexShader9 **);
using GetDeclarationF = HRESULT(WINAPI *)(IDirect3DDevice9 *, IDirect3DVertexDeclaration9 **);
using GetPixelShaderF = HRESULT(WINAPI *)(IDirect3DDevice9 *, IDirect3DPixelShader9 **);
GetViewportF oGetViewport = nullptr; GetScissorF oGetScissor = nullptr; GetRenderStateF oGetRenderState = nullptr;
GetVertexShaderF oGetVertexShader = nullptr; GetDeclarationF oGetDeclaration = nullptr; GetPixelShaderF oGetPixelShader = nullptr;
HRESULT WINAPI hGetViewport(IDirect3DDevice9 *d, D3DVIEWPORT9 *v) {
    if (!active || !v) return oGetViewport(d, v);
    *v = engineViewport;
    return D3D_OK;
}
HRESULT WINAPI hGetClipPlane(IDirect3DDevice9 *d, DWORD index, float *plane) {
    if (!active || !plane || index >= 6) return oGetClipPlane(d, index, plane);
    std::memcpy(plane, enginePlanes[index], sizeof(enginePlanes[index]));
    return D3D_OK;
}
HRESULT WINAPI hGetScissor(IDirect3DDevice9 *d, RECT *r) {
    if (!active || !r) return oGetScissor(d, r);
    *r = engineScissor;
    return D3D_OK;
}
HRESULT WINAPI hGetRenderState(IDirect3DDevice9 *d, D3DRENDERSTATETYPE s, DWORD *v) {
    if (active && v && s == D3DRS_SCISSORTESTENABLE) { *v = scissorEnabled; return D3D_OK; }
    return oGetRenderState(d, s, v);
}
template<class T> HRESULT engineBinding(T *engine, T **out) {
    *out = engine;
    if (engine) engine->AddRef();
    return D3D_OK;
}
HRESULT WINAPI hGetVertexShader(IDirect3DDevice9 *d, IDirect3DVertexShader9 **s) {
    return active && s ? engineBinding(engineShader, s) : oGetVertexShader(d, s);
}
HRESULT WINAPI hGetDeclaration(IDirect3DDevice9 *d, IDirect3DVertexDeclaration9 **v) {
    return active && v && engineDeclaration ? engineBinding(engineDeclaration, v) : oGetDeclaration(d, v);
}
HRESULT WINAPI hGetPixelShader(IDirect3DDevice9 *d, IDirect3DPixelShader9 **s) {
    return active && s ? engineBinding(enginePixelShader, s) : oGetPixelShader(d, s);
}
template<class T> bool hook(void *address, void *detour, T &original) {
    if (createHook(address, detour, reinterpret_cast<void **>(&original)) != MH_OK) return false;
    if (MH_EnableHook(address) != MH_OK) { MH_RemoveHook(address); original = nullptr; return false; }
    return true;
}
IDirect3DIndexBuffer9 *identityIndices = nullptr;
bool labInstancePlain() noexcept {
    static const bool off = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_SP_PLAIN", v, 2) == 1 && v[0] == L'0'; }();
    return !off;
}
unsigned eligibleIndex = 0, lastEligible = 0, labLo = 0, labHi = 0, labDetail = ~0u;
std::vector<uint32_t> labPixelSeen, labPixelAllowed;
bool labPixelRestrict = false;
bool labRangeSet = false;
// Engine viewport and scissor state (per-half issue by shifting the viewport, clears).
void perHalfState(IDirect3DDevice9 *d) noexcept {
    if (appliedWide) { oSetViewport(d, &engineViewport); appliedWide = false; }
    engineScissorBack(d);
    forceScissor(d, false);
    if (planesApplied) applyPlanes(d, -1);
    if (appliedInstances) { d->SetStreamSourceFreq(0, 1); appliedInstances = false; }
    if (appliedPixelShader != enginePixelShader) { oSetPixelShader(d, enginePixelShader); appliedPixelShader = enginePixelShader; }
}
// One two-instance draw over the wide viewport, when the pixel program can
// discard the other half (a texcoord set free in both programs).
D3DPRIMITIVETYPE currentPrimitive = D3DPT_TRIANGLELIST;
bool currentIndexed = false;
// 1: mirror instanced vs per half; 2: mirror per half on the wide viewport vs shifted viewports.
unsigned labMirrorMode() noexcept { static const unsigned m = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_SP_MIRROR", v, 2) == 1 ? unsigned(v[0] - L'0') : 0u; }(); return m; }
bool labMirror() noexcept { return labMirrorMode() != 0; }
template<class Call> bool instanced(IDirect3DDevice9 *d, Call call, HRESULT &hr) noexcept {
    static const bool linesOff = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_SP_LINES", v, 2) == 1 && v[0] == L'0'; }();
    if (linesOff && (currentPrimitive == D3DPT_LINELIST || currentPrimitive == D3DPT_LINESTRIP)) return false;
    static const int labSetting = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_SP_INSTANCING", v, 2) == 1 ? int(v[0] == L'1') : -1; }();
    const bool disabled = !wideLayout || (labSetting >= 0 ? !labSetting : !instancingEnabled && labMirrorMode() != 1);
    static const bool orthoOff = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_SP_ORTHO", v, 2) == 1 && v[0] == L'0'; }();
    if (disabled || !enginePixelShader || !fullEye(engineViewport) ||
        (orthoOff && recordsOrtho))
        return false;
    static const bool backgroundOff = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_SP_BACKGROUND", v, 2) == 1 && v[0] == L'0'; }();
    if (backgroundOff && engineView[3] == 0 && engineView[7] == 0 && engineView[11] == 0) return false;
    // Occlusion-query boxes (colour writes off) drawn instanced gave wrong query
    // results (the engine then culled visible objects, e.g. the moon); they stay per half.
    if (!colorWrites) return false;
    if (clipPlanes) return false; // One plane set cannot serve both instances.

    if (scissorEnabled && (engineScissor.left > 0 || engineScissor.top > 0 || engineScissor.right < LONG(eyeWidth) ||
                           engineScissor.bottom < LONG(engineViewport.Height)))
        return false;
    auto &pixel = pixelInfo(enginePixelShader);
    if (!pixel.known) return false;
    static const int onlyVersion = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_SP_PSVER", v, 2) == 1 ? int(v[0] - L'0') : 0; }();
    if (onlyVersion == 1 && pixel.sm2) return false;
    if (onlyVersion == 2 && !pixel.sm2) return false;
    const uint32_t written = shaderTexcoords.count(engineShader) ? shaderTexcoords[engineShader] : 0xffu;
    // The vertex program carries the eye test in its lowest unwritten set; the
    // pixel program must not read that set (for 1.x, through any stage's index).
    unsigned k = 0;
    while (k < 8 && (written & (1u << k))) ++k;
    const unsigned sets = pixel.sm2 ? 8 : 4;
    if (k >= sets || (pixel.sets & (1u << k))) return false;
    if (!pixel.sm2)
        for (unsigned n = 0; n < 4; ++n) {
            DWORD index = n;
            if ((pixel.sets & (1u << n)) && SUCCEEDED(d->GetTextureStageState(n, D3DTSS_TEXCOORDINDEX, &index)) && (index & 0xffff) == k)
                return false;
        }
    IDirect3DPixelShader9 *variant = pixelVariant(d, pixel, k);
    if (!variant) return false;
    if (labPixelRestrict && std::find(labPixelAllowed.begin(), labPixelAllowed.end(), pixel.hash) == labPixelAllowed.end())
        return false;
    if (std::find(labPixelSeen.begin(), labPixelSeen.end(), pixel.hash) == labPixelSeen.end() && labPixelSeen.size() < 64)
        labPixelSeen.push_back(pixel.hash);
    {
        static const bool logStages = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_SP_STAGES", v, 2) == 1 && v[0] == L'1'; }();
        static unsigned stageLogs = 0;
        if (logStages && stageLogs < 400) {
            ++stageLogs;
            DWORD tci = 0, ttf = 0, blend = 0, src = 0, dst = 0;
            d->GetTextureStageState(k, D3DTSS_TEXCOORDINDEX, &tci); d->GetTextureStageState(k, D3DTSS_TEXTURETRANSFORMFLAGS, &ttf);
            d->GetRenderState(D3DRS_ALPHABLENDENABLE, &blend); d->GetRenderState(D3DRS_SRCBLEND, &src); d->GetRenderState(D3DRS_DESTBLEND, &dst);
            log("Single pass lab stage ps=%08x ver=%08x k=%u tci=%lx ttf=%lx blend=%lu %lu/%lu", pixel.hash, pixel.words.empty() ? 0u : pixel.words[0], k, tci, ttf, blend, src, dst);
        }
    }
    static const uint32_t logHash = [] { wchar_t v[16]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_SP_LOGPS", v, 16) ? uint32_t(wcstoul(v, nullptr, 16)) : 0u; }();
    static unsigned logged = 0;
    if (logHash && pixel.hash == logHash && logged < 40) {
        ++logged;
        DWORD colorWrite = 0, zEnable = 0, zWrite = 0, blend = 0, zFunc = 0, stencil = 0, alphaTest = 0, cull = 0;
        d->GetRenderState(D3DRS_COLORWRITEENABLE, &colorWrite); d->GetRenderState(D3DRS_ZENABLE, &zEnable);
        d->GetRenderState(D3DRS_ZWRITEENABLE, &zWrite); d->GetRenderState(D3DRS_ALPHABLENDENABLE, &blend);
        d->GetRenderState(D3DRS_ZFUNC, &zFunc); d->GetRenderState(D3DRS_STENCILENABLE, &stencil);
        d->GetRenderState(D3DRS_ALPHATESTENABLE, &alphaTest); d->GetRenderState(D3DRS_CULLMODE, &cull);
        DWORD tci = 0, ttf = 0;
        d->GetTextureStageState(k, D3DTSS_TEXCOORDINDEX, &tci); d->GetTextureStageState(k, D3DTSS_TEXTURETRANSFORMFLAGS, &ttf);
        log("Single pass lab ps stage %u texcoordindex=%lx transformflags=%lx", k, tci, ttf);
        log("Single pass lab ps draw prim=%u written=%x", unsigned(currentPrimitive), written);
        log("Single pass lab ps draw: vs=%p k=%u colorWrite=%lx z=%lu zwrite=%lu zfunc=%lu blend=%lu stencil=%lu alphaTest=%lu cull=%lu depth=%.2f-%.2f view0=%u",
            static_cast<void *>(engineShader), k, colorWrite, zEnable, zWrite, zFunc, blend, stencil, alphaTest, cull,
            engineViewport.MinZ, engineViewport.MaxZ, unsigned(engineView[3] == 0 && engineView[7] == 0 && engineView[11] == 0));
    }
    const unsigned eligible = eligibleIndex++;
    if (eligible == labDetail)
        log("Single pass lab draw %u: vs=%p ps=%p k=%u ps version=%08x sets=%x written=%x", eligible, static_cast<void *>(engineShader),
            static_cast<void *>(enginePixelShader), k, pixel.words.empty() ? 0u : pixel.words[0], pixel.sets, written);
    if (labRangeSet && (eligible < labLo || eligible >= labHi)) return false;
    applyWide(d);
    if (scissorEnabled || forcedScissor) applyScissor(d, RECT{0, 0, LONG(layout.width), LONG(layout.height)});
    if (!appliedInstances) { d->SetStreamSourceFreq(0, D3DSTREAMSOURCE_INDEXEDDATA | 2u); appliedInstances = true; }
    if (appliedPixelShader != variant) { oSetPixelShader(d, variant); appliedPixelShader = variant; }
    d->SetStreamSource(15, ring, instancedOffset, RecordBytes);
    hr = call(true);
    ++stats.instanced;
    return true;
}
// Issues `call` for the left half (engine viewport) and the right half (shifted).
// Lab (SS2VR_LAB_SP_MIRROR=1): every draw also goes to a mirror target pair,
// instanced where allowed, while the real target gets the per-half draws: the
// two images of one frame differ only by instancing.
IDirect3DSurface9 *mirrorColor = nullptr, *mirrorDepth = nullptr;
bool mirroring = false; // Inside the mirror half of a draw.
template<class Call> void onMirror(IDirect3DDevice9 *d, Call body) noexcept {
    IDirect3DSurface9 *color = nullptr, *depth = nullptr;
    if (!mirrorColor || !mirrorDepth || FAILED(d->GetRenderTarget(0, &color)) || FAILED(d->GetDepthStencilSurface(&depth))) {
        if (color) color->Release();
        if (depth) depth->Release();
        return;
    }
    mirroring = true;
    // SetRenderTarget resets the viewport and scissor rectangle to the target.
    d->SetRenderTarget(0, mirrorColor); d->SetDepthStencilSurface(mirrorDepth);
    oSetViewport(d, &engineViewport); oSetScissor(d, &engineScissor); appliedWide = false; scissorApplied = false;
    body();
    d->SetRenderTarget(0, color); d->SetDepthStencilSurface(depth);
    oSetViewport(d, &engineViewport); oSetScissor(d, &engineScissor); appliedWide = false; scissorApplied = false;
    color->Release(); depth->Release();
    mirroring = false;
}
bool waterDraw() noexcept {
    const auto it = engineShader ? shaderEyeClip.find(engineShader) : shaderEyeClip.end();
    return it != shaderEyeClip.end() && it->second;
}
// Saves c30..c31 around a water draw (later programs, e.g. skinned bones,
// expect the engine's values there) and sets each eye's position: the water
// program's view position (c4, in its model space) plus the eye's offset.
// Reflective materials: the view position (object space) per eye, from the
// centre camera's plus the eye's world offset turned into the object's space by
// its object-to-absolute rows. Restored after the draw.
// Right-eye twins of engine screen grabs (render thread; common/screen_grab.hpp).
// Each key texture is held (AddRef) so its address cannot be reused by another
// texture while it maps to a twin; all go with the device's other resources.
// `twin` is null for a grab that cannot have one; `current` says the twin holds
// the right eye's image of the grab's latest copy.
struct GrabTwin { IDirect3DTexture9 *texture = nullptr, *twin = nullptr; IDirect3DSurface9 *surface = nullptr, *level = nullptr;
                  bool current = false; uint64_t used = 0; };
static GrabTwin grabTwins[48]; // The engine keeps a pool of power-of-two grabs by size (V1071: 9 within a minute).
static unsigned grabTwinCount = 0;
static uint64_t grabClock = 0;
// Samplers looked at per draw (every grab seen sits on sampler 2; one GetTexture each, per pass draw).
constexpr DWORD GrabSamplers = 8;
static void releaseGrabTwin(GrabTwin &g) noexcept {
    if (g.surface) g.surface->Release();
    if (g.twin) g.twin->Release();
    if (g.texture) g.texture->Release();
    g = {};
}
static void releaseGrabTwins() noexcept {
    for (unsigned i = 0; i < grabTwinCount; ++i) releaseGrabTwin(grabTwins[i]);
    grabTwinCount = 0;
}
static GrabTwin *grabOf(IDirect3DSurface9 *level) noexcept {
    for (unsigned i = 0; i < grabTwinCount; ++i)
        if (grabTwins[i].level == level) return &grabTwins[i];
    return nullptr;
}
IDirect3DSurface9 *grabTwinSurface(IDirect3DDevice9 *d, IDirect3DSurface9 *target) noexcept {
    if (!d || !target) return nullptr;
    if (GrabTwin *known = grabOf(target)) return known->surface;
    IDirect3DTexture9 *texture = nullptr;
    if (FAILED(target->GetContainer(__uuidof(IDirect3DTexture9), reinterpret_cast<void **>(&texture))) || !texture) return nullptr;
    D3DSURFACE_DESC desc{};
    IDirect3DSurface9 *level = nullptr;
    const bool first = SUCCEEDED(texture->GetSurfaceLevel(0, &level)) && level == target;
    if (level) level->Release();
    if (!first || FAILED(target->GetDesc(&desc))) { texture->Release(); return nullptr; } // Draws sample level 0 grabs only.
    if (grabTwinCount == std::size(grabTwins)) { // The one copied longest ago makes room (never all: others are in use this frame).
        unsigned oldest = 0;
        for (unsigned i = 1; i < grabTwinCount; ++i)
            if (grabTwins[i].used < grabTwins[oldest].used) oldest = i;
        releaseGrabTwin(grabTwins[oldest]);
        grabTwins[oldest] = grabTwins[--grabTwinCount];
        grabTwins[grabTwinCount] = {};
    }
    GrabTwin g{texture};
    g.level = target; // Compared only (the key texture's reference keeps it alive).
    const bool eligible = texture->GetLevelCount() == 1 && (desc.Usage & D3DUSAGE_RENDERTARGET) && desc.Pool == D3DPOOL_DEFAULT;
    if (!eligible || FAILED(d->CreateTexture(desc.Width, desc.Height, 1, D3DUSAGE_RENDERTARGET, desc.Format, D3DPOOL_DEFAULT, &g.twin, nullptr)) ||
        FAILED(g.twin->GetSurfaceLevel(0, &g.surface))) {
        if (g.twin) g.twin->Release();
        g.twin = nullptr; g.surface = nullptr; // Kept: its draws get the neutral image, not the left eye's.
    }
    static unsigned traced = 0;
    if (traced++ < 32)
        log("Single pass right-eye screen grab %ux%u format=%d%s", desc.Width, desc.Height, int(desc.Format),
            g.twin ? "" : " cannot have a twin (neutral image for its draws)");
    grabTwins[grabTwinCount++] = g;
    return g.surface;
}
// Whether a screen grab is bound to any sampler (such draws need per-eye regions).
static bool grabBound(IDirect3DDevice9 *d) noexcept {
    if (!grabTwinCount) return false;
    bool found = false;
    for (DWORD s = 0; s < GrabSamplers && !found; ++s) {
        IDirect3DBaseTexture9 *bound = nullptr;
        if (FAILED(d->GetTexture(s, &bound)) || !bound) continue;
        for (unsigned i = 0; i < grabTwinCount && !found; ++i)
            found = static_cast<IDirect3DBaseTexture9 *>(grabTwins[i].texture) == bound;
        bound->Release();
    }
    return found;
}
// While a draw of the pass samples a grabbed screen image, the right eye's
// regions sample its twin (the right eye's own image) instead of the left
// eye's. A grab whose twin is not current is replaced by the neutral image for
// both eyes: never one eye's view in the other.
struct GrabTwinScope {
    IDirect3DDevice9 *d = nullptr;
    DWORD stage[4]{};
    IDirect3DTexture9 *left[4]{}, *right[4]{};
    unsigned count = 0, applied = 0;
    NeutralImages neutral;
    GrabTwinScope(IDirect3DDevice9 *device, bool stereo) noexcept {
        if (!grabTwinCount) return;
        d = device;
        // Lab (SS2VR_LAB_GRAB_TRACE=1): which programs sample which grabs.
        static const bool trace = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_GRAB_TRACE", v, 2) == 1 && v[0] == L'1'; }();
        uint32_t without = 0;
        for (DWORD s = 0; s < GrabSamplers; ++s) {
            IDirect3DBaseTexture9 *bound = nullptr;
            if (FAILED(d->GetTexture(s, &bound)) || !bound) continue;
            for (unsigned i = 0; i < grabTwinCount; ++i) {
                const GrabTwin &g = grabTwins[i];
                if (static_cast<IDirect3DBaseTexture9 *>(g.texture) != bound) continue;
                const bool shown = screen_grab::sourceFor(1, g.twin != nullptr, g.current) == screen_grab::Source::Twin && count < 4;
                if (shown) { stage[count] = s; left[count] = g.texture; right[count] = g.twin; ++count; }
                else without |= 1u << s;
                static uint64_t seen[64]; static unsigned traced = 0;
                if ((trace || !shown) && traced < (trace ? 64u : 12u)) {
                    const uint32_t hash = enginePixelShader ? pixelInfo(enginePixelShader).hash : 0u;
                    const uint64_t key = (uint64_t(hash) << 16) ^ (uint64_t(s) << 8) ^ (stereo ? 1u : 0u) ^ (shown ? 2u : 0u) ^ (waterDraw() ? 4u : 0u) ^
                                         (uint64_t(reinterpret_cast<uintptr_t>(g.texture)) << 32);
                    if (std::find(seen, seen + traced, key) == seen + traced) {
                        seen[traced++] = key;
                        D3DSURFACE_DESC desc{}; g.texture->GetLevelDesc(0, &desc);
                        log("Screen grab %ux%u format=%d on sampler %lu of program %08x: %s (twin=%d current=%d stereo=%d water=%d set=%d)",
                            desc.Width, desc.Height, int(desc.Format), s, hash, shown ? "each eye its own image" : "neutral image, no right-eye image",
                            int(g.twin != nullptr), int(g.current), int(stereo), int(waterDraw()), waterSetOf(engineShader));
                    }
                }
                break;
            }
            bound->Release();
        }
        if (without) neutral.bind(d, without);
    }
    void eye(unsigned e) noexcept {
        const unsigned want = e & 1;
        if (!count || applied == want) return;
        for (unsigned i = 0; i < count; ++i) d->SetTexture(stage[i], want ? right[i] : left[i]);
        applied = want;
    }
    ~GrabTwinScope() { if (d) { eye(0); neutral.restore(d); } }
};
struct ReflectionViewScope {
    IDirect3DDevice9 *d;
    bool active = false;
    unsigned view = 0;
    float saved[4]{}, eye[2][4]{};
    ReflectionViewScope(IDirect3DDevice9 *device, bool stereo) noexcept : d(device) {
        if (!stereo) return;
        const auto it = shaderReflectionView.find(engineShader);
        if (it == shaderReflectionView.end()) return;
        float rows[12], wvp[16], inverse[9], offset[2][3];
        view = it->second.view;
        const bool turned = it->second.matrix != sp::NoMatrix
            ? SUCCEEDED(d->GetVertexShaderConstantF(it->second.matrix, rows, 3))
            : it->second.clip != sp::NoMatrix && SUCCEEDED(d->GetVertexShaderConstantF(it->second.clip, wvp, 4)) &&
                  env_probe_math::modelRotation(wvp, engineView, engineProjection, rows);
        if (!turned || FAILED(d->GetVertexShaderConstantF(view, saved, 1)) || !water::invert3(rows, inverse) ||
            !water::eyeOffset(engineView, changes[0], offset[0]) || !water::eyeOffset(engineView, changes[1], offset[1]))
            return;
        for (unsigned e = 0; e < 2; ++e) {
            for (unsigned r = 0; r < 3; ++r)
                eye[e][r] = saved[r] + inverse[3 * r] * offset[e][0] + inverse[3 * r + 1] * offset[e][1] + inverse[3 * r + 2] * offset[e][2];
            eye[e][3] = saved[3];
            if (!std::isfinite(eye[e][0] + eye[e][1] + eye[e][2])) return;
        }
        active = true;
    }
    void apply(unsigned i) noexcept { if (active) d->SetVertexShaderConstantF(view, eye[i & 1], 1); }
    ~ReflectionViewScope() { if (active) d->SetVertexShaderConstantF(view, saved, 1); }
};
// Lab (SS2VR_LAB_WATER_TRACE=1): where each water mesh drawn is in the world, once
// per mesh and place (its vertices' bounds), to go and look at it.
static void labWaterPlace(IDirect3DDevice9 *d, const float *wvp) noexcept {
    static struct { const void *buffer; int x, y, z; } known[64];
    static unsigned count = 0;
    IDirect3DVertexBuffer9 *vb = nullptr;
    UINT offset = 0, stride = 0;
    M4 inv;
    if (count == std::size(known) || !invert(multiply(m4(engineAdjusted, 4), m4(engineView, 3)), inv) ||
        FAILED(d->GetStreamSource(0, &vb, &offset, &stride)) || !vb) return;
    const M4 model = multiply(inv, m4(wvp, 4));
    const int at[3]{int(std::lround(model[3])), int(std::lround(model[7])), int(std::lround(model[11]))};
    bool seen = false;
    for (unsigned i = 0; i < count && !seen; ++i)
        seen = known[i].buffer == vb && std::abs(known[i].x - at[0]) < 3 && std::abs(known[i].y - at[1]) < 3 && std::abs(known[i].z - at[2]) < 3;
    void *data = nullptr;
    D3DVERTEXBUFFER_DESC desc{};
    if (!seen && stride >= 12 && SUCCEEDED(vb->GetDesc(&desc)) && SUCCEEDED(vb->Lock(0, 0, &data, D3DLOCK_READONLY)) && data) {
        known[count++] = {vb, at[0], at[1], at[2]};
        double low[3]{1e9, 1e9, 1e9}, high[3]{-1e9, -1e9, -1e9};
        for (UINT v = offset; v + stride <= desc.Size; v += stride) {
            float p[3];
            std::memcpy(p, static_cast<const uint8_t *>(data) + v, sizeof p);
            for (unsigned r = 0; r < 3; ++r) {
                const double w = model[4 * r] * p[0] + model[4 * r + 1] * p[1] + model[4 * r + 2] * p[2] + model[4 * r + 3];
                low[r] = std::min(low[r], w); high[r] = std::max(high[r], w);
            }
        }
        vb->Unlock();
        log("Lab water place origin=%d,%d,%d low=%.1f,%.2f,%.1f high=%.1f,%.2f,%.1f stride=%u vertices=%u", at[0], at[1], at[2],
            low[0], low[1], low[2], high[0], high[1], high[2], stride, (desc.Size - offset) / stride);
    }
    vb->Release();
}
struct WaterConstantsScope {
    IDirect3DDevice9 *d;
    bool active = false, eyes = false, cube = false, mirrored = false, anchored = false, pixelSaved = false;
    float savedAnchor[4]{}, savedPixel[12]{};
    static constexpr unsigned PerPixelConstant = 26; // c26 normal, c27 sphere, c28 fresnel (shader_patch perPixel).
    float saved[20]{}, view[4]{}, offset[2][3]{}, savedMirror[16]{}, toMirror[2][16]{};
    IDirect3DTexture9 *reflection[2]{}; // Each eye's mirror image (water_mirror.hpp).
    // The cube's proxy sphere radius (env_probe), in the program's model units.
    float proxy = water::ProxyRadius;
    // How far along each eye's reflected ray the mirror is looked up (model units):
    // 0, the water point itself, since each eye has its own mirror camera (exact).
    float mirrorDistance = 0;
    ProbePixel pixel;
    IDirect3DBaseTexture9 *image = nullptr;
    DWORD sampling[4]{};
    NeutralImages neutral; // Reflection off under the engine's programs.
    // Reflection off without the cube variants: the neutral image where the pixel
    // program looks the reflection up. Logged when that cannot be found.
    void neutralImage(unsigned why) noexcept {
        namespace reason = ss2vr::water::reason;
        const uint32_t samplers = waterImagesOf(enginePixelShader, waterSetOf(engineShader));
        const bool bound = neutral.bind(d, samplers);
        traceWaterReflection("in the pass", bound ? ss2vr::water::Reflection::NeutralImage : ss2vr::water::Reflection::Engine,
                             why | (bound ? 0u : reason::NoSampler), samplers, enginePixelShader);
    }
    WaterConstantsScope(IDirect3DDevice9 *device, bool stereo) noexcept : d(device) {
        namespace reason = ss2vr::water::reason;
        if (!stereo || !waterDraw()) {
            // A water program without the stereo variant's per-eye lookup still looks
            // its reflection up by screen position: reflection off for it too.
            if (!labWaterUnpatched() && waterSetOf(engineShader) >= 0) { env_probe::noteWater(); neutralImage(reason::NotStereo); }
            return;
        }
        env_probe::noteWater();
        active = SUCCEEDED(d->GetVertexShaderConstantF(WaterConstant, saved, 5)) &&
                 SUCCEEDED(d->GetVertexShaderConstantF(4, view, 1));
        eyes = active && water::eyeOffset(engineView, changes[0], offset[0]) &&
               water::eyeOffset(engineView, changes[1], offset[1]);
        // The program's view position (c4) is in its model space: the eyes' world
        // offsets are turned (and scaled) into it by the inverse model rotation.
        const auto vertex = shaderProbe.find(engineShader);
        float wvp[16], rows[12];
        const bool turned = active && vertex != shaderProbe.end() &&
            SUCCEEDED(d->GetVertexShaderConstantF(vertex->second.clipMatrix, wvp, 4)) &&
            env_probe_math::modelRotation(wvp, engineView, engineProjection, rows);
        if (turned) {
            const float scale = std::sqrt(rows[0] * rows[0] + rows[1] * rows[1] + rows[2] * rows[2]);
            if (std::isfinite(scale) && scale > 1e-4f) {
                proxy = env_probe::radius() / scale; // The cube's sphere (env_probe), model units.
                // Lab (SS2VR_LAB_MIRROR_DISTANCE=<metres>): look up a point that far along the reflected ray instead.
                static const float metres = [] { wchar_t v[16]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_MIRROR_DISTANCE", v, 16) ? float(_wtof(v)) : 0.f; }();
                mirrorDistance = metres / scale;
            }
        }
        if (eyes && turned) {
            float inverse[9];
            if (water::invert3(rows, inverse))
                for (auto &o : offset) {
                    const float w[3]{o[0], o[1], o[2]};
                    for (unsigned r = 0; r < 3; ++r) o[r] = inverse[3 * r] * w[0] + inverse[3 * r + 1] * w[1] + inverse[3 * r + 2] * w[2];
                }
        }
        // The water's plane (its mesh is flat at model y = 0), for the next frame's
        // mirror; this frame's mirror image when it was rendered for this plane.
        if (active && turned && engineAdjusted && !labWaterUnpatched()) {
            M4 inv, model;
            double plane[4];
            if (invert(multiply(m4(engineAdjusted, 4), m4(engineView, 3)), inv) &&
                ss2vr::water_mirror::modelPlane(model = multiply(inv, m4(wvp, 4)), plane)) {
                const float *v = engineView;
                water_mirror::noteWater(plane, Vec3{-(v[0] * v[3] + v[4] * v[7] + v[8] * v[11]),
                                                    -(v[1] * v[3] + v[5] * v[7] + v[9] * v[11]),
                                                    -(v[2] * v[3] + v[6] * v[7] + v[10] * v[11])});
                M4 worldToClip[2];
                if (vertex->second.mirror && water_mirror::image(plane, reflection, worldToClip)) {
                    pixel = probePixelOf(d, enginePixelShader);
                    if (pixel.mirror && SUCCEEDED(d->GetTexture(pixel.sampler, &image))) {
                        for (unsigned e = 0; e < 2; ++e) {
                            const M4 m = multiply(worldToClip[e], model);
                            for (unsigned k = 0; k < 16; ++k) toMirror[e][k] = float(m[k]);
                        }
                        const float *rows = toMirror[0];
                        const D3DSAMPLERSTATETYPE kinds[4]{D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_ADDRESSW, D3DSAMP_SRGBTEXTURE};
                        for (unsigned k = 0; k < 4; ++k) d->GetSamplerState(pixel.sampler, kinds[k], &sampling[k]);
                        d->GetVertexShaderConstantF(MirrorConstant, savedMirror, 4);
                        mirrored = cube = true; // Restored like the cube's bindings.
                        d->SetVertexShaderConstantF(MirrorConstant, rows, 4);
                        oSetVertexShader(d, vertex->second.mirror);
                        oSetPixelShader(d, pixel.mirror);
                        appliedPixelShader = pixel.mirror;
                        d->SetTexture(pixel.sampler, reflection[0]);
                        for (unsigned k = 0; k < 3; ++k) d->SetSamplerState(pixel.sampler, kinds[k], D3DTADDRESS_CLAMP);
                        d->SetSamplerState(pixel.sampler, D3DSAMP_SRGBTEXTURE, FALSE);
                        return;
                    }
                    if (image) { image->Release(); image = nullptr; }
                }
            }
        }
        if (!active) return; // Not drawn (unusable()).
        // The environment cube once it is rendered from its anchor, with both
        // programs' variants: the world-fixed reflection. Otherwise reflection off
        // (the neutral cube through the same variants, else the neutral image under
        // the engine's programs): never the engine's own image, which follows the head.
        pixel = probePixelOf(d, enginePixelShader);
        IDirect3DCubeTexture9 *environment = env_probe::cube(d);
        const bool variants = vertex != shaderProbe.end() && vertex->second.variant && pixel.variant;
        // The cube's anchor in the water's model space (its sphere is centred there);
        // for the neutral cube any finite point does: the viewer.
        float anchorModel[4]{view[0], view[1], view[2], 1};
        bool placed = false;
        if (environment && turned && engineAdjusted && variants) {
            float anchorWorld[3], at[3]{};
            M4 inv, model, modelInverse;
            placed = env_probe::anchor(anchorWorld) && invert(multiply(m4(engineAdjusted, 4), m4(engineView, 3)), inv) &&
                     invert(model = multiply(inv, m4(wvp, 4)), modelInverse);
            for (unsigned r = 0; r < 3 && placed; ++r) {
                const double v = modelInverse[4 * r] * anchorWorld[0] + modelInverse[4 * r + 1] * anchorWorld[1] +
                                 modelInverse[4 * r + 2] * anchorWorld[2] + modelInverse[4 * r + 3];
                placed = std::isfinite(v);
                at[r] = float(v);
            }
            if (placed) std::copy(std::begin(at), std::end(at), anchorModel);
        }
        unsigned why = (environment ? 0u : reason::NoCube) | (turned ? 0u : reason::NoRotation) | (labWaterUnpatched() ? reason::Lab : 0u) |
            (vertex != shaderProbe.end() && vertex->second.variant ? 0u : reason::NoVariant) | (engineAdjusted ? 0u : reason::NoCamera) |
            (pixel.variant ? 0u : reason::NoPixelVariant);
        if (!placed && !(why & reason::NotWorld)) why |= reason::NoAnchor;
        {
            // Lab (SS2VR_LAB_WATER_TRACE=1): every water draw of a few stereo passes in the level.
            static const bool every = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_WATER_TRACE", v, 2) == 1 && v[0] == L'1'; }();
            if (every && turned && engineAdjusted) labWaterPlace(d, wvp);
            if (every && labPassCount > 900 && labWaterTraced < 60) {
                ++labWaterTraced;
                DWORD cull = 0, zfunc = 0, blend = 0;
                d->GetRenderState(D3DRS_CULLMODE, &cull); d->GetRenderState(D3DRS_ZFUNC, &zfunc); d->GetRenderState(D3DRS_ALPHABLENDENABLE, &blend);
                log("Lab water draw pass=%u indexed=%d primitive=%u vs=%p ps=%08x reasons=%x cull=%lu zfunc=%lu blend=%lu probeVariant=%d", labPassCount,
                    int(currentIndexed), unsigned(currentPrimitive),
                    static_cast<void *>(engineShader), enginePixelShader ? pixelInfo(enginePixelShader).hash : 0u, why, cull, zfunc, blend,
                    int(vertex != shaderProbe.end() && vertex->second.variant));
            }
        }
        auto chosen = ss2vr::water::reflectionFor(why);
        if (chosen == ss2vr::water::Reflection::Engine) { traceWaterReflection("in the pass", chosen, why, 0); return; } // Lab only.
        if (chosen == ss2vr::water::Reflection::NeutralCube && !(environment = env_probe::neutralCube(d)))
            chosen = ss2vr::water::Reflection::NeutralImage;
        if (chosen != ss2vr::water::Reflection::NeutralImage && FAILED(d->GetTexture(pixel.sampler, &image))) {
            image = nullptr;
            chosen = ss2vr::water::Reflection::NeutralImage;
        }
        if (chosen == ss2vr::water::Reflection::NeutralImage) { neutralImage(why); return; }
        traceWaterReflection("in the pass", chosen, why, 1u << pixel.sampler);
        if (!turned) { // The neutral cube is the same in every direction: any rotation does.
            const float identity[12]{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
            std::copy(std::begin(identity), std::end(identity), rows);
        }
        const D3DSAMPLERSTATETYPE kinds[4]{D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_ADDRESSW, D3DSAMP_SRGBTEXTURE};
        for (unsigned k = 0; k < 4; ++k) d->GetSamplerState(pixel.sampler, kinds[k], &sampling[k]);
        cube = true;
        d->SetVertexShaderConstantF(WaterConstant + 2, rows, 3);
        anchored = SUCCEEDED(d->GetVertexShaderConstantF(CubeAnchorConstant, savedAnchor, 1));
        d->SetVertexShaderConstantF(CubeAnchorConstant, anchorModel, 1);
        // Per pixel when both programs have it: the water's normal (its mesh is flat
        // at model y = 0, so the model's up turned into the world) and the sphere.
        const bool perPixel = vertex->second.perPixel && pixel.perPixel &&
            SUCCEEDED(d->GetPixelShaderConstantF(PerPixelConstant, savedPixel, 3));
        if (perPixel) {
            const float up[3]{rows[1], rows[5], rows[9]};
            const float length = std::sqrt(up[0] * up[0] + up[1] * up[1] + up[2] * up[2]);
            const float radius = env_probe::radius();
            // The fresnel term per pixel: the program's factors (x, edge-on value y),
            // scaled by 1/y (the vertex program left y in its alpha); 0, 1 when it kept its own.
            float factors[4]{0, 1, 0, 0}, fresnel[2]{0, 1};
            if (vertex->second.fresnel >= 0 && SUCCEEDED(d->GetVertexShaderConstantF(UINT(vertex->second.fresnel), factors, 1)) &&
                std::isfinite(factors[0]) && std::isfinite(factors[1]) && std::fabs(factors[1]) > 1e-3f)
                fresnel[0] = factors[0] / factors[1];
            const float c[12]{up[0] / length, up[1] / length, up[2] / length, 0, .9f * radius, 1, radius * radius, 0,
                              fresnel[0], fresnel[1], 0, 0};
            d->SetPixelShaderConstantF(PerPixelConstant, c, 3);
            pixelSaved = true;
            static float traced = -1e9f;
            if (traced != factors[0]) { traced = factors[0]; log("Single pass water fresnel per pixel: constant c%d = %.3f, %.3f", vertex->second.fresnel, factors[0], factors[1]); }
        }
        oSetVertexShader(d, perPixel ? vertex->second.perPixel : vertex->second.variant);
        oSetPixelShader(d, perPixel ? pixel.perPixel : pixel.variant);
        appliedPixelShader = perPixel ? pixel.perPixel : pixel.variant;
        {
            static int traced = -1;
            if (traced != int(perPixel)) { traced = int(perPixel); log("Single pass water reflection found per %s", perPixel ? "pixel" : "vertex"); }
        }
        d->SetTexture(pixel.sampler, environment);
        for (unsigned k = 0; k < 3; ++k) d->SetSamplerState(pixel.sampler, kinds[k], D3DTADDRESS_CLAMP);
        d->SetSamplerState(pixel.sampler, D3DSAMP_SRGBTEXTURE, FALSE);
    }
    void eye(unsigned i) noexcept {
        if (!active) return;
        const unsigned e = i & 1;
        const float c[8]{view[0] + (eyes ? offset[e][0] : 0.f), view[1] + (eyes ? offset[e][1] : 0.f),
                         view[2] + (eyes ? offset[e][2] : 0.f), 0, water::DomeScale, 1,
                         mirrored ? mirrorDistance : proxy * proxy, .9f * proxy};
        d->SetVertexShaderConstantF(WaterConstant, c, 2);
        if (mirrored) { // That eye's own mirror camera and image.
            d->SetVertexShaderConstantF(MirrorConstant, toMirror[e], 4);
            d->SetTexture(pixel.sampler, reflection[e]);
        }
    }
    // A water draw whose constants could not be read: its stereo variant would
    // look the reflection up from whatever c30.. hold, so it is not drawn.
    bool unusable() const noexcept { return waterDraw() && !active; }
    ~WaterConstantsScope() {
        if (cube) {
            const D3DSAMPLERSTATETYPE kinds[4]{D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV, D3DSAMP_ADDRESSW, D3DSAMP_SRGBTEXTURE};
            for (unsigned k = 0; k < 4; ++k) d->SetSamplerState(pixel.sampler, kinds[k], sampling[k]);
            d->SetTexture(pixel.sampler, image);
            if (mirrored) d->SetVertexShaderConstantF(MirrorConstant, savedMirror, 4);
            if (anchored) d->SetVertexShaderConstantF(CubeAnchorConstant, savedAnchor, 1);
            if (pixelSaved) d->SetPixelShaderConstantF(PerPixelConstant, savedPixel, 3);
            oSetVertexShader(d, variantOf(d, engineShader));
            oSetPixelShader(d, enginePixelShader);
            appliedPixelShader = enginePixelShader;
        }
        if (image) image->Release();
        neutral.restore(d);
        if (active) d->SetVertexShaderConstantF(WaterConstant, saved, 5);
    }
};
template<class Call> HRESULT perHalf(IDirect3DDevice9 *d, Call call, bool stereo, bool shifted = false) noexcept;
template<class Call> HRESULT issueHalves(IDirect3DDevice9 *d, Call call, bool instancing) noexcept;
// Issues a draw for both halves, then puts the engine's viewport, scissor and
// bindings back: nothing outside the pass's own draws (the engine's
// render-to-texture work, the bridge's draws, state read back) sees the state
// applied for the halves.
template<class Call> HRESULT bothHalves(IDirect3DDevice9 *d, Call call, bool instancing = true) noexcept {
    const HRESULT hr = issueHalves(d, call, instancing);
    if (!lazyState) perHalfState(d);
    return hr;
}
template<class Call> HRESULT issueHalves(IDirect3DDevice9 *d, Call call, bool instancing) noexcept {
    static const uint32_t lockHash = [] { wchar_t v[16]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_SP_SCREENLOCK", v, 16) ? uint32_t(wcstoul(v, nullptr, 16)) : 0u; }();
    screenLocked = engineScreenLock || (lockHash && enginePixelShader && pixelInfo(enginePixelShader).hash == lockHash);
    if (screenLocked) ++stats.screenLocked;
    // Lab (SS2VR_LAB_SP_SKIP=1): the allowed pixel programs (0 = fixed function)
    // are not drawn at all; with the region sweep this finds a program by its effect.
    static const bool labSkip = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_SP_SKIP", v, 2) == 1 && v[0] == L'1'; }();
    {
        // Lab (SS2VR_LAB_SP_SKIPPS=hash[,hash...]): those pixel programs are never drawn in the stereo pass.
        static const std::wstring skipList = [] { wchar_t v[128]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_SP_SKIPPS", v, 128) ? std::wstring(v) : std::wstring(); }();
        if (!skipList.empty() && enginePixelShader) {
            wchar_t hex[16];
            std::swprintf(hex, 16, L"%08x", pixelInfo(enginePixelShader).hash);
            if (skipList.find(hex) != std::wstring::npos) return D3D_OK;
        }
    }
    if (labSkip) {
        const uint32_t hash = enginePixelShader ? pixelInfo(enginePixelShader).hash : 0u;
        if (std::find(labPixelSeen.begin(), labPixelSeen.end(), hash) == labPixelSeen.end() && labPixelSeen.size() < 64)
            labPixelSeen.push_back(hash);
        if (labPixelRestrict && std::find(labPixelAllowed.begin(), labPixelAllowed.end(), hash) != labPixelAllowed.end())
            return D3D_OK;
    }
    {
        // Lab (SS2VR_LAB_WATER_SKIP=1): water draws are left out, to find water by difference.
        static const bool skipWater = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_WATER_SKIP", v, 2) == 1 && v[0] == L'1'; }();
        static unsigned waterDraws = 0, waterLogged = 0;
        const bool water = waterDraw();
        if (water && waterDraws++ % 600 == 0 && waterLogged < 16) { // Bounded: water is drawn every frame.
            ++waterLogged;
            log("Single pass water draw %u stereo=%u", waterDraws, unsigned(stereoBound()));
        }
        if (skipWater && water) return D3D_OK;
        // Lab (SS2VR_LAB_WATER_DUMP=1): the first draws of each water program
        // pair: both programs' bytecode, their constants and the bound textures.
        static const bool dumpWater = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_WATER_DUMP", v, 2) == 1 && v[0] == L'1'; }();
        static unsigned probes = 0;
        if (dumpWater && water && waterDraws % 300 == 1 && probes < 60 && engineView) {
            ++probes;
            float c4[4]{};
            d->GetVertexShaderConstantF(4, c4, 1);
            const float *v = engineView;
            const float cam[3]{-(v[0] * v[3] + v[4] * v[7] + v[8] * v[11]), -(v[1] * v[3] + v[5] * v[7] + v[9] * v[11]),
                               -(v[2] * v[3] + v[6] * v[7] + v[10] * v[11])};
            log("Lab water probe eye=%.2f,%.2f,%.2f c4=%.2f,%.2f,%.2f origin=%.2f,%.2f,%.2f", cam[0], cam[1], cam[2], c4[0], c4[1], c4[2],
                cam[0] - c4[0], cam[1] - c4[1], cam[2] - c4[2]);
        }
        static std::vector<std::pair<void *, void *>> dumped;
        if (dumpWater && water && dumped.size() < 6 &&
            std::find(dumped.begin(), dumped.end(), std::pair<void *, void *>{engineShader, enginePixelShader}) == dumped.end()) {
            dumped.push_back({engineShader, enginePixelShader});
            const auto hex = [](const char *what, const void *object, auto *shader) {
                UINT size = 0;
                if (!shader || FAILED(shader->GetFunction(nullptr, &size)) || !size || size > 16384) return;
                std::vector<uint8_t> bytes(size);
                if (FAILED(shader->GetFunction(bytes.data(), &size))) return;
                for (UINT at = 0; at < size; at += 256) {
                    char line[600]; int k = 0;
                    for (UINT b = at; b < std::min(size, at + 256); ++b) k += std::snprintf(line + k, sizeof(line) - k, "%02x", bytes[b]);
                    log("Lab water %s %p bytes=%u at=%u %s", what, object, size, at, line);
                }
            };
            hex("vs", engineShader, engineShader);
            hex("ps", enginePixelShader, enginePixelShader);
            {
                // The first vertices' positions, in model and world space (planar water?).
                IDirect3DVertexBuffer9 *vb = nullptr; UINT offset = 0, stride = 0;
                IDirect3DVertexDeclaration9 *decl = nullptr;
                D3DVERTEXELEMENT9 elements[MAXD3DDECLLENGTH + 1]{}; UINT count = 0;
                int positionOffset = -1, positionType = -1;
                if (SUCCEEDED(d->GetVertexDeclaration(&decl)) && decl && SUCCEEDED(decl->GetDeclaration(nullptr, &count)) &&
                    count <= MAXD3DDECLLENGTH + 1 && SUCCEEDED(decl->GetDeclaration(elements, &count)))
                    for (UINT e = 0; e < count && elements[e].Stream != 0xff; ++e)
                        if (elements[e].Usage == D3DDECLUSAGE_POSITION && elements[e].Stream == 0) { positionOffset = elements[e].Offset; positionType = elements[e].Type; }
                if (decl) decl->Release();
                D3DVERTEXBUFFER_DESC desc{};
                if (SUCCEEDED(d->GetStreamSource(0, &vb, &offset, &stride)) && vb && SUCCEEDED(vb->GetDesc(&desc))) {
                    log("Lab water vb pool=%u usage=%lx size=%u stride=%u offset=%u position=%d type=%d", unsigned(desc.Pool),
                        desc.Usage, desc.Size, stride, offset, positionOffset, positionType);
                    void *data = nullptr;
                    const auto vertex = shaderProbe.find(engineShader);
                    float wvp[16]{};
                    const bool haveWvp = vertex != shaderProbe.end() && SUCCEEDED(d->GetVertexShaderConstantF(vertex->second.clipMatrix, wvp, 4));
                    M4 model{};
                    bool haveModel = false;
                    if (haveWvp && engineAdjusted) {
                        M4 apv = multiply(m4(engineAdjusted, 4), m4(engineView, 3)), inv;
                        if (invert(apv, inv)) { model = multiply(inv, m4(wvp, 4)); haveModel = true; }
                    }
                    if (positionOffset < 0 && stride == 12) { positionOffset = 0; positionType = D3DDECLTYPE_FLOAT3; } // Positions only.
                    if (positionOffset >= 0 && positionType == D3DDECLTYPE_FLOAT3 && stride &&
                        SUCCEEDED(vb->Lock(0, 0, &data, D3DLOCK_READONLY)) && data) {
                        const UINT total = (desc.Size - offset) / stride;
                        for (UINT k = 0; k < 8 && total; ++k) {
                            const UINT at = k * (total - 1) / 7;
                            float p3[3];
                            std::memcpy(p3, static_cast<const uint8_t *>(data) + offset + at * stride + positionOffset, sizeof p3);
                            double w[3]{};
                            if (haveModel) for (unsigned r = 0; r < 3; ++r) w[r] = model[4*r]*p3[0] + model[4*r+1]*p3[1] + model[4*r+2]*p3[2] + model[4*r+3];
                            log("Lab water vertex %u model=%.3f,%.3f,%.3f world=%.3f,%.3f,%.3f", k, p3[0], p3[1], p3[2], w[0], w[1], w[2]);
                        }
                        vb->Unlock();
                    } else log("Lab water vb not readable");
                    if (haveModel) log("Lab water model row0 %.4f %.4f %.4f %.4f row1 %.4f %.4f %.4f %.4f row2 %.4f %.4f %.4f %.4f row3 %.4f %.4f %.4f %.4f",
                        model[0], model[1], model[2], model[3], model[4], model[5], model[6], model[7], model[8], model[9], model[10], model[11],
                        model[12], model[13], model[14], model[15]);
                }
                if (vb) vb->Release();
            }
            float vc[16 * 4]{}, pc[8 * 4]{};
            d->GetVertexShaderConstantF(0, vc, 16);
            d->GetPixelShaderConstantF(0, pc, 8);
            for (unsigned r = 0; r < 16; ++r) log("Lab water vc%u %.4f %.4f %.4f %.4f", r, vc[4*r], vc[4*r+1], vc[4*r+2], vc[4*r+3]);
            for (unsigned r = 0; r < 8; ++r) log("Lab water pc%u %.4f %.4f %.4f %.4f", r, pc[4*r], pc[4*r+1], pc[4*r+2], pc[4*r+3]);
            if (engineView) log("Lab water view %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f | %.4f %.4f %.4f %.4f", engineView[0], engineView[1],
                engineView[2], engineView[3], engineView[4], engineView[5], engineView[6], engineView[7], engineView[8], engineView[9],
                engineView[10], engineView[11]);
            for (DWORD stage = 0; stage < 8; ++stage) {
                IDirect3DBaseTexture9 *t = nullptr;
                if (FAILED(d->GetTexture(stage, &t)) || !t) continue;
                D3DSURFACE_DESC desc{};
                const auto type = t->GetType();
                if (type == D3DRTYPE_TEXTURE) static_cast<IDirect3DTexture9 *>(t)->GetLevelDesc(0, &desc);
                else if (type == D3DRTYPE_CUBETEXTURE) static_cast<IDirect3DCubeTexture9 *>(t)->GetLevelDesc(0, &desc);
                DWORD addressU = 0, addressV = 0, minFilter = 0, flags = 0, transform = 0;
                d->GetSamplerState(stage, D3DSAMP_ADDRESSU, &addressU); d->GetSamplerState(stage, D3DSAMP_ADDRESSV, &addressV);
                d->GetSamplerState(stage, D3DSAMP_MINFILTER, &minFilter);
                d->GetTextureStageState(stage, D3DTSS_TEXTURETRANSFORMFLAGS, &flags);
                d->GetTextureStageState(stage, D3DTSS_TEXCOORDINDEX, &transform);
                log("Lab water texture stage=%lu %p type=%d %ux%u format=%d usage=%lx pool=%d levels=%lu address=%lu,%lu filter=%lu ttf=%lu tci=%lx",
                    stage, static_cast<void *>(t), int(type), desc.Width, desc.Height, int(desc.Format), desc.Usage, int(desc.Pool),
                    t->GetLevelCount(), addressU, addressV, minFilter, flags, transform);
                t->Release();
            }
            IDirect3DSurface9 *rt = nullptr;
            if (SUCCEEDED(d->GetRenderTarget(0, &rt)) && rt) {
                D3DSURFACE_DESC desc{}; rt->GetDesc(&desc);
                log("Lab water target %p %ux%u viewport=%lu,%lu %lux%lu", static_cast<void *>(rt), desc.Width, desc.Height,
                    engineViewport.X, engineViewport.Y, engineViewport.Width, engineViewport.Height);
                rt->Release();
            }
        }
    }
    const bool stereo = stereoBound();
    if (stereo && !writeRecords(d)) { perHalfState(d); return call(false); }
    HRESULT result = D3D_OK;
    if (labMirrorMode() == 2) {
        result = perHalf(d, call, stereo, true);
        onMirror(d, [&] {
            bool wide = stereo;
            if (wide && enginePixelShader) {
                const uint32_t hash = pixelInfo(enginePixelShader).hash;
                if (std::find(labPixelSeen.begin(), labPixelSeen.end(), hash) == labPixelSeen.end() && labPixelSeen.size() < 64)
                    labPixelSeen.push_back(hash);
                wide = !labPixelRestrict || std::find(labPixelAllowed.begin(), labPixelAllowed.end(), hash) != labPixelAllowed.end();
            }
            perHalf(d, call, stereo, !wide);
        });
        return result;
    }
    if (labMirror()) {
        result = perHalf(d, call, stereo);
        onMirror(d, [&] {
            HRESULT ignored = D3D_OK;
            if (!(stereo && instancing && !shaderReflectionView.count(engineShader) && !grabBound(d) && instanced(d, call, ignored))) perHalf(d, call, stereo);
        });
        return result;
    }
    // Programs whose view position is set per eye (ReflectionViewScope) need the per-eye draws.
    // So does any water program (its reflection image is replaced around its draw, WaterConstantsScope).
    if (stereo && instancing && !instancingSuspended && !eyePixelCount && !waterDraw() && waterSetOf(engineShader) < 0 &&
        !shaderReflectionView.count(engineShader) &&
        !grabBound(d) && instanced(d, call, result)) return result;
    return perHalf(d, call, stereo);
}
template<class Call> HRESULT perHalf(IDirect3DDevice9 *d, Call call, bool stereo, bool shifted) noexcept {
    // Lab (SS2VR_LAB_WATER_HIDE=1): water is not drawn, to find it in a capture.
    static const bool waterHidden = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_WATER_HIDE", v, 2) == 1 && v[0] == L'1'; }();
    if (stereo && waterHidden && waterDraw()) return D3D_OK;
    static const bool wideOff = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_SP_WIDEHALF", v, 2) == 1 && v[0] == L'0'; }();
    static const bool wideBisect = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_SP_WIDEBISECT", v, 2) == 1 && v[0] == L'1'; }();
    if (wideBisect && stereo && !shifted && enginePixelShader) {
        const uint32_t hash = pixelInfo(enginePixelShader).hash;
        if (std::find(labPixelSeen.begin(), labPixelSeen.end(), hash) == labPixelSeen.end() && labPixelSeen.size() < 64) labPixelSeen.push_back(hash);
        if (labPixelRestrict && std::find(labPixelAllowed.begin(), labPixelAllowed.end(), hash) == labPixelAllowed.end()) shifted = true;
    }
    // Region path: the whole target as the viewport, each region's mapping in its
    // record and the region (with the engine viewport and scissor mapped into it)
    // as the scissor. In the plain wide layout full-eye draws then match
    // instanced draws bit for bit (multi-pass surfaces mix both).
    if (stereo && ((!wideOff && !shifted) || !wideLayout)) {
        if (appliedInstances) { d->SetStreamSourceFreq(0, 1); appliedInstances = false; }
        if (appliedPixelShader != enginePixelShader) { oSetPixelShader(d, enginePixelShader); appliedPixelShader = enginePixelShader; }
        applyWide(d);
        forceScissor(d, true);
        const D3DVIEWPORT9 &v = engineViewport;
        RECT clip{LONG(v.X), LONG(v.Y), LONG(v.X + v.Width), LONG(v.Y + v.Height)};
        if (scissorEnabled) {
            clip.left = std::max(clip.left, engineScissor.left); clip.top = std::max(clip.top, engineScissor.top);
            clip.right = std::min(clip.right, engineScissor.right); clip.bottom = std::min(clip.bottom, engineScissor.bottom);
        }
        {
            static const uint32_t logHash = [] { wchar_t v[16]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_SP_LOGDRAW", v, 16) ? uint32_t(wcstoul(v, nullptr, 16)) : 0u; }();
            static unsigned logged = 0;
            // SS2VR_LAB_SP_LOGDRAW_AFTER=<passes>: only draws after that many stereo passes (in the level).
            static const unsigned after = [] { wchar_t v[16]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_SP_LOGDRAW_AFTER", v, 16) ? unsigned(wcstoul(v, nullptr, 10)) : 0u; }();
            if (logHash && labPassCount >= after && enginePixelShader && pixelInfo(enginePixelShader).hash == logHash && logged < 3) {
                ++logged;
                DWORD blend = 0, src = 0, dst = 0, z = 0, cull = 0, fog = 0, alphaRef = 0, alphaTest = 0;
                d->GetRenderState(D3DRS_ALPHABLENDENABLE, &blend); d->GetRenderState(D3DRS_SRCBLEND, &src); d->GetRenderState(D3DRS_DESTBLEND, &dst);
                d->GetRenderState(D3DRS_ZENABLE, &z); d->GetRenderState(D3DRS_CULLMODE, &cull); d->GetRenderState(D3DRS_FOGENABLE, &fog);
                d->GetRenderState(D3DRS_ALPHATESTENABLE, &alphaTest); d->GetRenderState(D3DRS_ALPHAREF, &alphaRef);
                float c[16]{}; d->GetVertexShaderConstantF(0, c, 4);
                log("Single pass lab draw ps=%08x prim=%u planes=%lx scissor=%u vp=%lu,%lu %lux%lu z=%.2f-%.2f ortho=%u blend=%lu %lu/%lu z=%lu cull=%lu fog=%lu atest=%lu/%lu view0=%u c0=%.3f,%.3f,%.3f,%.3f c1=%.3f,%.3f,%.3f,%.3f",
                    logHash, unsigned(currentPrimitive), clipPlanes, unsigned(scissorEnabled), v.X, v.Y, v.Width, v.Height, v.MinZ, v.MaxZ,
                    unsigned(recordsOrtho), blend, src, dst, z, cull, fog, alphaTest, alphaRef,
                    unsigned(engineView[3] == 0 && engineView[7] == 0 && engineView[11] == 0), c[0], c[1], c[2], c[3], c[4], c[5], c[6], c[7]);
                // Heuristic stack scan (no frame pointers): dwords pointing into engine modules.
                char line[1400]; size_t at = 0; unsigned found = 0;
                const auto *sp = reinterpret_cast<const uintptr_t *>(&found);
                const auto *tib = reinterpret_cast<const NT_TIB *>(NtCurrentTeb());
                const auto *top = static_cast<const uintptr_t *>(tib->StackBase);
                for (const uintptr_t *w = sp; w + 1 <= top && found < 28 && at < sizeof(line) - 64; ++w) {
                    const uintptr_t value = *w;
                    HMODULE m = nullptr;
                    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                            reinterpret_cast<LPCWSTR>(value), &m) || !m) continue;
                    const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(m);
                    const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(reinterpret_cast<const uint8_t *>(m) + dos->e_lfanew);
                    const uintptr_t start = reinterpret_cast<uintptr_t>(m);
                    if (value < start + 0x1000 || value >= start + nt->OptionalHeader.SizeOfImage) continue;
                    wchar_t name[MAX_PATH]{}; GetModuleFileNameW(m, name, MAX_PATH);
                    const wchar_t *base = wcsrchr(name, L'\\'); base = base ? base + 1 : name;
                    if (!_wcsicmp(base, L"d3d9.dll") || !wcsstr(name, L"Bin")) continue;
                    ++found;
                    at += size_t(std::snprintf(line + at, sizeof(line) - at, " %.4ls+%lx", base,
                        static_cast<unsigned long>(value - reinterpret_cast<uintptr_t>(m))));
                }
                log("Single pass lab draw stack:%s", line);
                float k[96]{}; d->GetVertexShaderConstantF(0, k, 24);
                for (unsigned r = 0; r < 24; r += 4)
                    log("Single pass lab draw c%u..: %.4f,%.4f,%.4f,%.4f | %.4f,%.4f,%.4f,%.4f | %.4f,%.4f,%.4f,%.4f | %.4f,%.4f,%.4f,%.4f", r,
                        k[4*r],k[4*r+1],k[4*r+2],k[4*r+3],k[4*r+4],k[4*r+5],k[4*r+6],k[4*r+7],k[4*r+8],k[4*r+9],k[4*r+10],k[4*r+11],k[4*r+12],k[4*r+13],k[4*r+14],k[4*r+15]);
                log("Single pass lab draw vs=%p adjusted=%.4f,%.4f,%.4f,%.4f / %.4f,%.4f,%.4f,%.4f", static_cast<void *>(engineShader),
                    engineAdjusted[0], engineAdjusted[1], engineAdjusted[2], engineAdjusted[3], engineAdjusted[4], engineAdjusted[5], engineAdjusted[6], engineAdjusted[7]);
                for (DWORD i = 0; i < 6; ++i)
                    if (clipPlanes & (1u << i))
                        log("Single pass lab draw plane %lu = %.4f,%.4f,%.4f,%.4f", i, enginePlanes[i][0], enginePlanes[i][1], enginePlanes[i][2], enginePlanes[i][3]);
            }
        }
        HRESULT hr = D3D_OK;
        WaterConstantsScope waterScope(d, stereo);
        if (stereo && waterScope.unusable()) return D3D_OK;
        ReflectionViewScope reflectionView(d, stereo);
        GrabTwinScope grabs(d, stereo);
        const bool partial = scissorEnabled && (clip.left > LONG(v.X) || clip.top > LONG(v.Y) ||
                                                clip.right < LONG(v.X + v.Width) || clip.bottom < LONG(v.Y + v.Height));
        const RECT eyeClipRect[2]{partial ? eyeScissor(0, clip) : clip, partial ? eyeScissor(1, clip) : clip};
        if (partial) ++stats.scissors;
        for (unsigned j = 0; j < layout.count; ++j) {
            const RECT &c = eyeClipRect[layout.region[j].eye ? 1 : 0];
            const RECT r = regionRect(layout.region[j], c.left, c.top, c.right, c.bottom);
            if (r.right <= r.left || r.bottom <= r.top) continue;
            applyScissor(d, r);
            applyPlanes(d, int(2 + j));
            waterScope.eye(layout.region[j].eye);
            reflectionView.apply(layout.region[j].eye);
            grabs.eye(layout.region[j].eye);
            if (eyePixelCount) d->SetPixelShaderConstantF(eyePixelStart, eyePixel[layout.region[j].eye], eyePixelCount);
            d->SetStreamSource(15, ring, regionOffset + j * RecordBytes, RecordBytes);
            const HRESULT one = call(false);
            if (SUCCEEDED(hr)) hr = one;
        }
        return hr;
    }
    // Shifted path (programs without a stereo variant, lab): the engine viewport
    // placed in each eye's full view region; inset regions are skipped.
    perHalfState(d);
    if (!stereo) ++stats.unpatched;
    HRESULT hr = D3D_OK;
    const D3DVIEWPORT9 &v = engineViewport;
    WaterConstantsScope waterScope(d, stereo);
    if (stereo && waterScope.unusable()) return D3D_OK;
    ReflectionViewScope reflectionView(d, stereo);
    GrabTwinScope grabs(d, stereo);
    for (unsigned j = 0; j < layout.count; ++j) {
        const Region &g = layout.region[j];
        if (!g.scaled) continue;
        waterScope.eye(g.eye);
        reflectionView.apply(g.eye);
        grabs.eye(g.eye);
        const RECT r = regionRect(g, LONG(v.X), LONG(v.Y), LONG(v.X + v.Width), LONG(v.Y + v.Height));
        if (r.right <= r.left || r.bottom <= r.top) continue;
        D3DVIEWPORT9 placed{DWORD(r.left), DWORD(r.top), DWORD(r.right - r.left), DWORD(r.bottom - r.top), v.MinZ, v.MaxZ};
        oSetViewport(d, &placed);
        if (scissorEnabled) {
            const RECT e = stereo ? eyeScissor(g.eye, engineScissor) : engineScissor;
            if (stereo && g.eye == 0) ++stats.scissors;
            const RECT s = regionRect(g, e.left, e.top, e.right, e.bottom);
            oSetScissor(d, &s);
        }
        if (stereo) { d->SetStreamSource(15, ring, eyeOffset[g.eye], RecordBytes); applyPlanes(d, int(g.eye)); }
        if (eyePixelCount) d->SetPixelShaderConstantF(eyePixelStart, eyePixel[g.eye], eyePixelCount);
        const HRESULT one = call(false);
        if (SUCCEEDED(hr)) hr = one;
    }
    oSetViewport(d, &engineViewport);
    if (scissorEnabled) oSetScissor(d, &engineScissor);
    scissorApplied = false;
    return hr;
}
} // namespace

bool install(IDirect3DDevice9 *d, const Originals &o) noexcept {
    bridge = o;
    if (hooked || hookFailed) return hooked;
    auto v = *reinterpret_cast<void ***>(d);
    hooked = hook(v[92], reinterpret_cast<void *>(hSetVertexShader), oSetVertexShader) &&
             hook(v[87], reinterpret_cast<void *>(hSetDeclaration), oSetDeclaration) &&
             hook(v[89], reinterpret_cast<void *>(hSetFvf), oSetFvf) &&
             hook(v[47], reinterpret_cast<void *>(hSetViewport), oSetViewport) &&
             hook(v[75], reinterpret_cast<void *>(hSetScissor), oSetScissor) &&
             hook(v[48], reinterpret_cast<void *>(hGetViewport), oGetViewport) &&
             hook(v[50], reinterpret_cast<void *>(hSetClipPlane), oSetClipPlane) &&
             hook(v[51], reinterpret_cast<void *>(hGetClipPlane), oGetClipPlane) &&
             hook(v[76], reinterpret_cast<void *>(hGetScissor), oGetScissor) &&
             hook(v[58], reinterpret_cast<void *>(hGetRenderState), oGetRenderState) &&
             hook(v[93], reinterpret_cast<void *>(hGetVertexShader), oGetVertexShader) &&
             hook(v[88], reinterpret_cast<void *>(hGetDeclaration), oGetDeclaration) &&
             hook(v[108], reinterpret_cast<void *>(hGetPixelShader), oGetPixelShader) &&
             hook(v[57], reinterpret_cast<void *>(hSetRenderState), oSetRenderState) &&
             hook(v[107], reinterpret_cast<void *>(hSetPixelShader), oSetPixelShader) &&
             bridge.draw && bridge.drawIndexed && bridge.drawUp && bridge.drawIndexedUp && bridge.clear;
    hookFailed = !hooked;
    // Current bindings, in case the engine bound them before the hooks existed.
    d->GetVertexShader(&engineShader); if (engineShader) engineShader->Release();
    d->GetVertexDeclaration(&engineDeclaration); if (engineDeclaration) engineDeclaration->Release();
    d->GetPixelShader(&enginePixelShader); if (enginePixelShader) enginePixelShader->Release();
    d->GetViewport(&engineViewport); d->GetScissorRect(&engineScissor);
    DWORD scissor = 0; d->GetRenderState(D3DRS_SCISSORTESTENABLE, &scissor); scissorEnabled = scissor != 0;
    d->GetRenderState(D3DRS_COLORWRITEENABLE, &colorWrites);
    DWORD planes = 0; d->GetRenderState(D3DRS_CLIPPLANEENABLE, &planes); clipPlanes = planes & 0x3f;
    for (DWORD i = 0; i < 6; ++i) d->GetClipPlane(i, enginePlanes[i]);
    log("Single pass hooks installed=%u", unsigned(hooked));
    return hooked;
}
bool installed() noexcept { return hooked; }
void setInstancing(bool enabled) noexcept { instancingEnabled = enabled; }
uint64_t totalDraws() noexcept { return drawTotal; }
void setLazyState(bool enabled) noexcept { lazyState = enabled; }
void setScreenLocked(bool locked) noexcept { engineScreenLock = locked; }
void setMainView(const float *v) noexcept {
    if (!v) return;
    mainCamera[0] = -(v[0] * v[3] + v[4] * v[7] + v[8] * v[11]);
    mainCamera[1] = -(v[1] * v[3] + v[5] * v[7] + v[9] * v[11]);
    mainCamera[2] = -(v[2] * v[3] + v[6] * v[7] + v[10] * v[11]);
    mainCameraValid = std::isfinite(mainCamera[0] + mainCamera[1] + mainCamera[2]);
}
IDirect3DSurface9 *grabTwin(IDirect3DDevice9 *d, IDirect3DSurface9 *target) noexcept { return grabTwinSurface(d, target); }
void grabCopied(IDirect3DSurface9 *target, bool twinFilled, long w, long h) noexcept {
    GrabTwin *g = grabOf(target);
    if (!g) return;
    static unsigned traced = 0;
    if (g->current != twinFilled && traced < 12 && ++traced)
        log("Screen grab %p right-eye image %s (copy of %ldx%ld)", static_cast<void *>(g->texture), twinFilled ? "current" : "out of date", w, h);
    g->current = twinFilled;
    g->used = ++grabClock;
}
static void releaseWaterGrabLists() noexcept;
void releaseDeviceResources() noexcept {
    releaseGrabTwins();
    releaseWaterGrabLists();
    // D3DPOOL_DEFAULT resources must be gone before IDirect3DDevice9::Reset; all
    // are recreated on first use.
    for (IUnknown **r : {reinterpret_cast<IUnknown **>(&ring), reinterpret_cast<IUnknown **>(&identityIndices),
                         reinterpret_cast<IUnknown **>(&mirrorColor), reinterpret_cast<IUnknown **>(&mirrorDepth)})
        if (*r) { (*r)->Release(); *r = nullptr; }
    ringNext = 0;
}
void setEngineMatrices(const float *adjusted, const float *projection, const float *view) noexcept {
    engineAdjusted = adjusted; engineProjection = projection; engineView = view;
}
bool waterBound() noexcept { return waterDraw(); }
static NeutralImages outsideNeutral;
bool neutralWaterBegin(IDirect3DDevice9 *d) noexcept {
    if (!d || outsideNeutral.count || labWaterUnpatched()) return false;
    // Without the pass's hooks ([Render] SinglePass=0) the engine's programs are not tracked.
    IDirect3DVertexShader9 *vs = engineShader;
    if (!hooked && FAILED(d->GetVertexShader(&vs))) vs = nullptr;
    const int set = waterSetOf(vs);
    if (!hooked && vs) vs->Release();
    // The pass, the mirror pass and the cube faces handle (or leave out) their own water.
    if (set < 0 || drawing(d) || water_mirror::drawing(d) || env_probe::facePass(d)) return false;
    IDirect3DPixelShader9 *ps = enginePixelShader;
    if (!hooked && FAILED(d->GetPixelShader(&ps))) ps = nullptr;
    const uint32_t samplers = waterImagesOf(ps, set);
    env_probe::noteWater();
    const bool bound = outsideNeutral.bind(d, samplers);
    namespace reason = ss2vr::water::reason;
    traceWaterReflection("outside the pass", bound ? ss2vr::water::Reflection::NeutralImage : ss2vr::water::Reflection::Engine,
                         reason::NotStereo | (bound ? 0u : reason::NoSampler), samplers, ps);
    if (!hooked && ps) ps->Release();
    return bound;
}
void neutralWaterEnd(IDirect3DDevice9 *d) noexcept { if (d) outsideNeutral.restore(d); }
// Screen grabs and water surfaces (skipWaterGrab). Keys are held (AddRef) so an
// address is never another object's while listed; released with the device's
// other resources. Both lists are small: the engine keeps a pool of grabs by size
// (V1071: 9), and a level has a few water meshes.
static IDirect3DBaseTexture9 *screenGrabs[64];
static unsigned screenGrabCount = 0;
static IDirect3DVertexBuffer9 *waterBuffers[32];
static unsigned waterBufferCount = 0, waterBufferNext = 0;
static void releaseWaterGrabLists() noexcept {
    for (unsigned i = 0; i < screenGrabCount; ++i) screenGrabs[i]->Release();
    for (unsigned i = 0; i < waterBufferCount; ++i) waterBuffers[i]->Release();
    screenGrabCount = waterBufferCount = waterBufferNext = 0;
}
void noteScreenGrab(IDirect3DSurface9 *target) noexcept {
    if (!target) return;
    IDirect3DTexture9 *texture = nullptr;
    if (FAILED(target->GetContainer(__uuidof(IDirect3DTexture9), reinterpret_cast<void **>(&texture))) || !texture) return;
    auto *base = static_cast<IDirect3DBaseTexture9 *>(texture);
    if (std::find(screenGrabs, screenGrabs + screenGrabCount, base) != screenGrabs + screenGrabCount) { texture->Release(); return; }
    if (screenGrabCount == std::size(screenGrabs)) { // The oldest makes room.
        screenGrabs[0]->Release();
        std::move(screenGrabs + 1, screenGrabs + screenGrabCount, screenGrabs);
        --screenGrabCount;
    }
    screenGrabs[screenGrabCount++] = base; // Holds the reference GetContainer added.
    static unsigned noted = 0;
    if (noted < 16 && ++noted) {
        D3DSURFACE_DESC desc{};
        target->GetDesc(&desc);
        log("VR screen grab texture %p %ux%u format=%d (%u known)", static_cast<void *>(base), desc.Width, desc.Height,
            int(desc.Format), screenGrabCount);
    }
}
static bool screenGrabBound(IDirect3DDevice9 *d, DWORD &sampler) noexcept {
    for (DWORD s = 0; s < GrabSamplers; ++s) {
        IDirect3DBaseTexture9 *bound = nullptr;
        if (FAILED(d->GetTexture(s, &bound)) || !bound) continue;
        bool found = std::find(screenGrabs, screenGrabs + screenGrabCount, bound) != screenGrabs + screenGrabCount;
        for (unsigned i = 0; i < grabTwinCount && !found; ++i)
            found = static_cast<IDirect3DBaseTexture9 *>(grabTwins[i].texture) == bound ||
                    (grabTwins[i].twin && static_cast<IDirect3DBaseTexture9 *>(grabTwins[i].twin) == bound);
        bound->Release();
        if (found) { sampler = s; return true; }
    }
    return false;
}
bool skipWaterGrab(IDirect3DDevice9 *d) noexcept {
    if (!d) return false;
    IDirect3DVertexShader9 *vs = engineShader;
    if (!hooked && FAILED(d->GetVertexShader(&vs))) vs = nullptr;
    const bool waterProgram = waterSetOf(vs) >= 0;
    if (!hooked && vs) vs->Release();
    const auto streamBuffer = [&]() -> IDirect3DVertexBuffer9 * {
        IDirect3DVertexBuffer9 *vb = nullptr;
        UINT offset = 0, stride = 0;
        if (FAILED(d->GetStreamSource(0, &vb, &offset, &stride))) return nullptr;
        return vb; // AddRef'd.
    };
    if (waterProgram) {
        if (IDirect3DVertexBuffer9 *vb = streamBuffer()) {
            if (std::find(waterBuffers, waterBuffers + waterBufferCount, vb) == waterBuffers + waterBufferCount) {
                if (waterBufferCount < std::size(waterBuffers)) waterBuffers[waterBufferCount++] = vb;
                else { waterBuffers[waterBufferNext]->Release(); waterBuffers[waterBufferNext] = vb; waterBufferNext = (waterBufferNext + 1) % waterBufferCount; }
                static unsigned noted = 0;
                if (noted < 8 && ++noted) log("VR water surface vertex buffer %p (%u known)", static_cast<void *>(vb), waterBufferCount);
            } else vb->Release();
        }
    }
    // Lab (SS2VR_LAB_TWO_PASS_FILE=1): no water while Temp/SS2VR/hide-water exists. The
    // difference with it is each eye's water exactly, in either way of drawing.
    static const bool labHideFile = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_TWO_PASS_FILE", v, 2) == 1 && v[0] == L'1'; }();
    if (labHideFile && waterProgram) {
        static uint64_t checked = 0;
        static bool hide = false;
        if (const uint64_t now = GetTickCount64(); now - checked > 50) { checked = now; hide = GetFileAttributesA("Temp\\SS2VR\\hide-water") != INVALID_FILE_ATTRIBUTES; }
        if (hide) return true;
    }
    // Cheap tests first: only a water program or a draw from a known water
    // surface's buffer can be one (most draws: one stream query, no texture scan).
    if (!screenGrabCount && !grabTwinCount) return false;
    bool sameSurface = false;
    if (!waterProgram) {
        if (!waterBufferCount) return false;
        if (IDirect3DVertexBuffer9 *vb = streamBuffer()) {
            sameSurface = std::find(waterBuffers, waterBuffers + waterBufferCount, vb) != waterBuffers + waterBufferCount;
            vb->Release();
        }
        if (!sameSurface) return false;
    }
    DWORD sampler = 0;
    if (!screenGrabBound(d, sampler)) return false;
    const bool water = waterProgram || sameSurface;
    // Lab (SS2VR_LAB_WATER_GRAB_KEEP=1): water keeps its screen grab, to compare.
    static const bool labKeep = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_WATER_GRAB_KEEP", v, 2) == 1 && v[0] == L'1'; }();
    {
        // Each grab-sampling water program once, then a count every 600 left out.
        IDirect3DPixelShader9 *ps = enginePixelShader;
        if (!hooked && FAILED(d->GetPixelShader(&ps))) ps = nullptr;
        const uint32_t hash = ps ? pixelInfo(ps).hash : 0u;
        if (!hooked && ps) ps->Release();
        static uint64_t seen[48]; static unsigned seenCount = 0, skipped = 0;
        const uint64_t key = uint64_t(hash) << 8 | uint64_t(sampler) << 2 | (waterProgram ? 1u : 0u) | (sameSurface ? 2u : 0u);
        if (seenCount < std::size(seen) && std::find(seen, seen + seenCount, key) == seen + seenCount) {
            seen[seenCount++] = key;
            log("VR draw samples a screen grab on sampler %lu: program %08x water=%d (program=%d same surface=%d) -> %s", sampler, hash,
                int(water), int(waterProgram), int(sameSurface), water ? (labKeep ? "kept (lab)" : "left out") : "kept (not water)");
        }
        if (water && !labKeep && skipped++ % 600 == 0) log("VR water draws with a screen grab left out: %u", skipped);
    }
    return water && !labKeep;
}
bool engineCamera(const float *&adjusted, const float *&view) noexcept {
    adjusted = engineAdjusted; view = engineView;
    return engineAdjusted && engineView && engineProjection;
}
const float *engineProjectionMatrix() noexcept { return engineProjection; }
bool backgroundBound() noexcept { return engineView && engineProjection && backgroundViewer(engineView, engineProjection); }
bool programBound() noexcept { return engineShader != nullptr; }
DWORD engineClipPlanes() noexcept { return clipPlanes; }
// Lazy state: these callers work past the pass's tracking and expect the engine's state on the device.
void rawClipPlane(IDirect3DDevice9 *d, DWORD index, const float *plane) noexcept {
    if (lazyState && active) perHalfState(d);
    if (oSetClipPlane) oSetClipPlane(d, index, plane);
}
void rawRenderState(IDirect3DDevice9 *d, D3DRENDERSTATETYPE state, DWORD value) noexcept {
    if (lazyState && active) perHalfState(d);
    if (oSetRenderState) oSetRenderState(d, state, value);
}
Layout wideLayoutOf(UINT width, UINT height) noexcept {
    Layout l;
    l.width = width * 2; l.height = height; l.count = 2;
    for (unsigned i = 0; i < 2; ++i) l.region[i] = {RECT{LONG(i * width), 0, LONG((i + 1) * width), LONG(height)}, i, 1, 0, 1, 0, true};
    return l;
}
bool begin(IDirect3DDevice9 *d, IDirect3DSurface9 *target, UINT width, UINT height, const EyeChange (&change)[2],
           const Layout *regions) noexcept {
    if (!hooked || !engineAdjusted || !engineProjection || !engineView || !target || !change[0].valid || !change[1].valid ||
        !width || !height || (regions && (!regions->count || regions->count > MaxRegions)))
        return false;
    engineScreenLock = false; // Never inherited from an earlier, interrupted pass.
    eyePixelCount = 0; eyePixel[0] = eyePixel[1] = nullptr; instancingSuspended = false;
    active = true; wideTarget = target; eyeWidth = width; eyeHeight = height;
    layout = regions ? *regions : wideLayoutOf(width, height);
    wideLayout = !regions;
    changes[0] = change[0]; changes[1] = change[1];
    recordsValid = false;
    eligibleIndex = 0;
    appliedWide = appliedInstances = forcedScissor = suspended = scissorApplied = false;
    appliedPixelShader = enginePixelShader;
    if (!identityIndices && SUCCEEDED(d->CreateIndexBuffer(65536 * 2, D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_DEFAULT,
                                                            &identityIndices, nullptr))) {
        void *mapped = nullptr;
        if (SUCCEEDED(identityIndices->Lock(0, 0, &mapped, 0)) && mapped) {
            auto *indices = static_cast<uint16_t *>(mapped);
            for (unsigned k = 0; k < 65536; ++k) indices[k] = uint16_t(k);
            identityIndices->Unlock();
        } else { identityIndices->Release(); identityIndices = nullptr; }
    }
    d->SetStreamSourceFreq(15, D3DSTREAMSOURCE_INSTANCEDATA | 1u);
    bindVariants(d);
    if (labMirror() && wideLayout) {
        D3DSURFACE_DESC cd{}, zd{};
        IDirect3DSurface9 *depth = nullptr;
        if (!mirrorColor && SUCCEEDED(target->GetDesc(&cd)))
            d->CreateRenderTarget(cd.Width, cd.Height, cd.Format, D3DMULTISAMPLE_NONE, 0, FALSE, &mirrorColor, nullptr);
        if (!mirrorDepth && SUCCEEDED(d->GetDepthStencilSurface(&depth)) && depth && SUCCEEDED(depth->GetDesc(&zd)))
            d->CreateDepthStencilSurface(zd.Width, zd.Height, zd.Format, D3DMULTISAMPLE_NONE, 0, FALSE, &mirrorDepth, nullptr);
        if (depth) depth->Release();
        onMirror(d, [&] {
            D3DVIEWPORT9 full{0, 0, layout.width, layout.height, 0, 1};
            oSetViewport(d, &full);
            bridge.clear(d, 0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER | D3DCLEAR_STENCIL, 0xff000000, 1, 0);
        });
    }
    ++stats.passes;
    ++labPassCount;
    return true;
}
void end(IDirect3DDevice9 *d) noexcept {
    if (!active) return;
    perHalfState(d);
    lastEligible = eligibleIndex;
    labRangeSet = false; labDetail = ~0u;
    active = false; wideTarget = nullptr; suspended = false;
    eyePixelCount = 0; eyePixel[0] = eyePixel[1] = nullptr; instancingSuspended = false;
    d->SetStreamSource(15, nullptr, 0, 0);
    d->SetStreamSourceFreq(15, 1);
    if (engineDeclaration) oSetDeclaration(d, engineDeclaration);
    oSetVertexShader(d, engineShader);
    oSetViewport(d, &engineViewport);
}
void beforeRenderTarget(IDirect3DDevice9 *d, DWORD index) noexcept {
    if (active && !index && !mirroring) perHalfState(d);
}
void afterRenderTarget(IDirect3DDevice9 *d, DWORD index, IDirect3DSurface9 *target) noexcept {
    // The engine drawing into a grabbed image (not a whole-screen copy): its
    // right-eye twin is stale until the next copy, so both eyes use the image.
    for (unsigned i = 0; target && i < grabTwinCount; ++i)
        if (grabTwins[i].level == target) grabTwins[i].current = false;
    if (!active || index || !target || mirroring) return;
    // SetRenderTarget resets the viewport and scissor rectangle to the target;
    // the wide target stands in for an eye-sized one.
    const bool away = target != wideTarget;
    D3DSURFACE_DESC desc{};
    if (SUCCEEDED(target->GetDesc(&desc))) {
        if (!away) desc.Width = eyeWidth, desc.Height = eyeHeight;
        engineViewport = {0, 0, desc.Width, desc.Height, 0.f, 1.f};
        engineScissor = {0, 0, LONG(desc.Width), LONG(desc.Height)};
        if (!away) { oSetViewport(d, &engineViewport); oSetScissor(d, &engineScissor); }
    }
    appliedWide = false; scissorApplied = false;
    if (away == suspended) return;
    suspended = away;
    if (away) {
        ++stats.suspensions;
        if (engineDeclaration) oSetDeclaration(d, engineDeclaration);
        oSetVertexShader(d, engineShader);
    } else bindVariants(d);
}
bool passExtent(UINT &targetWidth, UINT &targetHeight, UINT &width, UINT &height) noexcept {
    if (!active || !wideTarget) return false;
    targetWidth = layout.width; targetHeight = layout.height; width = eyeWidth; height = eyeHeight;
    return targetWidth && targetHeight && width && height;
}
void setEyePixelConstants(UINT start, UINT count, const float *left, const float *right) noexcept {
    if (!count || !left || !right) { eyePixelCount = 0; eyePixel[0] = eyePixel[1] = nullptr; return; }
    eyePixelStart = start; eyePixelCount = count; eyePixel[0] = left; eyePixel[1] = right;
}
void setInstancingSuspended(bool value) noexcept { instancingSuspended = value; }
bool drawing(IDirect3DDevice9 *d) noexcept {
    if (!active || !wideTarget) return false;
    IDirect3DSurface9 *rt = nullptr;
    if (FAILED(d->GetRenderTarget(0, &rt)) || !rt) return false;
    const bool wide = rt == wideTarget;
    rt->Release();
    return wide;
}
unsigned vertexCount(D3DPRIMITIVETYPE type, UINT primitives) noexcept {
    switch (type) {
    case D3DPT_TRIANGLELIST: return primitives * 3;
    case D3DPT_TRIANGLESTRIP: case D3DPT_TRIANGLEFAN: return primitives + 2;
    case D3DPT_LINELIST: return primitives * 2;
    case D3DPT_LINESTRIP: return primitives + 1;
    default: return primitives;
    }
}
HRESULT draw(IDirect3DDevice9 *d, D3DPRIMITIVETYPE type, UINT start, UINT count) noexcept {
    ++stats.draws; ++drawTotal;
    currentPrimitive = type; currentIndexed = false;
    const unsigned vertices = vertexCount(type, count);
    return bothHalves(d, [&](bool instances) -> HRESULT {
        // DXVK instances indexed draws only: draw through the identity index buffer.
        if (!instances) return bridge.draw(d, type, start, count);
        IDirect3DIndexBuffer9 *previous = nullptr;
        d->GetIndices(&previous);
        d->SetIndices(identityIndices);
        const HRESULT hr = bridge.drawIndexed(d, type, INT(start), 0, vertices, 0, count);
        d->SetIndices(previous);
        if (previous) previous->Release();
        return hr;
    }, identityIndices && vertices <= 65536 && labInstancePlain());
}
HRESULT drawIndexed(IDirect3DDevice9 *d, D3DPRIMITIVETYPE type, INT base, UINT minimum, UINT vertices, UINT start, UINT count) noexcept {
    ++stats.draws; ++drawTotal;
    currentPrimitive = type; currentIndexed = true;
    return bothHalves(d, [&](bool) { return bridge.drawIndexed(d, type, base, minimum, vertices, start, count); });
}
HRESULT drawUp(IDirect3DDevice9 *d, D3DPRIMITIVETYPE type, UINT count, const void *data, UINT stride) noexcept {
    ++stats.draws; ++drawTotal; ++stats.userPointer;
    currentPrimitive = type; currentIndexed = false;
    return bothHalves(d, [&](bool) { return bridge.drawUp(d, type, count, data, stride); }, false);
}
HRESULT drawIndexedUp(IDirect3DDevice9 *d, D3DPRIMITIVETYPE type, UINT minimum, UINT vertices, UINT count, const void *indices,
                      D3DFORMAT format, const void *data, UINT stride) noexcept {
    ++stats.draws; ++drawTotal; ++stats.userPointer;
    currentPrimitive = type; currentIndexed = true;
    return bothHalves(d, [&](bool) { return bridge.drawIndexedUp(d, type, minimum, vertices, count, indices, format, data, stride); }, false);
}
HRESULT clearHalves(IDirect3DDevice9 *d, DWORD count, const D3DRECT *rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil) noexcept;
HRESULT clear(IDirect3DDevice9 *d, DWORD count, const D3DRECT *rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil) noexcept {
    const HRESULT hr = clearHalves(d, count, rects, flags, color, z, stencil);
    if (labMirror()) onMirror(d, [&] { clearHalves(d, count, rects, flags, color, z, stencil); });
    return hr;
}
HRESULT clearHalves(IDirect3DDevice9 *d, DWORD count, const D3DRECT *rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil) noexcept {
    // Each region: the engine viewport (and rectangles, and scissor) mapped into it.
    perHalfState(d);
    HRESULT hr = D3D_OK;
    const D3DVIEWPORT9 &v = engineViewport;
    std::vector<D3DRECT> mapped(rects ? count : 0);
    for (unsigned j = 0; j < layout.count; ++j) {
        const Region &g = layout.region[j];
        const RECT r = regionRect(g, LONG(v.X), LONG(v.Y), LONG(v.X + v.Width), LONG(v.Y + v.Height));
        if (r.right <= r.left || r.bottom <= r.top) continue;
        D3DVIEWPORT9 placed{DWORD(r.left), DWORD(r.top), DWORD(r.right - r.left), DWORD(r.bottom - r.top), v.MinZ, v.MaxZ};
        oSetViewport(d, &placed);
        if (scissorEnabled) {
            const RECT s = regionRect(g, engineScissor.left, engineScissor.top, engineScissor.right, engineScissor.bottom);
            oSetScissor(d, &s);
        }
        for (DWORD k = 0; rects && k < count; ++k) {
            const RECT m = regionRect(g, rects[k].x1, rects[k].y1, rects[k].x2, rects[k].y2);
            mapped[k] = {m.left, m.top, m.right, m.bottom};
        }
        const HRESULT one = bridge.clear(d, count, rects ? mapped.data() : nullptr, flags, color, z, stencil);
        if (SUCCEEDED(hr)) hr = one;
    }
    oSetViewport(d, &engineViewport);
    if (scissorEnabled) oSetScissor(d, &engineScissor);
    scissorApplied = false;
    return hr;
}
void labInstanceRange(unsigned lo, unsigned hi, unsigned detail) noexcept { labLo = lo; labHi = hi; labDetail = detail; labRangeSet = true; }
unsigned labEligibleCount() noexcept { return lastEligible; }
void labTraceWaterAgain() noexcept { labWaterTraced = 0; }
std::vector<uint32_t> labInstancedPixelShaders() noexcept { return labPixelSeen; }
IDirect3DSurface9 *labMirrorTarget() noexcept { return labMirror() ? mirrorColor : nullptr; }
void labAllowPixelShaders(const std::vector<uint32_t> &hashes, bool restrict) noexcept { labPixelAllowed = hashes; labPixelRestrict = restrict; }
Stats takeStats() noexcept { const Stats out = stats; stats = {}; return out; }
} // namespace ss2vr::game::single_pass
