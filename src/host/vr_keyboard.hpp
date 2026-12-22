#pragma once
// The headset keyboard for a focused native text field (src/game/text_entry.cpp
// publishes it in Shared::text). On SteamVR: SteamVR's own keyboard through the
// OpenVR overlay interface of its client (vrclient_x64.dll, found the way
// openvr_api finds it), typed keys sent back to the game through the IPC ring.
// On Monado/WiVRn: WayVR's keyboard overlay, shown through WayVR's IPC by the
// native Linux helper ss2vr-wayvr (src/wayvr), which types into the focused
// window itself. When neither can be shown the game offers its own key grid.
#include "common/ipc.hpp"
#include "common/text_entry.hpp"
#include <cctype>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <string>
#include <windows.h>

namespace ss2vr::host {
namespace te = ss2vr::text_entry;

// OpenVR, declared by hand (no SDK): IVRClientCore_003 and IVROverlay_028, the
// versions SteamVR and Proton's vrclient bridge provide. Vtable slots from the
// OpenVR SDK's openvr.h / openvr_capi.h (VR_IVROverlay_FnTable order):
//   IVRClientCore_003: 0 Init(EVRApplicationType, const char *startupInfo),
//     1 Cleanup(), 2 IsInterfaceVersionValid, 3 GetGenericInterface(const char *, EVRInitError *).
//   IVROverlay_028: 1 CreateOverlay(key, name, VROverlayHandle_t *), 3 DestroyOverlay,
//     48 PollNextOverlayEvent(handle, VREvent_t *, uint32 size), 75 ShowKeyboardForOverlay(handle,
//     EGamepadTextInputMode, EGamepadTextInputLineMode, uint32 flags, const char *description,
//     uint32 charMax, const char *existing, uint64 userValue), 76 GetKeyboardText(char *, uint32),
//     77 HideKeyboard().
// VREvent_t (Windows packing, x64): 64 bytes, eventType at 0, data at 16; keyboard data:
// cNewInput[8] at 0, uUserValue at 8, overlayHandle at 16. Events 1200 KeyboardClosed,
// 1201 KeyboardCharInput, 1202 KeyboardDone. KeyboardFlag_Minimal 1; input mode 1 password.
struct OpenVrKeyboard {
    using Factory = void *(__cdecl *)(const char *, int *);
    HMODULE client = nullptr;
    void *core = nullptr, *overlay = nullptr;
    uint64_t handle = 0;
    bool failed = false, shown = false, password = false, entered = false;
    uint32_t generation = 0;
    std::function<void(const char *)> log;
    template <class F> F slot(void *object, unsigned index) { return reinterpret_cast<F>((*static_cast<void ***>(object))[index]); }
    static std::wstring clientPath() {
        // %LOCALAPPDATA%\openvr\openvrpaths.vrpath, "runtime": [ "<SteamVR or C:\vrclient>" ].
        wchar_t appData[MAX_PATH]{};
        if (!GetEnvironmentVariableW(L"LOCALAPPDATA", appData, MAX_PATH)) return {};
        FILE *file = _wfopen((std::wstring(appData) + L"\\openvr\\openvrpaths.vrpath").c_str(), L"rb");
        if (!file) return {};
        std::string text(65536, '\0');
        text.resize(std::fread(text.data(), 1, text.size(), file));
        std::fclose(file);
        const size_t key = text.find("\"runtime\"");
        const size_t open = key == std::string::npos ? key : text.find('"', text.find('[', key));
        if (open == std::string::npos) return {};
        std::string path;
        for (size_t i = open + 1; i < text.size() && text[i] != '"'; ++i) {
            if (text[i] == '\\' && i + 1 < text.size()) ++i;
            path += text[i];
        }
        if (path.empty()) return {};
        std::wstring wide(MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0), L'\0');
        MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, wide.data(), int(wide.size()));
        wide.resize(wcslen(wide.c_str()));
        if (!wide.empty() && wide.back() != L'\\' && wide.back() != L'/') wide += L'\\';
        return wide;
    }
    // A marker beside the host spans the first OpenVR calls (start, the first
    // show and event poll). A host that died there leaves it: later hosts keep
    // SteamVR's keyboard off (the game's own keys instead) rather than restart into
    // the same crash while the field is still focused. Deleting the file retries.
    std::wstring marker;
    bool markerHeld = false;
    void releaseMarker() { if (markerHeld) { DeleteFileW(marker.c_str()); markerHeld = false; } }
    bool start() {
        if (overlay) return true;
        if (failed) return false;
        failed = true; // Until every step succeeds; not retried.
        wchar_t module[MAX_PATH]{};
        GetModuleFileNameW(nullptr, module, MAX_PATH);
        marker = module;
        marker.resize(marker.find_last_of(L"\\/") + 1);
        marker += L"steamvr-keyboard.starting";
        if (GetFileAttributesW(marker.c_str()) != INVALID_FILE_ATTRIBUTES) {
            log("SteamVR keyboard: off (a host stopped while starting it before; delete Bin/SS2VR/steamvr-keyboard.starting to try again)");
            return false;
        }
        if (FILE *file = _wfopen(marker.c_str(), L"wb")) { std::fclose(file); markerHeld = true; }
        if (!startClient()) { releaseMarker(); return false; }
        failed = false;
        return true;
    }
    bool startClient() {
        const std::wstring root = clientPath();
        for (const wchar_t *relative : {L"bin\\vrclient_x64.dll", L"bin\\win64\\vrclient_x64.dll"})
            if (!client && !root.empty()) client = LoadLibraryW((root + relative).c_str());
        if (!client) { log("SteamVR keyboard: vrclient_x64.dll not found (openvrpaths.vrpath runtime)"); return false; }
        const auto factory = reinterpret_cast<Factory>(reinterpret_cast<void *>(GetProcAddress(client, "VRClientCoreFactory")));
        int error = 0;
        core = factory ? factory("IVRClientCore_003", &error) : nullptr;
        if (!core) { char m[96]; std::snprintf(m, sizeof m, "SteamVR keyboard: no IVRClientCore_003 (error %d)", error); log(m); return false; }
        const int init = slot<int(__cdecl *)(void *, int, const char *)>(core, 0)(core, 2 /* VRApplication_Overlay */, nullptr);
        if (init) { char m[96]; std::snprintf(m, sizeof m, "SteamVR keyboard: overlay client init failed (EVRInitError %d)", init); log(m); core = nullptr; return false; }
        int interfaceError = 0;
        overlay = slot<void *(__cdecl *)(void *, const char *, int *)>(core, 3)(core, "IVROverlay_028", &interfaceError);
        if (!overlay) { char m[96]; std::snprintf(m, sizeof m, "SteamVR keyboard: no IVROverlay_028 (error %d)", interfaceError); log(m); return false; }
        const int created = slot<int(__cdecl *)(void *, const char *, const char *, uint64_t *)>(overlay, 1)(
            overlay, "ss2vr.textentry", "SS2VR keyboard", &handle);
        if (created) { char m[96]; std::snprintf(m, sizeof m, "SteamVR keyboard: CreateOverlay failed (EVROverlayError %d)", created); log(m); overlay = nullptr; return false; }
        log("SteamVR keyboard: OpenVR overlay client ready (IVROverlay_028)");
        return true;
    }
    bool show(uint32_t forGeneration, bool passwordField, const char *description) {
        if (!start()) return false;
        hide(); // One keyboard at a time: the previous field's goes first.
        password = passwordField;
        // A password: the keyboard's own masked text box, typed in whole on Done. Else
        // minimal (no text box): each character goes to the game as it is typed.
        const int result = slot<int(__cdecl *)(void *, uint64_t, int, int, uint32_t, const char *, uint32_t, const char *, uint64_t)>(
            overlay, 75)(overlay, handle, passwordField ? 1 : 0, 0, passwordField ? 0u : 1u, description, 256, "", forGeneration);
        char m[128];
        std::snprintf(m, sizeof m, "SteamVR keyboard: shown for field %u (%s) result %d", forGeneration, passwordField ? "password" : "text", result);
        log(m);
        shown = result == 0;
        entered = false;
        generation = forGeneration;
        return shown;
    }
    void hide() {
        if (!overlay || !shown) return;
        slot<void(__cdecl *)(void *)>(overlay, 77)(overlay);
        shown = false;
        log("SteamVR keyboard: hidden");
    }
    // Keys typed since the last call; closed: the user closed the keyboard.
    template <class Put> void events(Put &&put, bool &closed) {
        if (!overlay) return;
        struct Release { OpenVrKeyboard &k; ~Release() { k.releaseMarker(); } } release{*this}; // After the first poll.
        alignas(8) uint8_t event[64];
        for (int n = 0; n < 64 && slot<bool(__cdecl *)(void *, uint64_t, void *, uint32_t)>(overlay, 48)(overlay, handle, event, 64); ++n) {
            uint32_t type = 0;
            std::memcpy(&type, event, 4);
            // The previous field's keyboard reports its closing after this one is up:
            // it named its own field (uUserValue; 0 when a runtime leaves it out).
            uint64_t field = 0;
            std::memcpy(&field, event + 24, 8);
            if ((type == 1200 || type == 1202) && field && field != generation) continue;
            if (type == 1201 && !password) { // KeyboardCharInput
                te::KeyEvent keys[8];
                const size_t count = te::keyEvents(reinterpret_cast<const char *>(event + 16), strnlen(reinterpret_cast<const char *>(event + 16), 8), keys, 8);
                for (size_t i = 0; i < count; ++i) {
                    if (keys[i].kind == te::KeyKind::Enter) entered = true;
                    put(keys[i]);
                }
            } else if (type == 1202) { // KeyboardDone
                if (password) {
                    char text[512]{};
                    slot<uint32_t(__cdecl *)(void *, char *, uint32_t)>(overlay, 76)(overlay, text, sizeof text);
                    te::KeyEvent keys[256];
                    const size_t count = te::keyEvents(text, strnlen(text, sizeof text), keys, 255);
                    for (size_t i = 0; i < count; ++i) put(keys[i]);
                }
                if (!entered) put(te::KeyEvent{te::KeyKind::Enter, 0}); // Once, whether typed or Done.
                entered = true;
                shown = false;
                closed = true;
            } else if (type == 1200) { // KeyboardClosed
                shown = false;
                closed = true;
            }
        }
    }
};

// WayVR's keyboard overlay through the native helper (wine runs Linux programs
// from CreateProcess; wine's own sockets cannot reach WayVR's abstract socket).
struct WayvrKeyboard {
    bool shown = false, unusable = false;
    std::function<void(const char *)> log;
    std::wstring helper, statusFile;
    uint64_t pendingSince = 0;
    uint32_t pendingGeneration = 0;
    static std::string unixPath(const std::wstring &path) {
        using Convert = char *(__cdecl *)(const wchar_t *);
        static const auto convert = reinterpret_cast<Convert>(
            reinterpret_cast<void *>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "wine_get_unix_file_name")));
        if (!convert) return {};
        char *converted = convert(path.c_str());
        if (!converted) return {};
        std::string out = converted;
        HeapFree(GetProcessHeap(), 0, converted);
        return out;
    }
    bool prepare() {
        if (!helper.empty()) return !unusable;
        wchar_t module[MAX_PATH]{};
        GetModuleFileNameW(nullptr, module, MAX_PATH);
        std::wstring folder = module;
        folder.resize(folder.find_last_of(L"\\/") + 1);
        helper = folder + L"ss2vr-wayvr";
        wchar_t temp[MAX_PATH]{};
        GetTempPathW(MAX_PATH, temp);
        statusFile = std::wstring(temp) + L"ss2vr-wayvr-status.txt";
        if (GetFileAttributesW(helper.c_str()) == INVALID_FILE_ATTRIBUTES || unixPath(helper).empty()) {
            unusable = true;
            log("WayVR keyboard: unavailable (no ss2vr-wayvr helper, or not running under Wine)");
        }
        return !unusable;
    }
    bool run(const char *action) {
        if (!prepare()) return false;
        DeleteFileW(statusFile.c_str());
        const std::string status = unixPath(statusFile), program = unixPath(helper);
        std::wstring line = L"\"" + helper + L"\" " + std::wstring(action, action + std::strlen(action)) + L" \"" +
                            std::wstring(status.begin(), status.end()) + L"\"";
        STARTUPINFOW startup{sizeof startup};
        PROCESS_INFORMATION process{};
        BOOL ok = CreateProcessW(helper.c_str(), line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process);
        if (!ok && GetLastError() == ERROR_BAD_EXE_FORMAT) {
            // Installed without its executable bit (a Linux file system): the shell sets it.
            std::wstring shell = L"/bin/sh -c 'chmod +x \"$0\" 2>/dev/null; exec \"$0\" \"$@\"' \"" +
                                 std::wstring(program.begin(), program.end()) + L"\" " +
                                 std::wstring(action, action + std::strlen(action)) + L" \"" + std::wstring(status.begin(), status.end()) + L"\"";
            ok = CreateProcessW(L"Z:\\bin\\sh", shell.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process);
        }
        if (!ok) {
            char m[96];
            std::snprintf(m, sizeof m, "WayVR keyboard: helper did not start (error %lu)", GetLastError());
            log(m);
            unusable = true;
            return false;
        }
        if (process.hProcess) CloseHandle(process.hProcess);
        if (process.hThread) CloseHandle(process.hThread);
        return true;
    }
    // The helper's answer: "shown <protocol>", "hidden <protocol>", "old <protocol>"
    // (a WayVR without WlxOverlaySetVisible), "refused <reason>", "none" (no WayVR).
    bool answer(std::string &out) {
        FILE *file = _wfopen(statusFile.c_str(), L"rb");
        if (!file) return false;
        char text[256]{};
        const size_t n = std::fread(text, 1, sizeof text - 1, file);
        std::fclose(file);
        if (!n || text[n - 1] != '\n') return false; // Still being written.
        text[n - 1] = 0;
        out = text;
        return true;
    }
};

class VrKeyboard {
public:
    std::function<void(const char *)> log;
    void runtime(const char *name) {
        std::string lower = name ? name : "";
        for (char &c : lower) c = char(std::tolower(static_cast<unsigned char>(c)));
        steamvr = lower.find("steamvr") != std::string::npos;
        runtimeKnown = true;
        char m[160];
        std::snprintf(m, sizeof m, "Text entry keyboard: runtime %s -> %s", name ? name : "?", steamvr ? "SteamVR keyboard" : "WayVR keyboard");
        log(m);
    }
    // Every host loop, with or without a running session.
    void step(Channel &channel, int setting) {
        if (!channel.shared || !runtimeKnown) return;
        openvr.log = wayvr.log = log;
        uint32_t generation = 0;
        bool active = false, password = false;
        char description[64]{};
        {
            Lock lock(channel);
            if (!lock) return;
            const auto &t = channel.shared->text;
            generation = t.focusGeneration;
            active = t.active != 0;
            password = t.password != 0;
            std::memcpy(description, t.description, sizeof description - 1);
        }
        const auto choice = te::keyboardChoice(setting);
        const bool useSteamVR = steamvr && (choice == te::KeyboardChoice::Auto || choice == te::KeyboardChoice::SteamVR);
        const bool useWayvr = !steamvr && (choice == te::KeyboardChoice::Auto || choice == te::KeyboardChoice::WayVR);
        uint32_t status = TextKeyboardNone;
        if (active && generation != shownGeneration && generation != closedGeneration) {
            shownGeneration = generation;
            if (useSteamVR) status = openvr.show(generation, password, description) ? TextKeyboardSteamVR : TextKeyboardUnavailable;
            else if (useWayvr && !wayvr.shown) status = wayvr.run("show") ? (wayvr.pendingSince = GetTickCount64(), wayvr.pendingGeneration = generation, TextKeyboardNone)
                                                                       : TextKeyboardUnavailable;
            else if (useWayvr) status = TextKeyboardWayVR; // Already up for the previous field.
            else status = TextKeyboardUnavailable;
            publishStatus(channel, status, generation);
        }
        if (!active && shownGeneration) {
            openvr.hide();
            if (wayvr.shown) { wayvr.run("hide"); wayvr.shown = false; }
            shownGeneration = 0;
        }
        // WayVR's answer arrives in a moment.
        std::string answer;
        if (wayvr.pendingSince && wayvr.answer(answer)) {
            char m[192];
            std::snprintf(m, sizeof m, "WayVR keyboard: %s", answer.c_str());
            log(m);
            wayvr.shown = answer.rfind("shown", 0) == 0;
            publishStatus(channel, wayvr.shown ? TextKeyboardWayVR : TextKeyboardUnavailable, wayvr.pendingGeneration);
            wayvr.pendingSince = 0;
        } else if (wayvr.pendingSince && GetTickCount64() - wayvr.pendingSince > 3000) {
            log("WayVR keyboard: no answer from the helper");
            publishStatus(channel, TextKeyboardUnavailable, wayvr.pendingGeneration);
            wayvr.pendingSince = 0;
        }
        bool closed = false;
        openvr.events([&](te::KeyEvent e) { if (pending.size() < 512) pending.push_back(e); }, closed);
        if (!active && !shownGeneration) pending.clear(); // The field went away.
        if (!pending.empty() || closed) {
            Lock lock(channel, 20);
            if (!lock) return;
            auto &t = channel.shared->text;
            // The game takes one key a frame: never more than the ring holds ahead of it.
            while (!pending.empty() && t.keyWrite - t.keyRead < TextEntryRing) {
                t.keys[t.keyWrite++ % TextEntryRing] = te::packKey(pending.front());
                pending.pop_front();
            }
            if (closed) { t.closedGeneration = openvr.generation; closedGeneration = openvr.generation; }
        }
        // A field gone before WayVR answered "shown": its keyboard goes too.
        if (wayvr.shown && !active && !wayvr.pendingSince) { wayvr.run("hide"); wayvr.shown = false; }
    }
private:
    bool steamvr = false, runtimeKnown = false;
    uint32_t shownGeneration = 0, closedGeneration = 0;
    std::deque<te::KeyEvent> pending; // Typed keys waiting for room in the ring.
    OpenVrKeyboard openvr;
    WayvrKeyboard wayvr;
    void publishStatus(Channel &channel, uint32_t status, uint32_t generation) {
        Lock lock(channel, 20);
        if (!lock) return;
        channel.shared->text.hostKeyboard = status;
        channel.shared->text.hostGeneration = generation;
    }
};
} // namespace ss2vr::host
