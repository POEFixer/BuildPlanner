// See BuildFileImport.h.
#include "BuildFileImport.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <knownfolders.h>
#include <shlobj.h>

#include <algorithm>
#include <map>
#include <new>
#include <set>
#include <unordered_map>

#include <nlohmann/json.hpp>

#include "BuildFile.h"
#include "BuildStore.h"   // Utf8Clamp
#include "GemData.h"
#include "JsonFile.h"
#include "Loadouts.h"   // ParseLevelRange
#include "Mobalytics.h"   // kMobalyticsHost
#include "PobItem.h"
#include "TreeData.h"

namespace bp {
namespace {

using json = nlohmann::json;

constexpr int kMaxLevel = 100;
constexpr size_t kMaxFileNesting = 32;            // the format needs 5
constexpr size_t kMaxFilePassives = 20000;        // entries: a file with level ranges lists a passive once per range
constexpr size_t kMaxFileSkills = 2000;
constexpr size_t kMaxFileSlots = 1000;
constexpr size_t kMaxFileGems = 128;              // of one skill, over all its level ranges (a stage keeps kMaxGems)
constexpr size_t kMaxTextBytes = 16u << 10;       // one additional_text
constexpr size_t kMaxPathTextBytes = 32u << 10;
constexpr std::string_view kReplacement = "\xEF\xBF\xBD";   // U+FFFD: what is left of a character a site cut in two

char LowerAscii(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }
bool IsDigit(char c) { return c >= '0' && c <= '9'; }
bool IsUpper(char c) { return c >= 'A' && c <= 'Z'; }
bool IsLower(char c) { return c >= 'a' && c <= 'z'; }

bool EqualsI(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (LowerAscii(a[i]) != LowerAscii(b[i])) return false;
    return true;
}

bool StartsWith(std::string_view s, std::string_view p) { return s.size() >= p.size() && s.substr(0, p.size()) == p; }

std::string_view Trim(std::string_view s) {
    const auto blank = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (!s.empty() && blank(s.front())) s.remove_prefix(1);
    while (!s.empty() && blank(s.back())) s.remove_suffix(1);
    return s;
}

const json* Member(const json& o, const char* key) {
    if (!o.is_object()) return nullptr;
    const auto it = o.find(key);
    return it == o.end() ? nullptr : &*it;
}

std::string Str(const json& o, const char* key, size_t cap = kMaxNameBytes) {
    const json* v = Member(o, key);
    return v && v->is_string() ? Utf8Clamp(std::string(Trim(v->get_ref<const std::string&>())), cap) : std::string();
}

// A whole number of 0..max; -1 when the member is absent or anything else.
int Number(const json& o, const char* key, int max) {
    const json* v = Member(o, key);
    if (!v || !v->is_number_integer()) return -1;
    const int64_t n = v->is_number_unsigned() && v->get<uint64_t>() > static_cast<uint64_t>(max) ? int64_t{-1} : v->get<int64_t>();
    return n >= 0 && n <= max ? static_cast<int>(n) : -1;
}

const json& List(const json& o, const char* key) {
    static const json kNone = json::array();
    const json* v = Member(o, key);
    return v && v->is_array() ? *v : kNone;
}

// An entry that may be a bare id or an object with an "id".
std::string IdOf(const json& entry) {
    if (entry.is_string()) return Utf8Clamp(std::string(Trim(entry.get_ref<const std::string&>())), kMaxNameBytes);
    return Str(entry, "id");
}

// Is `link` a page of this site?
bool OnSite(std::string_view link, std::string_view host) {
    for (const std::string_view scheme : {std::string_view("https://"), std::string_view("http://"), std::string_view("www.")})
        if (StartsWith(link, scheme)) link.remove_prefix(scheme.size());
    return StartsWith(link, host) && link.size() > host.size() && link[host.size()] == '/';
}

// ---- Level ranges ----

struct Levels {
    int lo = 0, hi = kMaxLevel;
    // Does one follow the other? "1 to 32" and "32 to 45" do.
    bool Before(const Levels& o) const { return hi < kMaxLevel && hi <= o.lo && lo < o.lo; }
    bool Apart(const Levels& o) const { return Before(o) || o.Before(*this); }
    // Is it part of the stage of the levels from..to (to 0: of a file that is one stage)? What is in use at the
    // stage's last level, but for what only starts there: "1 to 32" and "32 to 45" meet at 32.
    bool In(int from, int to) const { return to == 0 || (lo <= to && to <= hi && !(lo == to && from < to && hi > to)); }
};

// "level_interval": [from, to], [from] or from; anything else is the whole range.
Levels LevelsOf(const json& entry) {
    Levels r;
    const json* v = Member(entry, "level_interval");
    if (!v) return r;
    const auto read = [](const json& n, int& out) {
        if (n.is_number_unsigned()) out = static_cast<int>((std::min<uint64_t>)(n.get<uint64_t>(), kMaxLevel));
        else if (n.is_number_integer()) out = 0;   // negative
    };
    if (v->is_array()) {
        if (!v->empty()) read((*v)[0], r.lo);
        if (v->size() > 1) read((*v)[1], r.hi);
    } else {
        read(*v, r.lo);
    }
    if (r.lo > r.hi) std::swap(r.lo, r.hi);
    return r;
}

// ---- The markup of additional_text ----

// "<b>{text}", "<rgb(1, 2, 3)>{text}", nested: the text alone. A brace without a tag before it is text.
std::string StripMarkup(std::string_view s) {
    std::string out;
    std::vector<bool> open;   // per '{' seen: is it a tag's?
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '<') {
            const size_t end = s.find_first_of("<>{}", i + 1);
            if (end != std::string_view::npos && s[end] == '>' && end - i <= 32 && end + 1 < s.size() && s[end + 1] == '{') {
                open.push_back(true);
                i = end + 1;
                continue;
            }
        } else if (c == '{') {
            open.push_back(false);
        } else if (c == '}' && !open.empty()) {
            const bool tag = open.back();
            open.pop_back();
            if (tag) continue;
        }
        out.push_back(c);
    }
    return out;
}

std::vector<std::string> Lines(std::string_view text) {
    std::vector<std::string> out;
    size_t pos = 0;
    while (pos <= text.size()) {
        size_t nl = text.find('\n', pos);
        if (nl == std::string_view::npos) nl = text.size();
        out.emplace_back(Trim(text.substr(pos, nl - pos)));
        pos = nl + 1;
    }
    return out;
}

// The rarity of the colour a text starts with: what Path of Building and BuildFile.cpp write, and GGG's <unique>.
bool LeadingRarity(std::string_view text, Rarity& out) {
    std::string tag;
    for (const char c : Trim(text).substr(0, 40)) {
        if (c == ' ') continue;
        tag.push_back(c);
        if (c == '>') break;
    }
    if (tag == "<unique>" || tag == "<rgb(175,96,37)>") out = Rarity::Unique;
    else if (tag == "<rgb(255,255,119)>") out = Rarity::Rare;
    else if (tag == "<rgb(136,136,255)>") out = Rarity::Magic;
    else if (tag == "<rgb(200,200,200)>") out = Rarity::Normal;
    else return false;
    return true;
}

// ---- Items ----

// Does a line read like an item's base type ("Voltaic Staff", "Maji's Cap of Ire")? Words that start with a capital,
// but for short joining ones; letters, apostrophes and dashes only. "Any Belt" is the author's wish, not a base.
// This alone proves nothing ("Rare Prismatic Ring" passes): ask only where a base type stands (NamesBases).
bool ReadsLikeBase(std::string_view line) {
    static constexpr std::string_view kJoining[] = {"a", "and", "for", "from", "in", "of", "on", "the", "to", "with"};
    line = Trim(line);
    if (line.empty() || line.size() > 48 || StartsWith(line, "Any ") || line == "Stat Priority") return false;
    size_t words = 0, pos = 0;
    while (pos < line.size()) {
        size_t end = line.find(' ', pos);
        if (end == std::string_view::npos) end = line.size();
        const std::string_view word = line.substr(pos, end - pos);
        pos = end + 1;
        if (word.empty()) continue;
        for (const char c : word)
            if (!IsUpper(c) && !IsLower(c) && c != '\'' && c != '-') return false;
        const bool joining = words > 0 && std::find(std::begin(kJoining), std::end(kJoining), word) != std::end(kJoining);
        if (!joining && !IsUpper(word.front())) return false;
        ++words;
    }
    return words >= 1 && words <= 6;
}

// "Twin Bow (Dex Base)" -> "Twin Bow": Maxroll adds the attributes of a base type.
std::string WithoutAttributes(const std::string& line) {
    constexpr std::string_view kEnd = " Base)";
    const size_t open = line.rfind(" (");
    if (open == std::string::npos || open == 0 || line.size() < kEnd.size() || std::string_view(line).substr(line.size() - kEnd.size()) != kEnd) return line;
    return line.substr(0, open);
}

// "3. +46 to Spirit" -> "+46 to Spirit"; "" for a ruler ("-------").
std::string ModText(std::string_view line) {
    line = Trim(line);
    size_t digits = 0;
    while (digits < line.size() && digits < 3 && IsDigit(line[digits])) ++digits;
    if (digits > 0 && line.size() > digits + 1 && line[digits] == '.' && line[digits + 1] == ' ') line = Trim(line.substr(digits + 2));
    if (line.size() >= 3 && line.find_first_not_of("-=_") == std::string_view::npos) return {};
    return Utf8Clamp(std::string(line), kMaxModBytes);
}

// The sites whose way of writing a file is known.
bool OnKnownSite(std::string_view link) { return OnSite(link, kMobalyticsHost) || OnSite(link, "maxroll.gg"); }

// The first line of an item's text without colours is a base type only in the files of a site that writes it
// there. Some of their files have no link; then the text tells: on Mobalytics the mods follow as "1. ...", Maxroll
// has a bold "Stat Priority" list. Anybody else's first line is the author's words, and a wrong base would call the
// right item "another item".
bool NamesBases(const json& file, std::string_view link) {
    if (!link.empty()) return OnKnownSite(link);
    for (const json& s : List(file, "inventory_slots")) {
        const json* text = Member(s, "additional_text");
        if (!text || !text->is_string()) continue;
        const std::string_view t = text->get_ref<const std::string&>();
        if (t.find("<b>{<m>{Stat Priority}}") != std::string_view::npos) return true;
        if (const size_t nl = t.find('\n'); nl != std::string_view::npos && StartsWith(t.substr(nl + 1), "1. ")) return true;
    }
    return false;
}

// One slot's entry as an item; false when it says nothing. `namesBases`: NamesBases of its file.
bool ItemFrom(const json& entry, bool namesBases, BuildItem& out) {
    out = BuildItem{};
    const std::string unique = Str(entry, "unique_name"), raw = Str(entry, "additional_text", kMaxTextBytes);
    if (unique.empty() && raw.empty()) return false;
    const std::string text = StripMarkup(raw);
    if (unique.empty() && StartsWith(Trim(text), "Rarity:") && ParsePobItem(text, out)) return true;   // Path of Building's item text

    std::vector<std::string> lines = Lines(text);
    lines.erase(lines.begin(), std::find_if(lines.begin(), lines.end(), [](const std::string& l) { return !l.empty(); }));
    if (lines.empty() && unique.empty()) return false;
    // The header: the first line, or in a rarity's colour (Path of Building's texts) the two above the first empty
    // line, a name and a base type.
    Rarity rarity = Rarity::Normal;
    const bool coloured = LeadingRarity(raw, rarity);
    const auto blank = std::find_if(lines.begin(), lines.end(), [](const std::string& l) { return l.empty(); });
    size_t header = lines.empty() ? 0 : 1;
    if (coloured && blank != lines.end() && blank - lines.begin() == 2) header = 2;
    std::vector<std::string> head(lines.begin(), lines.begin() + static_cast<std::ptrdiff_t>(header));
    if (namesBases && !coloured && !head.empty())
        if (std::string base = WithoutAttributes(head.front()); ReadsLikeBase(base)) head.front() = std::move(base);
    size_t body = header;
    if (!unique.empty() || (coloured && rarity == Rarity::Unique)) {   // head is empty only with a unique_name
        out.rarity = Rarity::Unique;
        out.name = !unique.empty() ? unique : head.front();
        head.erase(std::remove_if(head.begin(), head.end(), [&out](const std::string& l) { return EqualsI(l, out.name); }), head.end());
        // What is left of the header is the base type, unless it is the first of the author's words.
        if (head.size() == 1 && (coloured || namesBases) && ReadsLikeBase(head.front())) out.base = head.front();
        else if (!head.empty()) body = header - head.size();
    } else if (head.size() == 2) {
        out.rarity = rarity;
        out.name = head[0];
        out.base = head[1];
    } else if (coloured || (namesBases && ReadsLikeBase(head.front()))) {
        out.rarity = rarity;
        out.base = head.front();
    } else {
        out.name = head.front();
    }
    out.name = Utf8Clamp(out.name, kMaxNameBytes);
    out.base = Utf8Clamp(out.base, kMaxNameBytes);
    for (size_t i = body; i < lines.size() && out.explicits.size() < kMaxModLines; ++i)
        if (std::string mod = ModText(lines[i]); !mod.empty()) out.explicits.push_back(ItemModLine{std::move(mod), 0});
    if (!coloured && out.rarity == Rarity::Normal && !out.base.empty() && !out.explicits.empty()) out.rarity = Rarity::Rare;
    return true;
}

// The GearSlot of an entry, kNoGearSlot when the plugin has none for it.
int SlotOf(const json& entry) {
    const std::string id = Str(entry, "inventory_id");
    const int x = (std::max)(0, Number(entry, "slot_x", 100));
    if (Number(entry, "slot_y", 100) > 0) return kNoGearSlot;
    const auto charm = [](int n) { return n >= 0 && n <= 2 ? static_cast<int>(GearSlot::Charm1) + n : kNoGearSlot; };
    if (id == "Charm1") return charm(x);
    if (id == "Trinket1") return charm(x >= 2 ? x - 2 : x);
    if (id == "Flask2") return static_cast<int>(GearSlot::Flask2);
    for (const GearSlotInfo& g : kGearSlots)
        if (id == g.inventoryId && x == g.cellX) return static_cast<int>(g.slot);
    return kNoGearSlot;
}

// ---- Gems ----

// "Metadata/Items/Gems/SkillGemShieldWall" -> "Shield Wall": a gem the table does not know.
std::string NameFromGemId(std::string_view id) {
    if (const size_t slash = id.rfind('/'); slash != std::string_view::npos) id = id.substr(slash + 1);
    for (const std::string_view prefix : {std::string_view("UniqueSkillGem"), std::string_view("SkillGem"), std::string_view("SupportGem")})
        if (id.size() > prefix.size() && StartsWith(id, prefix)) {
            id = id.substr(prefix.size());
            break;
        }
    std::string out;
    for (size_t i = 0; i < id.size(); ++i) {
        if (i > 0 && IsUpper(id[i]) && !IsUpper(id[i - 1])) out.push_back(' ');
        out.push_back(id[i]);
    }
    return Utf8Clamp(out, kMaxNameBytes);
}

BuildGem GemFrom(const std::string& id, const GemData* gems, size_t& unknown) {
    BuildGem g;
    if (const GemInfo* info = gems ? gems->Find(id) : nullptr) {
        g.name = info->name;
        g.gemId = info->gameId.empty() ? info->id : info->gameId;
        g.skillId = info->skillId;
        g.variantId = info->variantId;
        g.support = info->support;
    } else {
        g.name = NameFromGemId(id);
        g.gemId = id;
        g.support = IsSupportGem(gems, id, {}, {});
        ++unknown;
    }
    return g;
}

// "Level 18, 20% Quality" (Path of Building and BuildFile.cpp write it): false for any other text.
bool LevelFrom(std::string_view text, BuildGem& gem) {
    constexpr std::string_view kLevel = "Level ", kQuality = "% Quality";
    if (!StartsWith(text, kLevel)) return false;
    const auto number = [&text](size_t& i) {
        int n = 0;
        size_t digits = 0;
        for (; i < text.size() && IsDigit(text[i]) && digits < 3; ++i, ++digits) n = n * 10 + (text[i] - '0');
        return digits > 0 ? n : -1;
    };
    size_t i = kLevel.size();
    const int level = number(i);
    if (level < 1 || level > kMaxLevel) return false;
    if (i < text.size()) {
        if (text.substr(i, 2) != ", ") return false;
        i += 2;
        const int quality = number(i);
        if (quality < 0 || text.substr(i) != kQuality) return false;
        gem.quality = quality;
    }
    gem.level = level;
    return true;
}

// ---- One file ----

struct FilePassive {
    uint16_t node = 0;
    int set = 0;                 // 0 none, 1..3
    uint16_t pick = 0;           // the option of a choice passive, 0 none
    Attr attr = Attr::None;
    std::string note;
    Levels levels;
};
struct FileGem {
    BuildGem gem;
    Levels levels;
};
struct FileSkill {
    std::vector<FileGem> gems;   // [0] = the skill
    Levels levels;
};
struct FileItem {
    GearSlot slot = GearSlot::Count;
    BuildItem item;
    Levels levels;
};
struct FileBuild {
    std::string name, author, link, ascendancy, fileName;
    std::vector<FilePassive> passives;
    std::vector<FileSkill> skills;
    std::vector<FileItem> items;
    size_t unknownPassives = 0, unknownGems = 0, otherSlots = 0, skillTexts = 0;
};

struct TreeNames {
    std::unordered_map<std::string_view, uint32_t> byStringId;   // -> node index
    explicit TreeNames(const PassiveTree& tree) {
        byStringId.reserve(tree.nodes.size());
        for (size_t i = 0; i < tree.nodes.size(); ++i)
            if (!tree.nodes[i].stringId.empty()) byStringId.emplace(tree.nodes[i].stringId, static_cast<uint32_t>(i));
    }
};

// The one attribute the text names in English; None for none or several.
Attr AttrIn(std::string_view text) {
    static constexpr std::pair<std::string_view, Attr> kNames[] = {
        {"strength", Attr::Str}, {"dexterity", Attr::Dex}, {"intelligence", Attr::Int}};
    std::string lower;
    for (const char c : text) lower.push_back(LowerAscii(c));
    Attr found = Attr::None;
    for (const auto& [name, attr] : kNames) {
        if (lower.find(name) == std::string::npos) continue;
        if (found != Attr::None) return Attr::None;
        found = attr;
    }
    return found;
}

// Maxroll's "<rgb(200, 103, 110)>{Attribute} is recommended": the colour says which one (it writes "Dexterity +5" and
// "Intelligence +5" in the same green and blue).
Attr AttrByColour(std::string_view raw) {
    const size_t at = raw.find(">{Attribute} is recommended");
    const size_t from = at == std::string_view::npos ? at : raw.rfind('<', at);
    if (from == std::string_view::npos) return Attr::None;
    std::string colour;
    for (const char c : raw.substr(from + 1, at - from - 1))
        if (c != ' ') colour.push_back(c);
    return colour == "rgb(200,103,110)" ? Attr::Str : colour == "rgb(134,189,163)" ? Attr::Dex : colour == "rgb(162,207,251)" ? Attr::Int : Attr::None;
}

// What an entry says about the passive itself. Maxroll's text also has the order it would take ("Allocation Step
// #86") and the passive after this one ("Next node: Attribute (Intelligence +5)"); "Attribute is recommended" is
// AttrByColour's.
std::vector<std::string> PassiveLines(const json& entry) {
    constexpr std::string_view kSuffix = " is recommended";
    std::vector<std::string> out;
    for (std::string& line : Lines(StripMarkup(Str(entry, "additional_text", kMaxTextBytes)))) {
        if (line.empty() || StartsWith(line, "Allocation Step #") || line.find("Next node:") != std::string::npos || line == "Option:" ||
            line == "Attribute is recommended")
            continue;
        if (line.size() > kSuffix.size() && std::string_view(line).substr(line.size() - kSuffix.size()) == kSuffix) line.resize(line.size() - kSuffix.size());
        out.push_back(std::move(line));
    }
    return out;
}

// false: the tree data has no such passive.
bool PassiveFrom(const json& entry, const PassiveTree& tree, const TreeNames& names, FilePassive& out) {
    const std::string id = IdOf(entry);
    const Node* node = nullptr;
    if (const auto it = names.byStringId.find(id); it != names.byStringId.end()) {
        node = &tree.nodes[it->second];
    } else {
        // An option of a choice passive under its own Id: the passive it belongs to, with that option picked.
        for (const GameOption& o : tree.game.choiceOptions) {
            if (o.stringId != id) continue;
            for (const Node& n : tree.nodes)
                if (n.ChoiceById(o.id)) {
                    node = &n;
                    out.pick = o.id;
                    break;
                }
            break;
        }
    }
    if (!node || !node->Allocatable()) return false;
    out.node = node->id;
    out.levels = LevelsOf(entry);
    if (const int set = Number(entry, "weapon_set", 3); set > 0) out.set = set;
    if (const int pick = Number(entry, "variant_effect_id", 0xFFFF); pick > 0 && node->ChoiceById(static_cast<uint16_t>(pick)))
        out.pick = static_cast<uint16_t>(pick);
    if (node->Is(kNodeAttribute)) out.attr = AttrByColour(Str(entry, "additional_text", kMaxTextBytes));
    const std::vector<std::string> lines = PassiveLines(entry);
    std::string text;
    for (const std::string& line : lines) text += (text.empty() ? "" : "\n") + line;
    if (text.empty()) return true;
    if (const Attr named = node->Is(kNodeAttribute) ? AttrIn(text) : Attr::None; named != Attr::None) {
        out.attr = named;
        return true;
    }
    if (node->Is(kNodeVariantChoice)) {
        for (const std::string& line : lines)
            for (const VariantChoice& c : node->choices)
                if (!c.name.empty() && EqualsI(line, c.name)) {
                    if (out.pick == 0) out.pick = c.effectId;
                    return true;
                }
    }
    out.note = Utf8Clamp(text, kMaxNoteBytes);
    return true;
}

bool ParseFile(const BuildFileText& file, const GemData* gems, const PassiveTree& tree, const TreeNames& names, FileBuild& out, std::string& error) {
    if (file.json.size() > kMaxBuildFileBytes) {
        error = "it is larger than 4 MiB";
        return false;
    }
    if (!JsonNestingWithin(file.json, kMaxFileNesting)) {
        error = "it is nested too deeply";
        return false;
    }
    const json d = json::parse(file.json, nullptr, false);
    if (d.is_discarded() || !d.is_object()) {
        error = "it is damaged or incomplete (not valid JSON)";
        return false;
    }
    out.fileName = file.fileName;
    out.name = Str(d, "name");
    out.author = Str(d, "author");
    out.link = Str(d, "link", kMaxSourceBytes);
    out.ascendancy = Str(d, "ascendancy");
    for (const json& p : List(d, "passives")) {
        if (out.passives.size() >= kMaxFilePassives) break;
        FilePassive entry;
        if (PassiveFrom(p, tree, names, entry)) out.passives.push_back(std::move(entry));
        else ++out.unknownPassives;
    }
    for (const json& s : List(d, "skills")) {
        if (out.skills.size() >= kMaxFileSkills) break;
        const std::string id = IdOf(s);
        if (id.empty()) continue;
        FileSkill skill;
        skill.levels = LevelsOf(s);
        skill.gems.push_back(FileGem{GemFrom(id, gems, out.unknownGems), Levels{}});
        if (const std::string text(Trim(StripMarkup(Str(s, "additional_text", kMaxTextBytes)))); !text.empty() && !LevelFrom(text, skill.gems[0].gem))
            ++out.skillTexts;
        for (const json& u : List(s, "support_skills")) {
            if (skill.gems.size() >= kMaxFileGems) break;
            if (const std::string support = IdOf(u); !support.empty()) skill.gems.push_back(FileGem{GemFrom(support, gems, out.unknownGems), LevelsOf(u)});
        }
        out.skills.push_back(std::move(skill));
    }
    const bool namesBases = NamesBases(d, out.link);
    for (const json& s : List(d, "inventory_slots")) {
        if (out.items.size() >= kMaxFileSlots) break;
        FileItem item;
        if (!ItemFrom(s, namesBases, item.item)) continue;
        const int slot = SlotOf(s);
        if (slot == kNoGearSlot) {
            ++out.otherSlots;
            continue;
        }
        item.slot = static_cast<GearSlot>(slot);
        item.levels = LevelsOf(s);
        out.items.push_back(std::move(item));
    }
    return true;
}

// The last levels of the file's stages, ascending; empty: the file is one stage (see the header).
std::vector<int> StageEnds(const FileBuild& f) {
    bool split = false;
    for (const FilePassive& p : f.passives) split = split || p.levels.hi < kMaxLevel;
    for (const FileSkill& s : f.skills)
        for (const FileGem& g : s.gems) split = split || s.levels.hi < kMaxLevel || g.levels.hi < kMaxLevel;
    for (size_t i = 0; i < f.items.size() && !split; ++i)
        for (size_t k = i + 1; k < f.items.size() && !split; ++k)
            split = f.items[i].slot == f.items[k].slot && f.items[i].levels.Apart(f.items[k].levels);
    std::set<int> ends;
    if (!split) return {};
    for (const FilePassive& p : f.passives) ends.insert((std::max)(1, p.levels.hi));
    for (const FileSkill& s : f.skills) {
        ends.insert((std::max)(1, s.levels.hi));
        for (const FileGem& g : s.gems) ends.insert((std::max)(1, g.levels.hi));
    }
    for (const FileItem& i : f.items) ends.insert((std::max)(1, i.levels.hi));
    ends.insert(kMaxLevel);
    return {ends.begin(), ends.end()};
}

// ---- The names ----

// The names of a build and of its stages, one per file.
struct FileNames {
    std::string build;
    std::vector<std::string> stages;
};

// Without what a cut leaves at the end, and without braces: "{1}" in a title links sets to trees (Loadouts.h).
std::string CleanName(std::string_view s) {
    std::string out;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s.substr(i, kReplacement.size()) == kReplacement) {
            i += kReplacement.size() - 1;
            continue;
        }
        if (s[i] != '{' && s[i] != '}') out.push_back(s[i]);
    }
    std::string_view t = Trim(out);
    while (!t.empty() && (t.back() == '-' || t.back() == ' ')) t.remove_suffix(1);
    return std::string(t);
}

// Mobalytics writes "<variant> - <build>" (`mobalytics`: one of the files is from there), the other sites "<build> -
// <variant>". Only Mobalytics' way can be told from one name; of several other names the part they share is the
// build's. The answer does not depend on the order.
FileNames NamesOf(const std::vector<std::string>& names, bool mobalytics) {
    constexpr std::string_view kDash = " - ";
    FileNames n;
    const auto better = [&n](const std::string& name, bool longer) {
        if (name.empty()) return false;
        if (n.build.empty() || name.size() == n.build.size()) return n.build.empty() || name < n.build;
        return longer == (name.size() > n.build.size());
    };
    if (mobalytics) {
        for (const std::string& name : names) {
            const size_t at = name.find(kDash);
            const std::string stage = CleanName(std::string_view(name).substr(0, at));
            const std::string build = at == std::string::npos ? std::string() : CleanName(std::string_view(name).substr(at + kDash.size()));
            n.stages.push_back(build.empty() ? CleanName(name) : stage);
            if (better(build, true)) n.build = build;   // the site cuts the whole name: the shortest variant leaves the most of it
        }
    } else if (names.size() > 1) {
        size_t shared = names.front().size();
        for (const std::string& name : names) {
            size_t i = 0;
            while (i < shared && i < name.size() && name[i] == names.front()[i]) ++i;
            shared = i;
        }
        const size_t at = std::string_view(names.front()).substr(0, shared).rfind(kDash);
        const bool split = at != std::string_view::npos && at > 0 &&
                           std::all_of(names.begin(), names.end(), [at](const std::string& name) { return !CleanName(std::string_view(name).substr(at + 3)).empty(); });
        if (split) {
            n.build = CleanName(std::string_view(names.front()).substr(0, at));
            for (const std::string& name : names) n.stages.push_back(CleanName(std::string_view(name).substr(at + kDash.size())));
        }
    }
    if (n.stages.empty())
        for (const std::string& name : names) n.stages.push_back(CleanName(name));
    if (n.build.empty())
        for (const std::string& name : names)
            if (const std::string clean = CleanName(name); better(clean, false)) n.build = clean;
    return n;
}

// The level a stage's name says it starts at: "lvl 15-32" 15, "Act 3" about 32, "Leveling" 1, "Maps" and "Endgame"
// 100; 0 when it says nothing. The acts' levels are the usual ones of leveling guides, good enough for an order.
int StageStart(const std::string& stage) {
    int lo = 0, hi = 0;
    if (ParseLevelRange(stage, lo, hi)) return lo;
    static constexpr int kActs[] = {1, 14, 32, 41, 52, 60};
    static constexpr std::string_view kNumbers[] = {"one", "two", "three", "four", "five", "six"};
    std::vector<std::string> words(1);
    for (const char c : stage) {
        if (IsUpper(c) || IsLower(c) || IsDigit(c)) words.back().push_back(LowerAscii(c));
        else if (!words.back().empty()) words.emplace_back();
    }
    for (size_t i = 0; i < words.size(); ++i) {
        if (words[i] == "act" && i + 1 < words.size())
            for (size_t a = 0; a < std::size(kActs); ++a)
                if (words[i + 1] == std::to_string(a + 1) || words[i + 1] == kNumbers[a]) return kActs[a];
        if (words[i] == "maps" || words[i] == "mapping" || words[i] == "endgame") return kMaxLevel;
        if (words[i] == "leveling" || words[i] == "levelling" || words[i] == "campaign") return 1;
    }
    return 0;
}

// The order of the stages: by the number of passives; then those whose names say where they belong are put in that
// order among the places they have.
std::vector<size_t> StageOrder(const std::vector<size_t>& passives, const std::vector<std::string>& stages) {
    std::vector<size_t> order(passives.size());
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return passives[a] != passives[b] ? passives[a] < passives[b] : stages[a] < stages[b]; });
    std::vector<size_t> places, known;
    for (size_t i = 0; i < order.size(); ++i)
        if (StageStart(stages[order[i]]) > 0) {
            places.push_back(i);
            known.push_back(order[i]);
        }
    std::stable_sort(known.begin(), known.end(), [&](size_t a, size_t b) { return StageStart(stages[a]) < StageStart(stages[b]); });
    for (size_t i = 0; i < places.size(); ++i) order[places[i]] = known[i];
    return order;
}

// ---- The build ----

struct Who {
    std::string className, ascendName, ascendancyId;
    int classId = -1;
};

// By the file's "ascendancy", else by an ascendancy passive.
Who WhoOf(const FileBuild& f, const PassiveTree& tree, std::vector<std::string>& notes) {
    const ClassInfo* owner = nullptr;
    const AscendancyInfo* asc = f.ascendancy.empty() ? nullptr : tree.AscendancyById(f.ascendancy, &owner);
    for (size_t c = 0; c < tree.classes.size() && !asc && !f.ascendancy.empty(); ++c)
        for (const AscendancyInfo& a : tree.classes[c].ascendancies)
            if (EqualsI(a.name, f.ascendancy)) {
                asc = &a;
                owner = &tree.classes[c];
                break;
            }
    if (!asc && !f.ascendancy.empty()) notes.push_back("the ascendancy \"" + f.ascendancy + "\" is not in the passive tree data");
    for (size_t i = 0; i < f.passives.size() && !asc; ++i)
        if (const Node* n = tree.Find(f.passives[i].node); n && n->IsAscendancy()) asc = tree.AscendancyByNodesName(n->ascendancy, &owner);
    Who w;
    if (owner) {
        w.className = owner->name;
        w.classId = owner->integerId;
    }
    if (asc) {
        w.ascendName = asc->name;
        w.ascendancyId = asc->internalId;
    }
    return w;
}

struct Dropped {
    size_t nodes = 0, notes = 0, groups = 0, gems = 0, items = 0, stages = 0;
};

// What the file says for the levels from..to (to 0: everything) as the stage `title`; false when it has no passive
// there.
bool AddStage(const FileBuild& f, int from, int to, const std::string& title, const Who& who, const PassiveTree& tree, BuildData& b, Dropped& drop) {
    const auto inUse = [from, to](const Levels& l) { return l.In(from, to); };
    std::map<uint16_t, const FilePassive*> nodes;   // the entry that decides how the passive is taken
    std::map<uint16_t, std::string> notes;
    std::map<uint16_t, uint16_t> picks;
    std::map<uint16_t, Attr> attrs;
    for (const FilePassive& p : f.passives) {
        if (!inUse(p.levels)) continue;
        const FilePassive*& kept = nodes[p.node];
        if (!kept || p.set < kept->set) kept = &p;
        if (!p.note.empty()) notes.emplace(p.node, p.note);
        if (p.pick != 0) picks[p.node] = p.pick;
        if (p.attr != Attr::None) attrs[p.node] = p.attr;
    }
    if (nodes.empty()) return false;

    BuildSpec sp;
    sp.title = Utf8Clamp(title, kMaxTitleBytes);
    sp.treeVersion = tree.treeVersion;   // every id below is one of this tree
    sp.classId = who.classId;
    sp.ascendancyId = who.ascendancyId;
    for (const auto& [id, p] : nodes) {
        if (sp.nodes.size() >= kMaxNodes) {
            ++drop.nodes;
            continue;
        }
        sp.nodes.push_back(id);
        if (p->set == 1) sp.weaponSet1.push_back(id);
        else if (p->set == 2) sp.weaponSet2.push_back(id);
        else if (p->set == 3) sp.weaponSet3.push_back(id);
        if (const auto a = attrs.find(id); a != attrs.end())
            (a->second == Attr::Str ? sp.attrStr : a->second == Attr::Dex ? sp.attrDex : sp.attrInt).push_back(id);
        if (const auto v = picks.find(id); v != picks.end() && sp.variants.size() < kMaxSpecVariants) sp.variants.push_back(SpecVariant{id, v->second});
        if (const auto n = notes.find(id); n != notes.end()) {
            if (sp.notes.size() < kMaxSpecNotes) sp.notes.push_back(SpecNote{id, n->second});
            else ++drop.notes;
        }
    }

    BuildSkillSet skills;
    skills.title = sp.title;
    for (const FileSkill& s : f.skills) {
        if (!inUse(s.levels)) continue;
        if (skills.groups.size() >= kMaxGroups) {
            ++drop.groups;
            continue;
        }
        BuildSkillGroup g;
        for (size_t i = 0; i < s.gems.size(); ++i)
            if (i == 0 || inUse(s.gems[i].levels)) {
                if (g.gems.size() < kMaxGems) g.gems.push_back(s.gems[i].gem);
                else ++drop.gems;
            }
        skills.groups.push_back(std::move(g));
    }

    // One item per slot: of several, the one for the highest levels.
    std::map<GearSlot, const FileItem*> worn;
    for (const FileItem& i : f.items) {
        if (!inUse(i.levels)) continue;
        const FileItem*& kept = worn[i.slot];
        if (!kept || i.levels.lo >= kept->levels.lo) kept = &i;
    }
    BuildItemSet gear;
    gear.title = sp.title;
    for (const auto& [slot, entry] : worn) {
        const auto same = std::find(b.items.begin(), b.items.end(), entry->item);
        const int index = static_cast<int>(same - b.items.begin());
        if (same == b.items.end()) {
            if (b.items.size() >= kMaxItems) {
                ++drop.items;
                continue;
            }
            b.items.push_back(entry->item);
        }
        gear.slots.push_back(BuildItemSlot{InfoOf(slot).pobName, index});
    }
    b.specs.push_back(std::move(sp));
    b.skillSets.push_back(std::move(skills));
    b.itemSets.push_back(std::move(gear));
    return true;
}

bool Failed(ImportResult& r, ImportProblem p, std::string detail) {
    r.problem = p;
    r.detail = std::move(detail);
    r.build = BuildData{};
    return false;
}

size_t CountPassives(const FileBuild& f) {
    std::set<uint16_t> ids;
    for (const FilePassive& p : f.passives) ids.insert(p.node);
    return ids.size();
}

bool ImportImpl(const std::vector<BuildFileText>& texts, const GemData* gems, const PassiveTree* tree, const std::atomic<bool>* cancel, ImportResult& r) {
    if (!tree || tree->Empty()) return Failed(r, ImportProblem::BuildFileNoTree, "the passive tree data is not loaded");
    const TreeNames nodes(*tree);
    std::vector<FileBuild> files;
    std::set<std::string_view> seen;
    for (const BuildFileText& t : texts) {
        if (cancel && cancel->load()) return Failed(r, ImportProblem::Cancelled, "cancelled");
        if (!seen.insert(t.json).second) continue;   // the same file twice (in Downloads and in the game's folder)
        FileBuild f;
        std::string error;
        if (!ParseFile(t, gems, *tree, nodes, f, error))
            return Failed(r, ImportProblem::BuildFileParse, (t.fileName.empty() ? std::string() : t.fileName + ": ") + error);
        if (f.name.empty()) f.name = f.fileName;
        files.push_back(std::move(f));
    }

    std::vector<std::string> names;
    std::vector<size_t> passives;
    for (const FileBuild& f : files) {
        names.push_back(f.name);
        passives.push_back(CountPassives(f));
    }
    const bool mobalytics = std::any_of(files.begin(), files.end(), [](const FileBuild& f) { return OnSite(f.link, kMobalyticsHost); });
    const FileNames named = NamesOf(names, mobalytics);
    std::vector<std::string> notes;
    BuildData b;
    Dropped drop;
    std::set<std::string> titles;   // equal titles would link one file's skills to another's tree (Loadouts.h)
    size_t unknownGems = 0, otherSlots = 0, skillTexts = 0;
    for (const size_t at : StageOrder(passives, named.stages)) {
        const FileBuild& f = files[at];
        const std::string& name = named.stages[at];
        const Who who = WhoOf(f, *tree, notes);
        if (!who.className.empty()) {   // the build's own: the last stage's
            b.className = who.className;
            b.ascendName = who.ascendName;
        }
        r.unknownPassives += f.unknownPassives;
        unknownGems += f.unknownGems;
        otherSlots += f.otherSlots;
        skillTexts += f.skillTexts;
        const std::vector<int> ends = StageEnds(f);
        int from = 1;
        for (size_t i = 0; i < (std::max<size_t>)(1, ends.size()); ++i) {
            const int to = ends.empty() ? 0 : ends[i];
            std::string stage = ends.empty() ? name : "Level " + std::to_string(from) + "-" + std::to_string(to);
            if (!ends.empty() && files.size() > 1 && !name.empty()) stage = name + " - " + stage;
            const int first = from;
            from = to + 1;
            if (b.specs.size() >= kMaxSpecs) {
                ++drop.stages;
                continue;
            }
            std::string unique = stage;
            for (int k = 2; titles.count(unique) != 0; ++k) unique = stage + " (" + std::to_string(k) + ")";
            if (AddStage(f, first, to, unique, who, *tree, b, drop)) titles.insert(unique);
            else notes.push_back("\"" + unique + "\" has no passives and was left out");
        }
    }
    if (b.specs.empty())
        return Failed(r, ImportProblem::BuildFileEmpty,
                      r.unknownPassives > 0 ? "none of its passives is in the current passive tree, it was made for another game version" : "it has no passives");

    const auto warn = [&notes](size_t n, const char* text) {
        if (n > 0) notes.push_back(std::to_string(n) + " " + text);
    };
    warn(r.unknownPassives, "passives that are not in the passive tree data left out");
    warn(unknownGems, "gems the gem table does not know kept by name only");
    warn(otherSlots, "items in slots the plugin gives no hints for left out");
    warn(skillTexts, "texts of skills left out");
    warn(drop.nodes, "passives over the limit of a tree left out");
    warn(drop.notes, "notes over the limit of a tree left out");
    warn(drop.groups, "skills over the limit of a set left out");
    warn(drop.gems, "gems over the limit of a skill left out");
    warn(drop.items, "items over the limit left out");
    warn(drop.stages, "stages over the limit left out");
    for (std::string& n : notes) r.warnings.push_back(std::move(n));
    r.name = Utf8Clamp(named.build, kMaxNameBytes);
    const FileBuild& first = files.front();
    const bool web = StartsWith(first.link, "https://") || StartsWith(first.link, "http://");
    r.source = web ? first.link : !first.fileName.empty() ? Utf8Clamp(first.fileName, kMaxSourceBytes) : std::string("Build file");
    r.build = std::move(b);
    return true;
}

// ---- Paths and folders ----

bool Widen(std::string_view s, std::wstring& out) {
    out.clear();
    if (s.empty() || s.size() > kMaxPathTextBytes) return false;
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return false;
    out.resize(static_cast<size_t>(n));
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), static_cast<int>(s.size()), out.data(), n) == n;
}

bool HasBuildExtension(std::string_view name) {
    return name.size() > kBuildFileExt.size() && EqualsI(name.substr(name.size() - kBuildFileExt.size()), kBuildFileExt);
}

// A full path of a .build file on a drive: a network path could hold the job thread for long.
bool PathFrom(std::string_view text, std::filesystem::path& out) {
    text = Trim(text);
    if (text.size() < 4 || !(IsUpper(text[0]) || IsLower(text[0])) || text[1] != ':' || (text[2] != '\\' && text[2] != '/') || !HasBuildExtension(text))
        return false;
    for (size_t i = 0; i < text.size(); ++i)
        if (static_cast<unsigned char>(text[i]) < 0x20 || std::string_view("<>\"|?*").find(text[i]) != std::string_view::npos || (i != 1 && text[i] == ':'))
            return false;
    std::wstring wide;
    if (!Widen(text, wide)) return false;
    out = std::filesystem::path(wide);
    return true;
}

int64_t UnixSeconds(const FILETIME& t) {
    const uint64_t ticks = (static_cast<uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime;
    return static_cast<int64_t>(ticks / 10000000u) - 11644473600;
}

void ReadEntry(BuildFileEntry& e) {
    const FileRead f = ReadFileCapped(e.path, kMaxBuildFileBytes);
    e.read = f.Ok() || f.status == FileStatus::TooLarge;   // else another program holds it: tried again at the next look
    if (!f.Ok() || !JsonNestingWithin(f.bytes, kMaxFileNesting)) return;
    const json d = json::parse(f.bytes, nullptr, false);
    if (d.is_discarded() || !d.is_object()) return;
    e.name = Str(d, "name");
    e.author = Str(d, "author");
    e.link = Str(d, "link", kMaxSourceBytes);
    e.ascendancy = Str(d, "ascendancy");
    e.usable = !List(d, "passives").empty() && e.author != kBuildFileAuthor;
}

} // namespace

bool LooksLikeBuildFile(std::string_view text) {
    text = Trim(text);
    return !text.empty() && text.front() == '{';
}

std::vector<std::filesystem::path> BuildFilePaths(std::string_view text) {
    std::vector<std::filesystem::path> out;
    try {
        text = Trim(text);
        if (text.empty() || text.size() > kMaxPathTextBytes) return {};
        while (!text.empty()) {
            std::string_view one;
            if (text.front() == '"') {
                const size_t end = text.find('"', 1);
                if (end == std::string_view::npos) return {};
                one = text.substr(1, end - 1);
                text = Trim(text.substr(end + 1));
            } else {
                const size_t end = (std::min)(text.find('\n'), text.size());
                one = text.substr(0, end);
                text = Trim(text.substr(end));
            }
            std::filesystem::path path;
            if (!PathFrom(one, path)) return {};
            if (std::find(out.begin(), out.end(), path) == out.end()) out.push_back(std::move(path));
            if (out.size() > kMaxBuildFilesAtOnce) return {};
        }
        return out;
    } catch (...) {
        return {};
    }
}

bool ImportBuildFiles(const std::vector<BuildFileText>& files, const GemData* gems, const PassiveTree* tree, ImportResult& r,
                      const std::atomic<bool>* cancel) {
    try {
        if (files.empty()) return Failed(r, ImportProblem::BuildFileParse, "there is no file");
        return ImportImpl(files, gems, tree, cancel, r);
    } catch (const std::bad_alloc&) {
        return Failed(r, ImportProblem::BuildFileParse, "out of memory");
    } catch (...) {
        return Failed(r, ImportProblem::BuildFileParse, "the file could not be read");
    }
}

bool ImportBuildFilePaths(const std::vector<std::filesystem::path>& files, const GemData* gems, const PassiveTree* tree, ImportResult& r,
                          const std::atomic<bool>* cancel) {
    try {
        std::vector<BuildFileText> texts;
        for (const std::filesystem::path& path : files) {
            if (cancel && cancel->load()) return Failed(r, ImportProblem::Cancelled, "cancelled");
            FileRead f = ReadFileCapped(path, kMaxBuildFileBytes);
            const std::string name = PathUtf8(path.filename());
            if (!f.Ok()) {
                const std::string why = f.status == FileStatus::Missing ? "the file is not there any more"
                                        : f.status == FileStatus::TooLarge ? "the file is larger than 4 MiB" : f.error;
                return Failed(r, ImportProblem::BuildFileRead, name + ": " + why);
            }
            texts.push_back(BuildFileText{name, std::move(f.bytes)});
        }
        return ImportBuildFiles(texts, gems, tree, r, cancel);
    } catch (...) {
        return Failed(r, ImportProblem::BuildFileRead, "the files could not be read");
    }
}

std::vector<std::filesystem::path> BuildFileFolders() {
    std::vector<std::filesystem::path> out;
    try {
        PWSTR downloads = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, KF_FLAG_DEFAULT, nullptr, &downloads)) && downloads && downloads[0] != L'\0')
            out.emplace_back(downloads);
        if (downloads) CoTaskMemFree(downloads);
        if (std::filesystem::path game = BuildPlannerFolder(); !game.empty()) out.push_back(std::move(game));
    } catch (...) {
    }
    return out;
}

std::vector<BuildFileEntry> ScanBuildFiles(const std::vector<std::filesystem::path>& folders, const std::vector<BuildFileEntry>& known,
                                           const std::atomic<bool>* cancel) {
    std::vector<BuildFileEntry> out;
    try {
        for (const std::filesystem::path& folder : folders) {
            // A folder on a network share could hold the job thread for long, and PathFrom refuses its files.
            if (folder.native().size() < 3 || folder.native()[1] != L':') continue;
            WIN32_FIND_DATAW d{};
            const HANDLE h = FindFirstFileExW((folder / L"*.build").c_str(), FindExInfoBasic, &d, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
            if (h == INVALID_HANDLE_VALUE) continue;
            const struct Close {
                HANDLE h;
                ~Close() { FindClose(h); }
            } close{h};
            do {
                if ((d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
                BuildFileEntry e;
                e.path = folder / d.cFileName;
                if (!HasBuildExtension(PathUtf8(e.path.filename()))) continue;   // the pattern also matches a short name
                e.size = (static_cast<uint64_t>(d.nFileSizeHigh) << 32) | d.nFileSizeLow;
                e.time = UnixSeconds(d.ftLastWriteTime);
                out.push_back(std::move(e));
            } while (FindNextFileW(h, &d));
        }
        std::stable_sort(out.begin(), out.end(), [](const BuildFileEntry& a, const BuildFileEntry& b) { return a.time > b.time; });
        if (out.size() > kMaxFoundBuildFiles) out.resize(kMaxFoundBuildFiles);
        for (BuildFileEntry& e : out) {
            if (cancel && cancel->load()) break;
            const auto same = std::find_if(known.begin(), known.end(), [&e](const BuildFileEntry& k) { return k.read && k.path == e.path && k.size == e.size && k.time == e.time; });
            if (same != known.end()) e = *same;
            else ReadEntry(e);
        }
    } catch (...) {
        out.clear();
    }
    return out;
}

std::vector<FoundBuild> GroupBuildFiles(const std::vector<BuildFileEntry>& files) {
    std::vector<FoundBuild> out;
    try {
        struct Group {
            std::string link, author, ascendancy;
            std::vector<const BuildFileEntry*> files;
        };
        std::vector<Group> groups;
        for (const BuildFileEntry& e : files) {
            if (!e.usable) continue;
            const auto g = std::find_if(groups.begin(), groups.end(), [&e](const Group& x) {
                if (x.link != e.link || x.author != e.author) return false;
                // Only a page of these sites is one build: others put one address into every file.
                if (!OnKnownSite(e.link)) return x.files.front()->name == e.name && x.files.front()->size == e.size;
                return x.ascendancy == e.ascendancy || x.ascendancy.empty() || e.ascendancy.empty();
            });
            if (g == groups.end()) {
                groups.push_back(Group{e.link, e.author, e.ascendancy, {&e}});
                continue;
            }
            if (g->ascendancy.empty()) g->ascendancy = e.ascendancy;
            // The same name: a copy, or the file before its author changed the build. The newest counts. A name of
            // Mobalytics without " - " was cut inside the variant: two variants may share it.
            const bool whole = !OnSite(e.link, kMobalyticsHost) || e.name.find(" - ") != std::string::npos;
            const bool copy = std::any_of(g->files.begin(), g->files.end(),
                                          [&e, whole](const BuildFileEntry* x) { return x->name == e.name && (whole || x->size == e.size); });
            if (!copy && g->files.size() < kMaxBuildFilesAtOnce) g->files.push_back(&e);
        }
        for (const Group& g : groups) {
            FoundBuild b;
            b.author = g.author;
            b.time = g.files.front()->time;
            std::vector<std::string> names;
            for (const BuildFileEntry* e : g.files) {
                b.files.push_back(e->path);
                names.push_back(e->name);
            }
            b.name = names.size() == 1 ? CleanName(names.front()) : NamesOf(names, OnSite(g.link, kMobalyticsHost)).build;
            if (b.name.empty()) b.name = PathUtf8(b.files.front().stem());
            out.push_back(std::move(b));
        }
    } catch (...) {
        out.clear();
    }
    return out;
}

std::string BuildFilePathsText(const std::vector<std::filesystem::path>& files) {
    std::string out;
    for (const std::filesystem::path& f : files) out += (out.empty() ? "\"" : "\n\"") + PathUtf8(f) + "\"";
    return out;
}

} // namespace bp
