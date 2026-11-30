#include "text_entry.hpp"
#include "common/text_entry.hpp"
#include "common/winpath.hpp"
#include "game.hpp"
#include "menu.hpp"
#include <cstring>
#include <string>
#include <unordered_map>

// Server passwords and VR text entry.
//
// The PC game never asks for a server password: a client sends the cvar
// net_strConnectPassword, and a locked server refuses a wrong or missing one
// (CServerInterface::DisconnectClient with ETRSServer.PasswordRequired or
// .InvalidPassword). Here a refused join opens the game's own text popup
// (CPopupMenuEnterText) and joins again with what was typed; passwords are saved
// per server address in Bin/SS2VR/SS2VR.passwords.ini and sent on later joins.
// A server the Steam listing marks locked asks before the first try.
//
// Text entry: the game takes characters only from WM_KEYDOWN (Core's
// sysTranslateKeyboardEvent runs ToUnicode on the last key message). Keys typed
// on a headset keyboard (the host's SteamVR keyboard) come through the IPC ring
// and are posted one per frame, a character as a marked key the ToUnicode hook
// answers (text_entry.hpp injectedLParam). A WayVR keyboard types through a
// virtual input device into the focused window and needs nothing here.
//
// Native contracts (fingerprinted Sam2Game/Engine, decompiled):
//   Sam2Game 19C230 cdecl(CString class, CString name, CString title, IDENT) opens
//            a popup over the current menu; the CStrings are by value (callee frees).
//   Sam2Game 1A1130 cdecl(const char *name, const char *event, int): a popup's
//            event ("OnAccept"/"OnCancel") sent as <name>_<event> to the menu below.
//   Sam2Game 19B4A0 cdecl(CVariant *out, const CString *name) / 19B5D0 cdecl(name):
//            the menus' named value store; the text popup leaves "EnteredText" there.
//   Sam2Game 263C0 fastcall(game): starts a client join (CMSLoading); 19DC50 cdecl:
//            closes every menu. The server list (1CB1B0) and Specify Server
//            (CMSServerList::SpecifyServer_OnAccept) join this way.
//   Sam2Game 1CB1B0 thiscall(server list gadget, command, int): command 0x0B joins
//            the selected entry (+0x24 entries, +0x28 count, +0x30 selection; an
//            entry's +0x5C game-server flag, +0x60 SteamID).
//   Engine   1A9170 thiscall(listing, HServerListRequest, int server): Steam's
//            ServerResponded; gameserveritem_t from ISteamMatchmakingServers slot 7.
//   Engine   CClientInterface::ProcessMessage: message +4 type (5 disconnect),
//            +0x14 the server's reason (untranslated ETRS id).
//   Sam2Game 40A270 current menu (+0x30 focused gadget); 403350 game (+0x34 chat,
//            whose +0x78 is set while typing; +0x120 notifications, +0x10 count);
//            402FA0/402FA4 the join's lobby id (0 for a server); 4030A0 the
//            Specify Server text. 2D67D0 CMGEnterText's vtable; a popup's +0x34 name.
namespace ss2vr::game::text_entry {
namespace te = ss2vr::text_entry;
namespace {
bool labTypingWanted() {
    static const bool wanted = [] { wchar_t v[4]{}; return GetEnvironmentVariableW(L"SS2VR_LAB_TYPE", v, 4) > 0; }();
    return wanted;
}
constexpr const char *PromptName = "SS2VRPassword";
struct NativeString { char *text; }; // SeriousEngine::CString: one pointer.
uintptr_t sam = 0;
bool enabled = false;
int keyboardSetting = 1;
bool savePasswords = true;
std::wstring storeFile;

// Native functions and data.
void(__thiscall *stringConstruct)(void *, const char *) = nullptr;
void(__thiscall *stringDestruct)(void *) = nullptr;
void *(__thiscall *stringAssign)(void *, const char *) = nullptr;
const uint32_t *invalidIdent = nullptr;
const char *(__cdecl *variantToString)(const void *) = nullptr;
void(__thiscall *variantDestruct)(void *) = nullptr;
void *(__cdecl *netCurrent)() = nullptr;
NativeString *connectPassword = nullptr;
uint32_t *steamGameserver = nullptr, *serverLobby = nullptr, *serverAddress = nullptr;
int32_t *serverPort = nullptr;
void(__cdecl *openPopup)(NativeString, NativeString, NativeString, uint32_t) = nullptr;
void *(__cdecl *storeGet)(void *, const void *) = nullptr;
void(__cdecl *storeRemove)(const void *) = nullptr;
void(__fastcall *startJoin)(uintptr_t) = nullptr;
void(__cdecl *closeMenus)() = nullptr;
int(__cdecl *menuInteractive)() = nullptr;
void *(__cdecl *matchmakingServers)() = nullptr;
void *(__cdecl *steamNetworking)() = nullptr;
uintptr_t enterTextTable = 0, enterTextPopupTable = 0, enterTextLargeTable = 0;
uintptr_t busyTables[16]{};

// Hooks' originals.
int(__fastcall *originalProcessMessage)(void *, void *, void *) = nullptr;
void(__fastcall *originalConnectRequest)(void *, void *) = nullptr;
void(__fastcall *originalServerResponded)(void *, void *, uint32_t, int) = nullptr;
void(__cdecl *originalPopupEvent)(const char *, const char *, int) = nullptr;
int(__fastcall *originalListCommand)(void *, void *, int, int) = nullptr;
int(WINAPI *originalToUnicode)(UINT, UINT, const BYTE *, LPWSTR, int, UINT) = nullptr;

bool readable(uintptr_t at, size_t bytes) {
    MEMORY_BASIC_INFORMATION m{};
    return at && VirtualQuery(reinterpret_cast<void *>(at), &m, sizeof m) && m.State == MEM_COMMIT &&
           !(m.Protect & (PAGE_NOACCESS | PAGE_GUARD)) && at + bytes <= uintptr_t(m.BaseAddress) + m.RegionSize;
}
uint32_t read32(uintptr_t at) { uint32_t v = 0; if (readable(at, 4)) std::memcpy(&v, reinterpret_cast<void *>(at), 4); return v; }
uintptr_t game() { return sam ? read32(sam + 0x403350) : 0; }
uintptr_t currentMenu() { return sam ? read32(sam + 0x40a270) : 0; }

bool resolveConnect(HMODULE engine, HMODULE core);
// ---- Steam listing: what the server browser knows about each server ----------
struct ServerInfo {
    uint32_t ip = 0, port = 0;
    bool locked = false;
    std::string name;
};
SRWLOCK listingLock = SRWLOCK_INIT;
std::unordered_map<uint64_t, ServerInfo> listing;
void __fastcall serverResponded(void *self, void *edx, uint32_t request, int index) {
    originalServerResponded(self, edx, request, index);
    if (!enabled || !matchmakingServers) return;
    void *servers = matchmakingServers();
    if (!servers || !readable(uintptr_t(servers), 4)) return;
    using Details = const uint8_t *(__thiscall *)(void *, uint32_t, int);
    const auto details = (*reinterpret_cast<Details **>(servers))[7](servers, request, index); // GetServerDetails
    if (!details || !readable(uintptr_t(details), 372)) return;
    // gameserveritem_t: +0 connection port, +4 IP (host order), +160 m_bPassword,
    // +172 server name[64], +364 SteamID.
    uint64_t id = 0;
    std::memcpy(&id, details + 364, 8);
    if (!id) return;
    ServerInfo info;
    uint16_t port = 0;
    std::memcpy(&port, details, 2);
    std::memcpy(&info.ip, details + 4, 4);
    info.port = port;
    info.locked = details[160] != 0;
    info.name.assign(reinterpret_cast<const char *>(details + 172), strnlen(reinterpret_cast<const char *>(details + 172), 63));
    AcquireSRWLockExclusive(&listingLock);
    if (listing.size() > 4096) listing.clear();
    listing[id] = info;
    ReleaseSRWLockExclusive(&listingLock);
}
bool listed(uint64_t id, ServerInfo &out) {
    AcquireSRWLockShared(&listingLock);
    const auto found = listing.find(id);
    const bool ok = found != listing.end();
    if (ok) out = found->second;
    ReleaseSRWLockShared(&listingLock);
    return ok;
}

// ---- Saved passwords (Bin/SS2VR/SS2VR.passwords.ini, [Passwords]) ---------------
std::wstring wide(const std::string &utf8) {
    if (utf8.empty()) return {};
    std::wstring out(MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), int(utf8.size()), nullptr, 0), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), int(utf8.size()), out.data(), int(out.size()));
    return out;
}
std::string utf8(const wchar_t *text) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(size_t(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), n, nullptr, nullptr);
    return out;
}
// Typed this session (also with SavePasswords=0), checked before the file.
std::unordered_map<std::string, std::string> sessionPasswords;
std::string savedPassword(const std::string &key) {
    if (key.empty()) return {};
    if (const auto found = sessionPasswords.find(key); found != sessionPasswords.end()) return found->second;
    if (storeFile.empty()) return {};
    wchar_t value[512]{};
    GetPrivateProfileStringW(L"Passwords", wide(key).c_str(), L"", value, 512, storeFile.c_str());
    return utf8(value);
}
void savePassword(const std::string &key, const std::string &password, bool file) {
    if (key.empty() || !te::storablePassword(password)) return;
    sessionPasswords[key] = password;
    if (!file || storeFile.empty()) return;
    WritePrivateProfileStringW(L"Passwords", wide(key).c_str(), wide(te::quoteIniValue(password)).c_str(), storeFile.c_str());
}
void forgetPassword(const std::string &key) {
    sessionPasswords.erase(key);
    if (!key.empty() && !storeFile.empty()) WritePrivateProfileStringW(L"Passwords", wide(key).c_str(), nullptr, storeFile.c_str());
}

// ---- The join being attempted -------------------------------------------------
struct Target {
    uint64_t steam = 0;
    uint32_t gameserver = 0, ip = 0, port = 0;
    std::string name;
    std::string addressKey() const { return te::addressKey(ip, port); }
    std::string key() const { const std::string a = addressKey(); return a.empty() ? te::steamKey(steam) : a; }
    std::string label() const { return name.empty() ? key() : name; }
};
Target attempt;             // The last Connect's server.
bool attemptUsedSaved = false;
// Whether this join's connect request (CNMConnectRequest::AcquireData, which reads
// the password cvar) has gone out. A refusal before it is the previous
// connection's, still queued on the same Steam session (V1303: a join again right
// after a refusal got the old "password required" back at once).
bool requestTracked = false, requestSent = false;
bool baselineKnown = false; // The cvar's own value (user.cfg) before any saved password replaced it.
std::string baselinePassword;
struct Prompt {
    bool pending = false, open = false, invalid = false, savedWasWrong = false;
    Target target;
    uint64_t since = 0, readySince = 0;
} prompt;

std::string currentPassword() {
    return connectPassword && connectPassword->text ? std::string(connectPassword->text) : std::string();
}
void setPassword(const std::string &value) {
    if (connectPassword && stringAssign) stringAssign(connectPassword, value.c_str());
}
Target joinTarget() {
    Target t;
    if (serverLobby) t.steam = uint64_t(serverLobby[1]) << 32 | serverLobby[0];
    t.gameserver = steamGameserver ? *steamGameserver : 0;
    t.ip = serverAddress ? *serverAddress : 0;
    t.port = serverPort && *serverPort > 0 ? uint32_t(*serverPort) : 0;
    ServerInfo info;
    const bool known = t.steam && listed(t.steam, info);
    if (known) t.name = info.name;
    const te::Endpoint chosen = te::joinEndpoint(known, {info.ip, info.port}, {t.ip, t.port});
    t.ip = chosen.ip;
    t.port = chosen.port;
    return t;
}
std::string savedFor(const Target &t) {
    std::string value = savedPassword(t.addressKey());
    if (value.empty()) value = savedPassword(te::steamKey(t.steam));
    return value;
}
} // namespace

void beforeConnect() {
    if (!resolveConnect(GetModuleHandleW(L"Engine.dll"), GetModuleHandleW(L"Core.dll"))) return;
    if (!baselineKnown) { baselinePassword = currentPassword(); baselineKnown = true; }
    attempt = joinTarget();
    requestTracked = enabled;
    requestSent = false;
    const std::string saved = savedFor(attempt);
    attemptUsedSaved = !saved.empty();
    // A saved password for this server, else the cvar's own value (user.cfg): a
    // password saved for another server is never sent here.
    setPassword(attemptUsedSaved ? saved : baselinePassword);
    log("Join password: server %s (%s)%s", attempt.key().c_str(), attempt.name.c_str(),
        attemptUsedSaved ? ", saved password sent" : currentPassword().empty() ? ", no password" : ", configured password sent");
}

namespace {
// ---- The prompt -----------------------------------------------------------------
bool openPrompt() {
    if (!openPopup || !stringConstruct || !invalidIdent) return false;
    std::string title = prompt.invalid ? "Wrong password for " : "Password for ";
    title += prompt.target.label();
    NativeString cls{}, name{}, text{};
    stringConstruct(&cls, "CPopupMenuEnterText");
    stringConstruct(&name, PromptName);
    stringConstruct(&text, title.c_str());
    openPopup(cls, name, text, *invalidIdent); // Takes the three strings.
    prompt.open = true;
    log("Join password: prompt opened for %s (%s)", prompt.target.key().c_str(), prompt.invalid ? "wrong password" : "password required");
    return true;
}
bool busyMenu(uintptr_t menu) {
    const uint32_t table = read32(menu);
    for (const uintptr_t busy : busyTables)
        if (busy && table == busy) return true;
    return false;
}
// The disconnect shows its own notification first (and returns to the main menu
// when it is confirmed); the prompt follows once an ordinary menu is interactive.
void openWhenReady() {
    const uint64_t now = GetTickCount64();
    if (now - prompt.since > 120000) { prompt.pending = false; log("Join password: prompt dropped (no menu came up)"); return; }
    const uintptr_t g = game(), menu = currentMenu();
    const uintptr_t notifications = g ? read32(g + 0x120) : 0;
    const bool ready = g && menu && menuInteractive && menuInteractive() && !busyMenu(menu) &&
                       (!notifications || !read32(notifications + 0x10));
    // Lab typing (nobody to press OK): the disconnect notification is confirmed.
    static uint64_t labConfirmed = 0;
    if (!ready && labTypingWanted() && now - prompt.since > 4000 && now - labConfirmed > 2500 && menu && menuInteractive &&
        menuInteractive() && menus::queueCommand(0x0b)) {
        labConfirmed = now;
        log("Lab typing: confirmed the menu in front of the prompt");
    }
    static uint64_t traced = 0;
    if (!ready && now - traced > 5000) {
        traced = now;
        log("Join password: prompt waits (menu %08x table %x interactive %d notifications %u)", unsigned(menu),
            menu ? unsigned(read32(menu) - sam) : 0u, menu && menuInteractive ? menuInteractive() : 0,
            notifications ? read32(notifications + 0x10) : 0u);
    }
    if (!ready) { prompt.readySince = 0; return; }
    if (!prompt.readySince) prompt.readySince = now;
    if (now - prompt.readySince < 400) return;
    prompt.pending = false;
    openPrompt();
}
// The refused connection's last packets (the server's disconnect message, resent)
// stay in Steam's P2P queue, channel 0, which the engine's Steam socket reads
// (CSteamSocket::Receive: ISteamNetworking slot 2 ReadP2PPacket, slot 1
// IsP2PPacketAvailable). A new client read them first and took the old refusal as
// its own (V1303, V1304). They are dropped before joining again.
unsigned drainOldPackets() {
    void *networking = steamNetworking ? steamNetworking() : nullptr;
    if (!networking || !readable(uintptr_t(networking), 4)) return 0;
    using Available = bool(__thiscall *)(void *, uint32_t *, int);
    using Read = bool(__thiscall *)(void *, void *, uint32_t, uint32_t *, uint64_t *, int);
    void **table = *static_cast<void ***>(networking);
    unsigned dropped = 0;
    static uint8_t scrap[65536];
    uint32_t size = 0;
    while (dropped < 512 && reinterpret_cast<Available>(table[1])(networking, &size, 0)) {
        uint32_t read = 0;
        uint64_t remote = 0;
        if (!reinterpret_cast<Read>(table[2])(networking, scrap, sizeof scrap, &read, &remote, 0)) break;
        ++dropped;
    }
    return dropped;
}
// Joins the prompt's server again the way the server list does.
void rejoin(const Target &t) {
    const uintptr_t g = game();
    if (!g || !startJoin || !closeMenus || !serverLobby || !steamGameserver) return;
    *steamGameserver = t.gameserver ? t.gameserver : 1;
    serverLobby[0] = uint32_t(t.steam);
    serverLobby[1] = uint32_t(t.steam >> 32);
    if (t.ip && t.port && serverAddress && serverPort) { *serverAddress = t.ip; *serverPort = int32_t(t.port); }
    *reinterpret_cast<uint32_t *>(sam + 0x402fa0) = 0;
    *reinterpret_cast<uint32_t *>(sam + 0x402fa4) = 0;
    auto *specified = reinterpret_cast<NativeString *>(sam + 0x4030a0);
    if (specified->text && specified->text[0] && stringAssign) stringAssign(specified, "");
    const unsigned dropped = drainOldPackets();
    log("Join password: joining %s again (%u old packets dropped)", t.key().c_str(), dropped);
    closeMenus();
    startJoin(g);
}
std::string takeEnteredText() {
    if (!storeGet || !storeRemove || !variantToString || !variantDestruct || !stringConstruct || !stringDestruct) return {};
    NativeString key{};
    stringConstruct(&key, "EnteredText");
    alignas(8) uint8_t variant[32]{};
    storeGet(variant, &key);
    const char *text = variantToString(variant);
    std::string result = text ? text : "";
    variantDestruct(variant);
    storeRemove(&key);
    stringDestruct(&key);
    return result;
}
void __cdecl popupEvent(const char *name, const char *event, int argument) {
    if (!enabled || !name || std::strcmp(name, PromptName) || !event) {
        originalPopupEvent(name, event, argument);
        return;
    }
    // The prompt's own events: no menu has a handler for them.
    prompt.open = false;
    const Target t = prompt.target;
    const bool accept = !std::strcmp(event, "OnAccept");
    const std::string password = accept ? takeEnteredText() : std::string(); // Cancel removed it already.
    log("Join password: prompt %s (%u characters)", event, unsigned(password.size()));
    if (password.empty()) {
        if (prompt.savedWasWrong) {
            forgetPassword(t.addressKey());
            forgetPassword(te::steamKey(t.steam));
        }
        log("Join password: prompt cancelled for %s%s", t.key().c_str(), prompt.savedWasWrong ? " (wrong saved password removed)" : "");
        return;
    }
    savePassword(t.key(), password, savePasswords); // beforeConnect sends it on the join below.
    setPassword(password);
    log("Join password: entered for %s%s", t.key().c_str(), savePasswords ? " (saved)" : " (this session only)");
    rejoin(t);
}
// Server list: joining a server the listing marks locked, with no password known,
// asks first.
int __fastcall listCommand(void *list, void *edx, int command, int argument) {
    if (enabled && command == 0x0b && !prompt.open) {
        const auto l = uintptr_t(list);
        const int32_t selected = int32_t(read32(l + 0x30)), count = int32_t(read32(l + 0x28));
        const uintptr_t items = read32(l + 0x24);
        const uintptr_t entry = selected >= 0 && selected < count ? read32(items + uint32_t(selected) * 4) : 0;
        if (entry && readable(entry + 0x5c, 12)) {
            Target t;
            t.gameserver = read32(entry + 0x5c);
            t.steam = uint64_t(read32(entry + 0x64)) << 32 | read32(entry + 0x60);
            ServerInfo info;
            if (t.steam && listed(t.steam, info) && info.locked) {
                t.ip = info.ip; t.port = info.port; t.name = info.name;
                if (savedFor(t).empty() && (baselineKnown ? baselinePassword : currentPassword()).empty()) {
                    prompt = {};
                    prompt.target = t;
                    if (openPrompt()) return 1;
                }
            }
        }
    }
    return originalListCommand(list, edx, command, argument);
}
// The client's network messages: a refused join (disconnect, type 5) whose reason
// is a password asks for one.
void __fastcall connectRequest(void *request, void *edx) {
    originalConnectRequest(request, edx); // Reads net_strConnectPassword into the request.
    requestSent = true;
    log("Join password: connect request sent (%s)", currentPassword().empty() ? "no password" : "with a password");
}
int __fastcall processMessage(void *client, void *edx, void *message) {
    const uintptr_t m = uintptr_t(message);
    if (enabled && readable(m, 0x18) && read32(m + 4) == 5) {
        const auto reason = reinterpret_cast<const char *>(uintptr_t(read32(m + 0x14)));
        const te::Refusal refusal = readable(uintptr_t(reason), 1) ? te::classifyRefusal(reason) : te::Refusal::None;
        if (refusal != te::Refusal::None && requestTracked && !requestSent) {
            // The previous connection's refusal: this join's request is still to come.
            log("Join password: an earlier connection's refusal ignored (this join's request is not sent yet)");
            return 1;
        }
        if (refusal != te::Refusal::None) {
            prompt = {};
            prompt.pending = true;
            prompt.invalid = refusal == te::Refusal::InvalidPassword;
            prompt.savedWasWrong = prompt.invalid && attemptUsedSaved;
            prompt.target = attempt.steam ? attempt : joinTarget();
            prompt.since = GetTickCount64();
            log("Join password: server %s refused the join (%s)", prompt.target.key().c_str(),
                prompt.invalid ? (attemptUsedSaved ? "saved password wrong" : "wrong password") : "password required");
        }
    }
    return originalProcessMessage(client, edx, message);
}

// ---- Text entry -------------------------------------------------------------------
int WINAPI toUnicode(UINT key, UINT scan, const BYTE *state, LPWSTR buffer, int size, UINT flags) {
    uint16_t unit = 0;
    if (te::injectedUnit(scan, unit) && buffer && size > 0) {
        static unsigned traced = 0;
        if (traced < 48) { ++traced; log("Text entry: character delivered to the game's text translation"); }
        buffer[0] = wchar_t(unit);
        if (size > 1) buffer[1] = 0;
        return 1;
    }
    return originalToUnicode(key, scan, state, buffer, size, flags);
}
// The text field taking typing now: a menu's focused CMGEnterText, or the chat line.
struct Field {
    uintptr_t menu = 0, gadget = 0;
    bool chat = false, password = false;
    bool active() const { return gadget || chat; }
    bool operator==(const Field &o) const { return menu == o.menu && gadget == o.gadget && chat == o.chat; }
};
Field focusedField() {
    Field f;
    const uintptr_t menu = currentMenu();
    if (menu && readable(menu, 0x38)) {
        const uintptr_t gadget = read32(menu + 0x30);
        if (gadget && read32(gadget) == enterTextTable) {
            f.menu = menu;
            f.gadget = gadget;
            const uint32_t table = read32(menu);
            const auto name = reinterpret_cast<const char *>(uintptr_t(read32(menu + 0x34)));
            f.password = (table == enterTextPopupTable || table == enterTextLargeTable) && readable(uintptr_t(name), 16) &&
                         !std::strncmp(name, PromptName, std::strlen(PromptName) + 1);
            return f;
        }
    }
    const uintptr_t g = game();
    const uintptr_t chat = g ? read32(g + 0x34) : 0;
    f.chat = !menu && chat && read32(chat + 0x78) != 0;
    return f;
}
Field lastField;
uint64_t fieldSince = 0;
uint32_t focusGeneration = 0, keysRead = 0, hostKeyboard = 0, hostGeneration = 0;
uint32_t enteredGeneration = 0; // Enter sent for this field: later keys are not for it.
WORD keyDown = 0;
void post(WORD key, uint32_t lParam) {
    if (const HWND window = gameWindow()) PostMessageW(window, (lParam & 0x80000000u) ? WM_KEYUP : WM_KEYDOWN, key, LPARAM(lParam));
}
uint32_t keyLParam(WORD key, bool up) {
    uint32_t bits = 1u | ((MapVirtualKeyW(key, MAPVK_VK_TO_VSC) & 0xffu) << 16);
    if (up) bits |= 3u << 30;
    return bits;
}
// One key per frame: Core keeps only the last key message for the translation.
void inject(te::KeyEvent e) {
    static unsigned traced = 0;
    if (traced < 48) {
        ++traced;
        log("Text entry: key %s%s", e.kind == te::KeyKind::Char ? "character" : e.kind == te::KeyKind::Enter ? "Enter" : "Backspace",
            gameWindow() ? "" : " (no game window)");
    }
    if (e.kind == te::KeyKind::Backspace) { keyDown = VK_BACK; post(VK_BACK, keyLParam(VK_BACK, false)); }
    else if (e.kind == te::KeyKind::Enter) { keyDown = VK_RETURN; post(VK_RETURN, keyLParam(VK_RETURN, false)); }
    else { keyDown = 'A'; post('A', te::injectedLParam(e.unit)); } // ToUnicode answers the unit.
}
// Lab (SS2VR_LAB_TYPE=text, SS2VR_LAB_TYPE_ENTER=1): types the text into the first
// focused field, as a headset keyboard would.
std::wstring labText;
size_t labTyped = 0;
bool labEnter = false, labStarted = false;
uint64_t labDelayMs = 1500;
void labTypingInit() {
    static bool done = false;
    if (done) return;
    done = true;
    wchar_t v[256]{};
    if (GetEnvironmentVariableW(L"SS2VR_LAB_TYPE", v, 256)) labText = v;
    wchar_t e[2]{};
    labEnter = GetEnvironmentVariableW(L"SS2VR_LAB_TYPE_ENTER", e, 2) == 1 && e[0] == L'1';
    wchar_t delay[16]{};
    if (GetEnvironmentVariableW(L"SS2VR_LAB_TYPE_DELAY_MS", delay, 16)) labDelayMs = _wtoi(delay);
    if (!labText.empty()) log("Lab typing: %u characters%s", unsigned(labText.size()), labEnter ? " and Enter" : "");
}
bool labKey(te::KeyEvent &e) {
    if (labText.empty() && !labEnter) return false;
    if (labTyped < labText.size()) { e = {te::KeyKind::Char, uint16_t(labText[labTyped++])}; return true; }
    if (labEnter) { labEnter = false; e = {te::KeyKind::Enter, 0}; return true; }
    return false;
}
void textPoll() {
    labTypingInit();
    if (keyDown) { post(keyDown, keyLParam(keyDown, true)); keyDown = 0; return; }
    const Field field = focusedField();
    if (field.active() && !(field == lastField)) { ++focusGeneration; fieldSince = GetTickCount64(); }
    if (field.active() != lastField.active() || !(field == lastField))
        log("Text entry: %s", field.active() ? (field.chat ? "chat line focused" : field.password ? "password field focused" : "text field focused") : "no text field");
    lastField = field;
    te::KeyEvent key{};
    bool haveKey = false;
    if (channel.shared) {
        Lock lock(channel);
        if (lock) {
            auto &t = channel.shared->text;
            t.active = field.active();
            t.password = field.password;
            t.focusGeneration = focusGeneration;
            t.maxChars = 0;
            std::strncpy(t.description, field.password ? "Server password" : field.chat ? "Chat" : "Text", sizeof t.description - 1);
            if (t.hostKeyboard != hostKeyboard || t.hostGeneration != hostGeneration)
                log("Text entry: headset keyboard for field %u: %s", t.hostGeneration,
                    t.hostKeyboard == TextKeyboardSteamVR ? "SteamVR" : t.hostKeyboard == TextKeyboardWayVR ? "WayVR"
                    : t.hostKeyboard == TextKeyboardUnavailable ? "none available" : "none");
            if (t.hostKeyboard == TextKeyboardWayVR && (hostKeyboard != TextKeyboardWayVR || t.hostGeneration != hostGeneration))
                log("Text entry: WayVR types into the focused desktop window; the game window %s it",
                    foregroundGame() ? "has" : "does NOT have");
            hostKeyboard = t.hostKeyboard;
            hostGeneration = t.hostGeneration;
            if (t.keyWrite - keysRead > TextEntryRing) keysRead = t.keyWrite - TextEntryRing;
            t.keyRead = keysRead;
            while (keysRead != t.keyWrite && !haveKey) {
                const uint32_t word = t.keys[keysRead % TextEntryRing];
                ++keysRead;
                haveKey = field.active() && focusGeneration != enteredGeneration && te::unpackKey(word, key);
            }
            t.keyRead = keysRead;
        }
    }
    if (!haveKey && field.active() && !field.chat) {
        if (!labStarted && (!labText.empty() || labEnter) && GetTickCount64() - fieldSince > labDelayMs) {
            labStarted = true;
            log("Lab typing starts");
        }
        if (labStarted) haveKey = labKey(key);
    }
    if (haveKey && key.kind == te::KeyKind::Enter) enteredGeneration = focusGeneration;
    if (haveKey) inject(key);
}
} // namespace

bool nativeGridWanted() {
    if (!enabled || !vrInputLive()) return false;
    const auto choice = te::keyboardChoice(keyboardSetting);
    if (choice == te::KeyboardChoice::NativeGrid) return true;
    return choice == te::KeyboardChoice::Auto && hostKeyboard == TextKeyboardUnavailable && hostGeneration == focusGeneration &&
           focusGeneration;
}

void configure(int vrKeyboard, bool save) {
    keyboardSetting = vrKeyboard;
    savePasswords = save;
}

void poll() {
    if (!enabled) return;
    if (prompt.pending) openWhenReady();
    textPoll();
}

namespace {
// Engine/Core exports and the password file; also used by a command-line +connect,
// which comes before the engine attach (initialize).
bool resolveConnect(HMODULE engine, HMODULE core) {
    if (connectPassword && stringAssign) return true;
    if (!engine || !core) return false;
    const auto proc = [](HMODULE m, const char *name) { return reinterpret_cast<void *>(GetProcAddress(m, name)); };
    stringConstruct = reinterpret_cast<decltype(stringConstruct)>(proc(core, "??0CString@SeriousEngine@@QAE@PBD@Z"));
    stringDestruct = reinterpret_cast<decltype(stringDestruct)>(proc(core, "??1CString@SeriousEngine@@QAE@XZ"));
    stringAssign = reinterpret_cast<decltype(stringAssign)>(proc(core, "??4CString@SeriousEngine@@QAEAAV01@PBD@Z"));
    invalidIdent = static_cast<const uint32_t *>(proc(core, "?_st_idInvalid@SeriousEngine@@3UInvalidIdent@1@B"));
    variantToString = reinterpret_cast<decltype(variantToString)>(proc(engine, "?vntVariantToString@SeriousEngine@@YAPBDABVCVariant@1@@Z"));
    variantDestruct = reinterpret_cast<decltype(variantDestruct)>(proc(engine, "??1CVariant@SeriousEngine@@QAE@XZ"));
    netCurrent = reinterpret_cast<decltype(netCurrent)>(proc(engine, "?netGetCurrent@SeriousEngine@@YAPAVCNetworkInterface@1@XZ"));
    connectPassword = static_cast<NativeString *>(proc(engine, "?net_strConnectPassword@SeriousEngine@@3VCString@1@A"));
    steamGameserver = static_cast<uint32_t *>(proc(engine, "?net_bSteamGameserver@SeriousEngine@@3HA"));
    serverLobby = static_cast<uint32_t *>(proc(engine, "?net_idSteamServerLobby@SeriousEngine@@3VCSteamID@@A"));
    serverAddress = static_cast<uint32_t *>(proc(engine, "?net_ulServerAddress@SeriousEngine@@3KA"));
    serverPort = static_cast<int32_t *>(proc(engine, "?net_iServerPort@SeriousEngine@@3JA"));
    std::wstring bin;
    if (storeFile.empty() && moduleDirectory(nullptr, bin)) storeFile = bin + L"SS2VR\\SS2VR.passwords.ini";
    return connectPassword && stringAssign && steamGameserver && serverLobby && serverAddress && serverPort;
}
} // namespace

void initialize(HMODULE samModule, HMODULE engine, HMODULE core, ExportHook hook, InternalHook internalHook) {
    if (!samModule || !engine || !core || !hook || !internalHook) return;
    sam = reinterpret_cast<uintptr_t>(samModule);
    const auto proc = [](HMODULE m, const char *name) { return reinterpret_cast<void *>(GetProcAddress(m, name)); };
    resolveConnect(engine, core);
    if (const HMODULE steam = GetModuleHandleW(L"steam_api.dll")) {
        matchmakingServers = reinterpret_cast<decltype(matchmakingServers)>(proc(steam, "SteamMatchmakingServers"));
        steamNetworking = reinterpret_cast<decltype(steamNetworking)>(proc(steam, "SteamNetworking"));
    }
    openPopup = reinterpret_cast<decltype(openPopup)>(sam + 0x19c230);
    storeGet = reinterpret_cast<decltype(storeGet)>(sam + 0x19b4a0);
    storeRemove = reinterpret_cast<decltype(storeRemove)>(sam + 0x19b5d0);
    startJoin = reinterpret_cast<decltype(startJoin)>(sam + 0x263c0);
    closeMenus = reinterpret_cast<decltype(closeMenus)>(sam + 0x19dc50);
    menuInteractive = reinterpret_cast<decltype(menuInteractive)>(sam + 0x2300f0);
    enterTextTable = sam + 0x2d67d0;
    enterTextPopupTable = uintptr_t(proc(samModule, "??_7CPopupMenuEnterText@SeriousEngine@@6B@"));
    enterTextLargeTable = uintptr_t(proc(samModule, "??_7CPopupMenuEnterTextLarge@SeriousEngine@@6B@"));
    {
        size_t n = 0;
        for (const char *name : {"??_7CPopupMenuOk@SeriousEngine@@6B@", "??_7CPopupMenuOkLarge@SeriousEngine@@6B@",
                                 "??_7CPopupMenuYesNo@SeriousEngine@@6B@", "??_7CPopupMenuYesNoLarge@SeriousEngine@@6B@",
                                 "??_7CPopupMenuYesNoTimed@SeriousEngine@@6B@", "??_7CPopupMenuCancel@SeriousEngine@@6B@",
                                 "??_7CPopupMenuCancelLarge@SeriousEngine@@6B@", "??_7CPopupMenuPleaseWait@SeriousEngine@@6B@",
                                 "??_7CPopupMenuPleaseWaitLarge@SeriousEngine@@6B@", "??_7CPopupMenuEnterText@SeriousEngine@@6B@",
                                 "??_7CPopupMenuEnterTextLarge@SeriousEngine@@6B@", "??_7CPopupMenuAbortGame@SeriousEngine@@6B@",
                                 "??_7CPopupMenuAbortGameLarge@SeriousEngine@@6B@", "??_7CMSLoading@SeriousEngine@@6B@"})
            busyTables[n++] = uintptr_t(proc(samModule, name));
    }
    // The enter-text vtable's first entry is its mdGetDataType (Sam2Game 1AF6F0).
    const bool tableOk = read32(enterTextTable) == sam + 0x1af6f0;
    const bool resolved = stringConstruct && stringDestruct && stringAssign && invalidIdent && variantToString &&
                          variantDestruct && connectPassword && steamGameserver && serverLobby && serverAddress && serverPort &&
                          enterTextPopupTable && tableOk;
    if (!resolved) { log("Join password and text entry unavailable: native symbols missing (table %d)", int(tableOk)); return; }
    bool ok = hook(engine, "?ProcessMessage@CClientInterface@SeriousEngine@@MAEHPAVCNetworkMessage@2@@Z",
                   reinterpret_cast<void *>(processMessage), reinterpret_cast<void **>(&originalProcessMessage));
    ok = hook(engine, "?AcquireData@CNMConnectRequest@SeriousEngine@@UAEXXZ", reinterpret_cast<void *>(connectRequest),
              reinterpret_cast<void **>(&originalConnectRequest)) && ok;
    ok = internalHook(engine, 0x1a9170, reinterpret_cast<void *>(serverResponded), reinterpret_cast<void **>(&originalServerResponded)) && ok;
    ok = internalHook(samModule, 0x1a1130, reinterpret_cast<void *>(popupEvent), reinterpret_cast<void **>(&originalPopupEvent)) && ok;
    ok = internalHook(samModule, 0x1cb1b0, reinterpret_cast<void *>(listCommand), reinterpret_cast<void **>(&originalListCommand)) && ok;
    ok = hook(GetModuleHandleW(L"user32.dll"), "ToUnicode", reinterpret_cast<void *>(toUnicode), reinterpret_cast<void **>(&originalToUnicode)) && ok;
    // Detours pass through until every hook is in place.
    enabled = ok && originalProcessMessage && originalConnectRequest && originalServerResponded && originalPopupEvent && originalListCommand && originalToUnicode;
    log("Join password and text entry %s (VrKeyboard=%d SavePasswords=%d)", enabled ? "ready" : "unavailable", keyboardSetting,
        int(savePasswords));
}
} // namespace ss2vr::game::text_entry
