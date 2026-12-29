#pragma once
namespace ss2vr {
// Whether the player changed a graphics setting while the game's video options
// were up. `value` is compared with the one the options opened with: changed, the
// setting is the player's (its bit is set in the returned set); changed back in
// the same visit, it is what it was before the visit. Outside the options a
// change is the game's own doing and says nothing.
template <class T> struct VideoChoice {
    bool open = false, owned = false;
    T opened{};
    unsigned note(bool optionsUp, T value, unsigned own, unsigned bit) {
        if (!optionsUp) { open = false; return own; }
        if (!open) { open = true; opened = value; owned = (own & bit) != 0; }
        if (value != opened) { touched = true; return own | bit; }
        if (touched) { touched = false; if (!owned) return own & ~bit; }
        return own;
    }
private:
    bool touched = false;
};
} // namespace ss2vr
