#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#define XR_USE_PLATFORM_WIN32
#define XR_USE_GRAPHICS_API_D3D11
#define XR_NO_PROTOTYPES
#include "common/bindings.hpp"
#include "common/color.hpp"
#include "common/controls.hpp"
#include "common/frame_cadence.hpp"
#include "common/frame_policy.hpp"
#include "common/gaze.hpp"
#include "common/menu_key.hpp"
#include "common/head_clearance.hpp"
#include "common/native_ui_finish.hpp"
#include "common/options_bitmap.hpp"
#include "common/options_layout.hpp"
#include "common/options_model.hpp"
#include "common/ipc.hpp"
#include "common/math.hpp"
#include "common/rider.hpp"
#include "common/host_supervisor.hpp"
#include "common/session_focus.hpp"
#include "common/ui.hpp"
#include "common/win_settings.hpp"
#include "common/world_submission.hpp"
#include "common/vehicle_hands.hpp"
#include "vr_keyboard.hpp"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <d3d11.h>
#include <dxgi.h>
#include <exception>
#include <limits>
#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include <stdexcept>
#include <string>
#include <vector>
#include <windows.h>
#include <mmsystem.h>

// No engine pointers or gameplay policy live here. The game owns slot Rendering,
// controls, inventory, and wheel selection; this process owns OpenXR presentation.
namespace {
using namespace ss2vr;
using namespace ss2vr::options_model;
static_assert(sizeof(void *) == 8, "The OpenXR host must be built for x64");
constexpr XrDuration ImageWaitNs = 2'000'000;
constexpr ULONGLONG UiFreshMs = 250;
constexpr uint64_t CachedPairHoldMs = 1500;

template <class T> struct Com {
    T *p = nullptr;
    ~Com() {
        reset();
    }
    Com() = default;
    Com(const Com &) = delete;
    Com &operator=(const Com &) = delete;
    T **put() {
        reset();
        return &p;
    }
    T *operator->() const {
        return p;
    }
    void reset() {
        if (p)
            p->Release();
        p = nullptr;
    }
    void abandon() {
        p = nullptr;
    } // Only for a hung GPU at process teardown.
};
struct Handle {
    HANDLE h = nullptr;
    ~Handle() {
        if (h && h != INVALID_HANDLE_VALUE)
            CloseHandle(h);
    }
};
struct Library {
    HMODULE h = nullptr;
    ~Library() {
        if (h)
            FreeLibrary(h);
    }
};

std::wstring executableDirectory() {
    std::vector<wchar_t> path(32768);
    const DWORD n = GetModuleFileNameW(nullptr, path.data(), DWORD(path.size()));
    if (!n || n >= path.size())
        throw std::runtime_error("Cannot locate host directory");
    std::wstring value(path.data(), n);
    const auto slash = value.find_last_of(L"\\/");
    if (slash == std::wstring::npos)
        throw std::runtime_error("Host path has no directory");
    return value.substr(0, slash + 1);
}

struct Log {
    Handle file;
    DWORD written = 0;
    explicit Log(const std::wstring &directory) {
        // The game starts a new host when one stops, and a player restarts the game
        // after a failure: the logs of the last three hosts that reached an OpenXR
        // session are kept beside this one (ss2vr_host.1.log the latest), so the
        // reason one stopped is not overwritten. A host that never got a session
        // (the runtime not running: retried every few seconds) only replaces
        // ss2vr_host.failed.log, and cannot push the informative logs out.
        const auto name = [&](unsigned age) {
            return directory + (age ? L"ss2vr_host." + std::to_wstring(age) + L".log" : std::wstring(L"ss2vr_host.log"));
        };
        bool reachedSession = false;
        {
            Handle previous;
            previous.h = CreateFileW(name(0).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                     OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (previous.h != INVALID_HANDLE_VALUE && previous.h) {
                std::string text(64 * 1024, '\0');
                DWORD read = 0;
                if (ReadFile(previous.h, text.data(), DWORD(text.size()), &read, nullptr))
                    reachedSession = text.substr(0, read).find("OpenXR session state") != std::string::npos;
            }
        }
        if (reachedSession)
            for (unsigned age = 3; age-- != 0;)
                MoveFileExW(name(age).c_str(), name(age + 1).c_str(), MOVEFILE_REPLACE_EXISTING);
        else
            MoveFileExW(name(0).c_str(), (directory + L"ss2vr_host.failed.log").c_str(), MOVEFILE_REPLACE_EXISTING);
        file.h = CreateFileW(name(0).c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                             CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    void write(const char *message) noexcept {
        // Bounded, concise diagnostics only: no channel token, paths or pose logs.
        if (file.h == INVALID_HANDLE_VALUE || !file.h || written >= 256 * 1024)
            return;
        DWORD n = 0;
        WriteFile(file.h, message, DWORD(std::strlen(message)), &n, nullptr);
        written += n;
        WriteFile(file.h, "\r\n", 2, &n, nullptr);
        written += n;
    }
    void result(const char *operation, long long result) noexcept {
        char line[256];
        std::snprintf(line, sizeof(line), "%s: %lld", operation, result);
        write(line);
    }
};

// Channel::lock does not handle WAIT_ABANDONED. Use this narrow guard without
// changing the frozen IPC header; an abandoned writer invalidates the channel.
// Long IPC mutex holds stall the game's pair publication (diagnostics).
struct MutexStats {
    uint64_t longHolds = 0;
    double maxHoldMs = 0;
    uintptr_t site = 0;
};
inline MutexStats mutexStats;
struct Mutex {
    Channel &channel;
    bool held = false;
    LARGE_INTEGER acquired{};
    uintptr_t site = 0;
    __attribute__((noinline)) Mutex(Channel &c, DWORD wait) : channel(c) {
        site = reinterpret_cast<uintptr_t>(__builtin_return_address(0));
        const DWORD result = WaitForSingleObject(c.mutex, wait);
        QueryPerformanceCounter(&acquired);
        if (result == WAIT_ABANDONED) {
            ReleaseMutex(c.mutex);
            throw std::runtime_error("IPC mutex abandoned; refusing possibly partial payload");
        }
        if (result == WAIT_FAILED)
            throw std::runtime_error("IPC mutex wait failed");
        held = result == WAIT_OBJECT_0;
    }
    ~Mutex() {
        if (!held)
            return;
        LARGE_INTEGER now{}, frequency{};
        QueryPerformanceCounter(&now);
        QueryPerformanceFrequency(&frequency);
        const double ms = 1000. * double(now.QuadPart - acquired.QuadPart) / double(frequency.QuadPart);
        if (ms > 1) {
            ++mutexStats.longHolds;
            if (ms > mutexStats.maxHoldMs) { mutexStats.maxHoldMs = ms; mutexStats.site = site; }
        }
        ReleaseMutex(channel.mutex);
    }
    explicit operator bool() const {
        return held;
    }
};

#define XR_INSTANCE_FUNCTIONS(X)                                                                             \
    X(DestroyInstance)                                                                                       \
    X(GetInstanceProperties) X(PathToString)                                                                 \
    X(GetSystem)                                                                                             \
    X(GetSystemProperties)                                                                                   \
    X(EnumerateViewConfigurations)                                                                           \
    X(EnumerateViewConfigurationViews)                                                                       \
    X(EnumerateEnvironmentBlendModes)                                                                        \
    X(GetD3D11GraphicsRequirementsKHR)                                                                       \
    X(CreateSession)                                                                                         \
    X(DestroySession)                                                                                        \
    X(BeginSession)                                                                                          \
    X(EndSession)                                                                                            \
    X(PollEvent)                                                                                             \
    X(CreateReferenceSpace) X(EnumerateReferenceSpaces) X(DestroySpace) X(LocateSpace) X(EnumerateSwapchainFormats) X(CreateSwapchain)   \
        X(DestroySwapchain) X(EnumerateSwapchainImages) X(AcquireSwapchainImage) X(WaitSwapchainImage)       \
            X(ReleaseSwapchainImage) X(WaitFrame) X(BeginFrame) X(EndFrame) X(LocateViews) X(StringToPath)   \
                X(CreateActionSet) X(DestroyActionSet) X(CreateAction) X(SuggestInteractionProfileBindings)  \
                    X(AttachSessionActionSets) X(CreateActionSpace) X(ApplyHapticFeedback)                   \
                        X(StopHapticFeedback) X(SyncActions) X(GetActionStatePose) X(GetActionStateBoolean)  \
                            X(GetActionStateFloat) X(GetActionStateVector2f) X(GetCurrentInteractionProfile)

// 8-bit BGRA swapchain formats (copies from the game's BGRA images need that byte order).
inline bool bgraFormat(DXGI_FORMAT f) { return f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB; }
struct Api {
    Library loader;
    Log &log;
    bool lossPending = false;
    DXGI_FORMAT colorFormat = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    PFN_xrGetInstanceProcAddr GetInstanceProcAddr = nullptr;
    PFN_xrEnumerateInstanceExtensionProperties EnumerateInstanceExtensionProperties = nullptr;
    PFN_xrCreateInstance CreateInstance = nullptr;
#define DECLARE(name) PFN_xr##name name = nullptr;
    XR_INSTANCE_FUNCTIONS(DECLARE)
#undef DECLARE
    explicit Api(Log &l) : log(l) {}
    void check(XrResult result, const char *operation) {
        if (result == XR_SESSION_LOSS_PENDING)
            lossPending = true;
        if (XR_FAILED(result)) {
            log.result(operation, result);
            throw std::runtime_error(operation);
        }
    }
    void cleanup(XrResult result, const char *operation) noexcept {
        if (XR_FAILED(result))
            log.result(operation, result);
    }
    template <class T> void load(T &destination, XrInstance instance, const char *name) {
        PFN_xrVoidFunction fn = nullptr;
        check(GetInstanceProcAddr(instance, name, &fn), name);
        if (!fn)
            throw std::runtime_error("Loader returned a null OpenXR function");
        destination = reinterpret_cast<T>(fn);
    }
    void open(const std::wstring &directory) {
        // Absolute filenames restrict the loader search to the packaged host directory.
        for (const auto *filename : {L"libopenxr_loader.dll", L"openxr_loader.dll"}) {
            loader.h = LoadLibraryExW((directory + filename).c_str(), nullptr,
                                      LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
            if (loader.h)
                break;
        }
        if (!loader.h)
            throw std::runtime_error("Official OpenXR loader missing or unloadable beside host");
        const FARPROC entry = GetProcAddress(loader.h, "xrGetInstanceProcAddr");
        static_assert(sizeof(entry) == sizeof(GetInstanceProcAddr));
        std::memcpy(&GetInstanceProcAddr, &entry, sizeof(entry));
        if (!GetInstanceProcAddr)
            throw std::runtime_error("Loader has no xrGetInstanceProcAddr");
        load(EnumerateInstanceExtensionProperties, XR_NULL_HANDLE, "xrEnumerateInstanceExtensionProperties");
        load(CreateInstance, XR_NULL_HANDLE, "xrCreateInstance");
    }
    void instanceFunctions(XrInstance instance) {
        // Load destruction first, so partial initialization can be unwound.
#define LOAD(name) load(name, instance, "xr" #name);
        XR_INSTANCE_FUNCTIONS(LOAD)
#undef LOAD
    }
};
#undef XR_INSTANCE_FUNCTIONS

void hresult(HRESULT result, const char *operation, Log &log) {
    if (FAILED(result)) {
        log.result(operation, result);
        throw std::runtime_error(operation);
    }
}

Pose pose(const XrPosef &value) {
    return {{value.orientation.x, value.orientation.y, value.orientation.z, value.orientation.w},
            {value.position.x, value.position.y, value.position.z}};
}
XrPosef xrPose(Pose value) {
    // Runtimes validate layer orientations strictly (Monado rejects frames with
    // XR_ERROR_POSE_INVALID); composed float quaternions drift, so renormalize.
    const double x = value.q.x, y = value.q.y, z = value.q.z, w = value.q.w;
    const double norm = std::sqrt(x * x + y * y + z * z + w * w);
    if (!std::isfinite(norm) || norm < 1e-6 || !std::isfinite(value.p.x) || !std::isfinite(value.p.y) ||
        !std::isfinite(value.p.z))
        return {{0, 0, 0, 1}, {0, 0, 0}};
    return {{float(x / norm), float(y / norm), float(z / norm), float(w / norm)},
            {value.p.x, value.p.y, value.p.z}};
}
bool validPose(Pose p) {
    const float norm = p.q.x * p.q.x + p.q.y * p.q.y + p.q.z * p.q.z + p.q.w * p.q.w;
    return finite(p) && norm > .99f && norm < 1.01f;
}
// A hand: a pose the runtime calls valid is used even while it is not actively
// tracked. Inside-out controllers (Rift S, WMR, Quest) report positions as
// inferred whenever the cameras lose them, and some runtimes never set the
// tracked bits for them at all; requiring those bits disabled every hand action
// (fire, grip, wheels) while the sticks still worked.
bool located(const XrSpaceLocation &location) {
    constexpr auto needed = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
    return (location.locationFlags & needed) == needed && validPose(pose(location.pose));
}
// Lab (SS2VR_LAB_UNTRACKED_HANDS=1): hand poses report valid but never tracked,
// as some inside-out runtimes do.
XrSpaceLocationFlags labHandFlags(XrSpaceLocationFlags flags) {
    static const bool untracked = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_UNTRACKED_HANDS", v, 2) == 1 && v[0] == L'1'; }();
    return untracked ? flags & ~(XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT | XR_SPACE_LOCATION_POSITION_TRACKED_BIT) : flags;
}
// The head: a pose the runtime calls valid is used even while it is not
// actively tracked (inferred, e.g. lighthouses briefly out of view or tracking
// still starting); requiring tracked bits left the headset blank.
bool headLocated(const XrSpaceLocation &location) {
    constexpr auto needed = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
    return (location.locationFlags & needed) == needed && validPose(pose(location.pose));
}

struct Swapchain {
    Api *api = nullptr;
    XrSwapchain handle = XR_NULL_HANDLE;
    uint32_t width = 0, height = 0;
    ImageOwnership ownership;
    std::vector<XrSwapchainImageD3D11KHR> images;
    std::vector<uint8_t> converted;
    ~Swapchain() {
        destroy();
    }
    void destroy() noexcept {
        if (handle) {
            // Owner drains our submitted GPU work before destruction. Retire any
            // available acquisition first; a timed-out unwritten image may only
            // be disposed of by destroying the chain, never released unwaited.
            if (ownership.acquired && !api->lossPending) {
                try {
                    if (!releaseAcquired())
                        api->log.write("Unwritten image wait timed out during swapchain destruction");
                } catch (const std::exception &) {
                    api->log.write("Acquisition retirement failed during swapchain destruction");
                }
            }
            api->cleanup(api->DestroySwapchain(handle), "xrDestroySwapchain");
        }
        handle = XR_NULL_HANDLE;
        ownership = {};
        images.clear();
        lastWritten = SIZE_MAX; // A new chain's images hold nothing yet (the world hold reads it).
        width = height = 0;
    }
    void abandon() noexcept {
        handle = XR_NULL_HANDLE;
        images.clear();
    }
    void create(Api &functions, XrSession session, uint32_t w, uint32_t h, const void *next = nullptr) {
        api = &functions;
        XrSwapchainCreateInfo info{XR_TYPE_SWAPCHAIN_CREATE_INFO};
        info.next = next;
        info.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT |
                          XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
        info.format = api->colorFormat;
        info.sampleCount = 1;
        info.width = w;
        info.height = h;
        info.faceCount = info.arraySize = info.mipCount = 1;
        api->check(api->CreateSwapchain(session, &info, &handle), "xrCreateSwapchain BGRA8 UNORM");
        width = w;
        height = h;
        uint32_t count = 0;
        api->check(api->EnumerateSwapchainImages(handle, 0, &count, nullptr),
                   "xrEnumerateSwapchainImages count");
        if (!count)
            throw std::runtime_error("OpenXR swapchain contains no images");
        images.assign(count, XrSwapchainImageD3D11KHR{XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
        api->check(api->EnumerateSwapchainImages(
                       handle, count, &count, reinterpret_cast<XrSwapchainImageBaseHeader *>(images.data())),
                   "xrEnumerateSwapchainImages");
        images.resize(count);
        char description[192];
        std::snprintf(description, sizeof(description), "OpenXR swapchain: %ux%u format=%lld images=%u",
                      width, height, static_cast<long long>(info.format), count);
        api->log.write(description);
        for (auto &image : images) {
            if (!image.texture)
                throw std::runtime_error("OpenXR returned null D3D11 texture");
            D3D11_TEXTURE2D_DESC description{};
            image.texture->GetDesc(&description);
            if (description.Width != width || description.Height != height || description.ArraySize != 1 ||
                description.SampleDesc.Count != 1 || description.MipLevels != 1 ||
                (description.Format != api->colorFormat &&
                 description.Format != (bgraFormat(api->colorFormat) ? DXGI_FORMAT_B8G8R8A8_TYPELESS
                                                                     : DXGI_FORMAT_R8G8B8A8_TYPELESS)))
                throw std::runtime_error("OpenXR image layout does not match packed BGRA transport");
        }
    }
    bool waitImage(XrDuration timeout = ImageWaitNs) {
        if (api->lossPending)
            return false;
        if (!ownership.acquired) {
            XrSwapchainImageAcquireInfo acquire{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
            api->check(api->AcquireSwapchainImage(handle, &acquire, &ownership.index),
                       "xrAcquireSwapchainImage");
            ownership.acquired = true;
            if (ownership.index >= images.size())
                throw std::runtime_error("OpenXR swapchain index out of bounds");
        }
        if (!ownership.waited) {
            XrSwapchainImageWaitInfo wait{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
            wait.timeout = timeout;
            const XrResult result = api->WaitSwapchainImage(handle, &wait);
            if (result == XR_TIMEOUT_EXPIRED)
                return false;
            api->check(result, "xrWaitSwapchainImage");
            ownership.waited = true;
        }
        return !api->lossPending;
    }
    void uploadWaited(ID3D11DeviceContext *context, const uint8_t *bytes) {
        if (!ownership.acquired || !ownership.waited)
            throw std::runtime_error("Writing an unowned OpenXR image");
        if (!bgraFormat(api->colorFormat)) {
            converted.resize(size_t(width) * height * 4);
            bgraToRgba(converted.data(), bytes, size_t(width) * height);
            bytes = converted.data();
        }
        context->UpdateSubresource(images[ownership.index].texture, 0, nullptr, bytes, width * 4, 0);
        context->Flush();
        lastWritten = ownership.index;
        releaseWaited();
    }
    // The image last written (lab captures of what the headset was given).
    size_t lastWritten = SIZE_MAX;
    ID3D11Texture2D *lastTexture() const { return lastWritten < images.size() ? images[lastWritten].texture : nullptr; }
    // Zero-copy: the game's shared eye image goes straight into the waited image.
    void copyWaited(ID3D11DeviceContext *context, ID3D11Texture2D *source) {
        if (!ownership.acquired || !ownership.waited)
            throw std::runtime_error("Writing an unowned OpenXR image");
        context->CopySubresourceRegion(images[ownership.index].texture, 0, 0, 0, 0, source, 0, nullptr);
        lastWritten = ownership.index;
    }
    void releaseWaited() {
        if (!ownership.acquired || !ownership.waited)
            throw std::runtime_error("Releasing an unwaited OpenXR image");
        XrSwapchainImageReleaseInfo release{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
        api->check(api->ReleaseSwapchainImage(handle, &release), "xrReleaseSwapchainImage");
        ownership.didRelease();
    }
    bool releaseAcquired() {
        if (!ownership.acquired)
            return true;
        if (!waitImage())
            return false;
        releaseWaited();
        return true;
    }
    bool upload(ID3D11DeviceContext *context, const uint8_t *bytes) {
        if (!waitImage())
            return false;
        uploadWaited(context, bytes);
        return true;
    }
    XrSwapchainSubImage subimage() const {
        return {handle, {{0, 0}, {int32_t(width), int32_t(height)}}, 0};
    }
};

struct Frame {
    Api &api;
    XrSession session;
    XrTime time;
    bool active = true;
    static inline unsigned rejectedFrames = 0, droppedLayers = 0; // Process totals (Frame totals line).
    Frame(Api &a, XrSession s, XrTime t) : api(a), session(s), time(t) {}
    void rejected(XrResult result, const std::vector<const XrCompositionLayerBaseHeader *> &layers) {
        static unsigned reports = 0;
        ++rejectedFrames;
        if (reports >= 8) return;
        ++reports;
        char line[256];
        std::snprintf(line, sizeof line, "xrEndFrame rejected %d with %u layers; frame dropped", int(result),
                      unsigned(layers.size()));
        api.log.write(line);
        for (const auto *layer : layers) {
            if (!layer) continue;
            XrPosef pose{};
            if (layer->type == XR_TYPE_COMPOSITION_LAYER_QUAD)
                pose = reinterpret_cast<const XrCompositionLayerQuad *>(layer)->pose;
            else if (layer->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                const auto *projection = reinterpret_cast<const XrCompositionLayerProjection *>(layer);
                for (uint32_t v = 0; v < projection->viewCount && projection->views; ++v) {
                    const auto &view = projection->views[v];
                    const auto &q = view.pose.orientation;
                    const auto &r = view.subImage.imageRect;
                    std::snprintf(line, sizeof line, "  projection view %u q=%.6g,%.6g,%.6g,%.6g p=%.6g,%.6g,%.6g fov=%.3f,%.3f,%.3f,%.3f rect=%d,%d %dx%d layer=%u",
                                  v, q.x, q.y, q.z, q.w, view.pose.position.x, view.pose.position.y, view.pose.position.z,
                                  view.fov.angleLeft, view.fov.angleRight, view.fov.angleUp, view.fov.angleDown,
                                  r.offset.x, r.offset.y, r.extent.width, r.extent.height, view.subImage.imageArrayIndex);
                    api.log.write(line);
                }
                continue;
            }
            const auto &q = pose.orientation;
            std::snprintf(line, sizeof line, "  layer type=%d q=%.6g,%.6g,%.6g,%.6g p=%.6g,%.6g,%.6g", int(layer->type),
                          q.x, q.y, q.z, q.w, pose.position.x, pose.position.y, pose.position.z);
            api.log.write(line);
            if (layer->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
                const auto *quad = reinterpret_cast<const XrCompositionLayerQuad *>(layer);
                const auto &r = quad->subImage.imageRect;
                std::snprintf(line, sizeof line, "    quad at %p swapchain=%llx rect=%d,%d %dx%d index=%u size=%.3gx%.3g flags=%llx eyes=%d",
                              static_cast<const void *>(quad), static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(quad->subImage.swapchain)),
                              r.offset.x, r.offset.y, r.extent.width, r.extent.height, quad->subImage.imageArrayIndex, quad->size.width,
                              quad->size.height, static_cast<unsigned long long>(quad->layerFlags), int(quad->eyeVisibility));
                api.log.write(line);
            }
        }
    }
    ~Frame() {
        if (active) {
            XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
            end.displayTime = time;
            end.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
            api.cleanup(api.EndFrame(session, &end), "xrEndFrame zero layers during unwind");
        }
    }
    // A pose the runtime would reject (non-finite, or a quaternion far from
    // unit length) loses only its own layer; near-unit quaternions are
    // renormalised. One bad pose used to drop the whole frame (POSE_INVALID).
    static bool sanePose(XrPosef &pose) {
        auto &q = pose.orientation;
        const auto &p = pose.position;
        const float n = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
        if (!std::isfinite(n) || n < .5f || n > 1.5f || !std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(p.z))
            return false;
        q = {q.x / n, q.y / n, q.z / n, q.w / n};
        return true;
    }
    std::vector<const XrCompositionLayerBaseHeader *> sanitized;
    const std::vector<const XrCompositionLayerBaseHeader *> &sanitize(const std::vector<const XrCompositionLayerBaseHeader *> &layers) {
        sanitized.clear();
        for (const auto *layer : layers) {
            if (!layer) continue;
            bool ok = true;
            if (layer->type == XR_TYPE_COMPOSITION_LAYER_QUAD)
                ok = sanePose(const_cast<XrCompositionLayerQuad *>(reinterpret_cast<const XrCompositionLayerQuad *>(layer))->pose);
            else if (layer->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                const auto *projection = reinterpret_cast<const XrCompositionLayerProjection *>(layer);
                for (uint32_t v = 0; v < projection->viewCount && projection->views && ok; ++v)
                    ok = sanePose(const_cast<XrCompositionLayerProjectionView &>(projection->views[v]).pose);
            }
            if (ok) sanitized.push_back(layer);
            else ++droppedLayers;
        }
        return sanitized;
    }
    XrResult submit(const std::vector<const XrCompositionLayerBaseHeader *> &submitted) {
        const auto &layers = sanitize(submitted);
        XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
        end.displayTime = time;
        end.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;
        end.layerCount = uint32_t(layers.size());
        end.layers = layers.empty() ? nullptr : layers.data();
        // Khronos recommends discarding failed submissions rather than retrying
        // xrEndFrame with different parameters. Close our frame guard on attempt.
        active = false;
        const XrResult result = api.EndFrame(session, &end);
        // A rejected layer set loses one frame, not the VR session.
        if (result == XR_ERROR_POSE_INVALID || result == XR_ERROR_LAYER_INVALID ||
            result == XR_ERROR_SWAPCHAIN_RECT_INVALID || result == XR_ERROR_VALIDATION_FAILURE) {
            rejected(result, layers);
            return result;
        }
        api.check(result, "xrEndFrame");
        return result;
    }
};

struct Actions {
    XrActionSet set = XR_NULL_HANDLE;
    XrPath hand[2]{};
    XrAction aim{}, grip{}, haptic{};
    // Every control, one action each (common/bindings.hpp), by BindAction.
    XrAction act[BindActionCount]{};
    XrAction &action(BindAction a) { return act[unsigned(a)]; }
    // Finger sensing for the vehicle hands (ABI19): the thumb resting on the controller (face
    // buttons, stick, pad, thumbrest), the index finger on the trigger, and the grip's analog curl.
    XrAction thumbTouch{}, triggerTouch{}, gripCurl{};
    // XR_EXT_hand_tracking: per-finger curl from tracked joints (Index finger sensing, hand tracking).
    PFN_xrCreateHandTrackerEXT createHandTracker = nullptr;
    PFN_xrDestroyHandTrackerEXT destroyHandTracker = nullptr;
    PFN_xrLocateHandJointsEXT locateHandJoints = nullptr;
    XrHandTrackerEXT handTracker[2]{};
    XrSpace aimSpace[2]{}, gripSpace[2]{};
    // XR_EXT_eye_gaze_interaction: one gaze pose without subaction paths.
    XrAction gaze{};
    XrSpace gazeSpace{};
    bool gazeEnabled = false;
    XrPath currentProfile[2]{};
    // What the controls are bound to (the runtime's bound sources, else the suggested
    // defaults of the profile in hand), refreshed when the profile or binding changes:
    // the buttons sharing each hand's zoom source, the grab threshold (a force
    // sensor squeezes lighter), menu prompt glyphs and the names text prompts show.
    struct SuggestedProfile { XrPath path; unsigned kind; const char *axis; bool analogGrip; };
    std::vector<SuggestedProfile> suggestedProfiles;
    PFN_xrEnumerateBoundSourcesForAction enumerateBoundSources = nullptr;
    PFN_xrGetInputSourceLocalizedName localizedSourceName = nullptr;
    bool bindingsDirty = true;
    unsigned bindingRefreshes = 0;
    uint32_t zoomShared[2]{}, promptGlyphs = 0;
    float grabThreshold[2]{.65f, .65f};
    char promptNames[PromptNameCount][40]{};
    bool wheelForceDown[2]{};
    ActionStream primaryStream[2], zoomStream[2], gripPoseStream[2];
    // The grips' velocities located with the latest sample (published beside it).
    HandVelocity gripVelocity[2]{};
    SqueezeAdmission squeeze[2];
    WheelOpenGate wheelGate[2];
    void invalidateStreams() {
        bindingsDirty = true; // A profile change or a rebinding (no per-hand identifier).
        for (unsigned h = 0; h != 2; ++h) {
            wheelGate[h].sample(false, false, false);
            primaryStream[h].invalidate();
            zoomStream[h].invalidate();
            gripPoseStream[h].invalidate();
            squeeze[h].invalidate();
        }
    }
    XrPath path(Api &api, XrInstance instance, const char *name) {
        XrPath result = XR_NULL_PATH;
        api.check(api.StringToPath(instance, name, &result), "xrStringToPath");
        return result;
    }
    XrAction createAction(Api &api, const char *name, const char *label, XrActionType type) {
        XrActionCreateInfo create{XR_TYPE_ACTION_CREATE_INFO};
        std::snprintf(create.actionName, sizeof(create.actionName), "%s", name);
        std::snprintf(create.localizedActionName, sizeof(create.localizedActionName), "%s", label);
        create.actionType = type;
        create.countSubactionPaths = 2;
        create.subactionPaths = hand;
        XrAction result = XR_NULL_HANDLE;
        api.check(api.CreateAction(set, &create, &result), "xrCreateAction");
        return result;
    }
    void createGaze(Api &api, XrInstance instance) {
        XrActionCreateInfo create{XR_TYPE_ACTION_CREATE_INFO};
        std::snprintf(create.actionName, sizeof(create.actionName), "eye_gaze");
        std::snprintf(create.localizedActionName, sizeof(create.localizedActionName), "Eye gaze (foveation)");
        create.actionType = XR_ACTION_TYPE_POSE_INPUT;
        api.check(api.CreateAction(set, &create, &gaze), "xrCreateAction eye gaze");
        XrActionSuggestedBinding binding{gaze, path(api, instance, "/user/eyes_ext/input/gaze_ext/pose")};
        XrInteractionProfileSuggestedBinding suggestion{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
        suggestion.interactionProfile = path(api, instance, "/interaction_profiles/ext/eye_gaze_interaction");
        suggestion.countSuggestedBindings = 1;
        suggestion.suggestedBindings = &binding;
        const XrResult result = api.SuggestInteractionProfileBindings(instance, &suggestion);
        gazeEnabled = XR_SUCCEEDED(result);
        if (!gazeEnabled) api.log.result("Eye gaze binding", result);
    }
    // Why the last gaze sample was refused (diagnostics) and its sample age.
    enum class GazeMiss : uint8_t { None, Inactive, Locate, Untracked, Stale, NotFinite };
    GazeMiss gazeMiss = GazeMiss::None;
    XrSpaceLocationFlags gazeFlags = 0;
    double gazeAgeMs = 0;
    // Gaze direction in `space` at `time`; false while eye tracking is unavailable,
    // untracked, or its sample is older than GazeStaleMs (a streamed headset's eye
    // tracker can stall while its head tracking goes on).
    static constexpr double GazeStaleMs = 250;
    bool gazeDirection(Api &api, XrSession session, XrSpace space, XrTime time, Vec3 &direction) {
        if (!gazeEnabled || !gazeSpace) return false;
        XrActionStateGetInfo info{XR_TYPE_ACTION_STATE_GET_INFO};
        info.action = gaze;
        XrActionStatePose state{XR_TYPE_ACTION_STATE_POSE};
        if (XR_FAILED(api.GetActionStatePose(session, &info, &state)) || !state.isActive) { gazeMiss = GazeMiss::Inactive; return false; }
        XrEyeGazeSampleTimeEXT sampleTime{XR_TYPE_EYE_GAZE_SAMPLE_TIME_EXT};
        XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
        location.next = &sampleTime;
        if (XR_FAILED(api.LocateSpace(gazeSpace, space, time, &location))) { gazeMiss = GazeMiss::Locate; return false; }
        gazeFlags = location.locationFlags;
        constexpr XrSpaceLocationFlags needed = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
        if ((location.locationFlags & needed) != needed) { gazeMiss = GazeMiss::Untracked; return false; }
        gazeAgeMs = sampleTime.time > 0 && time > sampleTime.time ? double(time - sampleTime.time) / 1e6 : 0;
        if (gazeAgeMs > GazeStaleMs) { gazeMiss = GazeMiss::Stale; return false; }
        const auto &q = location.pose.orientation;
        direction = rotate(normalize(Quat{q.x, q.y, q.z, q.w}), {0, 0, -1});
        if (!std::isfinite(direction.x) || !std::isfinite(direction.y) || !std::isfinite(direction.z)) { gazeMiss = GazeMiss::NotFinite; return false; }
        gazeMiss = GazeMiss::None;
        return true;
    }
    void create(Api &api, XrInstance instance, XrSession session, const std::vector<std::string> &profileExtensions, bool eyeGaze = false) {
        hand[0] = path(api, instance, "/user/hand/left");
        hand[1] = path(api, instance, "/user/hand/right");
        XrActionSetCreateInfo create{XR_TYPE_ACTION_SET_CREATE_INFO};
        std::strcpy(create.actionSetName, "ss2vr");
        std::strcpy(create.localizedActionSetName, "Serious Sam 2 VR");
        api.check(api.CreateActionSet(instance, &create, &set), "xrCreateActionSet");
        aim = createAction(api, "aim", "Aim pose", XR_ACTION_TYPE_POSE_INPUT);
        grip = createAction(api, "grip", "Weapon attachment pose", XR_ACTION_TYPE_POSE_INPUT);
        haptic = createAction(api, "feedback", "Weapon and damage feedback", XR_ACTION_TYPE_VIBRATION_OUTPUT);
        // Every control is its own action (SteamVR's binding screen lists each under
        // "Serious Sam 2 VR" and can move it); common/bindings.hpp suggests the defaults.
        for (unsigned a = 0; a != BindActionCount; ++a) {
            const auto &info = bindActionInfo(BindAction(a));
            act[a] = createAction(api, info.name, info.label,
                info.type == BindType::Boolean ? XR_ACTION_TYPE_BOOLEAN_INPUT :
                info.type == BindType::Float ? XR_ACTION_TYPE_FLOAT_INPUT : XR_ACTION_TYPE_VECTOR2F_INPUT);
        }
        thumbTouch = createAction(api, "thumb_touch", "Hands: thumb on the controller", XR_ACTION_TYPE_BOOLEAN_INPUT);
        triggerTouch = createAction(api, "trigger_touch", "Hands: finger on the trigger", XR_ACTION_TYPE_BOOLEAN_INPUT);
        gripCurl = createAction(api, "grip_curl", "Hands: grip curl", XR_ACTION_TYPE_FLOAT_INPUT);
        // Optional queries for what each action is bound to (core 1.0, but a failure
        // only means the suggested defaults stand in).
        PFN_xrVoidFunction fn = nullptr;
        if (XR_SUCCEEDED(api.GetInstanceProcAddr(instance, "xrEnumerateBoundSourcesForAction", &fn)) && fn)
            enumerateBoundSources = reinterpret_cast<PFN_xrEnumerateBoundSourcesForAction>(fn);
        fn = nullptr;
        if (XR_SUCCEEDED(api.GetInstanceProcAddr(instance, "xrGetInputSourceLocalizedName", &fn)) && fn)
            localizedSourceName = reinterpret_cast<PFN_xrGetInputSourceLocalizedName>(fn);
        suggest(api, instance, profileExtensions);
        if (eyeGaze) createGaze(api, instance);
        XrSessionActionSetsAttachInfo attach{XR_TYPE_SESSION_ACTION_SETS_ATTACH_INFO};
        attach.countActionSets = 1;
        attach.actionSets = &set;
        api.check(api.AttachSessionActionSets(session, &attach), "xrAttachSessionActionSets");
        for (unsigned h = 0; h != 2; ++h) {
            XrActionSpaceCreateInfo space{XR_TYPE_ACTION_SPACE_CREATE_INFO};
            space.action = aim;
            space.subactionPath = hand[h];
            space.poseInActionSpace.orientation.w = 1;
            api.check(api.CreateActionSpace(session, &space, &aimSpace[h]), "xrCreateActionSpace aim");
            space.action = grip;
            api.check(api.CreateActionSpace(session, &space, &gripSpace[h]), "xrCreateActionSpace grip");
        }
        if (gazeEnabled) {
            XrActionSpaceCreateInfo space{XR_TYPE_ACTION_SPACE_CREATE_INFO};
            space.action = gaze;
            space.poseInActionSpace.orientation.w = 1;
            gazeEnabled = XR_SUCCEEDED(api.CreateActionSpace(session, &space, &gazeSpace));
        }
    }
    void suggest(Api &api, XrInstance instance, const std::vector<std::string> &extensions) {
        // kind: 0 ABXY with a thumbstick (Touch and its relatives), 1 Index, 2 Vive
        // wand, 3 WMR / Odyssey, 4 Valve Frame, 5 Khronos simple controller.
        // An extension profile is suggested only when its extension was enabled.
        struct Profile {
            const char *name, *extension, *axis;
            bool analogGrip;
            unsigned kind;
        };
        const Profile profiles[] = {
            {"/interaction_profiles/oculus/touch_controller", nullptr, "thumbstick", true, 0},
            {"/interaction_profiles/valve/index_controller", nullptr, "thumbstick", true, 1},
            {"/interaction_profiles/htc/vive_controller", nullptr, "trackpad", false, 2},
            {"/interaction_profiles/microsoft/motion_controller", nullptr, "thumbstick", false, 3},
            {"/interaction_profiles/valve/frame_controller_valve", "XR_VALVE_frame_controller_interaction", "thumbstick", true, 4},
            {"/interaction_profiles/khr/simple_controller", nullptr, nullptr, false, 5},
            {"/interaction_profiles/facebook/touch_controller_pro", "XR_FB_touch_controller_pro", "thumbstick", true, 0},
            {"/interaction_profiles/meta/touch_controller_plus", "XR_META_touch_controller_plus", "thumbstick", true, 0},
            {"/interaction_profiles/hp/mixed_reality_controller", "XR_EXT_hp_mixed_reality_controller", "thumbstick", true, 0},
            {"/interaction_profiles/bytedance/pico4_controller", "XR_BD_controller_interaction", "thumbstick", true, 0},
            {"/interaction_profiles/htc/vive_cosmos_controller", "XR_HTC_vive_cosmos_controller_interaction", "thumbstick", false, 0},
            {"/interaction_profiles/htc/vive_focus3_controller", "XR_HTC_vive_focus3_controller_interaction", "thumbstick", false, 0},
            {"/interaction_profiles/samsung/odyssey_controller", "XR_EXT_samsung_odyssey_controller", "thumbstick", false, 3}};
        unsigned accepted = 0;
        for (const auto &profile : profiles) {
            if (profile.extension && std::find(extensions.begin(), extensions.end(), profile.extension) == extensions.end())
                continue;
            std::vector<XrActionSuggestedBinding> bindings;
            auto bind = [&](XrAction a, unsigned h, const std::string &component) {
                const std::string name =
                    std::string(h ? "/user/hand/right/input/" : "/user/hand/left/input/") + component;
                bindings.push_back({a, path(api, instance, name.c_str())});
            };
            for (unsigned h = 0; h != 2; ++h) {
                bind(aim, h, "aim/pose");
                bind(grip, h, "grip/pose");
                bindings.push_back(
                    {haptic, path(api, instance,
                                  h ? "/user/hand/right/output/haptic" : "/user/hand/left/output/haptic")});
            }
            // Defaults only (common/bindings.hpp); the runtime's binding screen moves them.
            // Unconfirmed paths go last, so a refused suggestion can drop just them.
            for (const auto &s : suggestedBindings(profile.kind, profile.axis, profile.analogGrip))
                if (const XrAction a = act[unsigned(s.action)]; a && !unconfirmedComponent(profile.kind, s.component))
                    bind(a, s.hand, s.component);
            const size_t confirmed = bindings.size();
            for (const auto &s : suggestedBindings(profile.kind, profile.axis, profile.analogGrip))
                if (const XrAction a = act[unsigned(s.action)]; a && unconfirmedComponent(profile.kind, s.component))
                    bind(a, s.hand, s.component);
            const size_t unconfirmed = bindings.size() - confirmed;
            // Finger sensing (registry paths of these core profiles only: an unsupported path
            // would make the runtime refuse the whole profile's bindings).
            const std::string name = profile.name;
            for (unsigned h = 0; h != 2; ++h) {
                if (profile.analogGrip) bind(gripCurl, h, "squeeze/value");
                if (name == "/interaction_profiles/oculus/touch_controller") {
                    for (const char *c : {h ? "a/touch" : "x/touch", h ? "b/touch" : "y/touch", "thumbstick/touch", "thumbrest/touch"})
                        bind(thumbTouch, h, c);
                    bind(triggerTouch, h, "trigger/touch");
                } else if (name == "/interaction_profiles/valve/index_controller") {
                    for (const char *c : {"a/touch", "b/touch", "thumbstick/touch", "trackpad/touch"}) bind(thumbTouch, h, c);
                    bind(triggerTouch, h, "trigger/touch");
                } else if (name == "/interaction_profiles/htc/vive_controller" ||
                           name == "/interaction_profiles/microsoft/motion_controller") {
                    bind(thumbTouch, h, "trackpad/touch");
                }
            }
            XrInteractionProfileSuggestedBinding suggestion{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
            suggestion.interactionProfile = path(api, instance, profile.name);
            suggestion.countSuggestedBindings = uint32_t(bindings.size());
            suggestion.suggestedBindings = bindings.data();
            XrResult result = api.SuggestInteractionProfileBindings(instance, &suggestion);
            if (result == XR_ERROR_PATH_UNSUPPORTED && unconfirmed) {
                // The unconfirmed default paths sit right after the other defaults: retry
                // without the unconfirmed defaults (those actions stay bindable by the user).
                api.log.result((std::string(profile.name) + " (with unconfirmed default paths)").c_str(), result);
                bindings.erase(bindings.begin() + std::ptrdiff_t(confirmed), bindings.begin() + std::ptrdiff_t(confirmed + unconfirmed));
                suggestion.countSuggestedBindings = uint32_t(bindings.size());
                suggestion.suggestedBindings = bindings.data();
                result = api.SuggestInteractionProfileBindings(instance, &suggestion);
            }
            if (result != XR_SUCCESS) {
                api.log.result(profile.name,
                               result); // One profile's unsupported paths do not spoil the others.
                if (result != XR_ERROR_PATH_UNSUPPORTED)
                    api.check(result, "xrSuggestInteractionProfileBindings");
            } else {
                ++accepted;
                suggestedProfiles.push_back({path(api, instance, profile.name), profile.kind, profile.axis, profile.analogGrip});
            }
        }
        if (!accepted)
            throw std::runtime_error("Runtime rejected every controller binding profile");
    }
    XrActionStateGetInfo get(XrAction a, unsigned h) const {
        XrActionStateGetInfo info{XR_TYPE_ACTION_STATE_GET_INFO};
        info.action = a;
        info.subactionPath = hand[h];
        return info;
    }
    bool boolean(Api &api, XrSession session, XrAction a, unsigned h) {
        const auto state = booleanState(api, session, a, h);
        return state.isActive && state.currentState;
    }
    XrActionStateBoolean booleanState(Api &api, XrSession session, XrAction a, unsigned h) {
        auto info = get(a, h);
        XrActionStateBoolean state{XR_TYPE_ACTION_STATE_BOOLEAN};
        api.check(api.GetActionStateBoolean(session, &info, &state), "xrGetActionStateBoolean");
        return state;
    }
    // A vector action's value on one hand, clamped; centred while inactive or malformed.
    XrVector2f vector2(Api &api, XrSession session, BindAction a, unsigned h) {
        auto info = get(action(a), h);
        XrActionStateVector2f axis{XR_TYPE_ACTION_STATE_VECTOR2F};
        api.check(api.GetActionStateVector2f(session, &info, &axis), "xrGetActionStateVector2f");
        if (!axis.isActive || !std::isfinite(axis.currentState.x) || !std::isfinite(axis.currentState.y)) return {0, 0};
        return {std::clamp(axis.currentState.x, -1.f, 1.f), std::clamp(axis.currentState.y, -1.f, 1.f)};
    }
    XrActionStateFloat floatState(Api &api, XrSession session, XrAction a, unsigned h) {
        auto info = get(a, h);
        XrActionStateFloat state{XR_TYPE_ACTION_STATE_FLOAT};
        api.check(api.GetActionStateFloat(session, &info, &state), "xrGetActionStateFloat");
        return state;
    }
    // Hand trackers for XR_EXT_hand_tracking (both or neither); false when unavailable.
    bool createHandTrackers(Api &api, XrInstance instance, XrSession session) {
        PFN_xrVoidFunction fn = nullptr;
        if (XR_FAILED(api.GetInstanceProcAddr(instance, "xrCreateHandTrackerEXT", &fn)) || !fn) return false;
        createHandTracker = reinterpret_cast<PFN_xrCreateHandTrackerEXT>(fn);
        if (XR_FAILED(api.GetInstanceProcAddr(instance, "xrDestroyHandTrackerEXT", &fn)) || !fn) return false;
        destroyHandTracker = reinterpret_cast<PFN_xrDestroyHandTrackerEXT>(fn);
        if (XR_FAILED(api.GetInstanceProcAddr(instance, "xrLocateHandJointsEXT", &fn)) || !fn) return false;
        locateHandJoints = reinterpret_cast<PFN_xrLocateHandJointsEXT>(fn);
        for (unsigned h = 0; h != 2; ++h) {
            XrHandTrackerCreateInfoEXT info{XR_TYPE_HAND_TRACKER_CREATE_INFO_EXT};
            info.hand = h ? XR_HAND_RIGHT_EXT : XR_HAND_LEFT_EXT;
            info.handJointSet = XR_HAND_JOINT_SET_DEFAULT_EXT;
            if (XR_FAILED(createHandTracker(session, &info, &handTracker[h]))) {
                destroyHandTrackers();
                return false;
            }
        }
        return true;
    }
    void destroyHandTrackers() noexcept {
        for (auto &t : handTracker) {
            if (t && destroyHandTracker) destroyHandTracker(t);
            t = XR_NULL_HANDLE;
        }
    }
    // Touches, grip curl and tracked finger curl for one hand (ABI19 Input finger fields).
    void sampleFingers(Api &api, XrSession session, XrSpace local, XrTime time, Input &input, unsigned h) {
        const auto thumb = booleanState(api, session, thumbTouch, h);
        const auto onTrigger = booleanState(api, session, triggerTouch, h);
        const auto curl = floatState(api, session, gripCurl, h);
        if (thumb.isActive) {
            input.fingerTouchActive[h] |= ThumbTouch;
            if (thumb.currentState) input.fingerTouch[h] |= ThumbTouch;
        }
        if (onTrigger.isActive) {
            input.fingerTouchActive[h] |= TriggerTouch;
            if (onTrigger.currentState) input.fingerTouch[h] |= TriggerTouch;
        }
        if (curl.isActive && std::isfinite(curl.currentState)) {
            input.squeezeValueActiveMask |= 1u << h;
            input.squeezeValue[h] = std::clamp(curl.currentState, 0.f, 1.f);
        }
        if (!handTracker[h] || !locateHandJoints) return;
        XrHandJointsLocateInfoEXT info{XR_TYPE_HAND_JOINTS_LOCATE_INFO_EXT};
        info.baseSpace = local;
        info.time = time;
        XrHandJointLocationEXT joints[XR_HAND_JOINT_COUNT_EXT]{};
        XrHandJointLocationsEXT located{XR_TYPE_HAND_JOINT_LOCATIONS_EXT};
        located.jointCount = XR_HAND_JOINT_COUNT_EXT;
        located.jointLocations = joints;
        if (XR_FAILED(locateHandJoints(handTracker[h], &info, &located)) || !located.isActive) return;
        Vec3 position[XR_HAND_JOINT_COUNT_EXT];
        for (unsigned j = 0; j != XR_HAND_JOINT_COUNT_EXT; ++j) {
            if (!(joints[j].locationFlags & XR_SPACE_LOCATION_POSITION_VALID_BIT)) return;
            position[j] = {joints[j].pose.position.x, joints[j].pose.position.y, joints[j].pose.position.z};
        }
        const FingerCurl c = fingerCurlFromJoints(position);
        for (unsigned f = 0; f != FingerCount; ++f) input.fingerCurl[h][f] = c.curl[f];
        input.fingerCurlValidMask |= 1u << h;
    }
    void sample(Api &api, XrInstance instance, XrSession session, XrSpace local, XrTime time, Input &input, bool validViews) {
        gripVelocity[0] = gripVelocity[1] = {};
        XrActiveActionSet active{set, XR_NULL_PATH};
        XrActionsSyncInfo sync{XR_TYPE_ACTIONS_SYNC_INFO};
        sync.countActiveActionSets = 1;
        sync.activeActionSets = &active;
        // Without input focus (the runtime's own menu is open, or the session is not
        // shown) no action is read: the sample keeps its head and carries no control.
        // The runtime reports that state by event and by xrSyncActions; either is enough.
        const XrResult result = inputFocused(input) ? api.SyncActions(session, &sync) : XR_SESSION_NOT_FOCUSED;
        if (result == XR_SESSION_NOT_FOCUSED) {
            if (input.focused) input.focused = SessionVisible;
            for (unsigned h = 0; h != 2; ++h) {
                squeeze[h].sample(0, false, false, false);
                if (wheelGate[h].sample(false, false, false)) input.blockedWheels |= 1u << h;
                gripPoseStream[h].sample(false);
                input.wheelInputEpoch[h] = squeeze[h].epoch;
            }
            return;
        }
        api.check(result, "xrSyncActions");
        input.promptGlyphs = promptGlyphs;
        std::memcpy(input.bindingNames, promptNames, sizeof promptNames);
        uint32_t squeezeSources[2]{};
        bool squeezeValuesValid[2]{}, wheelOpenActive[2]{}, wheelOpenDown[2]{}, recenterDown = false;
        for (unsigned h = 0; h != 2; ++h) {
            XrInteractionProfileState profile{XR_TYPE_INTERACTION_PROFILE_STATE};
            api.check(api.GetCurrentInteractionProfile(session, hand[h], &profile), "xrGetCurrentInteractionProfile");
            if (profile.interactionProfile != currentProfile[h]) {
                currentProfile[h] = profile.interactionProfile;
                char pathName[XR_MAX_PATH_LENGTH] = "<none>";
                uint32_t length = 0;
                if (profile.interactionProfile) {
                    const auto result = api.PathToString(instance, profile.interactionProfile,
                        sizeof(pathName), &length, pathName);
                    if (XR_FAILED(result)) {
                        std::strcpy(pathName, "<unavailable>");
                        api.log.result("Interaction profile diagnostic", result);
                    }
                }
                char description[XR_MAX_PATH_LENGTH + 48];
                std::snprintf(description, sizeof(description), "OpenXR %s profile: %s",
                              h ? "right" : "left", pathName);
                api.log.write(description);
                primaryStream[h].invalidate();
                zoomStream[h].invalidate();
                gripPoseStream[h].invalidate();
                squeeze[h].invalidate();
                wheelGate[h].sample(false, false, false); // A profile change is a loss, not a release.
                wheelForceDown[h] = false;
                bindingsDirty = true;
            }
            auto info = get(aim, h);
            XrActionStatePose state{XR_TYPE_ACTION_STATE_POSE};
            api.check(api.GetActionStatePose(session, &info, &state), "xrGetActionStatePose");
            if (state.isActive) {
                XrSpaceLocation location{XR_TYPE_SPACE_LOCATION};
                api.check(api.LocateSpace(aimSpace[h], local, time, &location), "xrLocateSpace aim");
                location.locationFlags = labHandFlags(location.locationFlags);
                if (located(location)) {
                    input.hand[h] = pose(location.pose);
                    input.handValid[h] = 1;
                }
            }
            auto gripInfo = get(grip, h);
            XrActionStatePose gripState{XR_TYPE_ACTION_STATE_POSE};
            api.check(api.GetActionStatePose(session, &gripInfo, &gripState), "xrGetActionStatePose grip");
            gripVelocity[h] = {};
            if (gripState.isActive) {
                // The runtime's own hand velocity (throws): far steadier than differencing
                // poses whose game-side timestamps are coarse.
                XrSpaceVelocity velocity{XR_TYPE_SPACE_VELOCITY};
                XrSpaceLocation location{XR_TYPE_SPACE_LOCATION, &velocity};
                api.check(api.LocateSpace(gripSpace[h], local, time, &location), "xrLocateSpace grip");
                location.locationFlags = labHandFlags(location.locationFlags);
                if (located(location)) {
                    input.grip[h] = pose(location.pose);
                    input.gripValid[h] = 1;
                    const auto finiteVec = [](const XrVector3f &v) {
                        return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z) &&
                               v.x * v.x + v.y * v.y + v.z * v.z < 1e4f; // 100 m/s or rad/s: a glitch, not a hand.
                    };
                    if ((velocity.velocityFlags & XR_SPACE_VELOCITY_LINEAR_VALID_BIT) && finiteVec(velocity.linearVelocity)) {
                        gripVelocity[h].linear = {velocity.linearVelocity.x, velocity.linearVelocity.y, velocity.linearVelocity.z};
                        gripVelocity[h].valid |= LinearVelocityValid;
                    }
                    if ((velocity.velocityFlags & XR_SPACE_VELOCITY_ANGULAR_VALID_BIT) && finiteVec(velocity.angularVelocity)) {
                        gripVelocity[h].angular = {velocity.angularVelocity.x, velocity.angularVelocity.y, velocity.angularVelocity.z};
                        gripVelocity[h].valid |= AngularVelocityValid;
                    }
                }
            }
            gripPoseStream[h].sample(rideGripPoseEligible(input,h));
            if (!input.focused)
                continue;
            auto triggerInfo = get(action(BindAction::Fire), h);
            XrActionStateFloat triggerState{XR_TYPE_ACTION_STATE_FLOAT};
            api.check(api.GetActionStateFloat(session, &triggerInfo, &triggerState), "xrGetActionStateFloat trigger");
            const auto primary = primaryActionSample(primaryStream[h], triggerState.isActive != XR_FALSE,
                                                     triggerState.currentState);
            input.primaryInputGeneration[h] = primary.generation;
            if (primary.active) {
                input.primaryActiveMask |= 1u << h;
                input.trigger[h] = primary.value;
            }
            sampleFingers(api, session, local, time, input, h);
            // Move and turn, as bound on this hand; the hand's own stick (its weapon
            // wheel's selection) is whichever of the two is deflected more there.
            const XrVector2f move = vector2(api, session, BindAction::Move, h), turn = vector2(api, session, BindAction::Turn, h);
            input.move[h][0] = move.x; input.move[h][1] = move.y;
            input.turn[h][0] = turn.x; input.turn[h][1] = turn.y;
            const bool turnLarger = turn.x * turn.x + turn.y * turn.y > move.x * move.x + move.y * move.y;
            input.axis[h][0] = turnLarger ? turn.x : move.x;
            input.axis[h][1] = turnLarger ? turn.y : move.y;
            // Query both sources; an active malformed analog value is unavailable,
            // even when the boolean source is pressed. Preserve raw chord input.
            const auto wheelClick = booleanState(api, session, action(BindAction::Grab), h);
            const auto wheelAnalog = floatState(api, session, action(BindAction::GrabValue), h);
            const auto rawSqueeze = squeezeSample(wheelClick.isActive != XR_FALSE, wheelClick.currentState,
                wheelAnalog.isActive != XR_FALSE, wheelAnalog.currentState, grabThreshold[h]);
            squeezeSources[h] = rawSqueeze.sources;
            squeezeValuesValid[h] = rawSqueeze.valid;
            if (rawSqueeze.down) input.buttons[h] |= Wheel;
            const auto openState = booleanState(api, session, action(BindAction::WheelOpen), h);
            const auto openForce = floatState(api, session, action(BindAction::WheelOpenForce), h);
            const bool forceActive = openForce.isActive != XR_FALSE && std::isfinite(openForce.currentState);
            wheelForceDown[h] = forceActive && openForce.currentState > (wheelForceDown[h] ? .12f : .25f);
            wheelOpenActive[h] = openState.isActive != XR_FALSE || forceActive;
            wheelOpenDown[h] = (openState.isActive && openState.currentState) || wheelForceDown[h];
            // Every other boolean action sets its own bit and nothing else: no action
            // stands in for another, whichever buttons they share.
            for (unsigned a = 0; a != BindActionCount; ++a) {
                const auto &info = bindActionInfo(BindAction(a));
                if (info.type != BindType::Boolean || !info.button || info.button == Wheel || info.button == Recenter) continue;
                if (boolean(api, session, act[a], h)) input.buttons[h] |= info.button;
            }
            recenterDown = boolean(api, session, action(BindAction::Recenter), h) || recenterDown;
            // Sniper zoom: its own action per hand; what else is bound to its source there
            // is withheld while a sniper takes the press (contextualSniperButtons).
            const auto zoomState = booleanState(api, session, action(BindAction::Zoom), h);
            input.zoomSharedButtons[h] = zoomShared[h];
            const bool zoomActive = zoomStream[h].sample(zoomState.isActive != XR_FALSE);
            input.zoomInputGeneration[h] = zoomStream[h].generation;
            if (zoomActive) {
                input.zoomActiveMask |= 1u << h;
                if (zoomState.currentState)
                    input.zoomDownMask |= 1u << h;
            }
        }
        applyRecenter(input, recenterDown);
        // What the controls are now bound to (used from the next sample on).
        if (bindingsDirty && (currentProfile[0] || currentProfile[1])) refreshBindings(api, instance, session);
        for (unsigned h = 0; h != 2; ++h) {
            const bool admitted = squeeze[h].sample(squeezeSources[h], squeezeValuesValid[h],
                (input.buttons[h] & Wheel) != 0,
                input.focused && input.headValid && input.handValid[h] && validViews && !recenterHeld(input));
            input.wheelInputEpoch[h] = squeeze[h].epoch;
            if (admitted) input.wheelAdmissionMask |= 1u << h;
            if (wheelGate[h].sample(wheelOpenActive[h], wheelOpenDown[h],
                    input.focused && input.headValid && input.handValid[h] && validViews && !recenterHeld(input)))
                input.blockedWheels |= 1u << h;
            if (wheelGate[h].down) input.buttons[h] |= WheelOpen;
        }
    }
    // Each action's bound source paths: the runtime's answer for the profiles in
    // hand, else (a query failed) the suggested defaults of those profiles.
    bool boundSources(Api &api, XrInstance instance, XrSession session, std::vector<std::string> (&out)[BindActionCount]) {
        if (!enumerateBoundSources) return false;
        for (unsigned a = 0; a != BindActionCount; ++a) {
            XrBoundSourcesForActionEnumerateInfo info{XR_TYPE_BOUND_SOURCES_FOR_ACTION_ENUMERATE_INFO};
            info.action = act[a];
            uint32_t count = 0;
            if (XR_FAILED(enumerateBoundSources(session, &info, 0, &count, nullptr))) return false;
            std::vector<XrPath> paths(count);
            if (count && XR_FAILED(enumerateBoundSources(session, &info, count, &count, paths.data()))) return false;
            paths.resize(std::min<size_t>(count, paths.size()));
            for (XrPath p : paths) {
                char name[XR_MAX_PATH_LENGTH]{};
                uint32_t length = 0;
                if (XR_FAILED(api.PathToString(instance, p, sizeof name, &length, name))) return false;
                out[a].push_back(name);
            }
        }
        return true;
    }
    void defaultSources(std::vector<std::string> (&out)[BindActionCount]) {
        for (unsigned h = 0; h != 2; ++h)
            for (const auto &profile : suggestedProfiles)
                if (profile.path == currentProfile[h])
                    for (const auto &s : suggestedBindings(profile.kind, profile.axis, profile.analogGrip))
                        if (s.hand == h)
                            out[unsigned(s.action)].push_back(std::string(h ? "/user/hand/right/input/" : "/user/hand/left/input/") + s.component);
    }
    std::string sourceName(Api &api, XrInstance instance, XrSession session, const std::string &source) {
        XrPath path = XR_NULL_PATH;
        if (localizedSourceName && XR_SUCCEEDED(api.StringToPath(instance, source.c_str(), &path))) {
            XrInputSourceLocalizedNameGetInfo info{XR_TYPE_INPUT_SOURCE_LOCALIZED_NAME_GET_INFO};
            info.sourcePath = path;
            info.whichComponents = XR_INPUT_SOURCE_LOCALIZED_NAME_USER_PATH_BIT | XR_INPUT_SOURCE_LOCALIZED_NAME_COMPONENT_BIT;
            char name[128]{};
            uint32_t length = 0;
            if (XR_SUCCEEDED(localizedSourceName(session, &info, sizeof name, &length, name)) && name[0]) return name;
        }
        return genericSourceName(source);
    }
    void refreshBindings(Api &api, XrInstance instance, XrSession session) {
        bindingsDirty = false;
        std::vector<std::string> sources[BindActionCount], defaults[BindActionCount];
        defaultSources(defaults);
        bool runtime = boundSources(api, instance, session, sources);
        // A hand in a known profile with nothing bound to fire is no answer (an empty
        // enumeration) rather than a binding: the defaults stand in.
        for (unsigned h = 0; h != 2 && runtime; ++h) {
            if (!currentProfile[h]) continue;
            bool fire = false;
            for (const auto &f : sources[unsigned(BindAction::Fire)]) fire = fire || parseSourcePath(f).hand == int(h);
            runtime = fire;
        }
        if (bindingRefreshes < 16) { // The runtime's raw answer (its path format), bounded.
            std::string raw = "Bound sources:";
            for (unsigned a = 0; a != BindActionCount; ++a)
                for (const auto &p : sources[a]) raw += std::string(" ") + bindActionName(BindAction(a)) + "=" + p;
            if (raw.size() > 1400) raw.resize(1400);
            for (size_t at = 0; at < raw.size(); at += 480) api.log.write(raw.substr(at, 480).c_str());
        }
        if (!runtime)
            for (unsigned a = 0; a != BindActionCount; ++a) sources[a] = defaults[a];
        for (unsigned h = 0; h != 2; ++h) {
            // Buttons sharing this hand's zoom source (same hand and component).
            zoomShared[h] = 0;
            for (const auto &zoom : sources[unsigned(BindAction::Zoom)]) {
                const SourcePath z = parseSourcePath(zoom);
                if (z.hand != int(h) || z.component.empty()) continue;
                for (unsigned a = 0; a != BindActionCount; ++a) {
                    const auto &info = bindActionInfo(BindAction(a));
                    if (info.type != BindType::Boolean || !info.button || BindAction(a) == BindAction::Zoom) continue;
                    for (const auto &other : sources[a]) {
                        const SourcePath o = parseSourcePath(other);
                        if (o.hand == z.hand && o.component == z.component) zoomShared[h] |= info.button;
                    }
                }
            }
            // A force sensor (Index grip force) squeezes lighter than a grip's travel.
            // A runtime path may name the component only (.../input/squeeze): its
            // feature is then the default's for that component.
            grabThreshold[h] = .65f;
            for (const auto &grab : sources[unsigned(BindAction::GrabValue)]) {
                const SourcePath g = parseSourcePath(grab);
                if (g.hand != int(h)) continue;
                bool force = grab.find("/force") != std::string::npos;
                if (grab.find('/', grab.find("/input/") + 7) == std::string::npos)
                    for (const auto &d : defaults[unsigned(BindAction::GrabValue)])
                        force = force || (parseSourcePath(d).hand == int(h) && parseSourcePath(d).component == g.component &&
                                          d.find("/force") != std::string::npos);
                if (force) grabThreshold[h] = .4f;
            }
        }
        promptGlyphs = PromptGlyphsKnown; // Read (even if no menu action is on a face button).
        for (unsigned i = 0; i != PromptFunctionCount; ++i)
            promptGlyphs |= promptGlyphByte(sources[unsigned(PromptFunctions[i])]) << (8 * i);
        struct Named { PromptName name; BindAction action; int hand; };
        static constexpr Named named[] = {{PromptName::Use, BindAction::Use, -1}, {PromptName::FireRight, BindAction::Fire, 1},
            {PromptName::FireLeft, BindAction::Fire, 0}, {PromptName::Reload, BindAction::Reload, -1},
            {PromptName::Netricsa, BindAction::Netricsa, -1}, {PromptName::Grenade, BindAction::Grenade, -1},
            {PromptName::Jump, BindAction::Jump, -1}};
        std::memset(promptNames, 0, sizeof promptNames);
        for (const auto &n : named)
            for (const auto &source : sources[unsigned(n.action)])
                if (n.hand < 0 || parseSourcePath(source).hand == n.hand) {
                    std::snprintf(promptNames[unsigned(n.name)], sizeof promptNames[0], "%s",
                                  sourceName(api, instance, session, source).c_str());
                    break;
                }
        if (bindingRefreshes++ >= 16) return;
        // What every control is bound to, in the host log (the user's own bindings included).
        std::string line = runtime ? "Bindings (runtime):" : "Bindings (suggested defaults):";
        for (unsigned a = 0; a != BindActionCount; ++a) {
            line += std::string(" ") + bindActionName(BindAction(a)) + "=";
            if (sources[a].empty()) line += "-";
            for (size_t i = 0; i != sources[a].size(); ++i) line += (i ? "+" : "") + genericSourceName(sources[a][i]);
            line += ";";
        }
        for (const char *p = line.c_str(); *p;) { // Bounded lines.
            const size_t n = std::min<size_t>(std::strlen(p), 480);
            api.log.write(std::string(p, n).c_str());
            p += n;
        }
        char extra[160];
        std::snprintf(extra, sizeof extra, "Bindings: zoom shares %x/%x, grab threshold %.2f/%.2f, prompt glyphs %08x",
                      zoomShared[0], zoomShared[1], double(grabThreshold[0]), double(grabThreshold[1]), promptGlyphs);
        api.log.write(extra);
    }
    bool pulse(Api &api, XrSession session, unsigned handIndex, float amplitude, XrDuration duration) {
        XrHapticActionInfo info{XR_TYPE_HAPTIC_ACTION_INFO};
        info.action = haptic;
        info.subactionPath = hand[handIndex];
        XrHapticVibration vibration{XR_TYPE_HAPTIC_VIBRATION};
        vibration.duration = duration;
        vibration.frequency = XR_FREQUENCY_UNSPECIFIED;
        vibration.amplitude = amplitude;
        const XrResult result =
            api.ApplyHapticFeedback(session, &info, reinterpret_cast<const XrHapticBaseHeader *>(&vibration));
        if (XR_FAILED(result)) {
            api.log.result("Optional controller haptics disabled", result);
            return false;
        }
        api.check(result, "xrApplyHapticFeedback");
        return !api.lossPending;
    }
    void stopFeedback(Api &api, XrSession session) noexcept {
        if (!haptic || !session)
            return;
        for (unsigned h = 0; h != 2; ++h) {
            XrHapticActionInfo info{XR_TYPE_HAPTIC_ACTION_INFO};
            info.action = haptic;
            info.subactionPath = hand[h];
            api.cleanup(api.StopHapticFeedback(session, &info), "xrStopHapticFeedback");
        }
    }
    void destroy(Api &api) noexcept {
        for (auto &space : aimSpace) {
            if (space)
                api.cleanup(api.DestroySpace(space), "xrDestroySpace aim");
            space = XR_NULL_HANDLE;
        }
        for (auto &space : gripSpace) {
            if (space)
                api.cleanup(api.DestroySpace(space), "xrDestroySpace grip");
            space = XR_NULL_HANDLE;
        }
        if (set)
            api.cleanup(api.DestroyActionSet(set), "xrDestroyActionSet");
        set = XR_NULL_HANDLE; // Child actions are destroyed with their action set.
    }
};

// VR options: a tabbed panel opened from the weapon wheel's options bubble or
// the "VR options" button under the game's menus, drawn by GDI (layout: common/options_layout.hpp). Either controller points at it
// and its trigger clicks (a tab, a row's arrows or the row to step its value,
// Reset or Close); the stick moves between the tab bar, rows and buttons and
// changes values, the Use button steps them, the Menu button closes it. Game input is
// held neutral while it is open. Values apply at once and are written to
// SS2VR.user.ini; the game re-reads its settings when it changes.
struct OptionsPanel {
    Swapchain chain;
    OptionsBitmap bitmap;
    bool open = false, uploaded = false;
    Pose anchor{};
    unsigned page = 0;
    options_layout::Focus focus;
    options_layout::Hit hover, drawnHover;
    unsigned pointerHand = 1;
    bool pointing = false;
    float pointerU = 0, pointerV = 0;
    int stepY = 0, stepX = 0;
    ULONGLONG repeatY = 0, repeatX = 0;
    bool triggerHeld[2]{}, buttonHeld = false, closeHeld = false;
    std::vector<OptionsRow> drawn;
    unsigned drawnPage = ~0u, drawnFocus = ~0u;
    int32_t wheelHover[2]{-1, -1};
    bool wheelOpen[2]{};
    std::vector<std::wstring> microphones; // Capture devices, listed when the panel opens.
    std::vector<uint8_t> clean; // The drawn image without the pointer.
    // Held when the panel closed: kept from the game until released, so the
    // click or button that closed it is not also a shot or a menu press.
    uint32_t heldButtons[2]{};
    bool heldTrigger[2]{};
    uint32_t heldZoom = 0;
    int drawnX = -1, drawnY = -1;
};
// The "VR options" button under the game's own menus.
struct OptionsButton {
    Swapchain chain;
    OptionsBitmap bitmap;
    Pose pose{};
    ULONGLONG shownTick = 0;
    bool uploaded = false, drawnHover = false, hover = false, triggerHeld[2]{};
};
constexpr float OptionsWidth = 1.f, OptionsAspect = .75f, OptionsDistance = 1.f;
constexpr float OptionsButtonWidth = .5f, OptionsButtonAspect = .25f, OptionsButtonGap = .06f;

constexpr double CpuPairScale = .7; // See Host::cpuPairs.
struct Host {
    Log &log;
    Api api;
    Channel channel;
    host::VrKeyboard keyboard; // A focused text field's headset keyboard (vr_keyboard.hpp).
    Handle gameProcess;
    bool ownsChannel = false, running = false, quit = false, failed = false, runtimeStarting = false;
    XrInstance instance = XR_NULL_HANDLE;
    XrSystemId system = XR_NULL_SYSTEM_ID;
    XrSession session = XR_NULL_HANDLE;
    XrSpace local = XR_NULL_HANDLE, viewSpace = XR_NULL_HANDLE; // `local`: the world space (STAGE or LOCAL)
    XrReferenceSpaceType worldSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
    // Levelling: holding the recenter action (common/bindings.hpp) for
    // 2 s makes the current head orientation level. LOCAL is recreated turned by
    // the head's pitch and roll, so a tracking frame that came back tilted
    // (e.g. after the headset was taken off) can be put right; everything
    // (head, hands, layers) uses that one space.
    Quat levelCorrection{0, 0, 0, 1};
    uint64_t recenterHeldSince = 0;
    bool levelledThisHold = false;
    void levelOnHeldRecenter(const Input &input) {
        const uint64_t now = GetTickCount64();
        if (!recenterHeld(input) || !input.focused || !input.headValid || !finite(input.head)) {
            recenterHeldSince = 0;
            levelledThisHold = false;
            return;
        }
        if (!recenterHeldSince) recenterHeldSince = now;
        if (levelledThisHold || now - recenterHeldSince < 2000) return;
        levelledThisHold = true;
        const Quat q = normalize(input.head.q);
        const Quat tilt = normalize(multiply(q, yaw(-horizontalHeading(q)))); // head = tilt * yaw(h)
        const Quat corrected = normalize(multiply(levelCorrection, tilt));
        XrReferenceSpaceCreateInfo info{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        info.referenceSpaceType = worldSpaceType;
        info.poseInReferenceSpace.orientation = {corrected.x, corrected.y, corrected.z, corrected.w};
        XrSpace replacement = XR_NULL_HANDLE;
        if (XR_FAILED(api.CreateReferenceSpace(session, &info, &replacement)) || !replacement) {
            log.write("Levelling failed: LOCAL space not recreated");
            return;
        }
        api.cleanup(api.DestroySpace(local), "xrDestroySpace LOCAL (levelling)");
        local = replacement;
        levelCorrection = corrected;
        if (++referenceGeneration == 0) throw std::runtime_error("Reference generation overflow");
        invalidate();
        char line[128];
        std::snprintf(line, sizeof line, "View levelled: tilt %.1f degrees removed",
                      2 * std::acos(std::fmin(1.f, std::abs(tilt.w))) * 180 / 3.14159265f);
        log.write(line);
    }
    XrSessionState state = XR_SESSION_STATE_UNKNOWN;
    XrSystemProperties systemProperties{XR_TYPE_SYSTEM_PROPERTIES};
    std::array<XrViewConfigurationView, 2> viewConfiguration{};
    Com<ID3D11Device> device;
    Com<ID3D11DeviceContext> context;
    Com<ID3D11Query> drainQuery;
    // Zero-copy: the eye copy out of a slot's shared images, ended after the copy
    // instead of draining the GPU; the slot is not requested again until it is done.
    Com<ID3D11Query> copyQuery[2];
    bool copyPending[2]{};
    // Zero-copy eye images opened from the game's shared handles (slot x eye).
    Com<ID3D11Texture2D> sharedEye[2][2];
    uint32_t sharedOpened = 0, sharedTried = 0, sharedWidth = 0, sharedHeight = 0;
    uint64_t zeroCopyPairs = 0, latched = 0, capturePolls = 0;
    // Windows itself (not Wine): eye pairs arrive through the CPU (the game could not
    // share its images), so the eyes are made smaller to keep those copies short.
    bool cpuPairs = false;
    unsigned cpuPairStreak = 0;
    Actions actions;
    WorldSubmissionStream worldSubmission;
    Swapchain eye[2];
    OptionsPanel options;
    OptionsButton optionsButton;
    std::wstring settingsFile;
    ComfortAnchor menuAnchor, hudAnchor;
    VrSettings settings;
    uint32_t lastFire[2]{}, lastDamage = 0, lastImpact = 0;
    int32_t lastHover[2]{-1, -1};
    bool feedbackSeeded = false, hapticsAvailable = true;
    Fov currentFov[2];
    bool recenterWasHeld = false, recenterUi = false;
    Swapchain menuChain, cursorChain;
    // A pause menu or Netricsa over a level: the last world frame the headset was
    // given, held world-locked behind it (the paused world does not change).
    Swapchain backdrop[2];
    Request backdropRequest{};
    bool backdropValid = false, menuKeyed = false, menuAlpha = false;
    // A pause menu over the level with the world rendered live behind it (the game's
    // GameplayMenuView): stereo pairs go on, the keyed menu panel over them.
    bool liveBehindMenu = false;
    // Foveated readback: eye[] carries the downsampled full view, inset[] the
    // full-resolution crop submitted as a second projection layer.
    Swapchain inset[2];
    bool eyeGazeExtension = false, eyeGazeSupported = false, foveationActive = false, cachedFoveated = false;
    bool handTrackingExtension = false, handTrackingSupported = false;
    std::vector<std::string> profileExtensions; // Controller profile extensions enabled on the instance.
    // XR_META_foveation_eye_tracked (with XR_FB_foveation, _configuration and
    // XR_FB_swapchain_update_state; e.g. Steam Frame through SteamVR): the
    // runtime's per-eye foveation centres steer the in-game sharp region when
    // XR_EXT_eye_gaze_interaction is not offered. The profile is applied to the
    // eye swapchains as the extension requires; any failure leaves it unused.
    bool metaFoveationExtension = false, metaFoveation = false;
    bool refreshExtension = false;
    PFN_xrEnumerateDisplayRefreshRatesFB enumerateRefreshRates = nullptr;
    PFN_xrRequestDisplayRefreshRateFB requestRefreshRate = nullptr;
    // [Render] RefreshRate: the closest rate the headset offers, asked for once
    // the session runs (the Steam Frame's 72 Hz in the low-spec profile).
    void applyRefreshRate() {
        if (!(settings.refreshRate > 0) || !enumerateRefreshRates || !requestRefreshRate || !session) return;
        uint32_t count = 0;
        if (XR_FAILED(enumerateRefreshRates(session, 0, &count, nullptr)) || !count || count > 64) return;
        std::vector<float> rates(count);
        if (XR_FAILED(enumerateRefreshRates(session, count, &count, rates.data()))) return;
        float best = 0;
        for (float r : rates)
            if (std::isfinite(r) && r > 0 && (!best || std::fabs(r - settings.refreshRate) < std::fabs(best - settings.refreshRate)))
                best = r;
        if (!best) return;
        const XrResult result = requestRefreshRate(session, best);
        char line[160];
        std::snprintf(line, sizeof line, "Display refresh rate %.1f Hz requested (setting %.1f, %u offered): %d",
                      double(best), double(settings.refreshRate), count, int(result));
        log.write(line);
    }
    PFN_xrCreateFoveationProfileFB createFoveationProfile = nullptr;
    PFN_xrDestroyFoveationProfileFB destroyFoveationProfile = nullptr;
    PFN_xrUpdateSwapchainFB updateSwapchain = nullptr;
    PFN_xrGetFoveationEyeTrackedStateMETA foveationEyeTrackedState = nullptr;
    XrFoveationProfileFB foveationProfile = XR_NULL_HANDLE;
    Fov cachedInset[2];
    Vec3 lastGaze{};
    ULONGLONG lastGazeTick = 0;
    GazeJudge gazeJudge;
    // Gaze diagnostics, logged every 10 s while foveated: samples used/refused and why.
    struct GazeStats {
        unsigned used = 0, inactive = 0, locate = 0, untracked = 0, stale = 0, implausible = 0, headRelative = 0;
        double ageMs = 0, angle = 0;
        // The same sample located in the world space and turned into the head, against
        // it located in VIEW: apart, the runtime does not transform eye gaze by space
        // (a head-relative gaze reported in any space).
        unsigned compared = 0;
        double spaceDisagreement = 0;
        ULONGLONG since = 0;
    } gazeStats;
    // One gaze for this frame: the eye tracker's (or the lab's), judged against the
    // head; false (the fovea centred, the head aims) when there is none usable.
    bool frameGaze(const Input &input, XrTime time, Vec3 &out) {
        Vec3 raw;
        if (labGaze(input, raw)) { out = raw; return true; }
        auto &g = gazeStats;
        const ULONGLONG now = GetTickCount64();
        if (!g.since) g.since = now;
        bool ok = false;
        // Located in VIEW and turned by the head: right whether the runtime moves eye
        // gaze into the space asked for or (a streamed headset) always reports it
        // relative to the head; the world-space location is kept for the comparison.
        Vec3 inView;
        const bool viewed = input.headValid && viewSpace && actions.gazeDirection(api, session, viewSpace, time, inView);
        if (viewed) {
            Vec3 world;
            const auto miss = actions.gazeMiss;
            if (actions.gazeDirection(api, session, local, time, world)) {
                g.spaceDisagreement += angleBetween(rotate(inverse(normalize(input.head.q)), world), inView) * 180 / Pi;
                ++g.compared;
            }
            actions.gazeMiss = miss;
            raw = rotate(normalize(input.head.q), inView);
        }
        if (viewed) {
            if (!input.headValid) ++g.implausible;
            else {
                const GazeReading reading = gazeJudge.judge(raw, input.head.q, out);
                if (reading == GazeReading::Rejected) ++g.implausible;
                else {
                    ok = true; ++g.used;
                    if (reading == GazeReading::HeadRelative) ++g.headRelative;
                    g.ageMs += actions.gazeAgeMs;
                    g.angle += angleBetween(out, rotate(normalize(input.head.q), Vec3{0, 0, -1})) * 180 / Pi;
                }
            }
        } else switch (actions.gazeMiss) {
            case Actions::GazeMiss::Inactive: ++g.inactive; break;
            case Actions::GazeMiss::Locate: ++g.locate; break;
            case Actions::GazeMiss::Stale: ++g.stale; break;
            default: ++g.untracked; break;
        }
        if (now - g.since >= 10000) {
            static unsigned lines = 0;
            if (lines++ < 360) {
                char line[320];
                std::snprintf(line, sizeof line, "Eye gaze 10 s: used=%u (head-relative %u, mean age %.1f ms, mean %.1f deg off the head, "
                              "view/world locations %.1f deg apart over %u) "
                              "refused: inactive=%u locate=%u untracked=%u stale=%u implausible=%u flags=%llx reading=%s",
                              g.used, g.headRelative, g.used ? g.ageMs / g.used : 0., g.used ? g.angle / g.used : 0.,
                              g.compared ? g.spaceDisagreement / g.compared : 0., g.compared, g.inactive,
                              g.locate, g.untracked, g.stale, g.implausible, static_cast<unsigned long long>(actions.gazeFlags),
                              gazeJudge.headRelative ? "head-relative" : "world");
                log.write(line);
            }
            g = {};
            g.since = now;
        }
        return ok;
    }
    bool cursorUploaded = false;
    std::vector<uint8_t> menuSourcePixels;
    uint64_t menuSequence = 0;
    uint32_t shownMenuGeneration = 0; // The interaction generation of the panel image shown.
    uint32_t menuStripRows = 0;       // The uploaded panel's button strip (over a held world frame).
    bool menuStripHover = false;
    std::vector<uint8_t> menuComposite;
    MenuPointer presentedPointer;
    int cursorX = -1, cursorY = -1;
    PendingRequest outstanding[2];
    Request cachedRequest;
    HeadClearance cachedClearance;
    uint64_t cachedDeadline = 0;
    uint32_t cachedPresentation = 0;
    bool cachedValid = false, viewsTracked = false;
    PixelStore pixels; // The game's current pixel sections, reopened per generation.
    std::vector<XrTime> referenceChanges;
    uint32_t sessionGeneration = 0, referenceGeneration = 1;
    uint64_t inputSequence = 0, requestSequence = 0;
    bool firstHost = true;          // No host used this channel before (connect).
    ULONGLONG sessionBeganTick = 0; // The running session's xrBeginSession.
    // Lab (SS2VR_LAB_UNFOCUS=after,for; seconds since the session began): for that
    // window the session reads as VISIBLE, as under the SteamVR dashboard: the world
    // stays up, the controllers are withheld. The simulated runtime is always FOCUSED.
    bool labUnfocusedNow = false;
    bool labUnfocused() {
        struct Window { double after = 0, length = 0; bool set = false; };
        static const Window window = [] {
            Window w; wchar_t v[48]{};
            const DWORD n = GetEnvironmentVariableW(L"SS2VR_LAB_UNFOCUS", v, 48);
            w.set = n && n < 48 && swscanf(v, L"%lf,%lf", &w.after, &w.length) == 2 && w.after >= 0 && w.length > 0;
            return w;
        }();
        if (!window.set || !running || !sessionBeganTick) return false;
        const double t = double(GetTickCount64() - sessionBeganTick) / 1000.;
        const bool withheld = t >= window.after && t < window.after + window.length;
        if (withheld != labUnfocusedNow) {
            labUnfocusedNow = withheld;
            log.write(withheld ? "Lab: input focus withheld (the session reads as VISIBLE)" : "Lab: input focus returned");
            if (withheld) { // As the session state event does.
                if (!api.lossPending) actions.stopFeedback(api, session);
                invalidate();
            }
        }
        return withheld;
    }
    // Lab (SS2VR_LAB_HOST_EXIT=seconds): the first host of a game session stops that
    // long after its session began, as when the runtime ends the session; the game
    // must start another host and return to VR.
    bool labExitDue() const {
        static const double after = [] {
            wchar_t v[24]{};
            const DWORD n = GetEnvironmentVariableW(L"SS2VR_LAB_HOST_EXIT", v, 24);
            return n && n < 24 ? _wtof(v) : 0.;
        }();
        return after > 0 && firstHost && running && sessionBeganTick &&
               double(GetTickCount64() - sessionBeganTick) / 1000. >= after;
    }
    uint64_t xrEndSuccess = 0, xrLayerSuccess = 0, xrMenuSuccess = 0, xrWorldSuccess = 0;
    uint64_t uiPairs = 0, clearedPairs = 0; // Pairs with the native HUD composited; head-clearance opaque pairs.
    uint64_t completed = 0, timeouts = 0, fullSlots = 0, discarded = 0, imageTimeouts = 0, invalidViews = 0, copyWaits = 0;
    uint64_t requestLoop = 0, lastCompletionLoop = 0, eagerRequests = 0, copyRetries = 0;
    bool retryRequest = false, retryEager = false;
    FrameCadence cadence; // [Render] EvenFrames.
    Request retried{};
    uint64_t retired = 0, submissions = 0, reused = 0, lastSubmittedSequence = 0;
    ULONGLONG lastDiagnostics = 0, lastMutexDiagnostic = 0;
    // Host cost accounting for the 5 s diagnostics line (milliseconds sums).
    double perfWait = 0, perfUpload = 0, perfLoop = 0, perfSubmit = 0, perfPairAge = 0, perfRetry = 0;
    uint64_t perfLoops = 0, perfUploads = 0;
    LARGE_INTEGER perfLoopStart{};
    static double perfMs(LARGE_INTEGER a, LARGE_INTEGER b) {
        static LARGE_INTEGER frequency{};
        if (!frequency.QuadPart) QueryPerformanceFrequency(&frequency);
        return 1000. * double(b.QuadPart - a.QuadPart) / double(frequency.QuadPart);
    }
    static LARGE_INTEGER perfNow() { LARGE_INTEGER t{}; QueryPerformanceCounter(&t); return t; }

    explicit Host(Log &l) : log(l), api(l) {}
    ~Host() {
        disconnect();
        // Never destroy a texture while our immediate-context work still uses it.
        // A GPU that ignores the bounded drain cannot be torn down safely here;
        // retain the graphics/runtime objects until OS process teardown instead.
        if (context.p && !drainGpu()) {
            log.write("GPU drain timed out; graphics/runtime retained until process exit");
            for (auto &chain : eye)
                chain.abandon();
            options.chain.abandon();
            optionsButton.chain.abandon();
            menuChain.abandon();
            cursorChain.abandon();
            for (auto &chain : backdrop) chain.abandon();
            for (auto &chain : inset)
                chain.abandon();
            drainQuery.abandon();
            for (auto &query : copyQuery)
                query.abandon();
            for (auto &row : sharedEye)
                for (auto &image : row)
                    image.abandon();
            context.abandon();
            device.abandon();
            api.loader.h = nullptr;
            return;
        }
        if (foveationProfile && destroyFoveationProfile) destroyFoveationProfile(foveationProfile);
        foveationProfile = XR_NULL_HANDLE;
        for (auto &chain : eye)
            chain.destroy();
        options.chain.destroy();
        optionsButton.chain.destroy();
        menuChain.destroy();
        cursorChain.destroy();
        for (auto &chain : backdrop) chain.destroy();
        for (auto &chain : inset)
            chain.destroy();
        actions.destroyHandTrackers();
        actions.destroy(api);
        if (viewSpace)
            api.cleanup(api.DestroySpace(viewSpace), "xrDestroySpace VIEW");
        if (local)
            api.cleanup(api.DestroySpace(local), "xrDestroySpace LOCAL");
        if (session)
            api.cleanup(api.DestroySession(session), "xrDestroySession");
        for (auto &row : sharedEye)
            for (auto &image : row)
                image.reset();
        context.reset();
        drainQuery.reset();
        for (auto &query : copyQuery)
            query.reset();
        device.reset();
        if (instance && api.DestroyInstance)
            api.cleanup(api.DestroyInstance(instance), "xrDestroyInstance");
    }
    void noteDrainRetry(const char *what) noexcept {
        static unsigned traced = 0;
        if (traced++ < 8) {
            char line[96];
            std::snprintf(line, sizeof line, "GPU busy before %s; retried next frame", what);
            log.write(line);
        }
    }
    // A resize retried after a failed drain waits briefly, so a GPU that stays busy
    // costs the frame loop little (the next frame tries again).
    bool resizeDrainFailed = false;
    bool resizeDrain() noexcept {
        const bool ok = drainGpu(resizeDrainFailed ? 20 : 500);
        resizeDrainFailed = !ok;
        return ok;
    }
    bool drainGpu(ULONGLONG timeoutMs = 500) noexcept {
        if (!context.p || !drainQuery.p)
            return true; // No upload can precede creation of this query.
        context->End(drainQuery.p);
        context->Flush();
        const ULONGLONG deadline = GetTickCount64() + timeoutMs;
        for (;;) {
            const HRESULT result = context->GetData(drainQuery.p, nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH);
            if (result == S_OK || FAILED(device->GetDeviceRemovedReason()))
                return true;
            if (FAILED(result) || GetTickCount64() >= deadline)
                return false;
            Sleep(1);
        }
    }
    void connect(const std::wstring &token) {
        if (!channel.open(token, false))
            throw std::runtime_error("Existing IPC channel missing or incompatible");
        Mutex lock(channel, 100);
        if (!lock)
            throw std::runtime_error("IPC channel busy during initialization");
        auto &s = *channel.shared;
        if (s.magic != Magic || s.abi != Abi || s.bytes != sizeof(Shared) || !s.gamePid || s.hostPid ||
            s.shutdown || s.slot[0].state != SlotState::Empty || s.slot[1].state != SlotState::Empty)
            throw std::runtime_error("IPC channel stale, occupied or incompatible");
        gameProcess.h = OpenProcess(SYNCHRONIZE, FALSE, s.gamePid);
        if (!gameProcess.h || WaitForSingleObject(gameProcess.h, 0) != WAIT_TIMEOUT)
            throw std::runtime_error("IPC game process unavailable");
        // The game starts a new host on the same channel when one stops: this one
        // continues its sequences and generations, so nothing it publishes repeats an
        // identity the game has already seen. (A new channel: 0, 0, 1, 0.)
        const HostSeed seed = hostSeed(s);
        inputSequence = seed.inputSequence;
        requestSequence = seed.requestSequence;
        sessionGeneration = seed.session;
        referenceGeneration = seed.reference;
        firstHost = !seed.inputSequence && !seed.session;
        s.hostPid = GetCurrentProcessId();
        ownsChannel = true;
    }
    void disconnect() noexcept {
        if (!ownsChannel)
            return;
        try {
            Mutex lock(channel, 20);
            if (lock && channel.shared->hostPid == GetCurrentProcessId()) {
                Input input{};
                input.sequence = ++inputSequence;
                input.tickMs = GetTickCount64();
                input.session = sessionGeneration;
                input.reference = referenceGeneration;
                channel.shared->latest = input;
                channel.shared->gripPoseGeneration[0]=channel.shared->gripPoseGeneration[1]=0;
                worldSubmission.invalidate();
                channel.shared->worldSubmission=worldSubmission.value;
                channel.shared->pointer = {};
                if (failed && !channel.shared->error)
                    channel.shared->error = runtimeStarting ? HostErrorRuntimeStarting : HostErrorFailed;
                channel.shared->hostPid = 0;
                // Invalidate input even if a damaged slot cannot be reaped. Only
                // touch requests we own, and never release a Rendering slot.
                for (unsigned i = 0; i != 2; ++i) {
                    const auto &tracked = outstanding[i];
                    auto &slot = channel.shared->slot[i];
                    if (!tracked.active || !sameRequest(slot.request, tracked.request))
                        continue;
                    if (slot.state == SlotState::Rendering)
                        slot.cancelled = 1;
                    else if (slot.state == SlotState::Requested || slot.state == SlotState::Ready) {
                        slot.state = SlotState::Empty;
                        slot.cancelled = 0;
                    }
                }
            } else if (!lock)
                log.write("IPC mutex busy at shutdown; game stale-input guard must expire tracking");
        } catch (...) {
            log.write("Could not invalidate channel during shutdown");
        }
        SetEvent(channel.ready);
        ownsChannel = false;
    }
    void initialize(const std::wstring &directory) {
        settingsFile = directory + L"SS2VR.ini";
        settings = loadSettings(settingsFile);
        startup = settings;
        const bool wine=GetProcAddress(GetModuleHandleW(L"ntdll.dll"),"wine_get_version")!=nullptr;
        log.write(wine ? "Wine environment: host inherits the game's prefix; Proton OpenXR uses its native runtime bridge" :
                         "Windows environment: using the packaged loader and selected Windows OpenXR runtime");
        api.open(directory);
        uint32_t count = 0;
        api.check(api.EnumerateInstanceExtensionProperties(nullptr, 0, &count, nullptr),
                  "xrEnumerateInstanceExtensionProperties count");
        std::vector<XrExtensionProperties> extensions(count,
                                                      XrExtensionProperties{XR_TYPE_EXTENSION_PROPERTIES});
        api.check(api.EnumerateInstanceExtensionProperties(nullptr, count, &count, extensions.data()),
                  "xrEnumerateInstanceExtensionProperties");
        {
            // What the runtime offers (one line, bounded): which controller profiles,
            // eye gaze and foveation are possible here.
            std::string offered = "OpenXR runtime extensions:";
            for (const auto &e : extensions) {
                if (offered.size() > 3800) { offered += " ..."; break; }
                offered += ' ';
                offered += e.extensionName;
            }
            log.write(offered.c_str());
        }
        const bool supported = std::any_of(extensions.begin(), extensions.end(), [](const auto &e) {
            return !std::strcmp(e.extensionName, XR_KHR_D3D11_ENABLE_EXTENSION_NAME);
        });
        if (!supported) {
            if (wine) log.write("Proton: check wineopenxr registration, DXVK and native OpenXR runtime visibility in Steam's container");
            throw std::runtime_error("Runtime does not offer XR_KHR_D3D11_enable");
        }
        // Controller profiles that need their extension: enabled when offered, so the
        // runtime binds the controller in hand natively instead of by emulation.
        static const char *const controllerExtensions[]{"XR_VALVE_frame_controller_interaction",
            "XR_FB_touch_controller_pro", "XR_META_touch_controller_plus", "XR_EXT_hp_mixed_reality_controller",
            "XR_BD_controller_interaction", "XR_HTC_vive_cosmos_controller_interaction",
            "XR_HTC_vive_focus3_controller_interaction", "XR_EXT_samsung_odyssey_controller"};
        profileExtensions.clear();
        for (const char *name : controllerExtensions)
            if (std::any_of(extensions.begin(), extensions.end(), [&](const auto &e) { return !std::strcmp(e.extensionName, name); }))
                profileExtensions.push_back(name);
        const bool frameController = std::find(profileExtensions.begin(), profileExtensions.end(),
            "XR_VALVE_frame_controller_interaction") != profileExtensions.end();
        // Eye gaze drives foveated readback when the runtime reports a tracker.
        eyeGazeExtension = (settings.foveation.mode != 0 || settings.vehicleEyeAim) && std::any_of(extensions.begin(), extensions.end(),
            [](const auto &e) { return !std::strcmp(e.extensionName, "XR_EXT_eye_gaze_interaction"); });
        std::vector<const char *> enabled{XR_KHR_D3D11_ENABLE_EXTENSION_NAME};
        enabled.reserve(16);
        for (const auto &name : profileExtensions) enabled.push_back(name.c_str());
        if (eyeGazeExtension) enabled.push_back("XR_EXT_eye_gaze_interaction");
        const char *const metaNames[]{XR_FB_FOVEATION_EXTENSION_NAME, XR_FB_FOVEATION_CONFIGURATION_EXTENSION_NAME,
                                      XR_FB_SWAPCHAIN_UPDATE_STATE_EXTENSION_NAME, XR_META_FOVEATION_EYE_TRACKED_EXTENSION_NAME};
        metaFoveationExtension = settings.foveation.mode != 0 && std::all_of(std::begin(metaNames), std::end(metaNames), [&](const char *name) {
            return std::any_of(extensions.begin(), extensions.end(), [&](const auto &e) { return !std::strcmp(e.extensionName, name); });
        });
        if (metaFoveationExtension)
            for (const char *name : metaNames) enabled.push_back(name);
        refreshExtension = settings.refreshRate > 0 && std::any_of(extensions.begin(), extensions.end(),
            [](const auto &e) { return !std::strcmp(e.extensionName, XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME); });
        if (refreshExtension) enabled.push_back(XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME);
        // Finger tracking for free hands and vehicle hands: tracked joints where the runtime offers them.
        handTrackingExtension = settings.fingerTracking &&
            std::any_of(extensions.begin(), extensions.end(),
                        [](const auto &e) { return !std::strcmp(e.extensionName, XR_EXT_HAND_TRACKING_EXTENSION_NAME); });
        if (handTrackingExtension) enabled.push_back(XR_EXT_HAND_TRACKING_EXTENSION_NAME);
        XrInstanceCreateInfo create{XR_TYPE_INSTANCE_CREATE_INFO};
        std::strcpy(create.applicationInfo.applicationName, "Serious Sam 2 VR");
        std::strcpy(create.applicationInfo.engineName, "SS2VR host");
        create.applicationInfo.applicationVersion = create.applicationInfo.engineVersion = 1;
        // All used core calls are 1.0; this admits 1.0 runtimes with the required extension.
        create.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
        create.enabledExtensionCount = uint32_t(enabled.size());
        create.enabledExtensionNames = enabled.data();
        // SteamVR started by this call restarts its server once while it comes up, and
        // the first instance fails with XR_ERROR_RUNTIME_FAILURE: the game starts a new
        // host (see HostSupervisor) instead of playing on the desktop.
        const XrResult instanceResult = api.CreateInstance(&create, &instance);
        runtimeStarting = instanceResult == XR_ERROR_RUNTIME_FAILURE || instanceResult == XR_ERROR_RUNTIME_UNAVAILABLE;
        api.check(instanceResult, "xrCreateInstance");
        log.write(frameController ? "Frame controller extension enabled; native profile bindings available" :
                                   "Frame controller extension unavailable; existing runtime profile fallbacks retained");
        for (const auto &name : profileExtensions) log.write(("Controller profile extension enabled: " + name).c_str());
        api.instanceFunctions(instance);
        XrInstanceProperties runtime{XR_TYPE_INSTANCE_PROPERTIES};
        const auto propertiesResult = api.GetInstanceProperties(instance, &runtime);
        if (XR_SUCCEEDED(propertiesResult)) {
            char description[XR_MAX_RUNTIME_NAME_SIZE + 96];
            std::snprintf(description, sizeof(description), "OpenXR runtime: %s version=%u.%u.%u",
                runtime.runtimeName, XR_VERSION_MAJOR(runtime.runtimeVersion),
                XR_VERSION_MINOR(runtime.runtimeVersion), XR_VERSION_PATCH(runtime.runtimeVersion));
            log.write(description);
            keyboard.log = [this](const char *message) { log.write(message); };
            keyboard.runtime(runtime.runtimeName);
        } else log.result("Runtime properties diagnostic", propertiesResult);
        log.write("OpenXR enabled extension: XR_KHR_D3D11_enable");
        XrSystemGetInfo get{XR_TYPE_SYSTEM_GET_INFO};
        get.formFactor = XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY;
        const XrResult systemResult = api.GetSystem(instance, &get, &system);
        runtimeStarting = systemResult == XR_ERROR_FORM_FACTOR_UNAVAILABLE; // The spec's "retry later".
        api.check(systemResult, "xrGetSystem HMD");
        XrSystemEyeGazeInteractionPropertiesEXT gazeProperties{XR_TYPE_SYSTEM_EYE_GAZE_INTERACTION_PROPERTIES_EXT};
        XrSystemFoveationEyeTrackedPropertiesMETA metaProperties{XR_TYPE_SYSTEM_FOVEATION_EYE_TRACKED_PROPERTIES_META};
        XrSystemHandTrackingPropertiesEXT handProperties{XR_TYPE_SYSTEM_HAND_TRACKING_PROPERTIES_EXT};
        if (eyeGazeExtension) systemProperties.next = &gazeProperties;
        if (metaFoveationExtension) { metaProperties.next = const_cast<void *>(systemProperties.next); systemProperties.next = &metaProperties; }
        if (handTrackingExtension) { handProperties.next = const_cast<void *>(systemProperties.next); systemProperties.next = &handProperties; }
        api.check(api.GetSystemProperties(instance, system, &systemProperties), "xrGetSystemProperties");
        systemProperties.next = nullptr;
        handTrackingSupported = handTrackingExtension && handProperties.supportsHandTracking;
        eyeGazeSupported = eyeGazeExtension && gazeProperties.supportsEyeGazeInteraction;
        if (refreshExtension) {
            PFN_xrVoidFunction fn = nullptr;
            if (XR_SUCCEEDED(api.GetInstanceProcAddr(instance, "xrEnumerateDisplayRefreshRatesFB", &fn)))
                enumerateRefreshRates = reinterpret_cast<PFN_xrEnumerateDisplayRefreshRatesFB>(fn);
            fn = nullptr;
            if (XR_SUCCEEDED(api.GetInstanceProcAddr(instance, "xrRequestDisplayRefreshRateFB", &fn)))
                requestRefreshRate = reinterpret_cast<PFN_xrRequestDisplayRefreshRateFB>(fn);
        }
        if (metaFoveationExtension && metaProperties.supportsFoveationEyeTracked) {
            const auto optional = [&](const char *name) {
                PFN_xrVoidFunction fn = nullptr;
                return XR_SUCCEEDED(api.GetInstanceProcAddr(instance, name, &fn)) ? fn : nullptr;
            };
            createFoveationProfile = reinterpret_cast<PFN_xrCreateFoveationProfileFB>(optional("xrCreateFoveationProfileFB"));
            destroyFoveationProfile = reinterpret_cast<PFN_xrDestroyFoveationProfileFB>(optional("xrDestroyFoveationProfileFB"));
            updateSwapchain = reinterpret_cast<PFN_xrUpdateSwapchainFB>(optional("xrUpdateSwapchainFB"));
            foveationEyeTrackedState = reinterpret_cast<PFN_xrGetFoveationEyeTrackedStateMETA>(optional("xrGetFoveationEyeTrackedStateMETA"));
            metaFoveation = createFoveationProfile && destroyFoveationProfile && updateSwapchain && foveationEyeTrackedState;
        }
        log.write(metaFoveation ? "Eye-tracked foveation (XR_META_foveation_eye_tracked) available" :
                  metaFoveationExtension ? "Eye-tracked foveation extensions present but unsupported by the system" :
                                           "Eye-tracked foveation (XR_META_foveation_eye_tracked) not offered");
        if (systemProperties.graphicsProperties.maxLayerCount < 4)
            throw std::runtime_error("Runtime cannot present stereo and VR interface layers");
        api.check(api.EnumerateViewConfigurations(instance, system, 0, &count, nullptr),
                  "xrEnumerateViewConfigurations count");
        std::vector<XrViewConfigurationType> configurations(count);
        api.check(api.EnumerateViewConfigurations(instance, system, count, &count, configurations.data()),
                  "xrEnumerateViewConfigurations");
        if (std::find(configurations.begin(), configurations.end(),
                      XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO) == configurations.end())
            throw std::runtime_error("HMD does not offer PRIMARY_STEREO");
        api.check(api.EnumerateViewConfigurationViews(
                      instance, system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &count, nullptr),
                  "xrEnumerateViewConfigurationViews count");
        if (count != 2)
            throw std::runtime_error("PRIMARY_STEREO must contain exactly two views");
        for (auto &v : viewConfiguration)
            v = {XR_TYPE_VIEW_CONFIGURATION_VIEW};
        api.check(api.EnumerateViewConfigurationViews(instance, system,
                                                      XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 2, &count,
                                                      viewConfiguration.data()),
                  "xrEnumerateViewConfigurationViews");
        if (count != 2)
            throw std::runtime_error("Runtime changed stereo view count");
        api.check(api.EnumerateEnvironmentBlendModes(
                      instance, system, XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, 0, &count, nullptr),
                  "xrEnumerateEnvironmentBlendModes count");
        std::vector<XrEnvironmentBlendMode> blends(count);
        api.check(api.EnumerateEnvironmentBlendModes(instance, system,
                                                     XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO, count, &count,
                                                     blends.data()),
                  "xrEnumerateEnvironmentBlendModes");
        if (std::find(blends.begin(), blends.end(), XR_ENVIRONMENT_BLEND_MODE_OPAQUE) == blends.end())
            throw std::runtime_error("HMD does not offer opaque environment blending");
        graphics();
        XrGraphicsBindingD3D11KHR binding{XR_TYPE_GRAPHICS_BINDING_D3D11_KHR};
        binding.device = device.p;
        XrSessionCreateInfo sessionInfo{XR_TYPE_SESSION_CREATE_INFO};
        sessionInfo.next = &binding;
        sessionInfo.systemId = system;
        const XrResult sessionResult=api.CreateSession(instance,&sessionInfo,&session);
        if (XR_FAILED(sessionResult) && wine)
            log.write("Proton D3D11 OpenXR requires DXVK interop; forcing WineD3D/OpenGL is not this bridge's supported path");
        api.check(sessionResult,"xrCreateSession D3D11");
        XrReferenceSpaceCreateInfo space{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
        space.poseInReferenceSpace.orientation.w = 1;
        // The world space: STAGE when offered (the tracking system's level, fixed
        // play area), else LOCAL. A runtime may set LOCAL from the headset's pose
        // when the session starts or tracking returns; with the headset lying on
        // its side that turned the whole game sideways.
        {
            uint32_t count = 0;
            std::vector<XrReferenceSpaceType> types;
            if (XR_SUCCEEDED(api.EnumerateReferenceSpaces(session, 0, &count, nullptr)) && count) {
                types.resize(count);
                if (XR_FAILED(api.EnumerateReferenceSpaces(session, count, &count, types.data()))) types.clear();
            }
            const bool stage = std::find(types.begin(), types.end(), XR_REFERENCE_SPACE_TYPE_STAGE) != types.end();
            wchar_t lab[2]{}; // Lab: SS2VR_LAB_SPACE=L forces LOCAL.
            worldSpaceType = stage && !(GetEnvironmentVariableW(L"SS2VR_LAB_SPACE", lab, 2) == 1 && lab[0] == L'L')
                                 ? XR_REFERENCE_SPACE_TYPE_STAGE : XR_REFERENCE_SPACE_TYPE_LOCAL;
        }
        space.referenceSpaceType = worldSpaceType;
        if (XR_FAILED(api.CreateReferenceSpace(session, &space, &local))) {
            worldSpaceType = space.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_LOCAL;
            api.check(api.CreateReferenceSpace(session, &space, &local), "xrCreateReferenceSpace LOCAL");
        }
        log.write(worldSpaceType == XR_REFERENCE_SPACE_TYPE_STAGE ? "World space: STAGE" : "World space: LOCAL");
        space.referenceSpaceType = XR_REFERENCE_SPACE_TYPE_VIEW;
        api.check(api.CreateReferenceSpace(session, &space, &viewSpace), "xrCreateReferenceSpace VIEW");
        actions.create(api, instance, session, profileExtensions, eyeGazeSupported);
        {
            const bool tracked = handTrackingSupported && actions.createHandTrackers(api, instance, session);
            log.write(tracked ? "Finger tracking: hand joints (XR_EXT_hand_tracking)" :
                      handTrackingExtension ? "Finger tracking: hand joints unavailable; controller touch and grip" :
                                              "Finger tracking: controller touch and grip");
        }
        applyLabFoveation();
        const auto &f = settings.foveation;
        foveationActive = systemProperties.graphicsProperties.maxLayerCount >= 5 &&
            (f.mode == 2 || (f.mode == 1 && actions.gazeEnabled));
        {
            char line[192];
            std::snprintf(line, sizeof line, "Foveated readback %s, rendering %s (mode=%d eyeGaze=%s inset=%.2f periphery=%.2f)",
                          foveationActive ? "available" : "disabled",
                          f.mode == 2 ? "enabled" : f.mode == 1 ? "waits for eye gaze" : "disabled", f.mode,
                          actions.gazeEnabled ? "tracked" : eyeGazeExtension ? "unsupported" : "unavailable",
                          f.inset, f.periphery);
            log.write(line);
        }
        api.check(api.EnumerateSwapchainFormats(session, 0, &count, nullptr),
                  "xrEnumerateSwapchainFormats count");
        std::vector<int64_t> formats(count);
        api.check(api.EnumerateSwapchainFormats(session, count, &count, formats.data()),
                  "xrEnumerateSwapchainFormats");
        // The game's pixels are display-encoded (sRGB). An _SRGB swapchain says so;
        // in a UNORM one the runtime takes them for linear light and encodes them
        // again (the picture looked pale and washed out). Copies stay raw bytes.
        const auto offered = [&](DXGI_FORMAT f) { return std::find(formats.begin(), formats.end(), int64_t(f)) != formats.end(); };
        if (offered(DXGI_FORMAT_B8G8R8A8_UNORM_SRGB)) api.colorFormat = DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        else if (offered(DXGI_FORMAT_R8G8B8A8_UNORM_SRGB)) api.colorFormat = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        else if (offered(DXGI_FORMAT_B8G8R8A8_UNORM)) api.colorFormat = DXGI_FORMAT_B8G8R8A8_UNORM;
        else if (offered(DXGI_FORMAT_R8G8B8A8_UNORM)) api.colorFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
        else
            throw std::runtime_error("Runtime offers no 8-bit BGRA/RGBA swapchain format");
        {
            char line[96];
            std::snprintf(line, sizeof line, "Swapchain color format %d (%s)", int(api.colorFormat),
                          api.colorFormat == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB || api.colorFormat == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
                              ? "sRGB" : "UNORM, runtime may re-encode");
            log.write(line);
        }
        const auto &g = systemProperties.graphicsProperties;
        const uint32_t optionsSize = std::min({1024u, g.maxSwapchainImageWidth, g.maxSwapchainImageHeight});
        if (optionsSize < 512)
            throw std::runtime_error("Runtime texture limit too small for VR options");
        options.chain.create(api, session, optionsSize, uint32_t(optionsSize * OptionsAspect));
        options.bitmap.create(optionsSize, uint32_t(optionsSize * OptionsAspect));
        optionsButton.chain.create(api, session, 512, uint32_t(512 * OptionsButtonAspect));
        optionsButton.bitmap.create(512, uint32_t(512 * OptionsButtonAspect), true);
        optionsButton.uploaded = false;
        cursorChain.create(api, session, CursorSize, CursorSize);
        cursorUploaded = false;
        log.write("OpenXR D3D11 HMD session initialized; awaiting runtime READY and game dimensions");
    }
    void graphics() {
        XrGraphicsRequirementsD3D11KHR requirements{XR_TYPE_GRAPHICS_REQUIREMENTS_D3D11_KHR};
        api.check(api.GetD3D11GraphicsRequirementsKHR(instance, system, &requirements),
                  "xrGetD3D11GraphicsRequirementsKHR");
        Com<IDXGIFactory1> factory;
        hresult(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void **>(factory.put())),
                "CreateDXGIFactory1", log);
        Com<IDXGIAdapter1> adapter;
        // A runtime without a display adapter of its own (SteamVR's null headset)
        // names no LUID: the primary adapter, as for the game.
        const bool anyAdapter = !requirements.adapterLuid.LowPart && !requirements.adapterLuid.HighPart;
        if (anyAdapter) log.write("OpenXR runtime names no adapter LUID; using the primary adapter");
        for (UINT i = 0;; ++i) {
            const HRESULT result = factory->EnumAdapters1(i, adapter.put());
            if (result == DXGI_ERROR_NOT_FOUND) {
                char line[96];
                std::snprintf(line, sizeof line, "OpenXR adapter LUID %08lx:%08lx not among the system's adapters",
                              static_cast<unsigned long>(requirements.adapterLuid.HighPart),
                              static_cast<unsigned long>(requirements.adapterLuid.LowPart));
                log.write(line);
                throw std::runtime_error("Required OpenXR adapter LUID not found");
            }
            hresult(result, "EnumAdapters1", log);
            DXGI_ADAPTER_DESC1 desc{};
            hresult(adapter->GetDesc1(&desc), "GetDesc1", log);
            if (anyAdapter || (desc.AdapterLuid.LowPart == requirements.adapterLuid.LowPart &&
                               desc.AdapterLuid.HighPart == requirements.adapterLuid.HighPart))
                break;
        }
        const D3D_FEATURE_LEVEL available[] = {
            D3D_FEATURE_LEVEL_12_1, D3D_FEATURE_LEVEL_12_0, D3D_FEATURE_LEVEL_11_1,
            D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0,
            D3D_FEATURE_LEVEL_9_3,  D3D_FEATURE_LEVEL_9_2,  D3D_FEATURE_LEVEL_9_1};
        std::vector<D3D_FEATURE_LEVEL> levels;
        for (auto level : available)
            if (level >= requirements.minFeatureLevel)
                levels.push_back(level);
        if (levels.empty())
            throw std::runtime_error("OpenXR minimum D3D feature level unsupported by this host");
        D3D_FEATURE_LEVEL selected{};
        HRESULT result = D3D11CreateDevice(
            adapter.p, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels.data(),
            UINT(levels.size()), D3D11_SDK_VERSION, device.put(), &selected, context.put());
        // Older D3D11 libraries reject newer feature-level enum values. Retry
        // without those values, never dropping below the runtime's minimum.
        while (result == E_INVALIDARG && levels.size() > 1) {
            levels.erase(levels.begin());
            result = D3D11CreateDevice(adapter.p, D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                       D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels.data(), UINT(levels.size()),
                                       D3D11_SDK_VERSION, device.put(), &selected, context.put());
        }
        hresult(result, "D3D11CreateDevice on required adapter", log);
        DXGI_ADAPTER_DESC1 selectedAdapter{};
        if (SUCCEEDED(adapter->GetDesc1(&selectedAdapter))) {
            char name[160]{}, description[256];
            WideCharToMultiByte(CP_UTF8, 0, selectedAdapter.Description, -1, name, sizeof(name), nullptr, nullptr);
            std::snprintf(description, sizeof(description), "D3D11 adapter: %s vendor=%04x device=%04x feature=%04x",
                          name, selectedAdapter.VendorId, selectedAdapter.DeviceId, static_cast<unsigned>(selected));
            log.write(description);
        }
        if (selected < requirements.minFeatureLevel)
            throw std::runtime_error("D3D device below runtime minimum");
        D3D11_QUERY_DESC query{};
        query.Query = D3D11_QUERY_EVENT;
        hresult(device->CreateQuery(&query, drainQuery.put()), "CreateQuery GPU drain", log);
        for (auto &copy : copyQuery)
            hresult(device->CreateQuery(&query, copy.put()), "CreateQuery eye copy", log);
    }
    // Whether slot `index`'s shared images may be rendered again (its last eye
    // copy executed). Never blocks.
    bool copyDone(unsigned index) noexcept {
        if (index >= 2 || !copyPending[index])
            return true;
        if (!context.p || !copyQuery[index].p ||
            context->GetData(copyQuery[index].p, nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH) == S_OK ||
            FAILED(device->GetDeviceRemovedReason()))
            copyPending[index] = false;
        return !copyPending[index];
    }
    void cancelRequests() {
        for (auto &entry : outstanding)
            if (entry.active) {
                entry.expired = true;
                entry.expiry = Expiry::Invalidation;
            }
    }
    void invalidateCachedPair() {
        cachedValid = false;
        cachedPresentation = 0;
        cachedClearance = {};
    }
    void invalidate() {
        actions.invalidateStreams();
        worldSubmission.invalidate();
        presentedPointer = {};
        feedbackSeeded = false;
        menuAnchor.reset();
        hudAnchor.reset();
        invalidateCachedPair();
        cancelRequests();
    }
    Input emptyInput() {
        Input input{};
        input.sequence = ++inputSequence;
        input.tickMs = GetTickCount64();
        input.session = sessionGeneration;
        input.reference = referenceGeneration;
        return input;
    }
    void events() {
        for (;;) {
            XrEventDataBuffer event{XR_TYPE_EVENT_DATA_BUFFER};
            const XrResult result = api.PollEvent(instance, &event);
            if (result == XR_EVENT_UNAVAILABLE)
                break;
            api.check(result, "xrPollEvent");
            switch (event.type) {
            case XR_TYPE_EVENT_DATA_INSTANCE_LOSS_PENDING:
                log.write("OpenXR instance loss pending");
                failed = quit = true;
                invalidate();
                break;
            case XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED: {
                const auto &change = *reinterpret_cast<const XrEventDataSessionStateChanged *>(&event);
                if (change.session != session)
                    break;
                state = change.state;
                log.result("OpenXR session state", state);
                if (state != XR_SESSION_STATE_FOCUSED) {
                    if (running && !api.lossPending)
                        actions.stopFeedback(api, session);
                    invalidate();
                }
                if (state == XR_SESSION_STATE_READY && !running) {
                    XrSessionBeginInfo begin{XR_TYPE_SESSION_BEGIN_INFO};
                    begin.primaryViewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
                    api.check(api.BeginSession(session, &begin), "xrBeginSession");
                    running = true;
                    applyRefreshRate();
                    sessionBeganTick = GetTickCount64();
                    if (++sessionGeneration == 0)
                        throw std::runtime_error("Session generation overflow");
                    invalidate();
                } else if (state == XR_SESSION_STATE_STOPPING && running) {
                    // The runtime stops the session (headset taken off, another
                    // application shown): end it and wait for READY to begin again.
                    // An image the runtime no longer hands over does not prevent that.
                    try {
                        finishSessionAcquisitions();
                    } catch (const std::runtime_error &error) {
                        if (api.lossPending) throw;
                        log.write(error.what());
                        log.write("Session stop: an acquired image was not retired; ending the session anyway");
                    }
                    api.check(api.EndSession(session), "xrEndSession");
                    running = false;
                    sessionBeganTick = 0;
                } else if (state == XR_SESSION_STATE_EXITING || state == XR_SESSION_STATE_LOSS_PENDING) {
                    quit = true;
                    if (state == XR_SESSION_STATE_LOSS_PENDING)
                        failed = true;
                }
                break;
            }
            case XR_TYPE_EVENT_DATA_REFERENCE_SPACE_CHANGE_PENDING: {
                const auto &change =
                    *reinterpret_cast<const XrEventDataReferenceSpaceChangePending *>(&event);
                if (change.session == session && change.referenceSpaceType == worldSpaceType) {
                    // Changes are applied by frame time; none is while the session is
                    // stopped. A full queue takes its oldest change at once instead
                    // of ending the host.
                    if (referenceChanges.size() >= 32) {
                        referenceChanges.erase(referenceChanges.begin());
                        if (++referenceGeneration == 0)
                            throw std::runtime_error("Reference generation overflow");
                        invalidate();
                        log.write("LOCAL reference generation changed (pending changes coalesced)");
                    }
                    referenceChanges.push_back(change.changeTime);
                }
                break;
            }
            case XR_TYPE_EVENT_DATA_EVENTS_LOST:
                // A missed reference/session event invalidates our coordinate-generation contract.
                throw std::runtime_error("OpenXR events lost; refusing unknown tracking generation");
            case XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED: {
                const auto &change = *reinterpret_cast<const XrEventDataInteractionProfileChanged *>(&event);
                if (change.session == session)
                    actions.invalidateStreams(); // Same-profile rebinding has no per-hand event identifier.
                break;
            }
            default:
                break;
            }
        }
    }
    void applyReferenceChanges(XrTime time) {
        for (auto i = referenceChanges.begin(); i != referenceChanges.end();) {
            if (*i <= time) {
                if (++referenceGeneration == 0)
                    throw std::runtime_error("Reference generation overflow");
                invalidate();
                i = referenceChanges.erase(i);
                log.write("LOCAL reference generation changed");
            } else
                ++i;
        }
    }
    FrameContext frameContext() const {
        const auto &shared = *channel.shared;
        return {GetTickCount64(),
                shared.ui.tickMs,
                sessionGeneration,
                referenceGeneration,
                trackingEpoch(shared),
                shared.ui.trackingGeneration,
                shared.width,
                shared.height,
                shared.rendererReady != 0,
                (shared.ui.gameplay != 0 && !shared.menu.visible) || shared.ui.gameplay == GameplayMenuView ||
                    (shared.ui.gameplay == GameplayView && (shared.menu.overlay & MenuKeyed)), // A 3D cutscene shot.
                shared.latest.focused != 0,
                shared.latest.headValid != 0 && viewsTracked};
    }
    void reapLocked() {
        auto current = frameContext();
        for (unsigned i = 0; i != 2; ++i) {
            switch (pollSlot(channel.shared->slot[i], outstanding[i], current)) {
            case PollResult::IdentityError:
                throw std::runtime_error("IPC slot identity/state changed");
            case PollResult::AgeExpired:
                ++timeouts;
                break;
            case PollResult::Invalidated:
                ++discarded;
                break;
            case PollResult::Retired:
                ++retired;
                break;
            default:
                break;
            }
        }
    }
    // Loading blocks the game's presentation for seconds at a time: keep the
    // last flat frame (the loading screen) up instead of showing nothing.
    static constexpr ULONGLONG MenuHoldMs = 60000;
    struct Snapshot {
        uint32_t width = 0, height = 0;
        bool renderer = false;
        Ui ui{};
        bool menuVisible = false;
        uint32_t menuOverlay = 0; // MenuOverlay flags of the visible menu frame.
        uint32_t rideImpactSequence = 0;
    };
    Snapshot lastSnapshot;            // The last published frame state, for a frame the IPC was busy.
    ULONGLONG lastSnapshotTick = 0;
    unsigned heldSnapshots = 0;
    bool prepareHudAnchor(const Snapshot &snapshot, const Input &input) {
        const ULONGLONG now = GetTickCount64();
        if (!snapshot.ui.gameplay || snapshot.menuVisible || !input.focused || !input.headValid ||
            !snapshot.ui.tickMs || now < snapshot.ui.tickMs || now - snapshot.ui.tickMs > UiFreshMs) {
            hudAnchor.reset();
            return false;
        }
        return hudAnchor.update(input.head, true, now, recenterUi, settings.comfort);
    }
    bool publish(const Input &input, Snapshot &snapshot) {
        Mutex lock(channel, 1);
        if (!lock) {
            if (GetTickCount64() - lastMutexDiagnostic > 5000) {
                log.write("IPC mutex busy; input/render publication deferred");
                lastMutexDiagnostic = GetTickCount64();
            }
            return false;
        }
        auto &shared = *channel.shared;
        if (shared.magic != Magic || shared.abi != Abi || shared.bytes != sizeof(Shared) ||
            shared.hostPid != GetCurrentProcessId())
            throw std::runtime_error("IPC header or host ownership changed");
        if (shared.shutdown) {
            quit = true;
            invalidate();
        }
        shared.latest =
            quit ? emptyInput() : input; // Independent of render slot availability and renderer readiness.
        shared.latestTime = quit ? 0 : latestTime;
        shared.latestGaze = latestGaze;
        shared.latestGazeValid = quit ? 0 : latestGazeValid;
        for (unsigned h = 0; h < 2; ++h) shared.gripVelocity[h] = quit ? HandVelocity{} : actions.gripVelocity[h];
        for(unsigned h=0;h<2;++h)shared.gripPoseGeneration[h]=quit?0:actions.gripPoseStream[h].generation;
        shared.worldSubmission=worldSubmission.value;
        const auto eyeSize = recommendedEye();
        shared.recommendedWidth = eyeSize.first;
        shared.recommendedHeight = eyeSize.second;
        openSharedImages(shared.images);
        reapLocked();
        snapshot = {shared.width, shared.height, shared.rendererReady != 0, shared.ui,
                    shared.menu.visible && GetTickCount64() - shared.menu.tickMs < MenuHoldMs, shared.menu.overlay,
                    shared.rideImpactSequence};
        return true;
    }
    void publishWorldSubmission() {
        Mutex lock(channel,1);
        if(!lock)return; // The durable epoch survives until the next publication.
        auto &shared=*channel.shared;
        if(shared.magic!=Magic || shared.abi!=Abi || shared.bytes!=sizeof(Shared) ||
           shared.hostPid!=GetCurrentProcessId())
            throw std::runtime_error("World feedback IPC ownership changed");
        shared.worldSubmission=worldSubmission.value;
    }
    // OpenXR recommendedImageRect for the stereo views (the larger of the two),
    // scaled only by the user's [Render] Scale and bounded by the runtime maxima.
    std::pair<uint32_t, uint32_t> recommendedEye() const {
        uint32_t width = 0, height = 0, maxWidth = MaxDimension, maxHeight = MaxDimension;
        for (const auto &v : viewConfiguration) {
            width = std::max(width, v.recommendedImageRectWidth);
            height = std::max(height, v.recommendedImageRectHeight);
            maxWidth = std::min(maxWidth, v.maxImageRectWidth);
            maxHeight = std::min(maxHeight, v.maxImageRectHeight);
        }
        const auto &g = systemProperties.graphicsProperties;
        maxWidth = std::min(maxWidth, g.maxSwapchainImageWidth);
        maxHeight = std::min(maxHeight, g.maxSwapchainImageHeight);
        if (!width || !height || !maxWidth || !maxHeight) return {0, 0};
        const double scale = settings.renderScale * (cpuPairs ? CpuPairScale : 1.);
        return {std::clamp(uint32_t(std::lround(width * scale)), 1u, maxWidth),
                std::clamp(uint32_t(std::lround(height * scale)), 1u, maxHeight)};
    }
    // Reopen the game's pixel sections when it publishes a new generation.
    // Private lab only: one zero-copy left eye written as a PPM beside the log,
    // proving what the headset receives (lab captures otherwise use pixel pairs).
    // Lab: a driver's menu-capture-<name> file beside the host asks for the menu
    // panel's image (the game's 2D frame) as <name>-menu.ppm.
    void labMenuCapture(uint32_t width, uint32_t height) {
        static unsigned polls = 0;
        if (++polls % 15 || menuSourcePixels.size() < size_t(width) * height * 4) return;
        wchar_t lab[2]{};
        if (GetEnvironmentVariableW(L"SS2VR_LAB_PRIVATE_DISPLAY", lab, 2) != 1 || lab[0] != L'1') return;
        WIN32_FIND_DATAW found{};
        const std::wstring dir = executableDirectory();
        HANDLE search = FindFirstFileW((dir + L"menu-capture-*").c_str(), &found);
        if (search == INVALID_HANDLE_VALUE) return;
        const std::wstring request = found.cFileName;
        FindClose(search);
        DeleteFileW((dir + request).c_str());
        const std::wstring name = request.substr(13);
        bool safe = !name.empty() && name.size() < 40;
        for (wchar_t ch : name) safe = safe && (iswalnum(ch) || ch == L'-');
        if (!safe) return;
        if (auto *file = _wfopen((dir + name + L"-menu.ppm").c_str(), L"wb")) {
            std::fprintf(file, "P6\n%u %u\n255\n", width, height);
            for (size_t i = 0; i < size_t(width) * height; ++i) {
                const uint8_t *p = menuSourcePixels.data() + i * 4;
                const uint8_t rgb[3]{p[2], p[1], p[0]};
                std::fwrite(rgb, 1, 3, file);
            }
            std::fclose(file);
        }
        // Its keyed alpha too (white: shown, black: the world shows through).
        if (menuKeyed)
            if (auto *file = _wfopen((dir + name + L"-menu-alpha.pgm").c_str(), L"wb")) {
                std::fprintf(file, "P5\n%u %u\n255\n", width, height);
                for (size_t i = 0; i < size_t(width) * height; ++i) std::fputc(menuSourcePixels[i * 4 + 3], file);
                std::fclose(file);
            }
    }
    void probeZeroCopy(ID3D11Texture2D *source, const wchar_t *name = L"zero-copy-probe-left.ppm") {
        wchar_t lab[2]{};
        if (GetEnvironmentVariableW(L"SS2VR_LAB_PRIVATE_DISPLAY", lab, 2) != 1 || lab[0] != L'1' || !source)
            return;
        D3D11_TEXTURE2D_DESC description{};
        source->GetDesc(&description);
        description.Usage = D3D11_USAGE_STAGING;
        description.BindFlags = 0;
        description.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        description.MiscFlags = 0;
        Com<ID3D11Texture2D> staging;
        if (FAILED(device->CreateTexture2D(&description, nullptr, staging.put())))
            return;
        context->CopyResource(staging.p, source);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context->Map(staging.p, 0, D3D11_MAP_READ, 0, &mapped)))
            return;
        if (auto *file = _wfopen((executableDirectory() + name).c_str(), L"wb")) {
            std::fprintf(file, "P6\n%u %u\n255\n", description.Width, description.Height);
            std::vector<uint8_t> row(size_t(description.Width) * 3);
            for (uint32_t y = 0; y < description.Height; ++y) {
                const auto *bgra = static_cast<const uint8_t *>(mapped.pData) + size_t(y) * mapped.RowPitch;
                for (uint32_t x = 0; x < description.Width; ++x) {
                    row[x * 3] = bgra[x * 4 + 2];
                    row[x * 3 + 1] = bgra[x * 4 + 1];
                    row[x * 3 + 2] = bgra[x * 4];
                }
                std::fwrite(row.data(), 1, row.size(), file);
            }
            std::fclose(file);
            char written[160];
            std::snprintf(written, sizeof written, "Zero-copy probe written: %ls", name);
            log.write(written);
        }
        context->Unmap(staging.p, 0);
    }
    // Opens the game's shared eye images once per generation and acknowledges
    // them; until then (or if this fails) pairs arrive as pixel sections.
    void openSharedImages(SharedImages &images) {
        if (!device.p || images.generation == sharedTried) {
            images.opened = images.generation && images.generation == sharedOpened ? sharedOpened : 0;
            return;
        }
        sharedTried = images.generation;
        for (auto &row : sharedEye)
            for (auto &image : row)
                image.reset();
        sharedOpened = sharedWidth = sharedHeight = 0;
        images.opened = 0;
        if (!images.generation)
            return;
        // Copies need the swapchain's byte layout (BGRA); RGBA swapchains keep pixels.
        bool ok = bgraFormat(api.colorFormat) && images.width && images.height &&
            images.width <= MaxDimension && images.height <= MaxDimension;
        HRESULT failure = S_OK;
        for (unsigned slot = 0; slot != 2 && ok; ++slot)
            for (unsigned h = 0; h != 2 && ok; ++h) {
                const HANDLE handle = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(images.handle[slot][h]));
                failure = device->OpenSharedResource(handle, __uuidof(ID3D11Texture2D),
                                                     reinterpret_cast<void **>(sharedEye[slot][h].put()));
                ok = SUCCEEDED(failure) && sharedEye[slot][h].p;
                if (ok) {
                    D3D11_TEXTURE2D_DESC description{};
                    sharedEye[slot][h]->GetDesc(&description);
                    ok = description.Width == images.width && description.Height == images.height &&
                        description.MipLevels == 1 && description.ArraySize == 1 && description.SampleDesc.Count == 1 &&
                        (description.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                         description.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS);
                }
            }
        char message[160];
        if (!ok) {
            for (auto &row : sharedEye)
                for (auto &image : row)
                    image.reset();
            std::snprintf(message, sizeof(message), "Shared eye images generation=%u unavailable hr=%08lx; pixel pairs",
                          images.generation, static_cast<unsigned long>(failure));
            log.write(message);
            return;
        }
        sharedOpened = images.generation;
        sharedWidth = images.width;
        sharedHeight = images.height;
        images.opened = sharedOpened;
        std::snprintf(message, sizeof(message), "Shared eye images generation=%u %ux%u opened: zero-copy pairs",
                      images.generation, images.width, images.height);
        log.write(message);
    }
    bool currentPixels(const PixelSections &published) {
        if (!published.generation) return false;
        if (pixels.matches(published.generation, published.width, published.height)) return true;
        if (!pixels.open(channel.token, published.generation, published.width, published.height, false)) {
            log.write("Pixel sections unavailable; frame skipped");
            return false;
        }
        char message[128];
        std::snprintf(message, sizeof(message), "Pixel sections generation=%u %ux%u", published.generation,
                      published.width, published.height);
        log.write(message);
        return true;
    }
    void eyeChains(uint32_t width, uint32_t height) {
        if (!width || !height || width > MaxDimension || height > MaxDimension)
            throw std::runtime_error("Game dimensions outside IPC bounds");
        for (const auto &v : viewConfiguration) {
            if (width > v.maxImageRectWidth || height > v.maxImageRectHeight || v.maxSwapchainSampleCount < 1)
                throw std::runtime_error("Game dimensions exceed stereo runtime view limits");
        }
        const auto &g = systemProperties.graphicsProperties;
        if (width > g.maxSwapchainImageWidth || height > g.maxSwapchainImageHeight)
            throw std::runtime_error("Game dimensions exceed runtime swapchain limits");
        if (eye[0].width == width && eye[0].height == height && eye[1].handle)
            return;
        invalidateCachedPair();
        cancelRequests();
        if (!resizeDrain()) {
            noteDrainRetry("eye swapchain resize");
            return; // Tried again with the next request.
        }
        for (auto &chain : eye)
            chain.destroy();
        XrSwapchainCreateInfoFoveationFB foveationInfo{XR_TYPE_SWAPCHAIN_CREATE_INFO_FOVEATION_FB};
        for (unsigned h = 0; h != 2; ++h) {
            if (metaFoveation) {
                try {
                    eye[h].create(api, session, width, height, &foveationInfo);
                    continue;
                } catch (const std::exception &) {
                    log.write("Eye swapchain refused foveation info; eye-tracked foveation centres unused");
                    metaFoveation = false;
                    for (auto &chain : eye) chain.destroy();
                    h = ~0u; // Recreate both without it.
                    continue;
                }
            }
            eye[h].create(api, session, width, height);
        }
        applyEyeTrackedProfile();
        char message[128];
        std::snprintf(message, sizeof(message), "Stereo BGRA eye swapchains: %u x %u", width, height);
        log.write(message);
    }
    bool viewsAt(XrTime time, std::array<XrView, 2> &views) {
        for (auto &view : views)
            view = {XR_TYPE_VIEW};
        XrViewLocateInfo locate{XR_TYPE_VIEW_LOCATE_INFO};
        locate.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        locate.displayTime = time;
        locate.space = local;
        XrViewState validity{XR_TYPE_VIEW_STATE};
        uint32_t count = 0;
        api.check(api.LocateViews(session, &locate, &validity, 2, &count, views.data()), "xrLocateViews");
        // Valid views are shown even when not actively tracked (see headLocated).
        constexpr auto needed = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT;
        if (count != 2)
            throw std::runtime_error("Runtime returned a non-stereo view count");
        static XrViewStateFlags loggedFlags = ~XrViewStateFlags(0);
        static unsigned flagLogs = 0;
        if (validity.viewStateFlags != loggedFlags && flagLogs < 32) {
            loggedFlags = validity.viewStateFlags;
            ++flagLogs;
            char line[96];
            std::snprintf(line, sizeof line, "View state flags %llx (orientation/position valid=1/2, tracked=4/8)",
                          static_cast<unsigned long long>(validity.viewStateFlags));
            log.write(line);
        }
        const bool orientationValid = (validity.viewStateFlags & XR_VIEW_STATE_ORIENTATION_VALID_BIT) != 0;
        if ((validity.viewStateFlags & needed) == needed) {
            for (unsigned h = 0; h != 2; ++h) lastTrackedViews[h] = pose(views[h].pose);
            lastTrackedValid = true;
            if (rotationOnly) {
                rotationOnly = false;
                char line[96];
                std::snprintf(line, sizeof line, "Head position tracked again (rotation-only frames: %llu)",
                              static_cast<unsigned long long>(rotationOnlyFrames));
                log.write(line);
            }
        } else if (orientationValid && lastTrackedValid) {
            // 3DoF: each eye keeps its rotation; its position is rebuilt about the held
            // head centre from its last tracked offset (no jump, no flat fallback).
            const Vec3 centre = (lastTrackedViews[0].p + lastTrackedViews[1].p) * .5f;
            for (unsigned h = 0; h != 2; ++h) {
                const Quat q = normalize(pose(views[h].pose).q);
                const Vec3 local = rotate(inverse(lastTrackedViews[h].q), lastTrackedViews[h].p - centre);
                const Vec3 p = centre + rotate(q, local);
                views[h].pose.position = {p.x, p.y, p.z};
                views[h].pose.orientation = {q.x, q.y, q.z, q.w};
            }
            if (!rotationOnly) {
                rotationOnly = true;
                log.write("Head position not tracked: rotation only, position held (3DoF)");
            }
            ++rotationOnlyFrames;
        } else if ((validity.viewStateFlags & needed) != needed) {
            ++invalidViews;
            if (!settings.labFixedPose)
                return false;
            // Measurement only ([Lab] FixedPose): an untracked headset (e.g. base
            // stations off) gets a fixed head at the origin with the runtime's FOV.
            for (unsigned h = 0; h != 2; ++h) {
                auto &view = views[h];
                view.pose = {{0, 0, 0, 1}, {h ? .032f : -.032f, 0, 0}};
                auto &f = view.fov;
                if (!std::isfinite(f.angleLeft) || f.angleLeft >= f.angleRight || f.angleDown >= f.angleUp)
                    f = {-.8f, .8f, .8f, -.8f};
            }
        }
        // Lab (SS2VR_LAB_CANT=<degrees>, private display only): each eye turned
        // outward as on canted displays (Bigscreen Beyond), its field of view
        // shifted to cover the same directions.
        static const float labCant = [] {
            wchar_t lab[2]{}, v[16]{};
            if (GetEnvironmentVariableW(L"SS2VR_LAB_PRIVATE_DISPLAY", lab, 2) != 1 || lab[0] != L'1' ||
                !GetEnvironmentVariableW(L"SS2VR_LAB_CANT", v, 16)) return 0.f;
            return float(_wtof(v)) * Pi / 180.f;
        }();
        if (labCant != 0)
            for (unsigned h = 0; h != 2; ++h) {
                const float yawAngle = h ? -labCant : labCant; // Left eye turns left (+y), right eye right.
                auto &q = views[h].pose.orientation;
                const Quat turned = normalize(multiply(Quat{q.x, q.y, q.z, q.w}, Quat{0, std::sin(yawAngle / 2), 0, std::cos(yawAngle / 2)}));
                q = {turned.x, turned.y, turned.z, turned.w};
                views[h].fov.angleLeft += yawAngle; views[h].fov.angleRight += yawAngle;
            }
        // Lab (SS2VR_LAB_FOV=<outer,inner,up,down degrees>, private display only): a real
        // headset's uneven field of view (the simulated one is the same on every side).
        static const std::array<float, 4> labFov = [] {
            std::array<float, 4> a{};
            wchar_t lab[2]{}, v[64]{};
            if (GetEnvironmentVariableW(L"SS2VR_LAB_PRIVATE_DISPLAY", lab, 2) != 1 || lab[0] != L'1' ||
                !GetEnvironmentVariableW(L"SS2VR_LAB_FOV", v, 64) ||
                swscanf(v, L"%f,%f,%f,%f", &a[0], &a[1], &a[2], &a[3]) != 4) return std::array<float, 4>{};
            for (auto &x : a) x *= Pi / 180.f;
            return a;
        }();
        if (labFov[0] > 0)
            for (unsigned h = 0; h != 2; ++h)
                views[h].fov = {h ? -labFov[1] : -labFov[0], h ? labFov[0] : labFov[1], labFov[2], -labFov[3]};
        for (const auto &view : views) {
            const auto &f = view.fov;
            if (!validPose(pose(view.pose)) || !std::isfinite(f.angleLeft) || !std::isfinite(f.angleRight) ||
                !std::isfinite(f.angleUp) || !std::isfinite(f.angleDown) || f.angleLeft >= f.angleRight ||
                f.angleDown >= f.angleUp || std::abs(f.angleLeft) >= Pi * .5f ||
                std::abs(f.angleRight) >= Pi * .5f || std::abs(f.angleUp) >= Pi * .5f ||
                std::abs(f.angleDown) >= Pi * .5f)
                throw std::runtime_error(
                    "Runtime returned invalid pose or FOV unsupported by perspective IPC renderer");
        }
        return true;
    }
    XrTime latestTime = 0; // The predicted display time of the last sample (published with it).
    Vec3 latestGaze{};     // Its eye gaze (frameGaze), published with it.
    uint32_t latestGazeValid = 0;
    // Rotation only (3DoF: positional tracking lost, orientation still valid), as
    // Serious Sam Fusion does in VR: the game keeps running with the view following
    // the head's rotation and its position held where tracking last had it. The
    // last fully tracked eye poses give each eye's offset from the head centre.
    Pose lastTrackedViews[2]{};
    bool lastTrackedValid = false, rotationOnly = false;
    uint64_t rotationOnlyFrames = 0;
    Input sample(XrTime time, const std::array<XrView, 2> &views, bool validViews) {
        latestTime = time;
        Input input = emptyInput();
        // Shown (VISIBLE or FOCUSED): the head is tracked and the world is rendered.
        // The controllers belong to this session only while it is FOCUSED: the
        // SteamVR dashboard over the game leaves it VISIBLE.
        input.focused = sessionFocus(state == XR_SESSION_STATE_VISIBLE || state == XR_SESSION_STATE_FOCUSED,
                                     state == XR_SESSION_STATE_FOCUSED && !labUnfocused());
        XrSpaceLocation head{XR_TYPE_SPACE_LOCATION};
        api.check(api.LocateSpace(viewSpace, local, time, &head), "xrLocateSpace head VIEW");
        if (headLocated(head)) {
            input.head = pose(head.pose);
            input.headValid = 1;
        } else if (validViews) {
            const Pose a = pose(views[0].pose), b = pose(views[1].pose);
            const float sign = a.q.x * b.q.x + a.q.y * b.q.y + a.q.z * b.q.z + a.q.w * b.q.w < 0 ? -1.f : 1.f;
            input.head = {normalize({a.q.x + b.q.x * sign, a.q.y + b.q.y * sign, a.q.z + b.q.z * sign,
                                     a.q.w + b.q.w * sign}),
                          (a.p + b.p) * .5f};
            input.headValid = 1;
        }
        actions.sample(api, instance, session, local, time, input, validViews);
        latestGazeValid = frameGaze(input, time, latestGaze) ? 1 : 0;
        return input;
    }
    void discardEyeAcquisitions() {
        for (auto *chains : {eye, inset})
            for (unsigned h = 0; h != 2; ++h) {
                auto &chain = chains[h];
                if (chain.ownership.acquired && chain.waitImage()) {
                    // Release changes the runtime's most-recent image even without a write.
                    invalidateCachedPair();
                    chain.releaseWaited();
                }
            }
    }
    // Lab (SS2VR_LAB_GAZE=yaw,pitch in degrees, head-relative): a simulated eye
    // tracker for the eye-tracked foveation path (the lab runtime has none).
    static bool labGazeAngles(float &yawDegrees, float &pitchDegrees) {
        static const int set = [] {
            wchar_t v[32]{};
            return GetEnvironmentVariableW(L"SS2VR_LAB_GAZE", v, 32) ? 1 : 0;
        }();
        static float y = 0, p = 0;
        static const bool parsed = [] {
            wchar_t v[32]{};
            return GetEnvironmentVariableW(L"SS2VR_LAB_GAZE", v, 32) && swscanf(v, L"%f,%f", &y, &p) == 2;
        }();
        yawDegrees = y; pitchDegrees = p;
        return set && parsed;
    }
    static bool labGaze(const Input &input, Vec3 &gaze) {
        float y = 0, p = 0;
        if (!labGazeAngles(y, p) || !input.headValid) return false;
        const float a = y * Pi / 180, b = p * Pi / 180;
        gaze = rotate(input.head.q, Vec3{-std::sin(a) * std::cos(b), std::sin(b), -std::cos(a) * std::cos(b)});
        return true;
    }
    // The eye-tracked foveation profile on both eye swapchains (the runtime then
    // reports per-eye foveation centres); disables the path on any failure.
    void applyEyeTrackedProfile() {
        if (!metaFoveation) return;
        if (!foveationProfile) {
            XrFoveationEyeTrackedProfileCreateInfoMETA tracked{XR_TYPE_FOVEATION_EYE_TRACKED_PROFILE_CREATE_INFO_META};
            XrFoveationLevelProfileCreateInfoFB level{XR_TYPE_FOVEATION_LEVEL_PROFILE_CREATE_INFO_FB};
            level.next = &tracked;
            level.level = XR_FOVEATION_LEVEL_LOW_FB;
            level.verticalOffset = 0;
            level.dynamic = XR_FOVEATION_DYNAMIC_DISABLED_FB;
            XrFoveationProfileCreateInfoFB create{XR_TYPE_FOVEATION_PROFILE_CREATE_INFO_FB};
            create.next = &level;
            const XrResult result = createFoveationProfile(session, &create, &foveationProfile);
            if (XR_FAILED(result)) {
                log.result("xrCreateFoveationProfileFB", result);
                metaFoveation = false; foveationProfile = XR_NULL_HANDLE;
                return;
            }
        }
        for (auto &chain : eye) {
            XrSwapchainStateFoveationFB state{XR_TYPE_SWAPCHAIN_STATE_FOVEATION_FB};
            state.profile = foveationProfile;
            const XrResult result = updateSwapchain(chain.handle, reinterpret_cast<const XrSwapchainStateBaseHeaderFB *>(&state));
            if (XR_FAILED(result)) { log.result("xrUpdateSwapchainFB foveation", result); metaFoveation = false; return; }
        }
        log.write("Eye-tracked foveation profile applied to the eye swapchains");
    }
    // Per-eye foveation centres (NDC) as view tangents; false while invalid.
    bool metaEyeCentres(const Fov (&fov)[2], float (&centre)[2][2]) {
        if (!metaFoveation || !foveationEyeTrackedState) return false;
        XrFoveationEyeTrackedStateMETA state{XR_TYPE_FOVEATION_EYE_TRACKED_STATE_META};
        if (XR_FAILED(foveationEyeTrackedState(session, &state)) || !(state.flags & XR_FOVEATION_EYE_TRACKED_STATE_VALID_BIT_META))
            return false;
        for (unsigned h = 0; h != 2; ++h) {
            const float x = std::clamp(state.foveationCenter[h].x, -1.f, 1.f), y = std::clamp(state.foveationCenter[h].y, -1.f, 1.f);
            if (!std::isfinite(x) || !std::isfinite(y)) return false;
            const float l = std::tan(fov[h].left), r = std::tan(fov[h].right), d = std::tan(fov[h].down), u = std::tan(fov[h].up);
            centre[h][0] = l + (x + 1) * .5f * (r - l);
            centre[h][1] = d + (y + 1) * .5f * (u - d);
        }
        return true;
    }
    // Foveated rendering: [Render] Foveation 2 always, 1 while eye gaze arrives (GazeGate).
    GazeGate gazeGate;
    bool foveationWanted() const {
        return settings.foveation.mode == 2 || (settings.foveation.mode == 1 && gazeGate.live);
    }
    void updateGazeGate(const std::array<XrView, 2> &views, bool validViews) {
        bool valid = latestGazeValid != 0;
        if (!valid && validViews && metaFoveation) {
            Fov fov[2];
            for (unsigned h = 0; h != 2; ++h)
                fov[h] = {views[h].fov.angleLeft, views[h].fov.angleRight, views[h].fov.angleUp, views[h].fov.angleDown};
            float centres[2][2];
            valid = metaEyeCentres(fov, centres);
        }
        const bool before = gazeGate.live;
        if (gazeGate.update(valid, GetTickCount64()) == before) return;
        static unsigned lines = 0;
        if (settings.foveation.mode == 1 && lines++ < 40)
            log.write(gazeGate.live ? "Eye gaze arriving: eye-tracked foveation on" :
                                      "No eye gaze: eye-tracked foveation off, full resolution");
    }
    void insetChains(uint32_t width, uint32_t height) {
        if (inset[0].width == width && inset[0].height == height && inset[1].handle)
            return;
        invalidateCachedPair();
        cancelRequests();
        if (!resizeDrain()) {
            noteDrainRetry("inset swapchain resize");
            return; // Tried again with the next request (eyeChains cancelled it).
        }
        for (auto &chain : inset)
            chain.destroy();
        for (auto &chain : inset)
            chain.create(api, session, width, height);
        char message[128];
        std::snprintf(message, sizeof(message), "Foveated inset swapchains: %u x %u", width, height);
        log.write(message);
    }
    void finishSessionAcquisitions() {
        invalidate();
        menuSequence = 0;
        const uint64_t deadline = GetTickCount64() + 500;
        for (;;) {
            bool retiredAll = true;
            for (auto &chain : eye)
                retiredAll = chain.releaseAcquired() && retiredAll;
            retiredAll = options.chain.releaseAcquired() && retiredAll;
            retiredAll = optionsButton.chain.releaseAcquired() && retiredAll;
            retiredAll = menuChain.releaseAcquired() && retiredAll;
            retiredAll = cursorChain.releaseAcquired() && retiredAll;
            for (auto &chain : backdrop) retiredAll = chain.releaseAcquired() && retiredAll;
            for (auto &chain : inset)
                retiredAll = chain.releaseAcquired() && retiredAll;
            if (retiredAll)
                return;
            if (api.lossPending || GetTickCount64() >= deadline)
                throw std::runtime_error("Image retirement before session stop timed out");
            Sleep(1);
        }
    }
    // A finished pair waits to be shown (it is not taken).
    bool pairWaiting() {
        Mutex lock(channel, 1);
        if (!lock) return false;
        for (int i = 0; i < 2; i++)
            if (outstanding[i].active && !outstanding[i].expired &&
                channel.shared->slot[i].state == SlotState::Ready && channel.shared->slot[i].gpuReady)
                return true;
        return false;
    }
    void pollEyes() {
        int candidate = -1;
        {
            Mutex lock(channel, 1);
            if (!lock)
                return;
            reapLocked();
            // With two requests in flight both may be Ready: show the newest and
            // retire the older one so time never runs backwards.
            for (int i = 0; i < 2; i++)
                if (outstanding[i].active && !outstanding[i].expired &&
                    channel.shared->slot[i].state == SlotState::Ready && channel.shared->slot[i].gpuReady &&
                    (candidate < 0 || channel.shared->slot[i].request.sequence >
                                          channel.shared->slot[candidate].request.sequence))
                    candidate = i;
            if (candidate >= 0) {
                auto &older = channel.shared->slot[1 - candidate];
                if (outstanding[1 - candidate].active && older.state == SlotState::Ready && older.gpuReady &&
                    older.request.sequence < channel.shared->slot[candidate].request.sequence) {
                    older.state = SlotState::Empty;
                    older.cancelled = 0;
                    older.presentation = 0;
                    older.presentationReserved = 0;
                    older.headClearance = {};
                    outstanding[1 - candidate] = {};
                    ++discarded;
                }
            }
        }
        if (candidate < 0) {
            discardEyeAcquisitions();
            return;
        }
        // No IPC lock across XR waits. Ready remains owned until BOTH images are writable.
        const bool left = eye[0].waitImage(), right = eye[1].waitImage();
        // Inset images only for foveated readback (zero-copy pairs are never foveated
        // readback: with foveated rendering the game returns full-size eyes).
        // The inset images exist once a pair was requested foveated.
        const bool insets = foveationActive && !sharedOpened && inset[1].handle;
        const bool insetLeft = !insets || inset[0].waitImage(), insetRight = !insets || inset[1].waitImage();
        if (!left || !right || !insetLeft || !insetRight) {
            ++imageTimeouts;
            return;
        }
        if (!bothImagesReady(eye[0].ownership, eye[1].ownership) ||
            (insets && !bothImagesReady(inset[0].ownership, inset[1].ownership)))
            throw std::runtime_error("Stereo wait barrier failed");
        Request reply;
        HeadClearance clearance;
        uint64_t deadline = 0;
        uint32_t presentation = 0;
        bool accepted = false;
        uint8_t *source[2]{}, *insetSource[2]{};
        bool zeroCopy = false;
        Fov insetFov[2];
        {
            // A brief wait: a lock the game holds for a moment (publishing the next
            // request) otherwise showed the previous pair again this frame.
            Mutex lock(channel, 2);
            if (lock) {
                reapLocked();
                auto &slot = channel.shared->slot[candidate];
                auto &tracked = outstanding[candidate];
                if (tracked.active && !tracked.expired && slot.state == SlotState::Ready &&
                    eligibleFrame(tracked.request, tracked.deadline, frameContext())) {
                    reply = slot.request;
                    if (slot.presentationReserved || (slot.presentation & ~NativeUiComplete) ||
                        (slot.presentation == NativeUiComplete && reply.uiRequested != 1))
                        throw std::runtime_error("IPC response presentation metadata invalid");
                    if(!validHeadClearance(slot.headClearance))
                        throw std::runtime_error("IPC head clearance metadata invalid");
                    clearance=slot.headClearance;
                    deadline = tracked.deadline;
                    presentation = slot.presentation;
                    // The pair is uploaded straight from its pixel sections after the
                    // lock: only this thread can request the slot again afterwards.
                    zeroCopy = slot.sharedImage != 0;
                    accepted = zeroCopy ?
                        slot.gpuReady && slot.sharedImage == sharedOpened && reply.foveated != 1 &&
                            reply.width == sharedWidth && reply.height == sharedHeight &&
                            reply.width == eye[0].width && reply.height == eye[0].height &&
                            sharedEye[candidate][0].p && sharedEye[candidate][1].p :
                        currentPixels(channel.shared->pixels) &&
                        pixels.matches(slot.pixelGeneration, reply.width, reply.height) &&
                        (reply.foveated != 1 || insets);
                    for (unsigned h = 0; h < 2; h++)
                        source[h] = accepted && !zeroCopy ? pixels.buffer(slotPixelBuffer(candidate, h)) : nullptr;
                    // Thirty CPU pairs in a row (one now and then happens while images are
                    // recreated): sharing is not working on this machine.
                    if (accepted) cpuPairStreak = zeroCopy ? 0 : cpuPairStreak + 1;
                    if (accepted && cpuPairStreak >= 30 && !cpuPairs && !settings.renderScaleSet && !settings.lowSpec &&
                        !GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "wine_get_version")) {
                        cpuPairs = true;
                        log.write("Eye pairs copied through the CPU (no shared images): eyes at 0.7 of the recommended size");
                    }
                    if (accepted && reply.foveated == 1) {
                        accepted = foveationFits(reply.width, reply.height, reply.lowWidth, reply.lowHeight,
                                                 reply.insetWidth, reply.insetHeight);
                        for (unsigned h = 0; accepted && h < 2; h++) {
                            const PixelRect rect{slot.insetRect[h][0], slot.insetRect[h][1], slot.insetRect[h][2],
                                                 slot.insetRect[h][3]};
                            accepted = rect.w == int32_t(reply.insetWidth) && rect.h == int32_t(reply.insetHeight) &&
                                rect.x >= 0 && rect.y >= 0 && rect.x <= int32_t(reply.width) - rect.w &&
                                rect.y <= int32_t(reply.height) - rect.h;
                            insetSource[h] = source[h] + size_t(reply.lowWidth) * reply.lowHeight * 4;
                            insetFov[h] = rectFov(reply.fov[h], reply.width, reply.height, rect);
                        }
                    }
                    slot.state = SlotState::Empty;
                    slot.cancelled = 0;
                    slot.presentation = 0;
                    slot.presentationReserved = 0;
                    slot.headClearance = {};
                    slot.sharedImage = slot.gpuReady = 0;
                    tracked = {};
                    if (accepted) {
                        ++completed;
                        if (presentation == NativeUiComplete) ++uiPairs;
                        if (clearance.mode == HeadClearanceMode::Opaque) ++clearedPairs;
                    }
                }
            }
        }
        if (!accepted) {
            discardEyeAcquisitions();
            return;
        }
        invalidateCachedPair(); // A failure between releases must never expose a mixed pair.
        const LARGE_INTEGER uploadStart = perfNow();
        struct UploadTimer {
            Host &host; LARGE_INTEGER start;
            ~UploadTimer() { host.perfUpload += perfMs(start, perfNow()); ++host.perfUploads; }
        } uploadTimer{*this, uploadStart};
        if (zeroCopy) {
            // The slot is requested again only after this returns, so the copy
            // must have executed before the game can render into the image again.
            eye[0].copyWaited(context.p, sharedEye[candidate][0].p);
            eye[1].copyWaited(context.p, sharedEye[candidate][1].p);
            // The slot is requested again only once this copy has executed
            // (copyDone, in requestEyes): no GPU drain stalls this loop.
            if (copyQuery[candidate].p) {
                context->End(copyQuery[candidate].p);
                context->Flush();
                copyPending[candidate] = true;
            } else if (!drainGpu()) {
                log.write("Zero-copy eye copy did not complete; pair dropped");
                eye[0].releaseWaited();
                eye[1].releaseWaited();
                return;
            }
            eye[0].releaseWaited();
            eye[1].releaseWaited();
            perfPairAge += double(GetTickCount64() - (deadline - FrameAgeMs));
            if (++zeroCopyPairs == 600)
                probeZeroCopy(sharedEye[candidate][0].p);
            if (zeroCopyPairs == 600 || zeroCopyPairs == 1500) // Lab: both eyes, early and later.
                probeZeroCopy(sharedEye[candidate][1].p, zeroCopyPairs == 600 ? L"zero-copy-probe-right.ppm" : L"zero-copy-probe-right-late.ppm");
            if (zeroCopyPairs == 1500)
                probeZeroCopy(sharedEye[candidate][0].p, L"zero-copy-probe-left-late.ppm");
        } else {
            eye[0].uploadWaited(context.p, source[0]);
            eye[1].uploadWaited(context.p, source[1]);
        }
        // Lab: a driver's zc-capture-<name> file beside the host asks for the eye
        // images just given to the headset, as <name>-zc-left/right.ppm (the
        // observer's pixel-pair captures go stale once pairs arrive zero-copy).
        if (++capturePolls % 15 == 0) {
            wchar_t lab[2]{};
            if (GetEnvironmentVariableW(L"SS2VR_LAB_PRIVATE_DISPLAY", lab, 2) == 1 && lab[0] == L'1') {
                WIN32_FIND_DATAW found{};
                const std::wstring dir = executableDirectory();
                HANDLE search = FindFirstFileW((dir + L"zc-capture-*").c_str(), &found);
                if (search != INVALID_HANDLE_VALUE) {
                    const std::wstring request = found.cFileName;
                    FindClose(search);
                    DeleteFileW((dir + request).c_str());
                    const std::wstring name = request.substr(11);
                    bool safe = !name.empty() && name.size() < 40;
                    for (wchar_t ch : name) safe = safe && (iswalnum(ch) || ch == L'-');
                    if (safe) {
                        probeZeroCopy(eye[0].lastTexture(), (name + L"-zc-left.ppm").c_str());
                        probeZeroCopy(eye[1].lastTexture(), (name + L"-zc-right.ppm").c_str());
                    }
                }
            }
        }
        if (reply.foveated == 1)
            for (unsigned h = 0; h != 2; ++h) {
                // The inset fades over its border so the seam to the base view is soft.
                featherAlpha(insetSource[h], reply.insetWidth, reply.insetHeight, std::max(8u, reply.insetWidth / 16));
                inset[h].uploadWaited(context.p, insetSource[h]);
                cachedInset[h] = insetFov[h];
            }
        else if (insets)
            for (auto &chain : inset)
                chain.releaseWaited();
        hresult(device->GetDeviceRemovedReason(), "D3D11 device removed", log);
        if (!api.lossPending) {
            cachedRequest = reply;
            cachedClearance = clearance;
            // A dropped pair or two must not blank the world: the last pair stays
            // up (the runtime reprojects it to the current head pose) for 1.5 s.
            cachedDeadline = deadline - FrameAgeMs + CachedPairHoldMs;
            cachedPresentation = presentation;
            cachedFoveated = reply.foveated == 1;
            cachedValid = true;
        }
    }
    // Posted: a new request went into a slot. CopyGate: the only free slot's last eye
    // copy has not executed yet (retried after this frame is submitted).
    enum class Admission { None, Posted, CopyGate };
    Admission requestEyes(Request request, bool allowSecond = true) {
        Mutex lock(channel, 2);
        if (!lock)
            return Admission::None;
        reapLocked();
        auto &shared = *channel.shared;
        request.trackingGeneration = trackingEpoch(shared);
        uint64_t deadline = GetTickCount64() + FrameAgeMs;
        if (shared.shutdown || !eligibleFrame(request, deadline, frameContext()))
            return Admission::None;
        // One request may wait while the game holds the other slot (rendering it,
        // or Ready and waiting for its GPU work or for this loop), so the game finds
        // work as soon as it finishes a pair instead of drawing a frame the headset
        // never sees. A request the game has not taken yet is late-latched: it is
        // replaced by this loop's newer poses, so the game always renders from the
        // freshest prediction. Expiring/cancelled slots hold further requests.
        unsigned active = 0;
        int waiting = -1;
        for (unsigned i = 0; i != 2; ++i) {
            if (!outstanding[i].active)
                continue;
            ++active;
            if (outstanding[i].expired || shared.slot[i].cancelled) {
                ++fullSlots;
                return Admission::None;
            }
            if (shared.slot[i].state == SlotState::Requested)
                waiting = int(i);
        }
        if (waiting >= 0) {
            auto &slot = shared.slot[waiting];
            outstanding[waiting] = {true, false, false, Expiry::None, deadline, request};
            slot.request = request;
            ++latched;
            SetEvent(channel.ready);
            return Admission::None;
        }
        // A second request in flight only helps when the game is behind the
        // display; when it keeps up, it would render a pair that is discarded.
        if (active > 1 || (active == 1 && !allowSecond)) {
            ++fullSlots;
            return Admission::None;
        }
        int index = -1;
        bool copying = false;
        for (int i = 0; i < 2; i++)
            if (shared.slot[i].state == SlotState::Empty) {
                if (!copyDone(unsigned(i))) {
                    copying = true; // Its eye copy has not executed yet: not this loop.
                    continue;
                }
                index = i;
                break;
            }
        if (index < 0 && copying) {
            ++copyWaits;
            return Admission::CopyGate;
        }
        if (index < 0)
            throw std::runtime_error("Admission found no owned empty slot");
        auto &slot = shared.slot[index];
        outstanding[index] = {true, false, false, Expiry::None, deadline, request};
        slot.request = request;
        slot.cancelled = 0;
        slot.presentation = 0;
        slot.presentationReserved = 0;
        slot.headClearance = {};
        slot.state = SlotState::Requested;
        SetEvent(channel.ready);
        if (channel.request) SetEvent(channel.request); // The game's pacing wait ends now.
        return Admission::Posted;
    }
    bool projection(XrCompositionLayerProjection &layer,
                    std::array<XrCompositionLayerProjectionView, 2> &views,
                    XrCompositionLayerProjection &insetLayer, std::array<XrCompositionLayerProjectionView, 2> &insetViews) {
        if (!cachedValid) { ++missing[0]; return false; }
        if (!eye[0].ownership.previousImageAvailable() || !eye[1].ownership.previousImageAvailable() ||
            (cachedFoveated && (!inset[0].ownership.previousImageAvailable() || !inset[1].ownership.previousImageAvailable())))
            { ++missing[1]; return false; }
        if (!cachedPairEligible()) { ++missing[cachedPairBusy ? 3 : 2]; return false; }
        layer = {XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        layer.space = local;
        for (unsigned h = 0; h != 2; ++h) {
            views[h] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
            views[h].pose = xrPose(cachedRequest.eye[h]);
            const auto &f = cachedRequest.fov[h];
            views[h].fov = {f.left, f.right, f.up, f.down};
            views[h].subImage = eye[h].subimage();
        }
        layer.viewCount = 2;
        layer.views = views.data();
        insetLayer = {XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        if (cachedFoveated) {
            // Same pose and space as the base view: the inset is that view's own
            // full-resolution crop, so it stays aligned through reprojection.
            insetLayer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT |
                                    XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
            insetLayer.space = local;
            for (unsigned h = 0; h != 2; ++h) {
                insetViews[h] = views[h];
                const auto &f = cachedInset[h];
                insetViews[h].fov = {f.left, f.right, f.up, f.down};
                insetViews[h].subImage = inset[h].subimage();
            }
            insetLayer.viewCount = 2;
            insetLayer.views = insetViews.data();
        }
        return true;
    }
    bool finalProjectionEligible(const Input &input, bool validViews,const std::array<XrView,2>& views) {
        if (!cachedValid || !validViews || !input.focused || !input.headValid) {
            invalidateCachedPair();
            return false;
        }
        const Pose currentEyes[2]{pose(views[0].pose),pose(views[1].pose)};
        if(!headClearanceAllows(cachedClearance,cachedRequest,input,currentEyes,GetTickCount64())) {
            invalidateCachedPair();
            return false;
        }
        if (!cachedPairEligible(true)) {
            if (!cachedPairBusy) invalidateCachedPair();
            else ++dropped[4];
            return false;
        }
        return true;
    }
    // Whether the cached pair may still be shown. The check reads the shared
    // channel without waiting; when the game holds it at that instant, the last
    // verdict for this same pair stands for up to 100 ms (a busy lock used to
    // drop the world layer for that XR frame, which the compositor showed black).
    uint64_t eligibleSequence = 0, eligibleTick = 0;
    bool cachedPairBusy = false;
    unsigned busyHolds = 0, heldPairs = 0;
    // World layers dropped at the final check: pair too old, game UI stale, not
    // gameplay, other identity; and (4) busy lock with no fresh verdict.
    unsigned dropped[5]{};
    // No world layer offered: no cached pair, images not written, ineligible, busy.
    unsigned missing[4]{};
    bool cachedPairEligible(bool final = false) {
        cachedPairBusy = false;
        Mutex lock(channel, 0);
        const uint64_t now = GetTickCount64();
        if (!lock) {
            cachedPairBusy = true;
            // A pair that arrived since the last check was made in the same state.
            const bool held = eligibleTick && now - eligibleTick < 100;
            if (held && final) ++busyHolds;
            return held;
        }
        const FrameContext context = frameContext();
        if (!eligibleFrame(cachedRequest, cachedDeadline, context)) {
            // A pair already shown stays up briefly rather than the frame going black.
            if (eligibleSequence == cachedRequest.sequence && holdableFrame(cachedRequest, cachedDeadline, context)) {
                if (final) ++heldPairs;
                // A busy lock during a hold keeps it too (the hold itself is bounded):
                // left at the last eligible verdict, a hold over 100 ms went black.
                eligibleTick = now;
                return true;
            }
            if (final) {
                if (context.now >= cachedDeadline) ++dropped[0];
                else if (context.now < context.uiTick || context.now - context.uiTick > UiAgeMs) ++dropped[1];
                else if (!context.gameplay) ++dropped[2];
                else ++dropped[3];
            }
            return false;
        }
        eligibleSequence = cachedRequest.sequence;
        eligibleTick = now;
        return true;
    }
    bool admitFinalWorld(std::vector<const XrCompositionLayerBaseHeader *> &layers,
                         const XrCompositionLayerBaseHeader *world, const Input &input, bool validViews,
                         const std::array<XrView,2>& views, const XrCompositionLayerBaseHeader *insetWorld = nullptr) {
        if (std::find(layers.begin(), layers.end(), world) == layers.end())
            return false;
        if (finalProjectionEligible(input, validViews,views))
            return true;
        layers.erase(std::remove(layers.begin(), layers.end(), world), layers.end());
        if (insetWorld)
            layers.erase(std::remove(layers.begin(), layers.end(), insetWorld), layers.end());
        return false;
    }
    // --- VR options panel (pages, rows and steps: options_model.hpp) ---
    VrSettings startup; // As the game started: some settings apply only after a restart.
    unsigned pageItems(unsigned page) const { return options_model::pageItems(page); }
    options_model::OptionsContext optionsContext() const { return {true, gazeGate.live}; }
    void applyLabFoveation() {
        wchar_t lab[2]{}; // Lab: SS2VR_LAB_FOVEATION=0/1/2 overrides [Render] Foveation.
        if (GetEnvironmentVariableW(L"SS2VR_LAB_FOVEATION", lab, 2) == 1 && lab[0] >= L'0' && lab[0] <= L'2')
            settings.foveation.mode = int(lab[0] - L'0');
    }
    std::vector<OptionsRow> optionRows() const {
        return options_model::optionRows(options.page, settings, startup, optionsContext());
    }
    void changeOption(unsigned item, int direction) {
        if (!options_model::changeOption(item, direction, settings, options.microphones, settingsFile, optionsContext())) {
            char line[160];
            std::snprintf(line, sizeof line, "VR options: could not save %ls/%ls", OptionKeys[item].section, OptionKeys[item].key);
            log.write(line);
            return;
        }
        if (item == OptMenuDistance) menuAnchor.reset();
        char line[128];
        std::snprintf(line, sizeof line, "VR options: %ls/%ls changed (direction %d)", OptionKeys[item].section, OptionKeys[item].key,
                      direction);
        log.write(line);
    }
    // Reset page: its keys leave SS2VR.user.ini, so SS2VR.ini's values (the defaults) apply again.
    void resetPage() {
        options_model::resetPage(options.page, settingsFile, optionsContext());
        settings = loadSettings(settingsFile);
        applyLabFoveation();
        menuAnchor.reset();
        char line[96];
        std::snprintf(line, sizeof line, "VR options: page %ls reset", OptionsPages[options.page]);
        log.write(line);
    }
    void listMicrophones() { options.microphones = options_model::microphones(); }
    void openOptions(const Input &input) {
        const float heading = horizontalHeading(input.head.q);
        const Quat facing = yaw(heading);
        options.anchor = {facing, input.head.p + rotate(facing, Vec3{0, -.1f, -OptionsDistance})};
        options.open = true;
        options.focus = {};
        options.focus.clamp(pageItems(options.page));
        options.hover = {};
        options.pointing = false;
        options.uploaded = false;
        options.stepX = options.stepY = 0;
        // Controls already held when it opens act only after release.
        options.triggerHeld[0] = input.trigger[0] > .5f; options.triggerHeld[1] = input.trigger[1] > .5f;
        options.buttonHeld = options.closeHeld = true;
        listMicrophones();
        log.write("VR options opened");
    }
    // The wheel's options bubble: released while hovered (the game closes the wheel).
    void watchOptionsBubble(const Ui &ui, const Input &input) {
        const int32_t bubble = wheelBubbleHover(WheelBubble::VrOptions);
        for (unsigned h = 0; h != 2; ++h) {
            const bool open = ui.wheel[h].open != 0;
            if (options.wheelOpen[h] && !open && options.wheelHover[h] == bubble && !options.open && input.headValid)
                openOptions(input);
            static const bool trace = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_WHEEL_TRACE", v, 2) == 1 && v[0] == L'1'; }();
            if (trace && open && ui.wheel[h].hover != options.wheelHover[h]) {
                char line[96];
                std::snprintf(line, sizeof line, "Lab wheel hover hand=%u hover=%d count=%u", h, ui.wheel[h].hover, ui.wheel[h].count);
                log.write(line);
            }
            options.wheelOpen[h] = open;
            options.wheelHover[h] = open ? ui.wheel[h].hover : -1;
        }
    }
    void tick(unsigned hand, float amplitude) {
        if (hapticsAvailable && hand < 2 && !actions.pulse(api, session, hand, amplitude, 12'000'000)) hapticsAvailable = false;
    }
    void activateOptions(const options_layout::Hit &hit) {
        using options_layout::Target;
        const unsigned rows = pageItems(options.page);
        switch (hit.target) {
        case Target::Tab:
            if (hit.index < OptionsPageCount && hit.index != options.page) {
                options.page = hit.index;
                options.focus.index = 0;
            }
            break;
        case Target::Row:
            if (hit.index < rows) {
                options.focus.index = hit.index + 1;
                changeOption(OptionsPageStart[options.page] + hit.index, hit.direction < 0 ? -1 : 1);
            }
            break;
        case Target::Reset: options.focus.index = rows + 1; resetPage(); break;
        case Target::Close: options.open = false; break;
        default: break;
        }
    }
    // Navigation from this loop's input; the input the game sees is then neutral.
    void optionsInput(Input &input) {
        namespace L = options_layout;
        const ULONGLONG now = GetTickCount64();
        const auto neutral = [&] {
            for (unsigned h = 0; h != 2; ++h) {
                input.trigger[h] = 0;
                input.axis[h][0] = input.axis[h][1] = 0; input.move[h][0] = input.move[h][1] = input.turn[h][0] = input.turn[h][1] = 0;
                input.buttons[h] = 0;
            }
            input.zoomDownMask = 0;
        };
        // Lab (SS2VR_LAB_OPTIONS_PAGE=<0..4>): open on that page.
        static const int labPage = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_OPTIONS_PAGE", v, 2) == 1 && v[0] >= L'0' && v[0] <= L'4' ? int(v[0] - L'0') : -1; }();
        if (labPage >= 0 && options.drawnPage == ~0u) options.page = unsigned(labPage);
        // The pointer: the hand that last clicked first, then the other.
        options.pointing = false;
        L::Hit hover;
        if (input.focused && input.headValid)
            for (unsigned h : {options.pointerHand, 1 - options.pointerHand}) {
                if (!input.handValid[h]) continue;
                const PanelHit hit = pointAtPanel(input.hand[h], options.anchor, OptionsWidth, OptionsWidth * OptionsAspect);
                if (!hit.valid) continue;
                options.pointing = true;
                options.pointerHand = h;
                options.pointerU = hit.u; options.pointerV = hit.v;
                hover = L::hit(hit.u, hit.v, OptionsPageCount, pageItems(options.page));
                break;
            }
        if (hover != options.hover && hover.target != L::Target::None) tick(options.pointerHand, .12f);
        if (hover.target == L::Target::Row) options.focus.index = hover.index + 1; // Pointing selects the row.
        options.hover = hover;
        const auto axis = [&](unsigned c) {
            const float r = input.axis[1][c], l = input.axis[0][c];
            return std::abs(r) >= std::abs(l) ? r : l;
        };
        const auto edge = [&](float value, int &held, ULONGLONG &repeat) {
            const int d = value > .6f ? 1 : value < -.6f ? -1 : 0;
            int fire = 0;
            if (d && (d != held || now >= repeat)) { fire = d; repeat = now + (d != held ? 400 : 160); }
            held = d;
            return fire;
        };
        unsigned rows = pageItems(options.page);
        if (const int y = edge(axis(1), options.stepY, options.repeatY)) options.focus.move(y > 0 ? -1 : 1, rows);
        if (const int x = edge(axis(0), options.stepX, options.repeatX)) {
            if (options.focus.tabs()) {
                options.page = (options.page + OptionsPageCount + (x > 0 ? 1 : OptionsPageCount - 1)) % OptionsPageCount;
                rows = pageItems(options.page);
            } else if (options.focus.isRow(rows))
                changeOption(OptionsPageStart[options.page] + options.focus.rowIndex(), x);
            else
                options.focus.index = options.focus.reset(rows) ? rows + 2 : rows + 1; // Between Reset and Close.
        }
        // A trigger clicks where its controller points.
        for (unsigned h = 0; h != 2; ++h) {
            const bool held = input.trigger[h] > .75f;
            const bool click = held && !options.triggerHeld[h];
            options.triggerHeld[h] = held ? true : input.trigger[h] > .5f && options.triggerHeld[h];
            if (click && options.pointing && h == options.pointerHand && options.hover.target != L::Target::None) {
                tick(h, .3f);
                activateOptions(options.hover);
                rows = pageItems(options.page);
            }
        }
        // Menu select steps the focused row or presses the focused button; menu
        // back or the pause action closes (their own actions: common/bindings.hpp).
        const uint32_t buttons = input.buttons[0] | input.buttons[1];
        static const bool trace = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_WHEEL_TRACE", v, 2) == 1 && v[0] == L'1'; }();
        static uint32_t tracedButtons = 0;
        if (trace && buttons != tracedButtons) {
            char line[96];
            std::snprintf(line, sizeof line, "Lab options buttons=%x tick=%llu", buttons, static_cast<unsigned long long>(now));
            log.write(line);
        }
        tracedButtons = buttons;
        const bool select = (buttons & MenuSelect) != 0, close = (buttons & (Menu | MenuBack)) != 0;
        if (select && !options.buttonHeld && options.open) {
            if (options.focus.tabs())
                activateOptions({L::Target::Tab, (options.page + 1) % OptionsPageCount, 0});
            else if (options.focus.isRow(rows))
                activateOptions({L::Target::Row, options.focus.rowIndex(), 1});
            else
                activateOptions({options.focus.reset(rows) ? L::Target::Reset : L::Target::Close, 0, 0});
        }
        options.buttonHeld = select;
        if (close && !options.closeHeld) options.open = false;
        options.closeHeld = close;
        options.focus.clamp(pageItems(options.page));
        if (!options.open) {
            log.write("VR options closed");
            for (unsigned h = 0; h != 2; ++h) {
                options.heldButtons[h] = input.buttons[h]; // Not presses.
                options.heldTrigger[h] = input.trigger[h] > .1f;
            }
            options.heldZoom = input.zoomDownMask;
        }
        neutral();
    }
    void afterOptions(Input &input) {
        for (unsigned h = 0; h != 2; ++h) {
            options.heldButtons[h] &= input.buttons[h];
            input.buttons[h] &= ~options.heldButtons[h];
            options.heldTrigger[h] = options.heldTrigger[h] && input.trigger[h] > .1f;
            if (options.heldTrigger[h]) input.trigger[h] = 0;
        }
        options.heldZoom &= input.zoomDownMask;
        input.zoomDownMask &= ~options.heldZoom;
    }
    // The "VR options" button under an interactive game menu: pointing at it
    // keeps that trigger from the game; a pull opens the panel over the menu.
    void optionsButtonInput(Input &input) {
        auto &b = optionsButton;
        const bool hovered = b.hover; // One tick as the pointer reaches it.
        b.hover = false;
        const bool shown = b.shownTick && GetTickCount64() - b.shownTick < 200;
        int hand = -1;
        if (shown && !options.open && input.focused && input.headValid && !recenterHeld(input))
            for (unsigned h : {1u, 0u})
                if (input.handValid[h] &&
                    pointAtPanel(input.hand[h], b.pose, OptionsButtonWidth, OptionsButtonWidth * OptionsButtonAspect).valid) {
                    hand = int(h);
                    break;
                }
        for (unsigned h = 0; h != 2; ++h) {
            const bool held = input.trigger[h] > .75f;
            const bool click = held && !b.triggerHeld[h] && int(h) == hand;
            b.triggerHeld[h] = held ? true : input.trigger[h] > .5f && b.triggerHeld[h];
            if (click) {
                tick(h, .3f);
                openOptions(input);
                options.pointerHand = h;
            }
        }
        if (hand < 0) return;
        if (!hovered) tick(unsigned(hand), .12f);
        b.hover = true;
        input.trigger[hand] = 0; // Not a click on the game's menu.
        if (options.open)
            for (unsigned h = 0; h != 2; ++h) { input.trigger[h] = 0; input.axis[h][0] = input.axis[h][1] = 0; input.move[h][0] = input.move[h][1] = input.turn[h][0] = input.turn[h][1] = 0; input.buttons[h] = 0; input.zoomDownMask = 0; }
    }
    void dumpBitmap(const OptionsBitmap &bm, const wchar_t *name) {
        if (FILE *f = _wfopen((settingsFile.substr(0, settingsFile.find_last_of(L"\\/") + 1) + name).c_str(), L"wb")) {
            std::fprintf(f, "P6\n%u %u\n255\n", bm.width, bm.height);
            for (size_t i = 0; i < size_t(bm.width) * bm.height; ++i) {
                const uint8_t rgb[3]{bm.bits[i * 4 + 2], bm.bits[i * 4 + 1], bm.bits[i * 4]};
                std::fwrite(rgb, 1, 3, f);
            }
            std::fclose(f);
        }
    }
    void optionsButtonLayer(const Pose &menuPanel, float panelHeight, XrCompositionLayerQuad &quad,
                            std::vector<const XrCompositionLayerBaseHeader *> &output) {
        auto &b = optionsButton;
        const float height = OptionsButtonWidth * OptionsButtonAspect;
        b.pose = compose(menuPanel, Pose{{0, 0, 0, 1}, {0, -(panelHeight + height) * .5f - OptionsButtonGap, .01f}});
        b.shownTick = GetTickCount64();
        if (!b.uploaded || b.drawnHover != b.hover) {
            b.bitmap.drawButton(b.hover);
            static const bool dump = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_OPTIONS_DUMP", v, 2) == 1 && v[0] == L'1'; }();
            if (dump) dumpBitmap(b.bitmap, b.hover ? L"options-button-hover.ppm" : L"options-button.ppm");
            b.uploaded = false;
            if (!b.chain.upload(context.p, b.bitmap.bits)) { ++imageTimeouts; return; }
            b.drawnHover = b.hover;
            b.uploaded = true;
        }
        if (!b.chain.ownership.previousImageAvailable()) return;
        quad = {XR_TYPE_COMPOSITION_LAYER_QUAD};
        quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
        quad.space = local;
        quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        quad.subImage = b.chain.subimage();
        quad.pose = xrPose(b.pose);
        quad.size = {OptionsButtonWidth, height};
        output.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader *>(&quad));
    }
    // One quad: Proton's OpenXR bridge corrupted the panel quad when a pointer
    // quad followed it over the world (lab V747), so the pointer is drawn in.
    void optionsLayer(const Input &input, XrCompositionLayerQuad &quad, std::vector<const XrCompositionLayerBaseHeader *> &output) {
        if (!options.open || !input.focused || !input.headValid || !comfortablePanel(options.anchor, input.head, .3f)) return;
        auto &bm = options.bitmap;
        const auto rows = optionRows();
        bool same = options.uploaded && options.drawnPage == options.page && options.drawnFocus == options.focus.index &&
                    options.drawnHover == options.hover && rows.size() == options.drawn.size();
        for (size_t i = 0; same && i < rows.size(); ++i)
            same = rows[i].value == options.drawn[i].value && rows[i].note == options.drawn[i].note && rows[i].dim == options.drawn[i].dim;
        const int x = options.pointing ? std::clamp(int(options.pointerU * bm.width), 0, int(bm.width) - 1) : -1;
        const int y = options.pointing ? std::clamp(int(options.pointerV * bm.height), 0, int(bm.height) - 1) : -1;
        if (!same) {
            bm.draw(OptionsPages, OptionsPageCount, options.page, rows, options.focus, options.hover);
            options.clean.assign(bm.bits, bm.bits + size_t(bm.width) * bm.height * 4);
            static const bool dump = [] { wchar_t v[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_OPTIONS_DUMP", v, 2) == 1 && v[0] == L'1'; }();
            if (dump) { // Lab: each page's latest image beside the host log.
                wchar_t name[32];
                std::swprintf(name, 32, L"options-page%u.ppm", options.page);
                dumpBitmap(bm, name);
            }
        } else if ((x != options.drawnX || y != options.drawnY) && options.clean.size() == size_t(bm.width) * bm.height * 4)
            std::memcpy(bm.bits, options.clean.data(), options.clean.size());
        if (!same || x != options.drawnX || y != options.drawnY) {
            if (x >= 0) bm.pointer(x, y);
            options.uploaded = false;
            if (!options.chain.upload(context.p, bm.bits)) { ++imageTimeouts; return; }
            options.drawn = rows;
            options.drawnPage = options.page;
            options.drawnFocus = options.focus.index;
            options.drawnHover = options.hover;
            options.drawnX = x; options.drawnY = y;
            options.uploaded = true;
        }
        if (!options.chain.ownership.previousImageAvailable()) return;
        quad = {XR_TYPE_COMPOSITION_LAYER_QUAD};
        quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
        quad.space = local;
        quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        quad.subImage = options.chain.subimage();
        quad.pose = xrPose(options.anchor);
        quad.size = {OptionsWidth, OptionsWidth * OptionsAspect};
        output.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader *>(&quad));
    }
    // The pointer ring is its own small quad over the menu: moving it never
    // recopies or reuploads the (runtime-resolution sized) menu image.
    static constexpr uint32_t CursorSize = 64;
    bool cursorImage() {
        if (cursorUploaded) return cursorChain.ownership.previousImageAvailable();
        std::vector<uint8_t> ring(size_t(CursorSize) * CursorSize * 4, 0);
        const float centre = (CursorSize - 1) * .5f, outer = CursorSize * .5f - 1, inner = outer * .86f;
        for (uint32_t y = 0; y < CursorSize; ++y)
            for (uint32_t x = 0; x < CursorSize; ++x) {
                const float r = std::hypot(x - centre, y - centre);
                const float alpha = std::clamp(std::min(outer - r, r - inner) + .5f, 0.f, 1.f);
                uint8_t *p = &ring[(size_t(y) * CursorSize + x) * 4];
                p[0] = 255; p[1] = 235; p[2] = 40; p[3] = uint8_t(alpha * 255); // Same tint as the former ring.
            }
        if (!cursorChain.upload(context.p, ring.data())) return false;
        cursorUploaded = true;
        return cursorChain.ownership.previousImageAvailable();
    }
    // The cached pair (the last world frame given to the headset) into the backdrop.
    // held: the last pair the eye swapchains were given, after the cached pair was
    // retired (a moment in a level without a new pair: see the world hold below).
    bool captureBackdrop(bool held = false) {
        if ((!cachedValid && !(held && lastSubmittedSequence)) || !eye[0].lastTexture() || !eye[1].lastTexture())
            return false;
        for (unsigned h = 0; h != 2; ++h)
            if (backdrop[h].width != eye[h].width || backdrop[h].height != eye[h].height || !backdrop[h].handle) {
                if (!drainGpu()) return false;
                backdrop[h].destroy();
                backdrop[h].create(api, session, eye[h].width, eye[h].height);
            }
        for (unsigned h = 0; h != 2; ++h) {
            if (!backdrop[h].waitImage()) return false;
            backdrop[h].copyWaited(context.p, eye[h].lastTexture());
            context->Flush();
            backdrop[h].releaseWaited();
        }
        backdropRequest = cachedRequest;
        backdropValid = true;
        static unsigned captures = 0;
        if (++captures <= 64 || captures % 500 == 0)
            log.write(held ? "Level without a new pair: last world frame held" : "Menu over the level: last world frame held behind it");
        return true;
    }
    void backdropLayer(XrCompositionLayerProjection &layer, std::array<XrCompositionLayerProjectionView, 2> &views,
                       std::vector<const XrCompositionLayerBaseHeader *> &output) {
        if (!backdropValid || !backdrop[0].ownership.previousImageAvailable() || !backdrop[1].ownership.previousImageAvailable())
            return;
        layer = {XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        layer.space = local;
        for (unsigned h = 0; h != 2; ++h) {
            views[h] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
            views[h].pose = xrPose(backdropRequest.eye[h]);
            const auto &f = backdropRequest.fov[h];
            views[h].fov = {f.left, f.right, f.up, f.down};
            views[h].subImage = backdrop[h].subimage();
        }
        layer.viewCount = 2;
        layer.views = views.data();
        output.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader *>(&layer));
    }
    void menuLayer(const Input &input, XrCompositionLayerQuad &layer, XrCompositionLayerQuad &cursor,
                   XrCompositionLayerQuad &button, std::vector<const XrCompositionLayerBaseHeader *> &output) {
        if (!input.focused || !input.headValid)
            return;
        uint64_t sequence = 0;
        uint32_t width = 0, height = 0;
        uint32_t menuGeneration = 0;
        bool fresh = false, keyPending=false;
        {
            Mutex lock(channel, 1);
            if (lock) {
                const auto &menu = channel.shared->menu;
                if (!menu.visible || GetTickCount64() - menu.tickMs > MenuHoldMs || !menu.width || !menu.height ||
                    menu.width > MaxDimension || menu.height > MaxDimension)
                    return;
                if (currentPixels(channel.shared->pixels) && pixels.holds(menu.pixelGeneration, menu.width, menu.height)) {
                    width = menu.width;
                    height = menu.height;
                    sequence = menu.sequence;
                    menuGeneration = menu.interactionGeneration;
                    if (sequence != menuSequence || menuChain.width != width || menuChain.height != height + menuStripRows) {
                        menuSourcePixels.resize(size_t(width) * height * 4);
                        std::memcpy(menuSourcePixels.data(), pixels.buffer(MenuPixelBuffer), menuSourcePixels.size());
                        keyPending=menuKeyed;
                    }
                    fresh = true;
                }
            }
        }
        // Work on the private copy after releasing the shared frame/input mutex.
        if(keyPending)keyEdgeBlack(menuSourcePixels.data(),width,height);
        if (fresh) labMenuCapture(width, height);
        // The IPC busy for a moment or the pixel sections being replaced (a canvas
        // resize): the last panel image stays up. Leaving the panel out showed a
        // black frame in cutscenes and intermissions.
        if (!fresh) {
            if (!menuSequence || !menuChain.width || !menuChain.height) return;
            width = menuChain.width;
            if(menuChain.height<=menuStripRows)return;
            height = menuChain.height-menuStripRows;
            if(menuSourcePixels.size()!=size_t(width)*height*4)return;
            sequence = menuSequence;
            menuGeneration = shownMenuGeneration;
        }
        shownMenuGeneration = menuGeneration;
        // Over the held world frame only this one panel may be submitted (Proton,
        // below): the "VR options" button is painted into a strip under the menu
        // in the panel's own image, at the place the separate button sits elsewhere.
        const float panelHeight = settings.menuWidth * float(height) / width;
        const float buttonHeight = OptionsButtonWidth * OptionsButtonAspect;
        const bool strip = (backdropValid || liveBehindMenu) && menuGeneration && !options.open;
        const uint32_t stripRows = strip ? uint32_t(std::ceil((OptionsButtonGap + buttonHeight + .02f) / panelHeight * float(height))) : 0;
        const uint32_t imageHeight = height + stripRows;
        if (menuChain.width != width || menuChain.height != imageHeight) {
            const auto &limits = systemProperties.graphicsProperties;
            if (width > limits.maxSwapchainImageWidth || imageHeight > limits.maxSwapchainImageHeight)
                return;
            // A busy GPU (Windows: each eye uploaded from the CPU) may not drain in
            // time: no menu layer this frame, tried again next frame; never end VR.
            if (!resizeDrain()) {
                noteDrainRetry("menu resize");
                return;
            }
            menuChain.destroy();
            menuChain.create(api, session, width, imageHeight);
            menuSequence = 0;
            cursorX = cursorY = -1;
        }
        if (!menuAnchor.update(input.head, true, GetTickCount64(), recenterUi, settings.comfort))
            return;
        const Pose panel = menuAnchor.panel({0, 0, -settings.menuDistance});
        if (!comfortablePanel(panel, input.head)) {
            menuAnchor.reset();
            return;
        }
        auto &stripButton = optionsButton;
        if (strip) { // Where optionsButtonInput looks for it.
            stripButton.pose = compose(panel, Pose{{0, 0, 0, 1}, {0, -(panelHeight + buttonHeight) * .5f - OptionsButtonGap, 0}});
            stripButton.shownTick = GetTickCount64();
        }
        PanelHit hit;
        unsigned hand = 2;
        if (menuGeneration && !recenterHeld(input) && !options.open) // The options panel over the menu takes the pointer.
            for (unsigned candidate : {1u, 0u})
                if (input.handValid[candidate] && primaryActionEligible(input, candidate)) {
                    hit = pointAtPanel(input.hand[candidate], panel, settings.menuWidth, panelHeight);
                    if (hit.valid) {
                        hand = candidate;
                        break;
                    }
                }
        const int x = hit.valid ? std::min(int(width) - 1, int(hit.u * width)) : -1;
        const int y = hit.valid ? std::min(int(height) - 1, int(hit.v * height)) : -1;
        // A failed upload keeps the previous image (still in the swapchain).
        const bool redraw = sequence != menuSequence || stripRows != menuStripRows || (strip && stripButton.hover != menuStripHover);
        const uint8_t *image = menuSourcePixels.data();
        if (redraw && stripRows) {
            menuComposite.resize(size_t(width) * imageHeight * 4);
            std::fill(menuComposite.begin()+size_t(width)*height*4,menuComposite.end(),0);
            std::memcpy(menuComposite.data(), menuSourcePixels.data(), size_t(width) * height * 4);
            if (!menuKeyed && !menuAlpha)
                for (size_t i = 0; i < size_t(width) * height; ++i) menuComposite[i * 4 + 3] = 255;
            auto &bm = stripButton.bitmap;
            bm.drawButton(stripButton.hover);
            const float bw = OptionsButtonWidth / settings.menuWidth * float(width), bh = bw * OptionsButtonAspect;
            const float x0 = (float(width) - bw) * .5f, y0 = float(height) + OptionsButtonGap / panelHeight * float(height);
            for (uint32_t y = uint32_t(std::max(0.f, y0)); y < imageHeight && float(y) < y0 + bh; ++y)
                for (uint32_t x = uint32_t(std::max(0.f, x0)); x < width && float(x) < x0 + bw; ++x) {
                    const uint32_t sx = std::min(bm.width - 1, uint32_t((float(x) - x0) / bw * float(bm.width)));
                    const uint32_t sy = std::min(bm.height - 1, uint32_t((float(y) - y0) / bh * float(bm.height)));
                    std::memcpy(&menuComposite[(size_t(y) * width + x) * 4], bm.bits + (size_t(sy) * bm.width + sx) * 4, 4);
                }
            image = menuComposite.data();
        }
        if (redraw && menuChain.upload(context.p, image)) {
            menuStripRows = stripRows;
            menuStripHover = stripButton.hover;
            menuSequence = sequence;
            // Lab (SS2VR_LAB_MENU_DUMP=1): the menu image and where the pointer hits
            // it, once a second, to compare the game's own cursor with the hit.
            // SS2VR_LAB_MENU_DUMP=2: every flat frame shown (cutscenes, loading),
            // pointer or not, every 2 s.
            static const int dump = [] {
                wchar_t v[2]{};
                return GetEnvironmentVariableW(L"SS2VR_LAB_MENU_DUMP", v, 2) == 1 && (v[0] == L'1' || v[0] == L'2') ? int(v[0] - L'0') : 0;
            }();
            static unsigned dumps = 0;
            static uint64_t lastDump = 0;
            if (dump && (hit.valid || dump == 2) && dumps < (dump == 2 ? 60u : 16u) &&
                GetTickCount64() - lastDump > (dump == 2 ? 2000u : 1000u)) {
                lastDump = GetTickCount64();
                wchar_t name[64];
                std::swprintf(name, 64, L"menu-%u-u%03d-v%03d.ppm", dumps++, int(hit.u * 1000), int(hit.v * 1000));
                if (FILE *f = _wfopen((settingsFile.substr(0, settingsFile.find_last_of(L"\\/") + 1) + name).c_str(), L"wb")) {
                    std::fprintf(f, "P6\n%u %u\n255\n", width, height);
                    for (size_t i = 0; i < size_t(width) * height; ++i) {
                        const uint8_t rgb[3]{menuSourcePixels[i * 4 + 2], menuSourcePixels[i * 4 + 1], menuSourcePixels[i * 4]};
                        std::fwrite(rgb, 1, 3, f);
                    }
                    std::fclose(f);
                }
                if (menuKeyed) { // Its keyed alpha too (white: shown).
                    name[std::wcslen(name) - 4] = 0;
                    std::wcscat(name, L"-alpha.ppm");
                    if (FILE *f = _wfopen((settingsFile.substr(0, settingsFile.find_last_of(L"\\/") + 1) + name).c_str(), L"wb")) {
                        std::fprintf(f, "P5\n%u %u\n255\n", width, height);
                        for (size_t i = 0; i < size_t(width) * height; ++i) std::fputc(menuSourcePixels[i * 4 + 3], f);
                        std::fclose(f);
                    }
                }
                char line[256];
                const Pose &a = input.hand[hand < 2 ? hand : 1];
                std::snprintf(line, sizeof line, "Lab menu dump %u size=%ux%u u=%.4f v=%.4f hand=%u aim=%.3f,%.3f,%.3f q=%.3f,%.3f,%.3f,%.3f",
                              dumps - 1, width, height, hit.u, hit.v, hand, a.p.x, a.p.y, a.p.z, a.q.x, a.q.y, a.q.z, a.q.w);
                log.write(line);
            }
        }
        cursorX = x;
        cursorY = y;
        if (!menuChain.ownership.previousImageAvailable())
            return;
        layer = {XR_TYPE_COMPOSITION_LAYER_QUAD};
        // A keyed menu (the world left out) blends over the held world frame, as
        // does the button strip's clear background.
        const uint32_t shownStrip = menuChain.height > height ? menuChain.height - height : 0;
        if (menuKeyed || menuAlpha || shownStrip)
            layer.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
        layer.space = local;
        layer.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
        layer.subImage = menuChain.subimage();
        const float stripHeight = panelHeight * float(shownStrip) / float(height);
        layer.pose = xrPose(compose(panel, Pose{{0, 0, 0, 1}, {0, -stripHeight * .5f, 0}})); // The menu part stays put.
        layer.size = {settings.menuWidth, panelHeight + stripHeight};
        output.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader *>(&layer));
        // Over the held world frame only this one panel: Proton's OpenXR bridge
        // corrupts a second quad after a projection layer (V747, V783). The game
        // draws its own cursor in the menu; the VR options button waits for the
        // weapon wheel's bubble there.
        if (backdropValid || liveBehindMenu) {
            if (hit.valid)
                presentedPointer = {input.sequence, GetTickCount64(), sequence, input.session, input.reference,
                                    menuGeneration, 1, hand, hit.u, hit.v, input.trigger[hand],
                                    input.primaryInputGeneration[hand]};
            return;
        }
        if (menuGeneration && !options.open) optionsButtonLayer(panel, panelHeight, button, output); // Interactive menus only.
        if (hit.valid && cursorImage()) {
            const float diameter = sizeAtAngle(.7f * Pi / 180, settings.menuDistance);
            cursor = {XR_TYPE_COMPOSITION_LAYER_QUAD};
            cursor.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT |
                                XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
            cursor.space = local;
            cursor.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            cursor.subImage = cursorChain.subimage();
            cursor.pose = xrPose(compose(panel, Pose{{0, 0, 0, 1},
                {(hit.u - .5f) * settings.menuWidth, (.5f - hit.v) * panelHeight, .004f}}));
            cursor.size = {diameter, diameter};
            output.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader *>(&cursor));
        }
        if (hit.valid)
            presentedPointer = {input.sequence, GetTickCount64(), sequence, input.session, input.reference,
                                menuGeneration, 1, hand, hit.u, hit.v, input.trigger[hand],
                                input.primaryInputGeneration[hand]};
    }
    void feedback(const Ui &ui, const Input &input, bool menuVisible, uint32_t impacts) {
        // The world without controls (GameplayView) gives no feedback.
        bool valid = !quit && running && hapticsAvailable && ui.gameplay && ui.gameplay != GameplayView && inputFocused(input) &&
                     input.headValid && !menuVisible && ui.tickMs && GetTickCount64() >= ui.tickMs &&
                     GetTickCount64() - ui.tickMs <= UiFreshMs;
        if (!valid) {
            if (feedbackSeeded)
                actions.stopFeedback(api, session);
            feedbackSeeded = false;
            return;
        }
        // Vehicle vibration scales with the fire strength setting (off with it).
        const float vehicleScale = std::clamp(settings.fireHaptic / .35f, 0.f, 2.f);
        const bool impact = feedbackSeeded && impacts != lastImpact;
        if (feedbackSeeded) {
            for (unsigned h = 0; h != 2; ++h) {
                bool hurt = ui.damageSequence != lastDamage;
                bool fired = ui.fireSequence[h] != lastFire[h];
                // A light tick as an open wheel's hover moves onto another item.
                const bool hovered = ui.wheel[h].open && ui.wheel[h].hover != -1 && ui.wheel[h].hover != lastHover[h];
                float amplitude =
                    std::max(hurt ? settings.damageHaptic : 0.f, fired ? settings.fireHaptic : 0.f);
                const bool tick = amplitude <= 0 && hovered;
                if (tick)
                    amplitude = .25f;
                if (impact && vehicleScale > 0) {
                    amplitude = std::max(amplitude, std::min(1.f, .7f * vehicleScale));
                    hurt = true; // The longer pulse.
                }
                if (hapticsAvailable && amplitude > 0 && input.handValid[h]) {
                    hapticsAvailable =
                        actions.pulse(api, session, h, amplitude,
                                      hurt && (settings.damageHaptic > 0 || impact) ? impact ? 140'000'000 : 80'000'000 :
                                      tick ? 15'000'000 : 40'000'000);
                }
            }
        }
        lastImpact = impacts;
        for (unsigned h = 0; h != 2; ++h) {
            lastFire[h] = ui.fireSequence[h];
            lastHover[h] = ui.wheel[h].open ? ui.wheel[h].hover : -1;
        }
        lastDamage = ui.damageSequence;
        feedbackSeeded = true;
    }
    void diagnostics() {
        const ULONGLONG now = GetTickCount64();
        if (now - lastDiagnostics < 5000)
            return;
        lastDiagnostics = now;
        char line[768];
        std::snprintf(line, sizeof(line),
                      "Frame totals: ipc_complete=%llu deadline=%llu slots_full=%llu discarded=%llu "
                      "image_wait=%llu invalid_views=%llu retired=%llu submitted=%llu reused=%llu "
                      "xr_end_success=%llu xr_layers=%llu xr_menu=%llu xr_world=%llu ui_pairs=%llu opaque_pairs=%llu copy_waits=%llu busy_holds=%u held=%u rejected=%u bad_layers=%u dropped=%u,%u,%u,%u,%u missing=%u,%u,%u,%u",
                      static_cast<unsigned long long>(completed), static_cast<unsigned long long>(timeouts),
                      static_cast<unsigned long long>(fullSlots), static_cast<unsigned long long>(discarded),
                      static_cast<unsigned long long>(imageTimeouts),
                      static_cast<unsigned long long>(invalidViews), static_cast<unsigned long long>(retired),
                      static_cast<unsigned long long>(submissions), static_cast<unsigned long long>(reused),
                      static_cast<unsigned long long>(xrEndSuccess), static_cast<unsigned long long>(xrLayerSuccess),
                      static_cast<unsigned long long>(xrMenuSuccess), static_cast<unsigned long long>(xrWorldSuccess),
                      static_cast<unsigned long long>(uiPairs), static_cast<unsigned long long>(clearedPairs),
                      static_cast<unsigned long long>(copyWaits), busyHolds, heldPairs, Frame::rejectedFrames, Frame::droppedLayers, dropped[0], dropped[1], dropped[2],
                      dropped[3], dropped[4], missing[0], missing[1], missing[2], missing[3]);
        log.write(line);
        if (perfLoops) {
            std::snprintf(line, sizeof(line),
                          "Host perf loops=%llu loop=%.2fms wait=%.2fms submit=%.2fms uploads=%llu upload=%.2fms pair_age=%.1fms zero_copy=%llu latched=%llu eager=%llu copy_retries=%llu retry=%.2fms",
                          static_cast<unsigned long long>(perfLoops), perfLoop / perfLoops, perfWait / perfLoops,
                          perfSubmit / perfLoops, static_cast<unsigned long long>(perfUploads),
                          perfUploads ? perfUpload / perfUploads : 0., perfUploads ? perfPairAge / perfUploads : 0.,
                          static_cast<unsigned long long>(zeroCopyPairs), static_cast<unsigned long long>(latched),
                          static_cast<unsigned long long>(eagerRequests), static_cast<unsigned long long>(copyRetries),
                          perfRetry / perfLoops);
            log.write(line);
        }
        if (mutexStats.longHolds) {
            std::snprintf(line, sizeof(line), "Host IPC holds over 1 ms=%llu max=%.2fms site=+%llx",
                          static_cast<unsigned long long>(mutexStats.longHolds), mutexStats.maxHoldMs,
                          static_cast<unsigned long long>(mutexStats.site - reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr))));
            log.write(line);
            mutexStats = {};
        }
        perfWait = perfUpload = perfLoop = perfSubmit = perfPairAge = perfRetry = 0;
        perfLoops = perfUploads = 0;
    }
    void run() {
        timeBeginPeriod(1); // Sleep(1) in the drain loops is a millisecond, not a 15.6 ms tick.
        struct TimerPeriod { ~TimerPeriod() { timeEndPeriod(1); } } timerPeriod;
        while (!quit && !api.lossPending) {
            if (WaitForSingleObject(gameProcess.h, 0) != WAIT_TIMEOUT) {
                quit = true;
                break;
            }
            events();
            keyboard.step(channel, settings.vrKeyboard);
            if (labExitDue()) {
                log.write("Lab: host stops (SS2VR_LAB_HOST_EXIT)");
                quit = true;
            }
            if (quit || api.lossPending)
                break;
            if (!running) {
                Snapshot snapshot;
                publish(emptyInput(), snapshot);
                Sleep(10);
                continue;
            }
            XrFrameWaitInfo wait{XR_TYPE_FRAME_WAIT_INFO};
            XrFrameState frameState{XR_TYPE_FRAME_STATE};
            const LARGE_INTEGER waitStart = perfNow();
            if (perfLoopStart.QuadPart) { perfLoop += perfMs(perfLoopStart, waitStart); ++perfLoops; }
            perfLoopStart = waitStart;
            api.check(api.WaitFrame(session, &wait, &frameState), "xrWaitFrame");
            perfWait += perfMs(waitStart, perfNow());
            XrFrameBeginInfo begin{XR_TYPE_FRAME_BEGIN_INFO};
            api.check(api.BeginFrame(session, &begin), "xrBeginFrame");
            Frame frame(api, session, frameState.predictedDisplayTime);
            std::vector<const XrCompositionLayerBaseHeader *> layers;
            if (api.lossPending) {
                worldSubmission.invalidate();
                publishWorldSubmission();
                frame.submit(layers);
                break;
            }
            applyReferenceChanges(frameState.predictedDisplayTime);
            std::array<XrView, 2> views;
            const bool validViews = viewsAt(frameState.predictedDisplayTime, views);
            viewsTracked = validViews;
            Input input = sample(frameState.predictedDisplayTime, views, validViews);
            updateGazeGate(views, validViews);
            if (options.open) optionsInput(input);
            else afterOptions(input);
            optionsButtonInput(input);
            levelOnHeldRecenter(input);
            const bool recenterHeldNow = recenterHeld(input);
            recenterUi = recenterHeldNow && !recenterWasHeld;
            recenterWasHeld = recenterHeldNow;
            if (!validViews || !input.focused || !input.headValid) {
                menuAnchor.reset();
                hudAnchor.reset();
            }
            if (validViews)
                for (unsigned h = 0; h != 2; ++h) {
                    const auto &f = views[h].fov;
                    currentFov[h] = {f.angleLeft, f.angleRight, f.angleUp, f.angleDown};
                }
            Snapshot snapshot;
            bool published = publish(input, snapshot);
            // The IPC busy for a moment (the game copying a flat frame): this frame
            // shows what the last one did. Skipping it submitted no layers, a black
            // frame (74 in a 40 s clip of menus and the options panel).
            const ULONGLONG snapshotNow = GetTickCount64();
            if (published) {
                lastSnapshot = snapshot;
                lastSnapshotTick = snapshotNow;
            } else if (lastSnapshotTick && snapshotNow - lastSnapshotTick < 250) {
                snapshot = lastSnapshot;
                published = true;
                ++heldSnapshots;
            }
            if (published && !api.lossPending)
                feedback(snapshot.ui, input, snapshot.menuVisible, snapshot.rideImpactSequence);
            if (published) watchOptionsBubble(snapshot.ui, input);
            const bool hudPrepared = published && prepareHudAnchor(snapshot, input);
            std::array<XrCompositionLayerProjectionView, 2> projectionViews, insetViews;
            XrCompositionLayerProjection projectionLayer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
            XrCompositionLayerProjection insetLayer{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
            XrCompositionLayerQuad menuQuad{}, cursorQuad{}, optionsQuad{}, optionsButtonQuad{};
            XrCompositionLayerProjection backdropProjection{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
            std::array<XrCompositionLayerProjectionView, 2> backdropViews{};
            presentedPointer = {};
            // A menu over a level: hold the last world frame before the world path
            // below drops it.
            // Also a 3D cutscene shot (the world from the camera, no controls) under its
            // keyed panel of subtitles.
            liveBehindMenu = published && snapshot.menuVisible && (snapshot.menuOverlay & MenuOverLevel) &&
                             (snapshot.ui.gameplay == GameplayMenuView ||
                              (snapshot.ui.gameplay == GameplayView && (snapshot.menuOverlay & MenuKeyed)));
            if (liveBehindMenu) backdropValid = false;
            if (published && snapshot.menuVisible && (snapshot.menuOverlay & MenuOverLevel) && !backdropValid &&
                !liveBehindMenu && !api.lossPending)
                captureBackdrop();
            if (published && !quit && !api.lossPending && frameState.shouldRender) {
                if (snapshot.renderer && (!snapshot.menuVisible || liveBehindMenu) && validViews && input.focused &&
                    input.headValid) {
                    const auto &f = settings.foveation;
                    const uint32_t lowWidth = foveationExtent(snapshot.width, f.periphery),
                                   lowHeight = foveationExtent(snapshot.height, f.periphery),
                                   insetWidth = foveationExtent(snapshot.width, f.inset),
                                   insetHeight = foveationExtent(snapshot.height, f.inset);
                    const bool foveated = foveationActive && !sharedOpened && foveationWanted() &&
                        foveationFits(snapshot.width, snapshot.height, lowWidth, lowHeight, insetWidth, insetHeight);
                    // Zero-copy pairs: the game renders foveated itself (its single pass
                    // draws a reduced full view and a full-resolution inset per eye and
                    // returns full-size eyes), eye-tracked or at the view centre.
                    const bool rendered = !foveated && sharedOpened && foveationWanted();
                    if (foveated) {
                        eyeChains(lowWidth, lowHeight);
                        insetChains(insetWidth, insetHeight);
                    } else
                        eyeChains(snapshot.width, snapshot.height);
                    Request request{};
                    request.sequence = ++requestSequence;
                    request.predictedTime = frameState.predictedDisplayTime;
                    request.session = sessionGeneration;
                    request.reference = referenceGeneration;
                    request.width = snapshot.width;
                    request.height = snapshot.height;
                    request.input = input;
                    for (unsigned h = 0; h != 2; ++h) {
                        request.eye[h] = pose(views[h].pose);
                        const auto &v = views[h].fov;
                        request.fov[h] = {v.angleLeft, v.angleRight, v.angleUp, v.angleDown};
                    }
                    if (foveated || rendered) {
                        request.foveated = foveated ? 1 : 2;
                        request.lowWidth = lowWidth; request.lowHeight = lowHeight;
                        request.insetWidth = insetWidth; request.insetHeight = insetHeight;
                        Vec3 gaze;
                        const ULONGLONG now = GetTickCount64();
                        if (latestGazeValid) {
                            gaze = latestGaze;
                            lastGaze = gaze;
                            lastGazeTick = now;
                        }
                        // Hold the last gaze through blinks, then return to the view centre.
                        const bool gazeFresh = lastGazeTick && now - lastGazeTick < 300;
                        float metaCentres[2][2];
                        const bool metaFresh = !gazeFresh && metaEyeCentres(request.fov, metaCentres);
                        for (unsigned h = 0; h != 2; ++h) {
                            const Fov &fov = request.fov[h];
                            float tx = (std::tan(fov.left) + std::tan(fov.right)) * .5f;
                            float ty = (std::tan(fov.up) + std::tan(fov.down)) * .5f;
                            if (gazeFresh) gazeTangent(request.eye[h].q, lastGaze, fov, tx, ty);
                            else if (metaFresh) { tx = metaCentres[h][0]; ty = metaCentres[h][1]; }
                            request.insetCentre[h][0] = tx;
                            request.insetCentre[h][1] = ty;
                        }
                    }
                    if (hudPrepared) {
                        const Pose panel = hudAnchor.panel({0, 0, -settings.menuDistance});
                        if (comfortablePanel(panel, input.head)) {
                            request.uiPanel = panel;
                            request.uiWidth = settings.menuWidth;
                            request.uiHeight = settings.menuWidth * float(snapshot.height) / snapshot.width;
                            request.uiRequested = 1;
                        } else
                            hudAnchor.reset();
                    }
                    const uint64_t completedBefore = completed;
                    // Even frames: a game slower than the display shows a new pair every
                    // Nth display frame, and one pair is in flight at a time.
                    const bool even = settings.evenFrames;
                    if (!even || cadence.step(cadence.every > 1 && pairWaiting())) pollEyes();
                    if (even) {
                        if (completed != completedBefore) cadence.shown();
                        if (cadence.decide()) {
                            char line[120];
                            std::snprintf(line, sizeof line, "Even frames: a new image every %u display frames (display %.1f Hz)",
                                          cadence.every, frameState.predictedDisplayPeriod > 0 ? 1e9 / double(frameState.predictedDisplayPeriod) : 0.);
                            log.write(line);
                        }
                    }
                    // A pair that took two display frames or more: the game is behind the
                    // display, so its next request is posted now (with the other still in
                    // flight) instead of a display frame later, which it spent idle. A game
                    // that keeps up (a pair every frame) is held to one request as before.
                    ++requestLoop;
                    bool behind = false;
                    if (completed != completedBefore) {
                        behind = settings.eagerRequests && lastCompletionLoop && requestLoop - lastCompletionLoop >= 2;
                        lastCompletionLoop = requestLoop;
                    }
                    const Admission admission = requestEyes(request, (completed == completedBefore || behind) && cadence.every == 1);
                    if (behind && admission == Admission::Posted) ++eagerRequests;
                    // The slot just consumed is the only free one and its zero-copy eye copy
                    // was issued a moment ago: asked again once this frame is submitted.
                    retryRequest = settings.eagerRequests && admission == Admission::CopyGate;
                    retryEager = behind;
                    if (retryRequest) retried = request;
                    if (projection(projectionLayer, projectionViews, insetLayer, insetViews)) {
                        layers.push_back(
                            reinterpret_cast<const XrCompositionLayerBaseHeader *>(&projectionLayer));
                        if (insetLayer.viewCount)
                            layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader *>(&insetLayer));
                    }
                } else {
                    cadence.pause();
                    invalidateCachedPair();
                    cancelRequests();
                    discardEyeAcquisitions();
                }
                if (!api.lossPending) {
                    if (snapshot.menuVisible) {
                        hudAnchor.reset();
                        menuAlpha = (snapshot.menuOverlay & MenuAlpha) != 0;
                        if (liveBehindMenu) {
                            // The live world (the projection above) behind the keyed menu.
                            menuKeyed = (snapshot.menuOverlay & MenuKeyed) != 0;
                        } else {
                            // Over a level: keep the last world frame behind the menu.
                            if (snapshot.menuOverlay & MenuOverLevel) {
                                if (!backdropValid) captureBackdrop();
                                backdropLayer(backdropProjection, backdropViews, layers);
                            } else backdropValid = false;
                            menuKeyed = backdropValid && (snapshot.menuOverlay & MenuKeyed);
                            invalidateCachedPair();
                            cancelRequests();
                        }
                        if (!((backdropValid || liveBehindMenu) && options.open))
                            menuLayer(input, menuQuad, cursorQuad, optionsButtonQuad, layers);
                    } else {
                        menuAnchor.reset();
                    }
                    optionsLayer(input, optionsQuad, layers);
                }
            }
            if (!published || !frameState.shouldRender)
                discardEyeAcquisitions();
            if (quit || api.lossPending)
                layers.clear();
            const auto *world = reinterpret_cast<const XrCompositionLayerBaseHeader *>(&projectionLayer);
            const auto *insetWorld = reinterpret_cast<const XrCompositionLayerBaseHeader *>(&insetLayer);
            // Only the game's own HUD is shown (composited into the stereo pair);
            // there is no substitute panel when a pair arrives without it.
            bool worldPresented = admitFinalWorld(layers, world, input, validViews,views, insetWorld);
            // A native VR game: in a level (the game says play, held play or the world
            // without controls) a frame without a new world pair - a co-op stall, a death
            // view, stereo resources being made - shows the last world frame, world-fixed
            // and head tracked, never a black or flat view. A presented pair retires it.
            if (published && !snapshot.menuVisible) {
                if (worldPresented) backdropValid = false;
                else if (snapshot.ui.gameplay != GameplayOff && !quit && !api.lossPending && frameState.shouldRender &&
                         input.focused && input.headValid) {
                    if (!backdropValid) captureBackdrop(true);
                    std::vector<const XrCompositionLayerBaseHeader *> held;
                    backdropLayer(backdropProjection, backdropViews, held);
                    layers.insert(layers.begin(), held.begin(), held.end());
                }
            }
            worldPresented=finalNativeUiLayers(quit,api.lossPending,layers,worldPresented);
            if (worldPresented) {
                ++submissions;
                if (cachedRequest.sequence == lastSubmittedSequence)
                    ++reused;
                lastSubmittedSequence = cachedRequest.sequence;
            }
            const LARGE_INTEGER submitStart = perfNow();
            const auto endResult = frame.submit(layers);
            perfSubmit += perfMs(submitStart, perfNow());
            if (retryRequest) {
                // The eye copy runs on the GPU between the game's own work, usually within
                // a millisecond or two; checked only once here, the request waited for
                // the next display frame (the game idle meanwhile). This loop would
                // otherwise sleep in xrWaitFrame, so a bounded part of that time goes to
                // watching the copy: at most 3 ms and under a third of the display period.
                retryRequest = false;
                const double periodMs = double(frameState.predictedDisplayPeriod) / 1e6;
                const double budget = std::min(3.0, periodMs > 0 ? periodMs * .3 : 2.0);
                const LARGE_INTEGER retryStart = perfNow();
                for (;;) {
                    const Admission again = requestEyes(retried);
                    if (again == Admission::Posted) { ++copyRetries; if (retryEager) ++eagerRequests; }
                    if (again != Admission::CopyGate || perfMs(retryStart, perfNow()) >= budget || quit || api.lossPending) break;
                    Sleep(1);
                }
                perfRetry += perfMs(retryStart, perfNow());
            }
            worldSubmission.sample(GetCurrentProcessId(),cachedRequest,endResult==XR_SUCCESS &&
                worldPresented && std::find(layers.begin(),layers.end(),world)!=layers.end());
            publishWorldSubmission();
            if (endResult == XR_SUCCESS) {
                ++xrEndSuccess;
                if (worldPresented && std::find(layers.begin(),layers.end(),world)!=layers.end()) {
                    ++xrWorldSuccess;
                    static const bool labTrace=[] { wchar_t value[2]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_TRACE",value,2)==1 && value[0]==L'1'; }();
                    static uint64_t lastSequence=0;
                    static uint32_t lastSession=0,lastReference=0;
                    static unsigned receipts=0;
                    if(labTrace && receipts<8192 && (lastSequence!=cachedRequest.sequence ||
                        lastSession!=cachedRequest.session || lastReference!=cachedRequest.reference)) {
                        ++receipts;lastSequence=cachedRequest.sequence;lastSession=cachedRequest.session;lastReference=cachedRequest.reference;
                        char receipt[256]{};
                        std::snprintf(receipt,sizeof(receipt),"Lab projection submitted request=%llu session=%u reference=%u tracking=%u presentation=%u",
                            static_cast<unsigned long long>(cachedRequest.sequence),cachedRequest.session,cachedRequest.reference,
                            cachedRequest.trackingGeneration,cachedPresentation);
                        log.write(receipt);
                    }
                }
                if (!layers.empty()) ++xrLayerSuccess;
                if (std::find(layers.begin(), layers.end(),
                    reinterpret_cast<const XrCompositionLayerBaseHeader *>(&menuQuad)) != layers.end()) ++xrMenuSuccess;
            }
            // Only point at the menu quad actually submitted in this XR frame.
            // Session/reference/focus and short expiry are checked again by the
            // native menu input dispatcher before any cursor or click mutation.
            if (std::find(layers.begin(), layers.end(),
                          reinterpret_cast<const XrCompositionLayerBaseHeader *>(&menuQuad)) == layers.end())
                presentedPointer = {};
            {
                Mutex lock(channel, 1);
                if (lock && channel.shared->hostPid == GetCurrentProcessId())
                    channel.shared->pointer = presentedPointer;
            }
            diagnostics();
        }
        if (api.lossPending) {
            failed = true;
            log.write("OpenXR session loss returned by frame/action API");
        }
        if (running && !api.lossPending)
            actions.stopFeedback(api, session);
        invalidate();
        log.write("Host stopped; tracking invalidated and outstanding requests cancelled");
    }
};
} // namespace

int wmain(int argc, wchar_t **argv) {
    if (argc != 3 || std::wcscmp(argv[1], L"--channel") || !argv[2][0]) {
        std::fwprintf(stderr, L"Usage: ss2vr_host.exe --channel TOKEN\n");
        return 2;
    }
    const std::wstring token = argv[2];
    if (token.size() > 128 || !std::all_of(token.begin(), token.end(), [](wchar_t c) {
            return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || (c >= L'0' && c <= L'9') ||
                   c == L'-' || c == L'_';
        })) {
        std::fwprintf(stderr, L"Invalid channel token\n");
        return 2;
    }
    try {
        const std::wstring directory = executableDirectory();
        Log log(directory);
        Host host(log);
        try {
            host.connect(token);
            host.initialize(directory);
            host.run();
        } catch (const std::exception &error) {
            host.failed = true;
            log.write(error.what());
            return 1;
        }
        return 0;
    } catch (const std::exception &error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
