#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

// Text entry in VR and server passwords: the pure parts (unit tested in
// tests/text_entry_checks.cpp). The game side is src/game/text_entry.cpp, the
// headset side src/host/vr_keyboard.hpp, the WayVR helper src/wayvr/.
namespace ss2vr::text_entry {
// [Menu] VrKeyboard: which keyboard opens for a focused text field in VR.
enum class KeyboardChoice : int { Off = 0, Auto = 1, SteamVR = 2, WayVR = 3, NativeGrid = 4 };
inline KeyboardChoice keyboardChoice(int value) {
    return value >= 0 && value <= 4 ? KeyboardChoice(value) : KeyboardChoice::Auto;
}

// A server's refusal reason (CServerInterface::DisconnectClient's text, the
// untranslated ETRS id the client receives in its disconnect message).
enum class Refusal { None, PasswordRequired, InvalidPassword };
inline bool translationIdIs(const char *text, const char *id) {
    const size_t n = std::strlen(id);
    return text && !std::strncmp(text, id, n) && (text[n] == '=' || text[n] == 0);
}
inline Refusal classifyRefusal(const char *reason) {
    if (translationIdIs(reason, "ETRSServer.PasswordRequired")) return Refusal::PasswordRequired;
    if (translationIdIs(reason, "ETRSServer.InvalidPassword")) return Refusal::InvalidPassword;
    return Refusal::None;
}

// Saved passwords are keyed by the server's address and game port (host-order
// IPv4, as the Steam listing and the engine hold it): a dedicated server's
// SteamID changes at every restart, its address does not. "steam:<id>" is kept
// beside it for joins that name only the SteamID (+connect without an address).
inline std::string addressKey(uint32_t ip, uint32_t port) {
    if (!ip || !port || port > 65535) return {};
    char text[32];
    std::snprintf(text, sizeof text, "%u.%u.%u.%u:%u", ip >> 24, (ip >> 16) & 255u, (ip >> 8) & 255u, ip & 255u, port);
    return text;
}
// The join's address. The server list sets only the SteamID (Sam2Game 1CB1B0):
// the engine's address globals keep an earlier join's (Specify Server, +connect,
// a bundle's next-launch server), so a listed server's own address wins.
struct Endpoint {
    uint32_t ip = 0, port = 0;
};
inline Endpoint joinEndpoint(bool listed, Endpoint listing, Endpoint globals) {
    return listed && listing.ip && listing.port ? listing : globals;
}
inline std::string steamKey(uint64_t id) {
    if (!id) return {};
    char text[32];
    std::snprintf(text, sizeof text, "steam:%llu", static_cast<unsigned long long>(id));
    return text;
}
// GetPrivateProfileString strips one pair of surrounding quotes and surrounding
// spaces: a value written quoted reads back exactly.
inline std::string quoteIniValue(const std::string &value) { return '"' + value + '"'; }
// A password the file can hold on one line (no line breaks or NULs); the game's
// text field cannot produce those anyway.
inline bool storablePassword(const std::string &value) {
    if (value.empty() || value.size() > 255) return false;
    for (const char c : value)
        if (c == '\r' || c == '\n' || c == 0) return false;
    return true;
}

// Injected characters. The game ignores WM_CHAR: Core turns the last WM_KEYDOWN
// into text with ToUnicode(wParam, lParam, GetKeyboardState()) (Core's
// sysTranslateKeyboardEvent), so a posted key with a shifted character would
// arrive unshifted. An injected key carries its UTF-16 unit in the repeat count
// (bits 0-15) and this marker in the reserved bits 25-28; the mod's ToUnicode
// hook answers that unit for it.
constexpr uint32_t InjectedMarker = 0x16000000u, InjectedMarkerMask = 0x1e000000u;
constexpr uint32_t injectedLParam(uint16_t unit) { return InjectedMarker | unit; }
constexpr bool injectedUnit(uint32_t lParam, uint16_t &unit) {
    if ((lParam & (InjectedMarkerMask | 0xc0ff0000u)) != InjectedMarker || !(lParam & 0xffffu)) return false;
    unit = uint16_t(lParam & 0xffffu);
    return true;
}

// Key events from a keyboard (one SteamVR keyboard character, a WayVR-less lab
// script) as the game takes them: a character, Backspace or Enter.
enum class KeyKind : uint32_t { Char = 1, Backspace = 2, Enter = 3 };
struct KeyEvent {
    KeyKind kind = KeyKind::Char;
    uint16_t unit = 0;
};
// The IPC ring's word: kind in the top byte, the UTF-16 unit below.
constexpr uint32_t packKey(KeyEvent e) { return uint32_t(e.kind) << 24 | e.unit; }
constexpr bool unpackKey(uint32_t word, KeyEvent &e) {
    const uint32_t kind = word >> 24;
    if (kind < 1 || kind > 3 || (word & 0x00ff0000u)) return false;
    e.kind = KeyKind(kind);
    e.unit = uint16_t(word & 0xffffu);
    return e.kind != KeyKind::Char || e.unit >= 0x20;
}
// UTF-8 text to key events: "\b" Backspace, "\n"/"\r" Enter, other control
// characters and characters outside the Basic Multilingual Plane are dropped
// (the game's font has neither). Invalid sequences are skipped byte by byte.
inline size_t keyEvents(const char *utf8, size_t bytes, KeyEvent *out, size_t capacity) {
    size_t count = 0;
    const auto put = [&](KeyEvent e) { if (count < capacity) out[count++] = e; };
    for (size_t i = 0; i < bytes && utf8[i];) {
        const auto b = static_cast<unsigned char>(utf8[i]);
        uint32_t code = 0;
        size_t length = 0;
        if (b < 0x80) code = b, length = 1;
        else if ((b & 0xe0) == 0xc0) code = b & 0x1fu, length = 2;
        else if ((b & 0xf0) == 0xe0) code = b & 0x0fu, length = 3;
        else if ((b & 0xf8) == 0xf0) code = b & 0x07u, length = 4;
        else { ++i; continue; }
        if (i + length > bytes) break;
        bool valid = true;
        for (size_t k = 1; k < length; ++k) {
            const auto c = static_cast<unsigned char>(utf8[i + k]);
            if ((c & 0xc0) != 0x80) { valid = false; break; }
            code = code << 6 | (c & 0x3fu);
        }
        if (!valid || (length == 2 && code < 0x80) || (length == 3 && code < 0x800) || (length == 4 && code < 0x10000)) {
            ++i;
            continue;
        }
        i += length;
        if (code == 8 || code == 0x7f) put({KeyKind::Backspace, 0});
        else if (code == '\n' || code == '\r') put({KeyKind::Enter, 0});
        else if (code >= 0x20 && code < 0xd800) put({KeyKind::Char, uint16_t(code)});
        else if (code >= 0xe000 && code <= 0xfffd) put({KeyKind::Char, uint16_t(code)});
    }
    return count;
}

// WayVR (wlx-overlay-s) IPC: a Unix stream socket in the abstract namespace
// ("\0/tmp/wayvr_ipc.sock"), each packet a big-endian u32 length and serde JSON
// (externally tagged enums). The handshake must name the server's exact
// protocol version: 6 (current) has WlxOverlaySetVisible, 4 (26.8.0) has no way
// to show one overlay.
constexpr const char *WayvrSocketName = "/tmp/wayvr_ipc.sock";
constexpr unsigned WayvrProtocolCurrent = 6, WayvrProtocolOld = 4;
inline std::string jsonString(const char *text) {
    std::string out = "\"";
    for (const char *p = text; p && *p; ++p) {
        const auto c = static_cast<unsigned char>(*p);
        if (c == '"' || c == '\\') { out += '\\'; out += char(c); }
        else if (c < 0x20) { char e[8]; std::snprintf(e, sizeof e, "\\u%04x", c); out += e; }
        else out += char(c);
    }
    return out + '"';
}
inline std::string wayvrHandshake(unsigned version, const char *client) {
    return "{\"Handshake\":{\"protocol_version\":" + std::to_string(version) + ",\"magic\":\"wayvr_ipc\",\"client_name\":" +
           jsonString(client) + "}}";
}
inline std::string wayvrSetVisible(const char *overlay, bool visible) {
    return "{\"WlxOverlaySetVisible\":[" + jsonString(overlay) + (visible ? ",true]}" : ",false]}");
}
inline std::string wayvrFrame(const std::string &json) {
    const auto n = static_cast<uint32_t>(json.size());
    std::string out;
    out += char(n >> 24); out += char((n >> 16) & 255u); out += char((n >> 8) & 255u); out += char(n & 255u);
    return out + json;
}
// The server's first answer: HandshakeSuccess, or Disconnect with its reason
// (an unsupported protocol version is refused this way).
enum class WayvrReply { Unknown, Accepted, Refused };
inline WayvrReply wayvrReply(const std::string &json) {
    if (json.find("\"HandshakeSuccess\"") != std::string::npos) return WayvrReply::Accepted;
    if (json.find("\"Disconnect\"") != std::string::npos) return WayvrReply::Refused;
    return WayvrReply::Unknown;
}
} // namespace ss2vr::text_entry
