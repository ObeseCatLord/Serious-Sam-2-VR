#include "common/bindings.hpp"
#include "common/menu_prompt.hpp"
#include <cassert>
#include <cstring>
#include <map>
#include <set>
#include <string>
#ifdef NDEBUG
#error Binding checks require active assertions
#endif
using namespace ss2vr;
using A = BindAction;

namespace {
struct Profile { unsigned kind; const char *axis; bool analogGrip; };
const Profile Profiles[] = {{0, "thumbstick", true}, {0, "thumbstick", false}, {1, "thumbstick", true},
                            {2, "trackpad", false}, {3, "thumbstick", false}, {4, "thumbstick", true}};
bool has(const std::vector<SuggestedBinding> &b, A a, unsigned h, const std::string &c) {
    for (const auto &s : b) if (s.action == a && s.hand == h && s.component == c) return true;
    return false;
}
bool any(const std::vector<SuggestedBinding> &b, A a, unsigned h) {
    for (const auto &s : b) if (s.action == a && s.hand == h) return true;
    return false;
}
bool anyHand(const std::vector<SuggestedBinding> &b, A a) { return any(b, a, 0) || any(b, a, 1); }
std::string path(const SuggestedBinding &s) {
    return std::string(s.hand ? "/user/hand/right/input/" : "/user/hand/left/input/") + s.component;
}
// The context an action acts in: actions of different contexts may share a
// default button (the game reads each only in its own context); zoom shares its
// button deliberately (a sniper hand takes the press: Input::zoomSharedButtons).
enum class Context { Play, Aircraft, Menu, Zoom };
Context contextOf(A a) {
    switch (a) {
    case A::Climb: case A::Descend: case A::SeeThrough: return Context::Aircraft;
    case A::MenuSelect: case A::MenuBack: case A::MenuX: case A::MenuY: return Context::Menu;
    case A::Zoom: return Context::Zoom;
    default: return Context::Play;
    }
}

void actionTable() {
    // The binding files' keys: frozen. A saved custom binding finds its actions by
    // these names; renaming one silently unbinds it for that user.
    static const char *const golden[BindActionCount] = {"trigger", "move", "turn", "wheel_click", "wheel_value",
        "wheel_open", "wheel_open_force", "use", "jump", "climb", "descend", "menu", "recenter", "sprint", "zoom",
        "grenade", "reload", "see_through", "netricsa", "menu_select", "menu_back", "menu_x", "menu_y"};
    std::set<std::string> names, labels;
    uint32_t bits = 0;
    for (unsigned a = 0; a != BindActionCount; ++a) {
        const auto &info = bindActionInfo(A(a));
        assert(unsigned(info.action) == a);
        assert(!std::strcmp(info.name, golden[a]));
        assert(std::strlen(info.name) < 64); // XR_MAX_ACTION_NAME_SIZE
        for (const char *c = info.name; *c; ++c) assert((*c >= 'a' && *c <= 'z') || *c == '_' || (*c >= '0' && *c <= '9'));
        assert(std::strlen(info.label) >= 3 && std::strlen(info.label) < 128); // XR_MAX_LOCALIZED_ACTION_NAME_SIZE
        assert(names.insert(info.name).second && labels.insert(info.label).second);
        // A boolean action has its own bit (no two share one: none stands in for another).
        if (info.button) {
            assert(info.type == BindType::Boolean && (info.button & (info.button - 1)) == 0);
            assert(!(bits & info.button));
            bits |= info.button;
        }
    }
    assert(bindActionInfo(A::Grab).button == Wheel && bindActionInfo(A::Jump).button == Jump &&
           bindActionInfo(A::Climb).button == Climb && bindActionInfo(A::Recenter).button == Recenter);
    // Per hand where the hand is the meaning; everything else either hand.
    for (A a : {A::Fire, A::Grab, A::GrabValue, A::WheelOpen, A::WheelOpenForce, A::Zoom}) assert(bindActionInfo(a).perHand);
    for (A a : {A::Move, A::Turn, A::Use, A::Jump, A::Climb, A::Descend, A::Pause, A::Recenter, A::Sprint, A::Grenade,
                A::Reload, A::SeeThrough, A::Netricsa, A::MenuSelect, A::MenuBack, A::MenuX, A::MenuY})
        assert(!bindActionInfo(a).perHand);
    assert(bindActionInfo(A::Move).type == BindType::Vector2 && bindActionInfo(A::Turn).type == BindType::Vector2);
}
void everyProfile() {
    for (const auto &p : Profiles) {
        const auto b = suggestedBindings(p.kind, p.axis, p.analogGrip);
        for (unsigned h = 0; h != 2; ++h) {
            assert(has(b, A::Fire, h, "trigger/value"));
            // The grip grabs on both hands, and nothing else is on it (it never jumps or climbs).
            assert(any(b, A::Grab, h) || any(b, A::GrabValue, h));
            for (const auto &s : b)
                if (s.component.rfind("squeeze/", 0) == 0) assert(s.action == A::Grab || s.action == A::GrabValue);
            assert(any(b, A::WheelOpen, h) || any(b, A::WheelOpenForce, h)); // A wheel per hand.
        }
        assert(has(b, A::Move, 0, p.axis) && has(b, A::Turn, 1, p.axis));
        for (A a : {A::Use, A::Jump, A::Climb, A::Descend, A::Sprint, A::Zoom, A::MenuSelect, A::MenuBack})
            assert(anyHand(b, a));
        // The wands have no spare button for pause: the weapon wheel's menu bubble pauses.
        assert(anyHand(b, A::Pause) == (p.kind != 2 && p.kind != 3));
        // Within one context a button carries one action. Known exception: the Vive's
        // left pad click (the pad is its stick) sprints and opens its wheel, as before.
        std::map<std::string, std::set<Context>> seen;
        for (const auto &s : b) {
            if (p.kind == 2 && s.hand == 0 && s.component == "trackpad/click" && s.action == A::WheelOpen) continue;
            if (contextOf(s.action) == Context::Zoom) continue;
            assert(seen[path(s)].insert(contextOf(s.action)).second);
        }
        // Zoom shares only a button of its own hand that carries no other per-hand action.
        for (const auto &s : b) if (s.action == A::Zoom)
            for (const auto &o : b)
                if (o.hand == s.hand && o.component == s.component && o.action != A::Zoom)
                    assert(!bindActionInfo(o.action).perHand || o.action == A::WheelOpen);
        // Every path is under its hand's input and names a component.
        for (const auto &s : b) {
            const SourcePath sp = parseSourcePath(path(s));
            assert(sp.hand == int(s.hand) && !sp.component.empty());
        }
    }
}
void defaults() {
    // Index, the reference layout.
    const auto index = suggestedBindings(1, "thumbstick", true);
    assert(has(index, A::Jump, 1, "a/click") && has(index, A::Climb, 1, "a/click") && has(index, A::MenuSelect, 1, "a/click"));
    assert(has(index, A::Use, 1, "b/click") && has(index, A::MenuBack, 1, "b/click"));
    assert(has(index, A::Reload, 0, "a/click") && has(index, A::SeeThrough, 0, "a/click") && has(index, A::MenuX, 0, "a/click"));
    assert(has(index, A::Pause, 0, "b/click") && has(index, A::MenuY, 0, "b/click"));
    assert(has(index, A::Sprint, 0, "thumbstick/click") && has(index, A::Grenade, 1, "thumbstick/click"));
    assert(has(index, A::Zoom, 0, "thumbstick/click") && has(index, A::Zoom, 1, "thumbstick/click"));
    assert(has(index, A::GrabValue, 0, "squeeze/force") && has(index, A::GrabValue, 1, "squeeze/force"));
    assert(has(index, A::WheelOpenForce, 0, "trackpad/force") && has(index, A::WheelOpenForce, 1, "trackpad/force"));
    assert(has(index, A::Descend, 0, "trigger/value"));
    // Sprint and grenade are separate actions: neither is on the other's hand by default.
    assert(!any(index, A::Sprint, 1) && !any(index, A::Grenade, 0));
    // Recenter has no spare Index button: the weapon wheel's bubble recentres.
    assert(!anyHand(index, A::Recenter));
    // Frame: a gamepad split in two.
    const auto frame = suggestedBindings(4, "thumbstick", true);
    assert(has(frame, A::GrabValue, 0, "squeeze/value") && has(frame, A::GrabValue, 1, "squeeze/value"));
    assert(has(frame, A::Jump, 1, "a/click") && has(frame, A::Climb, 1, "a/click") && has(frame, A::Use, 1, "b/click"));
    assert(has(frame, A::Reload, 0, "dpad_down/click") && has(frame, A::Pause, 0, "view/click"));
    assert(has(frame, A::WheelOpen, 0, "dpad_left/click") && has(frame, A::WheelOpen, 1, "y/click"));
    assert(has(frame, A::Recenter, 0, "dpad_up/click"));
    // Only components the Frame's generated SteamVR binding already accepted, plus dpad_up.
    static const std::set<std::string> frameComponents = {"trigger/value", "squeeze/value", "thumbstick", "thumbstick/click",
        "dpad_down/click", "dpad_left/click", "dpad_up/click", "view/click", "menu/click", "a/click", "b/click", "x/click", "y/click"};
    for (const auto &s : frame) assert(frameComponents.count(s.component));
    const auto touch = suggestedBindings(0, "thumbstick", true);
    assert(has(touch, A::Reload, 0, "x/click") && has(touch, A::Pause, 0, "menu/click") && has(touch, A::MenuX, 0, "x/click"));
    assert(has(touch, A::WheelOpen, 0, "y/click") && has(touch, A::WheelOpen, 1, "thumbstick/click"));
    assert(has(touch, A::Jump, 1, "a/click") && has(touch, A::Use, 1, "b/click"));
    const auto vive = suggestedBindings(2, "trackpad", false);
    assert(has(vive, A::Jump, 1, "menu/click") && has(vive, A::Use, 0, "menu/click"));
    assert(has(vive, A::Zoom, 1, "menu/click") && has(vive, A::Move, 0, "trackpad") && has(vive, A::Turn, 1, "trackpad"));
    assert(has(vive, A::Grab, 0, "squeeze/click"));
    const auto simple = suggestedBindings(5, nullptr, false);
    assert(simple.size() == 4 && has(simple, A::Fire, 1, "select/click") && has(simple, A::Pause, 0, "menu/click"));
}
void sources() {
    SourcePath s = parseSourcePath("/user/hand/right/input/a/click");
    assert(s.hand == 1 && s.face == 'A' && s.component == "a");
    s = parseSourcePath("/user/hand/left/input/thumbstick/click");
    assert(s.hand == 0 && !s.face && s.component == "thumbstick");
    s = parseSourcePath("/user/hand/left/input/x");
    assert(s.hand == 0 && s.face == 'X');
    s = parseSourcePath("/user/gamepad/input/a/click");
    assert(s.hand < 0 && !s.face);
    assert(genericSourceName("/user/hand/right/input/b/click") == "right B");
    assert(genericSourceName("/user/hand/left/input/trigger/value") == "left trigger");
    assert(genericSourceName("/user/hand/right/input/thumbstick/click") == "right stick click");
    assert(genericSourceName("/user/hand/left/input/squeeze/force") == "left grip");
    assert(genericSourceName("/user/hand/left/input/dpad_up/click") == "left dpad up");
    assert(genericSourceName("nonsense").empty());
    // Prompt glyphs: the first face button bound; none for other sources.
    assert(promptGlyphByte({"/user/hand/right/input/a/click"}) == 0x11);
    assert(promptGlyphByte({"/user/hand/left/input/trigger/value", "/user/hand/left/input/y/click"}) == 0x04);
    assert(promptGlyphByte({"/user/hand/left/input/view/click"}) == 0 && promptGlyphByte({}) == 0);
    // The Index defaults give the Index glyphs the menus showed before.
    const auto index = suggestedBindings(1, "thumbstick", true);
    uint32_t glyphs = 0;
    for (unsigned i = 0; i != PromptFunctionCount; ++i) {
        std::vector<std::string> bound;
        for (const auto &b : index) if (b.action == PromptFunctions[i]) bound.push_back(path(b));
        glyphs |= promptGlyphByte(bound) << (8 * i);
    }
    assert(glyphs == IndexPromptGlyphs);
    static_assert(PromptNameCount == sizeof(Input::bindingNames) / sizeof(Input::bindingNames[0]));
}
} // namespace

int main() {
    actionTable();
    everyProfile();
    defaults();
    sources();
}
