#include "common/text_entry.hpp"
#include <cstdio>
#include <cstdlib>
using namespace ss2vr::text_entry;
static int failures = 0;
static void check(bool ok, const char *what) {
    if (!ok) { std::printf("FAIL %s\n", what); ++failures; }
}
int main() {
    // Refusal reasons as the server sends them (untranslated ETRS ids).
    check(classifyRefusal("ETRSServer.PasswordRequired=Password required") == Refusal::PasswordRequired, "required");
    check(classifyRefusal("ETRSServer.InvalidPassword=Invalid pasword") == Refusal::InvalidPassword, "invalid");
    check(classifyRefusal("ETRSServer.InvalidPassword") == Refusal::InvalidPassword, "bare id");
    check(classifyRefusal("ETRSServer.NoFreeSlots=No free slots available") == Refusal::None, "other");
    check(classifyRefusal("ETRSServer.PasswordRequiredX=") == Refusal::None, "prefix only");
    check(classifyRefusal(nullptr) == Refusal::None, "null");

    // Server keys.
    check(addressKey(0x81d5a143u, 26600) == "129.213.161.67:26600", "address key");
    check(addressKey(0, 26600).empty() && addressKey(0x0a000001u, 0).empty() && addressKey(1, 70000).empty(), "no key");
    check(steamKey(90071992547409920ull) == "steam:90071992547409920", "steam key");
    check(steamKey(0).empty(), "no steam key");
    check(quoteIniValue(" a\"b ") == "\" a\"b \"", "quoted");
    check(storablePassword("sneed") && !storablePassword("") && !storablePassword("a\nb") &&
          !storablePassword(std::string(256, 'x')), "storable");

    // A listed server's own address wins over the engine's (possibly stale) globals.
    Endpoint listing{0x81d5a143u, 26600}, globals{0x645c6c52u, 26700};
    check(joinEndpoint(true, listing, globals).ip == listing.ip && joinEndpoint(true, listing, globals).port == 26600, "listed");
    check(joinEndpoint(false, listing, globals).ip == globals.ip, "not listed");
    check(joinEndpoint(true, Endpoint{}, globals).port == 26700, "listed without address");

    // Injected key lParam round trip; real key messages are not mistaken for it.
    uint16_t unit = 0;
    check(injectedUnit(injectedLParam('A'), unit) && unit == 'A', "inject A");
    check(injectedUnit(injectedLParam(0x00e9), unit) && unit == 0x00e9, "inject e acute");
    check(!injectedUnit(injectedLParam(0), unit), "no unit");
    check(!injectedUnit(0x001e0001u, unit), "real 'A' keydown (scan 1e, repeat 1)");
    check(!injectedUnit(injectedLParam('A') | 0x00100000u, unit), "scan code set");
    check(!injectedUnit(injectedLParam('A') | 0xc0000000u, unit), "key up");
    check(injectedUnit(injectedLParam('A') | 0x21000000u, unit), "extended/context bits are free");

    // Keyboard text to key events.
    KeyEvent events[16];
    size_t n = keyEvents("Sn!", 3, events, 16);
    check(n == 3 && events[0].kind == KeyKind::Char && events[0].unit == 'S' && events[2].unit == '!', "ascii");
    n = keyEvents("\b\n\r", 3, events, 16);
    check(n == 3 && events[0].kind == KeyKind::Backspace && events[1].kind == KeyKind::Enter &&
          events[2].kind == KeyKind::Enter, "controls");
    n = keyEvents("\xc3\xa9\xe2\x82\xac", 5, events, 16); // e acute, euro sign
    check(n == 2 && events[0].unit == 0xe9 && events[1].unit == 0x20ac, "utf8");
    n = keyEvents("\xf0\x9f\x98\x80x", 5, events, 16); // emoji dropped
    check(n == 1 && events[0].unit == 'x', "astral dropped");
    n = keyEvents("\xc0\xafy\x01\xe2\x82", 6, events, 16); // overlong, control, truncated
    check(n == 1 && events[0].unit == 'y', "invalid skipped");
    n = keyEvents("abcdef", 6, events, 2);
    check(n == 2, "capacity");
    KeyEvent back;
    check(unpackKey(packKey({KeyKind::Char, 0x20ac}), back) && back.kind == KeyKind::Char && back.unit == 0x20ac, "pack char");
    check(unpackKey(packKey({KeyKind::Enter, 0}), back) && back.kind == KeyKind::Enter, "pack enter");
    check(!unpackKey(0, back) && !unpackKey(0x04000041u, back) && !unpackKey(packKey({KeyKind::Char, 5}), back), "bad words");

    // WayVR packets, byte for byte as serde_json writes them.
    check(wayvrHandshake(6, "SS2VR") ==
              "{\"Handshake\":{\"protocol_version\":6,\"magic\":\"wayvr_ipc\",\"client_name\":\"SS2VR\"}}", "handshake");
    check(wayvrSetVisible("kbd", true) == "{\"WlxOverlaySetVisible\":[\"kbd\",true]}", "show");
    check(wayvrSetVisible("kbd", false) == "{\"WlxOverlaySetVisible\":[\"kbd\",false]}", "hide");
    check(jsonString("a\"b\\c\n") == "\"a\\\"b\\\\c\\u000a\"", "json escape");
    const std::string frame = wayvrFrame("{}");
    check(frame.size() == 6 && frame[0] == 0 && frame[1] == 0 && frame[2] == 0 && frame[3] == 2 && frame.substr(4) == "{}",
          "frame");
    check(wayvrReply("{\"HandshakeSuccess\":{\"runtime\":\"wayvr-server\"}}") == WayvrReply::Accepted, "accepted");
    check(wayvrReply("{\"Disconnect\":{\"reason\":\"Unsupported protocol version 6\"}}") == WayvrReply::Refused, "refused");
    check(keyboardChoice(4) == KeyboardChoice::NativeGrid && keyboardChoice(9) == KeyboardChoice::Auto, "choice");
    if (failures) return EXIT_FAILURE;
    std::puts("text entry ok");
}
