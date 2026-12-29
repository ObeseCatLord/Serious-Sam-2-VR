#pragma once
#include "common/protocol.hpp"
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace ss2vr {
// Every control is a named OpenXR action of the "ss2vr" action set: SteamVR's
// binding screen (and any runtime's rebinding) moves each one freely. The
// suggested bindings below are only defaults; the game reads actions, never a
// button, a controller type or another action's state. Actions may share a
// button by default when they belong to different contexts (gameplay, aircraft,
// menus); nothing is derived from another action.
//
// Action names are the binding files' keys (SteamVR: /actions/ss2vr/in/<name>):
// a saved custom binding finds its actions by name, so names never change.
enum class BindAction : uint8_t {
    Fire, Move, Turn, Grab, GrabValue, WheelOpen, WheelOpenForce, Use, Jump, Climb, Descend, Pause, Recenter, Sprint, Zoom,
    Grenade, Reload, SeeThrough, Netricsa, MenuSelect, MenuBack, MenuX, MenuY, Count
};
inline constexpr unsigned BindActionCount = unsigned(BindAction::Count);
enum class BindType : uint8_t { Boolean, Float, Vector2 };
struct BindActionInfo {
    BindAction action;
    const char *name;  // XrActionCreateInfo::actionName (lower case, stable).
    const char *label; // Localized name shown by the runtime's binding screen.
    BindType type;
    uint32_t button;   // Input::buttons bit for a boolean action (0: read otherwise).
    bool perHand;      // The hand it is bound on matters (else either hand does the same).
};
inline const BindActionInfo &bindActionInfo(BindAction a) {
    static const BindActionInfo table[BindActionCount] = {
        {BindAction::Fire, "trigger", "Fire (each hand its weapon); click in menus", BindType::Float, 0, true},
        {BindAction::Move, "move", "Move", BindType::Vector2, 0, false},
        {BindAction::Turn, "turn", "Turn; steer and aim rides", BindType::Vector2, 0, false},
        {BindAction::Grab, "wheel_click", "Grab: objects, second weapon hand, steering wheel, flight stick", BindType::Boolean, Wheel, true},
        {BindAction::GrabValue, "wheel_value", "Grab (analog): objects, second weapon hand, steering wheel, flight stick", BindType::Float, 0, true},
        {BindAction::WheelOpen, "wheel_open", "Weapon wheel (hold)", BindType::Boolean, 0, true},
        {BindAction::WheelOpenForce, "wheel_open_force", "Weapon wheel (press, analog)", BindType::Float, 0, true},
        {BindAction::Use, "use", "Use", BindType::Boolean, Use, false},
        {BindAction::Jump, "jump", "Jump", BindType::Boolean, Jump, false},
        {BindAction::Climb, "climb", "Aircraft: climb", BindType::Boolean, Climb, false},
        {BindAction::Descend, "descend", "Aircraft: descend", BindType::Boolean, Descend, false},
        {BindAction::Pause, "menu", "Pause menu", BindType::Boolean, Menu, false},
        {BindAction::Recenter, "recenter", "Recenter (hold 2 s: level)", BindType::Boolean, Recenter, false},
        {BindAction::Sprint, "sprint", "Sprint (toggle)", BindType::Boolean, Sprint, false},
        {BindAction::Zoom, "zoom", "Sniper zoom (the hand holding the sniper)", BindType::Boolean, 0, true},
        {BindAction::Grenade, "grenade", "Grenade: take or put away", BindType::Boolean, Grenade, false},
        {BindAction::Reload, "reload", "Reload", BindType::Boolean, Reload, false},
        {BindAction::SeeThrough, "see_through", "Aircraft: see-through window", BindType::Boolean, SeeThrough, false},
        {BindAction::Netricsa, "netricsa", "Netricsa", BindType::Boolean, Netricsa, false},
        {BindAction::MenuSelect, "menu_select", "Menus: select (A)", BindType::Boolean, MenuSelect, false},
        {BindAction::MenuBack, "menu_back", "Menus: back (B)", BindType::Boolean, MenuBack, false},
        {BindAction::MenuX, "menu_x", "Menus: X function", BindType::Boolean, MenuX, false},
        {BindAction::MenuY, "menu_y", "Menus: Y function; Netricsa page", BindType::Boolean, MenuY, false},
    };
    return table[unsigned(a) < BindActionCount ? unsigned(a) : 0];
}
inline const char *bindActionName(BindAction a) { return bindActionInfo(a).name; }
inline const char *bindActionLabel(BindAction a) { return bindActionInfo(a).label; }

struct SuggestedBinding {
    BindAction action;
    unsigned hand; // 0 left, 1 right
    std::string component; // Under /user/hand/<hand>/input/
};
// kind: 0 ABXY with a thumbstick (Touch and its relatives), 1 Index, 2 Vive wand,
// 3 WMR / Odyssey, 4 Valve Frame, 5 Khronos simple controller. `axis` is the
// profile's stick (thumbstick or trackpad). Only registry paths of each profile:
// one unsupported path makes a runtime refuse that profile's whole suggestion.
inline std::vector<SuggestedBinding> suggestedBindings(unsigned kind, const char *axis, bool analogGrip) {
    std::vector<SuggestedBinding> b;
    auto add = [&](BindAction a, unsigned h, std::string c) { b.push_back({a, h, std::move(c)}); };
    auto button = [&](unsigned h, const std::string &c, std::initializer_list<BindAction> actions) {
        for (BindAction a : actions) add(a, h, c);
    };
    using A = BindAction;
    if (kind == 5) {
        for (unsigned h = 0; h != 2; ++h) { add(A::Fire, h, "select/click"); add(A::Pause, h, "menu/click"); }
        return b;
    }
    const std::string stick = axis ? axis : "thumbstick", click = stick + "/click";
    for (unsigned h = 0; h != 2; ++h) {
        add(A::Fire, h, "trigger/value");
        if (analogGrip) add(A::GrabValue, h, kind == 1 ? "squeeze/force" : "squeeze/value");
        else add(A::Grab, h, "squeeze/click");
    }
    add(A::Move, 0, stick);
    add(A::Turn, 1, stick);
    add(A::Descend, 0, "trigger/value"); // Aircraft only (no weapon is held there).
    switch (kind) {
    case 1: // Index: the reference layout.
        button(0, "a/click", {A::Reload, A::SeeThrough, A::MenuX});
        button(0, "b/click", {A::Pause, A::MenuY});
        button(0, click, {A::Sprint, A::Zoom});
        button(1, "a/click", {A::Jump, A::Climb, A::MenuSelect});
        button(1, "b/click", {A::Use, A::MenuBack});
        button(1, click, {A::Grenade, A::Zoom});
        add(A::WheelOpenForce, 0, "trackpad/force");
        add(A::WheelOpenForce, 1, "trackpad/force");
        break;
    case 0: // Touch and relatives: left X/Y where the Index has left A/B; the right
            // hand's menu/system button is the runtime's.
        button(0, "x/click", {A::Reload, A::SeeThrough, A::MenuX});
        button(0, "y/click", {A::WheelOpen, A::MenuY});
        button(0, "menu/click", {A::Pause});
        button(0, click, {A::Sprint, A::Zoom});
        button(1, "a/click", {A::Jump, A::Climb, A::MenuSelect});
        button(1, "b/click", {A::Use, A::MenuBack});
        button(1, click, {A::WheelOpen});
        break;
    case 4: // Frame: a gamepad split in two (left D-pad + view, right ABXY + menu).
        button(0, "dpad_down/click", {A::Reload, A::SeeThrough, A::MenuX});
        button(0, "dpad_left/click", {A::WheelOpen, A::MenuY});
        button(0, "dpad_up/click", {A::Recenter});
        button(0, "view/click", {A::Pause});
        button(0, click, {A::Sprint, A::Zoom});
        button(1, "a/click", {A::Jump, A::Climb, A::MenuSelect});
        button(1, "b/click", {A::Use, A::MenuBack});
        button(1, "x/click", {A::Reload, A::SeeThrough, A::MenuX});
        button(1, "y/click", {A::WheelOpen, A::MenuY});
        button(1, "menu/click", {A::Pause});
        button(1, click, {A::Grenade, A::Zoom});
        break;
    case 2: // Vive wand: two menu buttons and the trackpads.
    case 3: // WMR / Odyssey: the same, with thumbsticks too.
        button(1, "menu/click", {A::Jump, A::Climb, A::MenuSelect});
        button(0, "menu/click", {A::Use, A::MenuBack});
        if (kind == 2) {
            // The pad is the stick: its click sprints (left), zooms and opens the wheel;
            // the right sniper zooms on the right menu button.
            button(0, "trackpad/click", {A::Sprint, A::Zoom, A::WheelOpen});
            button(1, "trackpad/click", {A::WheelOpen});
            add(A::Zoom, 1, "menu/click");
        } else {
            button(0, click, {A::Sprint, A::Zoom});
            button(1, click, {A::Grenade, A::Zoom});
            add(A::WheelOpen, 0, "trackpad/click");
            add(A::WheelOpen, 1, "trackpad/click");
        }
        break;
    default:
        break;
    }
    return b;
}

// Defaults on paths not yet confirmed against a runtime's path list for the
// profile (the Frame's D-pad up: SteamVR's Frame accepted its D-pad down and left).
// A runtime refusing the profile's suggestion is asked again without them.
inline bool unconfirmedComponent(unsigned kind, const std::string &component) {
    return kind == 4 && component == "dpad_up/click";
}
// What a bound source path (/user/hand/<hand>/input/<component>[/<feature>]) is:
// its hand (0 left, 1 right, -1 none) and, for a face button, its letter.
struct SourcePath {
    int hand = -1;
    char face = 0; // 'A', 'B', 'X' or 'Y' for those buttons, else 0.
    std::string component;
};
inline SourcePath parseSourcePath(const std::string &path) {
    SourcePath s;
    static const char left[] = "/user/hand/left/input/", right[] = "/user/hand/right/input/";
    std::string rest;
    if (path.rfind(left, 0) == 0) { s.hand = 0; rest = path.substr(sizeof left - 1); }
    else if (path.rfind(right, 0) == 0) { s.hand = 1; rest = path.substr(sizeof right - 1); }
    else return s;
    s.component = rest.substr(0, rest.find('/'));
    if (s.component.size() == 1 && std::strchr("abxy", s.component[0])) s.face = char(s.component[0] - 'a' + 'A');
    return s;
}
// A readable name for a source when the runtime gives none: "right A", "left trigger".
inline std::string genericSourceName(const std::string &path) {
    const SourcePath s = parseSourcePath(path);
    if (s.hand < 0 || s.component.empty()) return {};
    std::string name = s.hand ? "right " : "left ";
    if (s.face) return name + s.face;
    std::string c = s.component;
    for (auto &ch : c) if (ch == '_') ch = ' ';
    if (c == "squeeze") c = "grip";
    if (c == "thumbstick" && path.find("/click") != std::string::npos) c = "stick click";
    else if (c == "thumbstick") c = "stick";
    else if (c == "trackpad" && path.find("/click") != std::string::npos) c = "pad click";
    else if (c == "trackpad" && path.find("/force") != std::string::npos) c = "pad press";
    return name + c;
}
// Menu prompt glyphs (Input::promptGlyphs): one byte per menu function (A select,
// B back, X, Y; byte i = bits 8i..8i+7): 0 when its action is bound to no face
// button, else the bound button's letter index + 1 (A 1 .. Y 4), plus 0x10 for
// the right hand. The first face button bound wins.
inline constexpr unsigned PromptFunctionCount = 4;
inline constexpr BindAction PromptFunctions[PromptFunctionCount] = {BindAction::MenuSelect, BindAction::MenuBack,
                                                                     BindAction::MenuX, BindAction::MenuY};
inline uint32_t promptGlyphByte(const std::vector<std::string> &sources) {
    for (const auto &path : sources) {
        const SourcePath s = parseSourcePath(path);
        if (s.face && s.hand >= 0) // MenuPrompt order: A, B, X, Y.
            return uint32_t(std::strchr("ABXY", s.face) - "ABXY" + 1) | (s.hand ? 0x10u : 0u);
    }
    return 0;
}
// Prompt names (Input::bindingNames): what the game's text prompts name.
enum class PromptName : uint8_t { Use, FireRight, FireLeft, Reload, Netricsa, Grenade, Jump, Count };
inline constexpr unsigned PromptNameCount = unsigned(PromptName::Count);
} // namespace ss2vr
