// See BuildStore.h. One cleaner (CleanData) applies every cap and repair, both to an imported build and to a
// build read from builds.json, so the two never disagree about what a valid build is.
#include "BuildStore.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <climits>
#include <cmath>
#include <iterator>
#include <map>
#include <type_traits>

#include <nlohmann/json.hpp>

#include "JsonFile.h"

namespace bp {
namespace {

using json = nlohmann::json;

constexpr size_t kMaxWarnings = 20;
constexpr size_t kMaxReadFileBytes = 16u << 20;   // builds.json as read
constexpr size_t kMaxClassBytes = 64;
constexpr size_t kMaxIdBytes = 256;               // gem / skill / variant ids
constexpr size_t kMaxVersionBytes = 16;

struct Warn {
    std::vector<std::string>* out = nullptr;
    size_t count = 0;
    void operator()(std::string text) {
        if (!out) return;
        try {
            if (count < kMaxWarnings) out->push_back(std::move(text));
            ++count;
        } catch (...) {
        }
    }
    void Finish() {
        if (!out || count <= kMaxWarnings) return;
        try {
            out->push_back(std::to_string(count - kMaxWarnings) + " more warnings not shown");
        } catch (...) {
        }
    }
};

std::string Trim(std::string_view s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return std::string(s.substr(a, b - a));
}

// The length of the valid UTF-8 sequence at `i` (strict: no overlong forms, no surrogates, at most
// U+10FFFF, no NUL), 0 when the bytes there are not one.
size_t Utf8SeqLen(std::string_view s, size_t i) {
    const auto* p = reinterpret_cast<const uint8_t*>(s.data());
    const uint8_t c = p[i];
    if (c < 0x80) return c == 0 ? 0 : 1;
    size_t len = 0;
    uint32_t cp = 0;
    if (c >= 0xC2 && c <= 0xDF) {
        len = 2;
        cp = c & 0x1Fu;
    } else if (c >= 0xE0 && c <= 0xEF) {
        len = 3;
        cp = c & 0x0Fu;
    } else if (c >= 0xF0 && c <= 0xF4) {
        len = 4;
        cp = c & 0x07u;
    } else {
        return 0;
    }
    if (s.size() - i < len) return 0;
    for (size_t k = 1; k < len; ++k) {
        const uint8_t cc = p[i + k];
        if ((cc & 0xC0) != 0x80) return 0;
        cp = (cp << 6) | (cc & 0x3Fu);
    }
    if ((len == 3 && cp < 0x800) || (len == 4 && (cp < 0x10000 || cp > 0x10FFFF)) || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
    return len;
}

const json* JFind(const json& j, const char* key) {
    if (!j.is_object()) return nullptr;
    const auto it = j.find(key);
    return it == j.end() ? nullptr : &*it;
}

// A string member, clamped to `maxBytes` (invalid UTF-8 removed); "" when absent or not a string.
std::string Str(const json& j, const char* key, size_t maxBytes) {
    const json* p = JFind(j, key);
    if (!p || !p->is_string()) return {};
    return Utf8Clamp(p->get_ref<const std::string&>(), maxBytes);
}

bool AsInt(const json& v, long long& n) {
    if (v.is_number_unsigned()) {
        const unsigned long long u = v.get<unsigned long long>();
        if (u > 0x7FFFFFFFFFFFFFFFull) return false;
        n = static_cast<long long>(u);
        return true;
    }
    if (v.is_number_integer()) {
        n = v.get<long long>();
        return true;
    }
    if (v.is_number_float()) {
        const double d = v.get<double>();
        if (!std::isfinite(d) || d != std::floor(d) || d < -9.0e15 || d > 9.0e15) return false;
        n = static_cast<long long>(d);
        return true;
    }
    return false;
}

// An integer member in [lo, hi], else `def`.
long long Int(const json& j, const char* key, long long def, long long lo, long long hi) {
    const json* p = JFind(j, key);
    long long n = 0;
    if (!p || !AsInt(*p, n)) return def;
    return (n >= lo && n <= hi) ? n : def;
}

bool Bool(const json& j, const char* key, bool def) {
    const json* p = JFind(j, key);
    return (p && p->is_boolean()) ? p->get<bool>() : def;
}

// The members of an array member, at most `cap` of them read (the rest are counted in *over).
template <typename F>
void Each(const json& j, const char* key, size_t cap, size_t* over, F&& f) {
    const json* p = JFind(j, key);
    if (!p || !p->is_array()) return;
    size_t n = 0;
    for (const json& v : *p) {
        if (n++ >= cap) {
            if (over) *over = p->size() - cap;
            break;
        }
        f(v);
    }
}

std::vector<uint16_t> U16List(const json& j, const char* key, size_t cap) {
    std::vector<uint16_t> out;
    Each(j, key, cap, nullptr, [&](const json& v) {
        long long n = 0;
        if (AsInt(v, n) && n >= 0 && n <= 0xFFFF) out.push_back(static_cast<uint16_t>(n));
    });
    return out;
}

std::vector<uint16_t> SortedUnique(std::vector<uint16_t> v) {
    std::sort(v.begin(), v.end());
    v.erase(std::unique(v.begin(), v.end()), v.end());
    return v;
}

std::vector<uint16_t> Intersect(const std::vector<uint16_t>& a, const std::vector<uint16_t>& b) {
    std::vector<uint16_t> out;
    std::set_intersection(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(out));
    return out;
}

std::vector<uint16_t> Minus(const std::vector<uint16_t>& a, const std::vector<uint16_t>& b) {
    std::vector<uint16_t> out;
    std::set_difference(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(out));
    return out;
}

bool IsVersionText(std::string_view v) {
    const size_t us = v.find('_');
    if (v.empty() || v.size() > kMaxVersionBytes || us == std::string_view::npos || us == 0 || us + 1 >= v.size()) return false;
    for (size_t i = 0; i < v.size(); ++i)
        if (i != us && !(v[i] >= '0' && v[i] <= '9')) return false;
    return true;
}

bool IsAscendancyIdText(std::string_view s) {
    if (s.empty() || s.size() > 32) return false;
    for (char c : s)
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return false;
    return true;
}

int IndexOr(int v, size_t size) { return (v >= 0 && static_cast<size_t>(v) < size) ? v : -1; }

template <typename T>
void Cap(std::vector<T>& v, size_t cap, const std::string& what, Warn& warn) {
    if (v.size() <= cap) return;
    warn(what + ": " + std::to_string(v.size() - cap) + " over the limit of " + std::to_string(cap) + " dropped");
    v.resize(cap);
}

void CleanSpec(BuildSpec& s, size_t itemCount, const std::string& where, Warn& warn) {
    s.title = Utf8Clamp(s.title, kMaxTitleBytes);
    if (!IsVersionText(s.treeVersion)) s.treeVersion.clear();
    if (s.classId < -1 || s.classId > 255) s.classId = -1;
    if (!s.ascendancyId.empty() && !IsAscendancyIdText(s.ascendancyId)) s.ascendancyId.clear();
    s.nodes = SortedUnique(std::move(s.nodes));
    Cap(s.nodes, kMaxNodes, where + " passives", warn);
    s.weaponSet1 = Intersect(SortedUnique(std::move(s.weaponSet1)), s.nodes);
    s.weaponSet2 = Minus(Intersect(SortedUnique(std::move(s.weaponSet2)), s.nodes), s.weaponSet1);
    s.weaponSet3 = Minus(Minus(Intersect(SortedUnique(std::move(s.weaponSet3)), s.nodes), s.weaponSet1), s.weaponSet2);
    s.attrInt = Intersect(SortedUnique(std::move(s.attrInt)), s.nodes);
    s.attrDex = Minus(Intersect(SortedUnique(std::move(s.attrDex)), s.nodes), s.attrInt);
    s.attrStr = Minus(Minus(Intersect(SortedUnique(std::move(s.attrStr)), s.nodes), s.attrInt), s.attrDex);

    std::map<uint16_t, int> sockets;
    for (const SpecSocket& k : s.sockets) {
        int idx = k.itemIndex;
        if (idx != -1 && IndexOr(idx, itemCount) < 0) {
            warn(where + ": the jewel of socket " + std::to_string(k.nodeId) + " points outside the items");
            idx = -1;
        }
        sockets[k.nodeId] = idx;
    }
    s.sockets.clear();
    for (const auto& [node, idx] : sockets) s.sockets.push_back(SpecSocket{node, idx});
    Cap(s.sockets, kMaxSpecSockets, where + " jewel sockets", warn);

    std::map<uint16_t, std::string> notes;
    for (SpecNote& n : s.notes) {
        std::string t = Trim(Utf8Clamp(n.text, kMaxNoteBytes));
        if (!t.empty()) notes[n.nodeId] = std::move(t);
    }
    s.notes.clear();
    for (auto& [node, text] : notes) s.notes.push_back(SpecNote{node, std::move(text)});
    Cap(s.notes, kMaxSpecNotes, where + " node notes", warn);

    // Variant picks: one per allocated node (the later wins), never an empty pick.
    std::map<uint16_t, uint16_t> picks;
    for (const SpecVariant& v : s.variants)
        if (v.effectId != 0 && std::binary_search(s.nodes.begin(), s.nodes.end(), v.nodeId)) picks[v.nodeId] = v.effectId;
    s.variants.clear();
    for (const auto& [node, effect] : picks) s.variants.push_back(SpecVariant{node, effect});
    Cap(s.variants, kMaxSpecVariants, where + " variant picks", warn);
}

void CleanSkillSet(BuildSkillSet& set, const std::string& where, Warn& warn) {
    set.title = Utf8Clamp(set.title, kMaxTitleBytes);
    Cap(set.groups, kMaxGroups, where + " skill groups", warn);
    for (BuildSkillGroup& g : set.groups) {
        g.label = Utf8Clamp(g.label, kMaxNameBytes);
        if (static_cast<uint8_t>(g.source) > static_cast<uint8_t>(GroupSource::DefaultAttack)) g.source = GroupSource::Gems;
        Cap(g.gems, kMaxGems, where + " gems of a group", warn);
        std::vector<BuildGem> kept;
        int actives = 0;
        for (BuildGem& gem : g.gems) {
            gem.name = Trim(Utf8Clamp(gem.name, kMaxNameBytes));
            if (gem.name.empty()) continue;   // a gem is never nameless
            gem.gemId = Utf8Clamp(gem.gemId, kMaxIdBytes);
            gem.skillId = Utf8Clamp(gem.skillId, kMaxIdBytes);
            gem.variantId = Utf8Clamp(gem.variantId, kMaxIdBytes);
            gem.level = std::clamp(gem.level, 0, 100);
            gem.quality = std::clamp(gem.quality, 0, 100);
            if (!gem.support) ++actives;
            kept.push_back(std::move(gem));
        }
        g.gems = std::move(kept);
        if (g.mainActive < 0 || g.mainActive >= actives) g.mainActive = 0;
    }
}

void CleanItem(BuildItem& it) {
    if (static_cast<uint8_t>(it.rarity) > static_cast<uint8_t>(Rarity::Relic)) it.rarity = Rarity::Normal;
    it.name = Utf8Clamp(it.name, kMaxNameBytes);
    it.base = Utf8Clamp(it.base, kMaxNameBytes);
    it.quality = std::clamp(it.quality, 0, 100);
    it.sockets = Utf8Clamp(it.sockets, kMaxNameBytes);
    if (it.runes.size() > kMaxRunes) it.runes.resize(kMaxRunes);
    for (std::string& r : it.runes) r = Utf8Clamp(r, kMaxNameBytes);
    it.runes.erase(std::remove(it.runes.begin(), it.runes.end(), std::string()), it.runes.end());
    it.levelReq = std::clamp(it.levelReq, 0, 100);
    it.itemLevel = std::clamp(it.itemLevel, 0, 100);
    constexpr uint32_t kKnownTags = kModCrafted | kModRune | kModEnchant | kModDesecrated | kModFractured | kModMutated | kModCustom | kModImplicit;
    for (int list = 0; list < 2; ++list) {
        std::vector<ItemModLine>& mods = list == 0 ? it.implicits : it.explicits;
        if (mods.size() > kMaxModLines) mods.resize(kMaxModLines);
        std::vector<ItemModLine> kept;
        for (ItemModLine& m : mods) {
            m.text = Utf8Clamp(m.text, kMaxModBytes);
            if (m.text.empty()) continue;
            m.tags &= kKnownTags;
            if (list == 0) m.tags |= kModImplicit;
            else m.tags &= ~static_cast<uint32_t>(kModImplicit);
            kept.push_back(std::move(m));
        }
        mods = std::move(kept);
    }
    it.raw = Utf8Clamp(it.raw, kMaxRawItemBytes);
}

void CleanItemSet(BuildItemSet& set, size_t itemCount, const std::string& where, Warn& warn) {
    set.title = Utf8Clamp(set.title, kMaxTitleBytes);
    std::vector<BuildItemSlot> kept;
    for (BuildItemSlot& slot : set.slots) {
        slot.name = Utf8Clamp(slot.name, kMaxNameBytes);
        if (slot.name.empty()) continue;
        if (slot.itemIndex != -1 && IndexOr(slot.itemIndex, itemCount) < 0) {
            warn(where + ": the item of the slot " + slot.name + " points outside the items");
            slot.itemIndex = -1;
        }
        if (slot.itemIndex < 0 && GearSlotFromPobName(slot.name) == kNoGearSlot) continue;
        if (std::any_of(kept.begin(), kept.end(), [&](const BuildItemSlot& k) { return k.name == slot.name; })) continue;
        kept.push_back(std::move(slot));
    }
    set.slots = std::move(kept);
    Cap(set.slots, kMaxSetSlots, where + " slots", warn);
}

// Every cap and repair of BuildData (Types.h). Items first: the trees and sets refer to them by index.
void CleanData(BuildData& b, const std::string& where, Warn& warn) {
    b.className = Utf8Clamp(Trim(b.className), kMaxClassBytes);
    b.ascendName = Utf8Clamp(Trim(b.ascendName), kMaxClassBytes);
    if (b.ascendName == "None") b.ascendName.clear();
    if (b.level < 0 || b.level > 100) b.level = 0;
    Cap(b.items, kMaxItems, where + " items", warn);
    for (BuildItem& it : b.items) CleanItem(it);
    Cap(b.specs, kMaxSpecs, where + " trees", warn);
    for (size_t i = 0; i < b.specs.size(); ++i) CleanSpec(b.specs[i], b.items.size(), where + " tree " + std::to_string(i + 1), warn);
    Cap(b.skillSets, kMaxSkillSets, where + " skill sets", warn);
    for (size_t i = 0; i < b.skillSets.size(); ++i) CleanSkillSet(b.skillSets[i], where + " skill set " + std::to_string(i + 1), warn);
    Cap(b.itemSets, kMaxItemSets, where + " item sets", warn);
    for (size_t i = 0; i < b.itemSets.size(); ++i)
        CleanItemSet(b.itemSets[i], b.items.size(), where + " item set " + std::to_string(i + 1), warn);
    b.activeSpec = IndexOr(b.activeSpec, b.specs.size());
    b.activeSkillSet = IndexOr(b.activeSkillSet, b.skillSets.size());
    b.activeItemSet = IndexOr(b.activeItemSet, b.itemSets.size());
}

uint64_t SplitMix(uint64_t& state) {
    uint64_t z = (state += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

constexpr const char* kRarityNames[] = {"normal", "magic", "rare", "unique", "relic"};
constexpr const char* kSourceNames[] = {"gems", "item", "tree", "defaultAttack"};

// builds.json is written from the model itself: building a document of the JSON library first, and its text
// from that, takes several times as long, on the render thread. The text is the one the library's dump(2)
// gives: two spaces per level, the members of an object in the byte order of their keys (the unit tests
// compare the two).

// What the file holds of each type: Fields(value, f) calls f(key, member) for every member, in key order.
template <class F>
void Fields(const SpecSocket& s, F&& f) {
    f("itemIndex", s.itemIndex);
    f("nodeId", s.nodeId);
}

template <class F>
void Fields(const SpecNote& n, F&& f) {
    f("nodeId", n.nodeId);
    f("text", n.text);
}

template <class F>
void Fields(const SpecVariant& v, F&& f) {
    f("effectId", v.effectId);
    f("nodeId", v.nodeId);
}

// `variants` and `weaponSet3` only when the tree has any (BuildStore.h).
template <class F>
void Fields(const BuildSpec& s, F&& f) {
    f("ascendancyId", s.ascendancyId);
    f("attrDex", s.attrDex);
    f("attrInt", s.attrInt);
    f("attrStr", s.attrStr);
    f("classId", s.classId);
    f("nodes", s.nodes);
    f("notes", s.notes);
    f("sockets", s.sockets);
    f("title", s.title);
    f("treeVersion", s.treeVersion);
    if (!s.variants.empty()) f("variants", s.variants);
    f("weaponSet1", s.weaponSet1);
    f("weaponSet2", s.weaponSet2);
    if (!s.weaponSet3.empty()) f("weaponSet3", s.weaponSet3);
}

template <class F>
void Fields(const BuildGem& g, F&& f) {
    f("enabled", g.enabled);
    f("gemId", g.gemId);
    f("level", g.level);
    f("name", g.name);
    f("quality", g.quality);
    f("skillId", g.skillId);
    f("support", g.support);
    f("variantId", g.variantId);
}

template <class F>
void Fields(const BuildSkillGroup& g, F&& f) {
    f("enabled", g.enabled);
    f("gems", g.gems);
    f("label", g.label);
    f("mainActive", g.mainActive);
    f("source", std::string_view(kSourceNames[std::min(static_cast<size_t>(g.source), std::size(kSourceNames) - 1)]));
}

template <class F>
void Fields(const BuildSkillSet& s, F&& f) {
    f("groups", s.groups);
    f("title", s.title);
}

template <class F>
void Fields(const BuildItemSlot& s, F&& f) {
    f("itemIndex", s.itemIndex);
    f("name", s.name);
}

template <class F>
void Fields(const BuildItemSet& s, F&& f) {
    f("slots", s.slots);
    f("title", s.title);
    f("useSecondWeaponSet", s.useSecondWeaponSet);
}

template <class F>
void Fields(const ItemModLine& m, F&& f) {
    f("tags", m.tags);
    f("text", m.text);
}

template <class F>
void Fields(const BuildItem& it, F&& f) {
    f("base", it.base);
    f("corrupted", it.corrupted);
    f("explicits", it.explicits);
    f("implicits", it.implicits);
    f("itemLevel", it.itemLevel);
    f("levelReq", it.levelReq);
    f("name", it.name);
    f("quality", it.quality);
    f("rarity", std::string_view(kRarityNames[std::min(static_cast<size_t>(it.rarity), std::size(kRarityNames) - 1)]));
    f("raw", it.raw);
    f("runes", it.runes);
    f("sockets", it.sockets);
}

template <class F>
void Fields(const StoredBuild& b, F&& f) {
    f("activeItemSet", b.activeItemSet);
    f("activeSkillSet", b.activeSkillSet);
    f("activeSpec", b.activeSpec);
    f("ascendName", b.ascendName);
    f("className", b.className);
    f("id", b.id);
    f("importedAt", b.importedAt);
    f("itemSets", b.itemSets);
    f("items", b.items);
    f("level", b.level);
    f("name", b.name);
    f("selectedItemSet", b.selectedItemSet);
    f("selectedSkillSet", b.selectedSkillSet);
    f("selectedSpec", b.selectedSpec);
    f("skillSets", b.skillSets);
    f("source", b.source);
    f("specs", b.specs);
}

struct StoreFile {   // the whole file
    const std::vector<StoredBuild>& builds;
};

template <class F>
void Fields(const StoreFile& s, F&& f) {
    f("builds", s.builds);
    f("version", kStoreFileVersion);
}

struct AnyField {
    template <class T>
    void operator()(const char*, const T&) const {}
};
template <class T>
concept HasFields = requires(const T& v) { Fields(v, AnyField{}); };

template <class T>
inline constexpr bool kIsList = false;
template <class T>
inline constexpr bool kIsList<std::vector<T>> = true;

// Where the text goes: into a string, or nowhere, only its size counted (the size guard of an import).
struct TextOut {
    std::string& text;
    void Put(std::string_view s) { text.append(s); }
    void Spaces(size_t n) { text.append(n, ' '); }
};
struct CountOut {
    size_t bytes = 0;
    void Put(std::string_view s) { bytes += s.size(); }
    void Spaces(size_t n) { bytes += n; }
};

template <class Out>
void WriteString(Out& out, std::string_view s) {
    static constexpr char kHex[] = "0123456789abcdef";
    out.Put("\"");
    size_t from = 0;   // s[from, i) is written as it is
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c >= 0x20 && c < 0x80 && c != '"' && c != '\\') {
            ++i;
            continue;
        }
        char control[6] = {'\\', 'u', '0', '0', '0', '0'};
        std::string_view as;
        switch (c) {
        case '"': as = "\\\""; break;
        case '\\': as = "\\\\"; break;
        case '\b': as = "\\b"; break;
        case '\f': as = "\\f"; break;
        case '\n': as = "\\n"; break;
        case '\r': as = "\\r"; break;
        case '\t': as = "\\t"; break;
        default:
            if (c < 0x20) {
                control[4] = kHex[c >> 4];
                control[5] = kHex[c & 15];
                as = std::string_view(control, sizeof(control));
            } else if (const size_t len = Utf8SeqLen(s, i); len != 0) {
                i += len;
                continue;
            } else {
                as = "\xEF\xBF\xBD";   // U+FFFD: the file stays readable whatever a text holds
            }
        }
        out.Put(s.substr(from, i - from));
        out.Put(as);
        from = ++i;
    }
    out.Put(s.substr(from));
    out.Put("\"");
}

constexpr size_t kFileIndent = 2;

// `v` as JSON; `indent`: the spaces its first line starts with.
template <class Out, class T>
void WriteValue(Out& out, const T& v, size_t indent) {
    if constexpr (HasFields<T>) {
        std::string_view before = "{\n";
        Fields(v, [&](const char* key, const auto& member) {
            out.Put(before);
            out.Spaces(indent + kFileIndent);
            out.Put("\"");
            out.Put(key);
            out.Put("\": ");
            WriteValue(out, member, indent + kFileIndent);
            before = ",\n";
        });
        out.Put("\n");
        out.Spaces(indent);
        out.Put("}");
    } else if constexpr (kIsList<T>) {
        if (v.empty()) {
            out.Put("[]");
            return;
        }
        std::string_view before = "[\n";
        for (const auto& e : v) {
            out.Put(before);
            out.Spaces(indent + kFileIndent);
            WriteValue(out, e, indent + kFileIndent);
            before = ",\n";
        }
        out.Put("\n");
        out.Spaces(indent);
        out.Put("]");
    } else if constexpr (std::is_same_v<T, bool>) {
        out.Put(v ? "true" : "false");
    } else if constexpr (std::is_integral_v<T>) {
        char digits[24];
        const std::to_chars_result r = std::to_chars(digits, digits + sizeof(digits), v);
        out.Put(std::string_view(digits, static_cast<size_t>(r.ptr - digits)));
    } else {
        WriteString(out, v);
    }
}

template <class Out>
void WriteStore(Out& out, const std::vector<StoredBuild>& builds) {
    WriteValue(out, StoreFile{builds}, 0);
    out.Put("\n");
}

std::vector<ItemModLine> ModsFrom(const json& o, const char* key) {
    std::vector<ItemModLine> mods;
    Each(o, key, kMaxModLines, nullptr, [&](const json& m) {
        if (!m.is_object()) return;
        ItemModLine line;
        line.text = Str(m, "text", kMaxModBytes);
        line.tags = static_cast<uint32_t>(Int(m, "tags", 0, 0, 0xFFFFFFFFll));
        mods.push_back(std::move(line));
    });
    return mods;
}

// One build of builds.json, before the cleaner. A list is read up to its cap (a tree's lists up to twice
// theirs: the cleaner still merges duplicates), so a huge array costs nothing here; `over` counts what the
// build's own lists hold past the cap, for the warning.
StoredBuild BuildFrom(const json& o, const std::string& where, Warn& warn) {
    StoredBuild b;
    size_t over = 0;
    const auto overflow = [&](const char* what) {
        if (over) warn(where + ": " + std::to_string(over) + " " + what + " over the limit dropped");
        over = 0;
    };
    b.name = Trim(Str(o, "name", kMaxNameBytes));
    b.source = Str(o, "source", kMaxSourceBytes);
    b.importedAt = Int(o, "importedAt", 0, 0, 0x7FFFFFFFFFFFll);
    b.className = Str(o, "className", kMaxClassBytes);
    b.ascendName = Str(o, "ascendName", kMaxClassBytes);
    b.level = static_cast<int>(Int(o, "level", 0, 0, 100));
    b.activeSpec = static_cast<int>(Int(o, "activeSpec", -1, -1, INT_MAX));
    b.activeSkillSet = static_cast<int>(Int(o, "activeSkillSet", -1, -1, INT_MAX));
    b.activeItemSet = static_cast<int>(Int(o, "activeItemSet", -1, -1, INT_MAX));
    b.selectedSpec = static_cast<int>(Int(o, "selectedSpec", -1, -1, INT_MAX));
    b.selectedSkillSet = static_cast<int>(Int(o, "selectedSkillSet", -1, -1, INT_MAX));
    b.selectedItemSet = static_cast<int>(Int(o, "selectedItemSet", -1, -1, INT_MAX));

    Each(o, "items", kMaxItems, &over, [&](const json& io) {
        BuildItem it;
        if (io.is_object()) {
            const std::string r = Str(io, "rarity", 16);
            for (size_t k = 0; k < std::size(kRarityNames); ++k)
                if (r == kRarityNames[k]) it.rarity = static_cast<Rarity>(k);
            it.name = Str(io, "name", kMaxNameBytes);
            it.base = Str(io, "base", kMaxNameBytes);
            it.quality = static_cast<int>(Int(io, "quality", 0, 0, 100));
            it.sockets = Str(io, "sockets", kMaxNameBytes);
            Each(io, "runes", kMaxRunes, nullptr, [&](const json& r2) {
                if (r2.is_string()) it.runes.push_back(Utf8Clamp(r2.get_ref<const std::string&>(), kMaxNameBytes));
            });
            it.levelReq = static_cast<int>(Int(io, "levelReq", 0, 0, 100));
            it.itemLevel = static_cast<int>(Int(io, "itemLevel", 0, 0, 100));
            it.corrupted = Bool(io, "corrupted", false);
            it.implicits = ModsFrom(io, "implicits");
            it.explicits = ModsFrom(io, "explicits");
            it.raw = Str(io, "raw", kMaxRawItemBytes);
        }
        b.items.push_back(std::move(it));   // a damaged item keeps its place: sets refer to it by index
    });
    overflow("items");

    Each(o, "specs", kMaxSpecs, &over, [&](const json& so) {
        if (!so.is_object()) return;
        BuildSpec s;
        s.title = Str(so, "title", kMaxTitleBytes);
        s.treeVersion = Str(so, "treeVersion", kMaxVersionBytes);
        s.classId = static_cast<int>(Int(so, "classId", -1, -1, 255));
        s.ascendancyId = Str(so, "ascendancyId", 32);
        s.nodes = U16List(so, "nodes", kMaxNodes * 2);
        s.weaponSet1 = U16List(so, "weaponSet1", kMaxNodes * 2);
        s.weaponSet2 = U16List(so, "weaponSet2", kMaxNodes * 2);
        s.weaponSet3 = U16List(so, "weaponSet3", kMaxNodes * 2);   // absent when the tree names none
        s.attrStr = U16List(so, "attrStr", kMaxNodes * 2);
        s.attrDex = U16List(so, "attrDex", kMaxNodes * 2);
        s.attrInt = U16List(so, "attrInt", kMaxNodes * 2);
        Each(so, "sockets", kMaxSpecSockets * 2, nullptr, [&](const json& k) {
            const long long node = Int(k, "nodeId", -1, 0, 0xFFFF);
            if (node >= 0) s.sockets.push_back(SpecSocket{static_cast<uint16_t>(node), static_cast<int>(Int(k, "itemIndex", -1, -1, INT_MAX))});
        });
        Each(so, "notes", kMaxSpecNotes * 2, nullptr, [&](const json& n) {
            const long long node = Int(n, "nodeId", -1, 0, 0xFFFF);
            if (node >= 0) s.notes.push_back(SpecNote{static_cast<uint16_t>(node), Str(n, "text", kMaxNoteBytes)});
        });
        Each(so, "variants", kMaxSpecVariants * 2, nullptr, [&](const json& v) {   // absent when the build names none
            const long long node = Int(v, "nodeId", -1, 0, 0xFFFF);
            const long long effect = Int(v, "effectId", 0, 1, 0xFFFF);
            if (node >= 0 && effect > 0) s.variants.push_back(SpecVariant{static_cast<uint16_t>(node), static_cast<uint16_t>(effect)});
        });
        b.specs.push_back(std::move(s));
    });
    overflow("trees");

    Each(o, "skillSets", kMaxSkillSets, &over, [&](const json& setJ) {
        BuildSkillSet set;
        if (setJ.is_object()) {
            set.title = Str(setJ, "title", kMaxTitleBytes);
            Each(setJ, "groups", kMaxGroups, nullptr, [&](const json& gj) {
                if (!gj.is_object()) return;
                BuildSkillGroup g;
                g.label = Str(gj, "label", kMaxNameBytes);
                g.enabled = Bool(gj, "enabled", true);
                g.mainActive = static_cast<int>(Int(gj, "mainActive", 0, 0, INT_MAX));
                const std::string src = Str(gj, "source", 32);
                for (size_t k = 0; k < std::size(kSourceNames); ++k)
                    if (src == kSourceNames[k]) g.source = static_cast<GroupSource>(k);
                Each(gj, "gems", kMaxGems, nullptr, [&](const json& gem) {
                    if (!gem.is_object()) return;
                    BuildGem x;
                    x.name = Str(gem, "name", kMaxNameBytes);
                    x.gemId = Str(gem, "gemId", kMaxIdBytes);
                    x.skillId = Str(gem, "skillId", kMaxIdBytes);
                    x.variantId = Str(gem, "variantId", kMaxIdBytes);
                    x.level = static_cast<int>(Int(gem, "level", 0, 0, 100));
                    x.quality = static_cast<int>(Int(gem, "quality", 0, 0, 100));
                    x.enabled = Bool(gem, "enabled", true);
                    x.support = Bool(gem, "support", false);
                    g.gems.push_back(std::move(x));
                });
                set.groups.push_back(std::move(g));
            });
        }
        b.skillSets.push_back(std::move(set));   // keeps its place: the user's pin is an index
    });
    overflow("skill sets");

    Each(o, "itemSets", kMaxItemSets, &over, [&](const json& setJ) {
        BuildItemSet set;
        if (setJ.is_object()) {
            set.title = Str(setJ, "title", kMaxTitleBytes);
            set.useSecondWeaponSet = Bool(setJ, "useSecondWeaponSet", false);
            Each(setJ, "slots", kMaxSetSlots, nullptr, [&](const json& sj) {
                BuildItemSlot slot;
                slot.name = Str(sj, "name", kMaxNameBytes);
                slot.itemIndex = static_cast<int>(Int(sj, "itemIndex", -1, -1, INT_MAX));
                set.slots.push_back(std::move(slot));
            });
        }
        b.itemSets.push_back(std::move(set));
    });
    overflow("item sets");
    return b;
}

} // namespace

std::string Utf8Clamp(std::string_view text, size_t maxBytes) {
    try {
        std::string out;
        out.reserve(std::min(text.size(), maxBytes));
        size_t i = 0;
        while (i < text.size()) {
            const size_t len = Utf8SeqLen(text, i);
            if (len == 0) {   // an invalid byte: removed
                ++i;
                continue;
            }
            if (out.size() + len > maxBytes) break;
            out.append(text.data() + i, len);
            i += len;
        }
        return out;
    } catch (...) {
        return {};
    }
}

std::string Utf8Cut(std::string_view text, size_t maxChars) {
    try {
        size_t i = 0, chars = 0;
        while (i < text.size() && chars < maxChars) {
            const size_t len = Utf8SeqLen(text, i);
            i += len == 0 ? 1 : len;
            ++chars;
        }
        std::string out = Utf8Clamp(text.substr(0, i), i);
        if (i < text.size()) out += "...";
        return out;
    } catch (...) {
        return {};
    }
}

BuildStore::BuildStore() {
    m_rng = static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) ^
            static_cast<uint64_t>(std::chrono::system_clock::now().time_since_epoch().count()) ^ reinterpret_cast<uintptr_t>(this);
}

bool BuildStore::ValidId(std::string_view id) {
    if (id.size() != 9 || id[0] != 'b') return false;
    for (size_t i = 1; i < id.size(); ++i) {
        const char c = id[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    }
    return true;
}

std::string BuildStore::NewId() {
    static const char kHex[] = "0123456789abcdef";
    const auto make = [](uint32_t v) {
        std::string id = "b";
        for (int shift = 28; shift >= 0; shift -= 4) id.push_back(kHex[(v >> shift) & 0xFu]);
        return id;
    };
    for (int attempt = 0; attempt < 10000; ++attempt) {
        std::string id = make(static_cast<uint32_t>(SplitMix(m_rng) >> 32));
        if (!Find(id)) return id;
    }
    // Practically unreachable (at most kMaxBuilds ids in a space of 2^32): count upwards instead.
    for (uint32_t v = 0;; ++v) {
        std::string id = make(v);
        if (!Find(id)) return id;
    }
}

StoredBuild* BuildStore::Find(std::string_view id) {
    if (id.empty()) return nullptr;
    for (StoredBuild& b : builds)
        if (b.id == id) return &b;
    return nullptr;
}

const StoredBuild* BuildStore::Find(std::string_view id) const {
    if (id.empty()) return nullptr;
    for (const StoredBuild& b : builds)
        if (b.id == id) return &b;
    return nullptr;
}

const StoredBuild* BuildStore::FindSame(const BuildData& build) const noexcept {
    try {
        if (builds.empty() || build.specs.empty()) return nullptr;
        // What Add would keep of it: stored builds went through the same caps (on Add and on every
        // load), so only a cleaned copy can equal one of them.
        BuildData candidate = build;
        Warn silent;
        CleanData(candidate, std::string(), silent);
        for (const StoredBuild& b : builds) {
            // The cheap differences first: most builds of a list differ here.
            if (b.level != candidate.level || b.specs.size() != candidate.specs.size() ||
                b.items.size() != candidate.items.size() || b.className != candidate.className)
                continue;
            if (static_cast<const BuildData&>(b) == candidate) return &b;
        }
    } catch (...) {
        // Out of memory while copying: "not found" lets the import add the build.
    }
    return nullptr;
}

std::string BuildStore::DefaultName(const BuildData& build, const std::string& source) {
    try {
        std::string name = Trim(build.className);
        if (!name.empty()) {
            const std::string asc = Trim(build.ascendName);
            if (!asc.empty() && asc != "None") name += " " + asc;
            if (build.level > 0 && build.level <= 100) name += " L" + std::to_string(build.level);
            return Utf8Clamp(name, kMaxNameBytes);
        }
        const std::string src = Trim(source);
        return src.empty() ? std::string("Build") : Utf8Cut(src, 80);
    } catch (...) {
        return "Build";
    }
}

std::string BuildStore::Add(const BuildData& build, const std::string& source, int64_t importedAt, std::vector<std::string>* warnings,
                            const std::string& name) {
    Warn warn;
    warn.out = warnings;
    try {
        if (builds.size() >= kMaxBuilds) {
            warn("the build list is full (" + std::to_string(kMaxBuilds) + " builds): delete one first");
            return {};
        }
        if (build.specs.empty()) {
            warn("the build has no passive tree");
            return {};
        }
        StoredBuild b;
        static_cast<BuildData&>(b) = build;
        const std::string trimmed = Trim(name);
        b.id = NewId();
        b.source = Utf8Clamp(source, kMaxSourceBytes);
        b.name = trimmed.empty() ? DefaultName(build, b.source) : Utf8Clamp(trimmed, kMaxNameBytes);
        if (b.name.empty()) b.name = "Build";
        CleanData(b, b.name, warn);
        b.importedAt = importedAt > 0 ? importedAt : 0;
        b.selectedSpec = b.selectedSkillSet = b.selectedItemSet = -1;
        builds.push_back(std::move(b));
        warn.Finish();
        return builds.back().id;
    } catch (...) {
        warn("the build could not be stored (out of memory?)");
        return {};
    }
}

std::string BuildStore::AddWithinLimit(const BuildData& build, const std::string& source, int64_t importedAt,
                                       std::vector<std::string>* warnings, bool* tooLarge, size_t maxFileBytes,
                                       const std::string& name) {
    if (tooLarge) *tooLarge = false;
    std::string id;
    try {
        id = Add(build, source, importedAt, warnings, name);
        if (id.empty()) return {};
        if (FileBytes() <= maxFileBytes) return id;
        Remove(id);
        if (tooLarge) *tooLarge = true;
        if (warnings) warnings->push_back("builds.json would grow over " + std::to_string(maxFileBytes) + " bytes with this build: not added");
        return {};
    } catch (...) {
        if (!id.empty()) Remove(id);
        return {};
    }
}

size_t BuildStore::FileBytes() const noexcept {
    CountOut out;
    WriteStore(out, builds);
    return out.bytes;
}

std::string BuildStore::ToJsonText() const {
    try {
        std::string text;
        text.reserve(FileBytes());
        TextOut out{text};
        WriteStore(out, builds);
        return text;
    } catch (...) {
        return {};
    }
}

bool BuildStore::FromJsonText(std::string_view text, std::vector<std::string>* warnings) {
    StoreFileVerdict verdict = StoreFileVerdict::Accepted;
    return Parse(text, warnings, verdict);
}

bool BuildStore::Parse(std::string_view text, std::vector<std::string>* warnings, StoreFileVerdict& verdict) {
    builds.clear();
    m_idsRepaired = false;
    verdict = StoreFileVerdict::Accepted;
    Warn warn;
    warn.out = warnings;
    try {
        const json j = json::parse(text.begin(), text.end(), nullptr, false);
        if (j.is_discarded() || !j.is_object()) {
            verdict = StoreFileVerdict::Unusable;
            warn(std::string("builds.json is not ") + (j.is_discarded() ? "valid JSON" : "a JSON object") + ": no builds loaded");
            warn.Finish();
            return false;
        }
        if (const long long v = Int(j, "version", 1, LLONG_MIN, LLONG_MAX); v > kStoreFileVersion) {
            verdict = StoreFileVerdict::Newer;
            warn("builds.json has version " + std::to_string(v) + ", written by a newer Build Planner: no builds loaded");
            warn.Finish();
            return false;
        } else if (v != kStoreFileVersion) {
            warn("builds.json has version " + std::to_string(v) + "; read as version " + std::to_string(kStoreFileVersion));
        }
        const json* list = JFind(j, "builds");
        if (!list) return true;
        if (!list->is_array()) {
            verdict = StoreFileVerdict::Unusable;
            warn("builds.json: \"builds\" is not a list: no builds loaded");
            warn.Finish();
            return true;
        }
        size_t index = 0;
        for (const json& o : *list) {
            ++index;
            if (builds.size() >= kMaxBuilds) {
                warn("builds.json: " + std::to_string(list->size() - (index - 1)) + " builds over the limit of " + std::to_string(kMaxBuilds) +
                     " dropped");
                break;
            }
            const std::string where = "builds.json build " + std::to_string(index);
            if (!o.is_object()) {
                warn(where + " is not an object: dropped");
                continue;
            }
            StoredBuild b = BuildFrom(o, where, warn);
            if (b.specs.empty()) {
                warn(where + " has no passive tree: dropped");
                continue;
            }
            const int selSpec = b.selectedSpec, selSkill = b.selectedSkillSet, selItem = b.selectedItemSet;
            const int actSpec = b.activeSpec, actSkill = b.activeSkillSet, actItem = b.activeItemSet;
            CleanData(b, where, warn);
            b.selectedSpec = IndexOr(selSpec, b.specs.size());
            b.selectedSkillSet = IndexOr(selSkill, b.skillSets.size());
            b.selectedItemSet = IndexOr(selItem, b.itemSets.size());
            if (selSpec != b.selectedSpec || selSkill != b.selectedSkillSet || selItem != b.selectedItemSet || actSpec != b.activeSpec ||
                actSkill != b.activeSkillSet || actItem != b.activeItemSet)
                warn(where + ": a tree or set index outside its list was reset");
            const std::string id = Str(o, "id", 16);
            if (ValidId(id) && !Find(id)) {
                b.id = id;
            } else {
                b.id = NewId();
                m_idsRepaired = true;
                warn(where + ": " + (id.empty() ? std::string("no id") : "the id \"" + id + "\" is invalid or taken") + ", given " + b.id);
            }
            if (b.name.empty()) b.name = DefaultName(b, b.source);
            builds.push_back(std::move(b));
        }
        warn.Finish();
        return true;
    } catch (...) {
        // Out of memory in the middle of the list: an unusable file leaves the store empty (BuildStore.h), or
        // the next save would put the whole file aside and leave the part of it read so far in its place.
        builds.clear();
        m_idsRepaired = false;
        verdict = StoreFileVerdict::Unusable;
        try {
            warn("builds.json could not be read completely: no builds loaded");
            warn.Finish();
        } catch (...) {
        }
        return true;
    }
}

bool BuildStore::Remove(std::string_view id) {
    for (auto it = builds.begin(); it != builds.end(); ++it)
        if (it->id == id) {
            builds.erase(it);
            return true;
        }
    return false;
}

bool BuildStore::Rename(std::string_view id, std::string_view name) {
    StoredBuild* b = Find(id);
    if (!b) return false;
    try {
        std::string n = Trim(name);
        if (n.empty() || n.size() > kMaxNameBytes || Utf8Clamp(n, kMaxNameBytes) != n) return false;
        b->name = std::move(n);
        return true;
    } catch (...) {
        return false;
    }
}

void LoadBuildStore(const std::filesystem::path& file, BuildStore& store, std::vector<std::string>* warnings) {
    store.builds.clear();
    store.m_idsRepaired = false;
    store.m_fileVerdict = StoreFileVerdict::Accepted;
    const auto note = [&](const std::string& text) {
        if (!warnings) return;
        try {
            warnings->push_back(text);
        } catch (...) {
        }
    };
    // A file another program holds for a moment (a scanner, a backup or sync tool) is not a bad file:
    // wait for it before giving up, or the next save would put a good builds.json aside.
    const FileRead r = ReadFilePatient(file, kMaxReadFileBytes);
    if (r.status == FileStatus::Missing) return;
    StoreFileVerdict verdict = StoreFileVerdict::Unusable;
    store.m_fileVerdict = verdict;   // until the file was read: nothing on the way may let a save overwrite it
    if (r.Ok()) {
        store.Parse(r.bytes, warnings, verdict);
    } else {
        note("builds.json could not be read (" + r.error + "): no builds loaded");
    }
    store.m_fileVerdict = verdict;
    if (verdict == StoreFileVerdict::Accepted) return;
    try {
        std::filesystem::path aside = file;
        aside += verdict == StoreFileVerdict::Newer ? L".newer" : L".corrupt";
        note(PathUtf8(file) + " is kept: it is moved to " + PathUtf8(aside.filename()) +
             " in the same folder before the plugin saves its builds again");
    } catch (...) {
    }
}

bool SaveBuildStore(const std::filesystem::path& file, const BuildStore& store, std::string* error) {
    const std::string text = store.ToJsonText();
    if (text.empty()) {
        if (error) *error = "out of memory while writing builds.json";
        return false;
    }
    if (store.m_fileVerdict != StoreFileVerdict::Accepted) {
        // The file the load could not use goes aside first; without that, nothing is written.
        try {
            const bool newer = store.m_fileVerdict == StoreFileVerdict::Newer;
            std::filesystem::path aside = file;
            aside += newer ? L".newer" : L".corrupt";
            unsigned long code = 0;
            switch (MoveFileAside(file, aside, &code)) {
            case AsideResult::Failed:
                if (error)
                    *error = PathUtf8(file) + (newer ? " was written by a newer Build Planner" : " could not be read when the plugin started") +
                             " and could not be moved to " + PathUtf8(aside.filename()) + " (Windows error " + std::to_string(code) +
                             "), so it was not overwritten. Close any program that has it open, or move the file out of that folder "
                             "yourself, then import or change a build again to save.";
                return false;
            case AsideResult::Done: store.m_fileVerdict = StoreFileVerdict::Accepted; break;   // kept as `aside`, or nothing left to keep
            case AsideResult::Folder: break;   // WriteFileAtomic refuses it on its own and the verdict stays
            }
        } catch (...) {
            if (error) *error = "builds.json was not saved: the file the plugin could not read could not be moved aside";
            return false;
        }
    }
    return WriteFileAtomic(file, text, error);
}

} // namespace bp
