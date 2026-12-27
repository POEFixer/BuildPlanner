#pragma once
// RootLayout.h - the game builds a separate UI root for each input mode. On the gamepad root the
// fields the plugin reads from the root (ServerData, PSD, ...) sit kGamepadRootShift bytes later than on the
// keyboard/mouse root, which the shipped offsets describe (measured on PoE2 client 1.0.1.2.2). From the PSD
// on, both roots lead to the same objects.
#include <cstdint>
#include <initializer_list>

#include "Game.h"
#include "Offsets.h"

namespace bp {

inline constexpr uint32_t kGamepadRootShift = 0x10;

// The shifts to try for a root slot, the configured layout first.
inline constexpr std::initializer_list<uint32_t> kRootShifts = {0u, kGamepadRootShift};

// Does `psd` look like the PlayerServerData? Its passive object slot and alias must agree and the object
// must carry its self pointers (the same tests CharReader applies to the configured object slot).
inline bool LooksLikePsd(IGame& g, const Offsets& o, uint64_t psd) {
    if (!PlausibleObject(psd)) return false;
    const uint64_t obj = g.Ptr(psd + o.passiveObjSlot);
    if (!PlausibleObject(obj)) return false;
    if (o.passiveObjAlias != 0 && g.Ptr(psd + o.passiveObjAlias) != obj + o.objSelfBias) return false;
    return g.Ptr(obj + o.objSelfA) == obj + o.objSelfBias && g.Ptr(obj + o.objSelfB) == obj;
}

// The PSD of either root layout: root + psdSlot (+ kGamepadRootShift), the first that validates; 0 none.
inline uint64_t FindPsd(IGame& g, const Offsets& o, uint64_t root) {
    for (const uint32_t shift : kRootShifts) {
        const uint64_t psd = g.Ptr(root + o.psdSlot + shift);
        if (LooksLikePsd(g, o, psd)) return psd;
    }
    return 0;
}

} // namespace bp
