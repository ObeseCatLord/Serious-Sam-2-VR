#pragma once
// Player names for name tags: a Steam persona name (UTF-8, from the player's
// own Steam client, relayed by the server) or the game's player name.
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace ss2vr {
constexpr size_t MaxPersonaCodePoints = 32, MaxPersonaBytes = 96;

namespace persona_detail {
// Next code point of `in` from `i`; invalid or overlong sequences give -1 and
// advance one byte.
inline int32_t decode(std::string_view in, size_t &i) {
    const auto byte = [&](size_t k) { return static_cast<unsigned char>(in[k]); };
    const unsigned char c = byte(i);
    if (c < 0x80) { ++i; return c; }
    size_t length = c >= 0xf0 && c < 0xf5 ? 4 : c >= 0xe0 ? 3 : c >= 0xc2 && c < 0xe0 ? 2 : 0;
    if (c >= 0xf5) length = 0;
    if (!length || i + length > in.size()) { ++i; return -1; }
    int32_t cp = c & (0xff >> (length + 1));
    for (size_t k = 1; k < length; ++k) {
        if ((byte(i + k) & 0xc0) != 0x80) { ++i; return -1; }
        cp = (cp << 6) | (byte(i + k) & 0x3f);
    }
    if ((length == 3 && (cp < 0x800 || (cp >= 0xd800 && cp < 0xe000))) || (length == 4 && (cp < 0x10000 || cp > 0x10ffff))) {
        ++i;
        return -1;
    }
    i += length;
    return cp;
}
inline void encode(std::string &out, int32_t cp) {
    if (cp < 0x80) out += char(cp);
    else if (cp < 0x800) { out += char(0xc0 | cp >> 6); out += char(0x80 | (cp & 0x3f)); }
    else if (cp < 0x10000) { out += char(0xe0 | cp >> 12); out += char(0x80 | ((cp >> 6) & 0x3f)); out += char(0x80 | (cp & 0x3f)); }
    else {
        out += char(0xf0 | cp >> 18); out += char(0x80 | ((cp >> 12) & 0x3f));
        out += char(0x80 | ((cp >> 6) & 0x3f)); out += char(0x80 | (cp & 0x3f));
    }
}
inline bool hex(int32_t cp) {
    return (cp >= '0' && cp <= '9') || (cp >= 'a' && cp <= 'f') || (cp >= 'A' && cp <= 'F');
}
} // namespace persona_detail

// Valid UTF-8 of at most 32 code points (and 96 bytes): invalid bytes, control
// and format characters and Serious Engine markup ("^cRRGGBB" colour, "^aAA"
// alpha, "^b"/"^i"/"^r"/"^C" style; "^^" is a caret) removed, spaces trimmed
// and collapsed.
inline std::string sanitizePersona(std::string_view in) {
    using namespace persona_detail;
    std::string out;
    size_t count = 0, i = 0;
    bool space = false;
    while (i < in.size() && count < MaxPersonaCodePoints) {
        int32_t cp = decode(in, i);
        if (cp < 0) continue;
        if (cp == '^' && i < in.size()) {
            size_t j = i;
            const int32_t code = decode(in, j);
            if (code != '^') {
                // Skip the code and its operand (hex digits for colour and alpha).
                const size_t digits = code == 'c' ? 6 : code == 'a' ? 2 : 0;
                i = j;
                for (size_t d = 0; d < digits && i < in.size(); ++d) {
                    size_t k = i;
                    if (!hex(decode(in, k))) break;
                    i = k;
                }
                continue;
            }
            i = j; // "^^": one caret.
        }
        const bool control = cp < 0x20 || (cp >= 0x7f && cp < 0xa0) || cp == 0xad || (cp >= 0x200b && cp <= 0x200f) ||
                             (cp >= 0x2028 && cp <= 0x202e) || (cp >= 0x2060 && cp <= 0x206f) || cp == 0xfeff ||
                             (cp >= 0xfff9 && cp <= 0xfffb);
        if (control) continue;
        if (cp == ' ' || cp == 0xa0 || cp == 0x3000) {
            space = !out.empty();
            continue;
        }
        std::string piece;
        if (space) piece += ' ';
        encode(piece, cp);
        if (out.size() + piece.size() > MaxPersonaBytes) break;
        out += piece;
        count += space ? 2 : 1;
        space = false;
    }
    return out;
}
// The tag font draws single bytes: printable ASCII stays, any other code
// point becomes '?'. Empty when the name has no letter or digit to show.
inline std::string tagText(std::string_view utf8, size_t limit) {
    std::string out;
    bool readable = false;
    for (size_t i = 0; i < utf8.size() && out.size() < limit;) {
        const int32_t cp = persona_detail::decode(utf8, i);
        if (cp < 0) continue;
        const char c = cp >= 0x20 && cp < 0x7f ? char(cp) : '?';
        readable |= (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
        out += c;
    }
    return readable ? out : std::string();
}
} // namespace ss2vr
