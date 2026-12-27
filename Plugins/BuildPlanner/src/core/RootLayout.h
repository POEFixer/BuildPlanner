#pragma once
// RootLayout.h - the game's two UI roots. With a controller the game shows another GameUI than with mouse and
// keyboard: its windows are other elements, and the character's data hangs off fields Offsets::gamepadRootShift
// later (client 1.0.1.2.2). From the PSD on both lead to the same objects. A reader looks for a controller
// window only below the controller's root: the searches are deep, and mouse and keyboard must not pay for them.
#include <cstdint>

#include "Game.h"
#include "Offsets.h"

namespace bp {

// Is `root` the controller's GameUI? The host has no inventory panel there and answers the GameUI itself
// (Game.h InventoryPanelRoot).
inline bool IsGamepadRoot(IGame& g, uint64_t root) { return root != 0 && g.InventoryPanelRoot() == root; }

// Does `psd` look like the PlayerServerData? Its passive object slot and alias agree and the object carries its
// self pointers.
inline bool LooksLikePsd(IGame& g, const Offsets& o, uint64_t psd) {
    if (!PlausibleObject(psd)) return false;
    const uint64_t obj = g.Ptr(psd + o.passiveObjSlot);
    if (!PlausibleObject(obj)) return false;
    if (o.passiveObjAlias != 0 && g.Ptr(psd + o.passiveObjAlias) != obj + o.objSelfBias) return false;
    return g.Ptr(obj + o.objSelfA) == obj + o.objSelfBias && g.Ptr(obj + o.objSelfB) == obj;
}

// The PSD of the GameUI `root`; 0 = unreadable. The shifted slot of the controller's root counts only when it
// checks out: a user's config/offsets.json may hold the shifted value as psdSlot already.
inline uint64_t FindPsd(IGame& g, const Offsets& o, uint64_t root) {
    if (IsGamepadRoot(g, root)) {
        const uint64_t psd = g.Ptr(root + o.psdSlot + o.gamepadRootShift);
        if (LooksLikePsd(g, o, psd)) return psd;
    }
    return g.Ptr(root + o.psdSlot);
}

// The way from `el` up to `root`.
struct RootPath {
    bool reached = false;   // it ends at `root` (false: an element of a UI that is gone, which may still read)
    bool shown = false;     // ... and `el` and every ancestor below `root` are visible (UiElem::visible is an own bit)
};
inline RootPath PathToRoot(IGame& g, uint64_t el, uint64_t root) {
    constexpr int kMaxClimb = 16;
    bool shown = true;
    for (int i = 0; i < kMaxClimb && PlausibleObject(el); ++i) {
        if (el == root) return {true, shown};
        const UiElem e = g.UiRead(el);
        if (!e.valid) break;
        shown = shown && e.visible;
        el = e.parent;
    }
    return {};
}

} // namespace bp
