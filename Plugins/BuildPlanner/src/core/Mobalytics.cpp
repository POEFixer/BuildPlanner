// BuildPlanner - Mobalytics build links
// Mobalytics.cpp - see Mobalytics.h. Everything here treats the answers as untrusted: every size is
// bounded (the download cap, a nesting cap checked before the JSON parser runs, the build model's
// kMax* caps), a value of an unexpected type counts as absent, and no exception leaves the module.
#include "Mobalytics.h"

#include <algorithm>
#include <iterator>
#include <map>
#include <memory>
#include <new>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include "BuildStore.h"   // Utf8Clamp
#include "GemData.h"
#include "TreeData.h"

namespace bp {
namespace {

using json = nlohmann::json;

// The fields of a build document the import reads. GraphQL answers every field it is asked for (null
// or not): a field asked here that the answer lacks means the answer is not of this query.
constexpr char kDocumentSelection[] =
    R"(error data { tags { data { groupSlug slug name } } content: contentV2 { __typename ... on NgfDocumentCmWidgetContentVariantsV1 { data { childrenVariants { id title } } } } data { buildVariants { values { id passiveTree { mainTree { selectedSlugs } set1Tree { selectedSlugs } set2Tree { selectedSlugs } ascendancyTree { selectedSlugs } attributeNodes { attribute nodeSlug } choiceNodes { nodeSlug optionSlug } jewels { isUnique jewelSlug nodeSlug prefixSlugs suffixSlugs } } skillGems { gems { activeSkill { gemSlug name level } weaponSet grantedByWeaponSet subSkills { gemSlug gemType } } } equipment { amulet { commonItem { isUnique name explicitDescriptions { description } } anointment { slug } } belt { commonItem { isUnique name explicitDescriptions { description } } } body { commonItem { isUnique name explicitDescriptions { description } } runes { slug } } boots { commonItem { isUnique name explicitDescriptions { description } } runes { slug } } flask1 { commonItem { isUnique name explicitDescriptions { description } } } flask2 { commonItem { isUnique name explicitDescriptions { description } } } charm1 { commonItem { isUnique name explicitDescriptions { description } } } charm2 { commonItem { isUnique name explicitDescriptions { description } } } charm3 { commonItem { isUnique name explicitDescriptions { description } } } gloves { commonItem { isUnique name explicitDescriptions { description } } runes { slug } } helmet { commonItem { isUnique name explicitDescriptions { description } } runes { slug } } leftRing { commonItem { isUnique name explicitDescriptions { description } } } rightRing { commonItem { isUnique name explicitDescriptions { description } } } extraRing { commonItem { isUnique name explicitDescriptions { description } } } mainHand { set1 { commonItem { isUnique name explicitDescriptions { description } } runes { slug } } set2 { commonItem { isUnique name explicitDescriptions { description } } runes { slug } } } offHand { set1 { commonItem { isUnique name explicitDescriptions { description } } runes { slug } } set2 { commonItem { isUnique name explicitDescriptions { description } } runes { slug } } } } } } } })";

constexpr char kGemListQuery[] =
    R"(query G($f: Poe2GemsFilter) { poe2 { staticData { poe2Gems(filter: $f) { data { slug urlSlug isSupport name } } } } })";

constexpr char kVariantsBlock[] = "NgfDocumentCmWidgetContentVariantsV1";
constexpr size_t kMaxGemListRows = 20000;
constexpr size_t kMaxSlugBytes = 256;      // a slug inside an answer (gem, rune, jewel, node)
constexpr size_t kMaxVariants = 256;       // read from one document (kMaxSpecs are kept)

// The document query of a link kind: the operation's field and its input type.
struct DocumentQuery {
    InputKind kind;
    const char* field;
    const char* inputType;
};
constexpr DocumentQuery kDocumentQueries[] = {
    {InputKind::MobalyticsFeatured, "userGeneratedDocumentBySlug", "Poe2UserGeneratedDocumentInputBySlug"},
    {InputKind::MobalyticsById, "userGeneratedDocumentById", "Poe2UserGeneratedDocumentInputById"},
    {InputKind::MobalyticsBySlug, "userGeneratedDocumentBySlugifiedNameV2", "NgfUserGeneratedDocumentInputBySlugifiedNameV2"},
};

const DocumentQuery* QueryOf(InputKind kind) {
    for (const DocumentQuery& q : kDocumentQueries)
        if (q.kind == kind) return &q;
    return nullptr;
}

// Mobalytics' equipment keys -> Path of Building's slot names (Types.h kGearSlots), in kGearSlots order.
// `set` is the weapon set key under mainHand / offHand ("" for the other slots).
struct SlotKey {
    const char* key;
    const char* set;
    const char* pobName;
};
constexpr SlotKey kSlots[] = {
    {"mainHand", "set1", "Weapon 1"},     {"offHand", "set1", "Weapon 2"},   {"mainHand", "set2", "Weapon 1 Swap"},
    {"offHand", "set2", "Weapon 2 Swap"}, {"helmet", "", "Helmet"},           {"body", "", "Body Armour"},
    {"gloves", "", "Gloves"},             {"boots", "", "Boots"},             {"belt", "", "Belt"},
    {"amulet", "", "Amulet"},             {"leftRing", "", "Ring 1"},         {"rightRing", "", "Ring 2"},
    {"extraRing", "", "Ring 3"},          {"flask1", "", "Flask 1"},          {"flask2", "", "Flask 2"},
    {"charm1", "", "Charm 1"},            {"charm2", "", "Charm 2"},          {"charm3", "", "Charm 3"},
};

char LowerAscii(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

bool EqualsI(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (LowerAscii(a[i]) != LowerAscii(b[i])) return false;
    return true;
}

std::string_view Trim(std::string_view s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

// Untrusted text quoted in a log line: printable ASCII, at most `max` characters.
std::string Clip(std::string_view s, size_t max = 40) {
    std::string out;
    for (size_t i = 0; i < s.size() && i < max; ++i) out.push_back((s[i] >= 0x20 && s[i] <= 0x7E) ? s[i] : '?');
    if (s.size() > max) out += "...";
    return out;
}

// ---- reading the answer -----------------------------------------------------------------------------

// The member `key` of an object (any type, null included); nullptr when `o` is no object or lacks it.
const json* Member(const json* o, const char* key) {
    if (!o || !o->is_object()) return nullptr;
    const auto it = o->find(key);
    return it == o->end() ? nullptr : &*it;
}

// The member when it is a string (else ""), capped.
std::string Str(const json* o, const char* key, size_t cap = kMaxNameBytes) {
    const json* v = Member(o, key);
    if (!v || !v->is_string()) return {};
    return Utf8Clamp(std::string(Trim(v->get_ref<const std::string&>())), cap);
}

// The member when it is an array, else nullptr (null and absent alike).
const json* Arr(const json* o, const char* key) {
    const json* v = Member(o, key);
    return (v && v->is_array()) ? v : nullptr;
}

bool Truthy(const json* v) {
    if (!v || v->is_null()) return false;
    if (v->is_boolean()) return v->get<bool>();
    if (v->is_string()) return !v->get_ref<const std::string&>().empty();
    return true;
}

// Is the nesting of a JSON text within `maxDepth` (brackets outside strings)? Checked before the parser.
bool NestingWithin(std::string_view s, size_t maxDepth) {
    size_t depth = 0;
    bool inString = false, escaped = false;
    for (const char c : s) {
        if (inString) {
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') inString = false;
            continue;
        }
        if (c == '"') {
            inString = true;
        } else if (c == '{' || c == '[') {
            if (++depth > maxDepth) return false;
        } else if (c == '}' || c == ']') {
            if (depth > 0) --depth;
        }
    }
    return true;
}

// Markup where JSON belongs (a browser check's page, an error page): JSON never starts with '<'.
bool LooksLikeHtml(std::string_view body) {
    const std::string_view head = Trim(body.substr(0, 512));
    return !head.empty() && head[0] == '<';
}

// "node-26725" -> 26725; false when it is not that form.
bool NodeFromSlug(std::string_view slug, uint16_t& id) {
    constexpr std::string_view kPrefix = "node-";
    if (slug.size() <= kPrefix.size() || slug.size() > kPrefix.size() + 5 || slug.substr(0, kPrefix.size()) != kPrefix) return false;
    uint32_t v = 0;
    for (const char c : slug.substr(kPrefix.size())) {
        if (c < '0' || c > '9') return false;
        v = v * 10 + static_cast<uint32_t>(c - '0');
    }
    if (v > 0xFFFF) return false;
    id = static_cast<uint16_t>(v);
    return true;
}

bool IsRoman(std::string_view w) {
    static constexpr std::string_view kRoman[] = {"i", "ii", "iii", "iv", "v", "vi", "vii", "viii", "ix", "x"};
    for (const std::string_view r : kRoman)
        if (w == r) return true;
    return false;
}

// "greater-iron-rune" -> "Greater Iron Rune", "prism-of-belief" -> "Prism of Belief", "rearm-ii" ->
// "Rearm II", "unleash-2" -> "Unleash" (Mobalytics numbers a repeated name). A name from a slug: no
// apostrophes, best effort.
std::string NameFromSlug(std::string_view slug) {
    static constexpr std::string_view kSmall[] = {"a", "an", "and", "at", "by", "for", "in", "of", "on", "or", "the", "to", "with"};
    slug = Trim(slug);
    if (slug.size() > kMaxSlugBytes) slug = slug.substr(0, kMaxSlugBytes);
    if (const size_t dash = slug.rfind('-'); dash != std::string_view::npos && dash + 1 < slug.size() && dash > 0) {
        bool digits = true;
        for (const char c : slug.substr(dash + 1)) digits = digits && c >= '0' && c <= '9';
        if (digits) slug = slug.substr(0, dash);
    }
    std::string out;
    size_t pos = 0;
    while (pos < slug.size()) {
        size_t end = slug.find('-', pos);
        if (end == std::string_view::npos) end = slug.size();
        std::string w;
        for (const char c : slug.substr(pos, end - pos)) w.push_back(LowerAscii(c));
        pos = end + 1;
        if (w.empty()) continue;
        const bool first = out.empty();
        if (IsRoman(w) && !first) {
            for (char& c : w) c = static_cast<char>(c - 'a' + 'A');
        } else if (first || std::find(std::begin(kSmall), std::end(kSmall), w) == std::end(kSmall)) {
            if (w[0] >= 'a' && w[0] <= 'z') w[0] = static_cast<char>(w[0] - 'a' + 'A');
        }
        if (!first) out.push_back(' ');
        out += w;
    }
    return Utf8Clamp(out, kMaxNameBytes);
}

// "1-0-cow" -> "1_0", "0-2-doth" -> "0_2"; "" when the slug is not <digits>-<digits>[-...].
std::string TreeVersionFromPatch(std::string_view slug) {
    size_t i = 0;
    const auto digits = [&]() {
        const size_t start = i;
        while (i < slug.size() && i - start < 4 && slug[i] >= '0' && slug[i] <= '9') ++i;
        return slug.substr(start, i - start);
    };
    const std::string_view major = digits();
    if (major.empty() || i >= slug.size() || slug[i] != '-') return {};
    ++i;
    const std::string_view minor = digits();
    if (minor.empty() || (i < slug.size() && slug[i] != '-')) return {};
    return std::string(major) + "_" + std::string(minor);
}

std::vector<uint16_t> Union(const std::vector<uint16_t>& a, const std::vector<uint16_t>& b) {
    std::vector<uint16_t> out;
    std::set_union(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(out));
    return out;
}

std::vector<uint16_t> Minus(const std::vector<uint16_t>& a, const std::vector<uint16_t>& b) {
    std::vector<uint16_t> out;
    std::set_difference(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(out));
    return out;
}

bool Has(const std::vector<uint16_t>& sorted, uint16_t id) { return std::binary_search(sorted.begin(), sorted.end(), id); }

// ---- the import state -------------------------------------------------------------------------------

// What was dropped or not resolved, counted over the whole document; each becomes one warning.
struct Dropped {
    std::vector<std::string> emptyVariants;   // titles of variants without passives
    size_t variantsOverCap = 0;
    size_t badNodeSlugs = 0;
    size_t nodesOverCap = 0;
    size_t choices = 0;                       // picks on choice passives not matched to the tree data
    size_t choicesNoTree = 0;
    size_t attributes = 0;                    // attribute choices on passives the variant does not allocate
    size_t jewelMods = 0;                     // jewels whose mods (ids, no text) were dropped
    size_t anointments = 0;
    size_t skillWeaponSets = 0;
    size_t gemsUnknown = 0;                   // gems the gem table does not know
    size_t groupsOverCap = 0, gemsOverCap = 0, itemsOverCap = 0;
    size_t socketsOverCap = 0;                // jewel sockets of a variant over kMaxSpecSockets
};

struct StaticGem {
    std::string urlSlug, name;
    bool support = false, hasSupport = false;
};
using GemList = std::unordered_map<std::string, StaticGem>;

// One gem of a group: `slug` and what the entry itself says (`entryName`, `supportHint`, `level`).
BuildGem ResolveGem(const std::string& slug, const std::string& entryName, bool supportHint, int level, const GemList* list,
                    const GemData* gems, Dropped& drop) {
    BuildGem g;
    const StaticGem* sg = nullptr;
    if (list) {
        const auto it = list->find(slug);
        if (it != list->end()) sg = &it->second;
    }
    const bool support = (sg && sg->hasSupport) ? sg->support : supportHint;
    std::string name = (sg && !sg->name.empty()) ? sg->name : (!entryName.empty() ? entryName : NameFromSlug(slug));
    const GemInfo* info = nullptr;
    if (gems && !gems->Empty()) {
        if (sg && !sg->urlSlug.empty()) info = gems->FindBySkillIdAnyCase(sg->urlSlug);
        if (!info) info = gems->FindBySkillIdAnyCase(slug);   // an old document may name a gem by its skill id
        if (!info) info = gems->FindByName(name, support);
    }
    if (info) {
        g.name = info->name;
        g.gemId = info->gameId.empty() ? info->id : info->gameId;
        g.skillId = info->skillId;
        g.variantId = info->variantId;
        g.support = info->support;
    } else {
        g.name = std::move(name);
        g.support = support;
        ++drop.gemsUnknown;
    }
    g.level = level;
    return g;
}

// A BuildItem from a commonItem (and its runes); false when it names nothing.
bool ItemFrom(const json* common, const json* runes, BuildItem& it) {
    it = BuildItem{};
    const std::string name = Str(common, "name");
    if (name.empty()) return false;
    if (Truthy(Member(common, "isUnique"))) {
        it.rarity = Rarity::Unique;
        it.name = name;
    } else {
        it.base = name;
        if (const json* mods = Member(common, "explicitDescriptions"); mods && mods->is_array()) {
            for (const json& m : *mods) {
                const std::string text = Str(&m, "description", 16u << 10);
                size_t pos = 0;
                while (pos <= text.size() && it.explicits.size() < kMaxModLines) {
                    size_t nl = text.find('\n', pos);
                    if (nl == std::string::npos) nl = text.size();
                    const std::string line(Trim(std::string_view(text).substr(pos, nl - pos)));
                    if (!line.empty()) it.explicits.push_back(ItemModLine{Utf8Clamp(line, kMaxModBytes), 0});
                    pos = nl + 1;
                }
            }
        }
        it.rarity = it.explicits.empty() ? Rarity::Normal : Rarity::Rare;
    }
    if (runes && runes->is_array()) {
        for (const json& r : *runes) {
            if (it.runes.size() >= kMaxRunes) break;
            const std::string rune = NameFromSlug(Str(&r, "slug", kMaxSlugBytes));
            if (!rune.empty()) it.runes.push_back(rune);
        }
    }
    return true;
}

// The index of `it` in b.items, added when no equal item is there yet; -1 when the cap is reached.
int AddItem(BuildData& b, BuildItem&& it, Dropped& drop) {
    for (size_t i = 0; i < b.items.size(); ++i)
        if (b.items[i] == it) return static_cast<int>(i);
    if (b.items.size() >= kMaxItems) {
        ++drop.itemsOverCap;
        return -1;
    }
    b.items.push_back(std::move(it));
    return static_cast<int>(b.items.size()) - 1;
}

// A node list ({selectedSlugs: [...]}), sorted and unique.
std::vector<uint16_t> NodeList(const json* tree, const char* key, Dropped& drop) {
    std::vector<uint16_t> out;
    if (const json* slugs = Arr(Member(tree, key), "selectedSlugs")) {
        for (const json& s : *slugs) {
            uint16_t id = 0;
            if (s.is_string() && NodeFromSlug(s.get_ref<const std::string&>(), id)) out.push_back(id);
            else ++drop.badNodeSlugs;
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

// Who the build is for, resolved once through the tree data.
struct Who {
    std::string className, ascendName, treeVersion;
    int classId = -1;
    std::string ascendancyId;
};

Who ResolveWho(const json* tags, const std::vector<const json*>& variants, const PassiveTree* tree, std::vector<std::string>& warn) {
    Who w;
    std::string patch;
    if (const json* list = Arr(tags, "data")) {
        for (const json& t : *list) {
            const std::string group = Str(&t, "groupSlug", kMaxSlugBytes);
            if (group == "class" && w.className.empty()) w.className = Str(&t, "name");
            else if (group == "ascendancy" && w.ascendName.empty()) w.ascendName = Str(&t, "name");
            else if (group == "patch" && patch.empty()) patch = Str(&t, "slug", kMaxSlugBytes);
        }
    }
    w.treeVersion = TreeVersionFromPatch(patch);
    if (!tree) return w;   // the caller warns once

    const ClassInfo* cls = w.className.empty() ? nullptr : tree->ClassByName(w.className);
    const AscendancyInfo* asc = nullptr;
    const ClassInfo* owner = nullptr;
    if (!w.ascendName.empty()) {
        // The class's own first (two classes never share an ascendancy name; still, the tag's class wins).
        for (int pass = 0; pass < 2 && !asc; ++pass) {
            for (const ClassInfo& c : tree->classes) {
                if ((pass == 0) != (&c == cls)) continue;
                for (const AscendancyInfo& a : c.ascendancies)
                    if (EqualsI(a.name, w.ascendName)) {
                        asc = &a;
                        owner = &c;
                        break;
                    }
                if (asc) break;
            }
        }
    }
    if (!asc) {   // no tag, or a name the data does not know: the ascendancy nodes say which
        for (const json* v : variants) {
            Dropped none;
            for (const uint16_t id : NodeList(Member(v, "passiveTree"), "ascendancyTree", none)) {
                const Node* n = tree->Find(id);
                if (n && n->IsAscendancy()) asc = tree->AscendancyByNodesName(n->ascendancy, &owner);
                if (asc) break;
            }
            if (asc) break;
        }
    }
    if (!cls && owner) cls = owner;
    if (asc && owner && cls && owner != cls) {
        warn.push_back("the ascendancy " + Clip(asc->name) + " is not one of the class " + Clip(cls->name) + ": the ascendancy is not set");
        asc = nullptr;
    }
    if (cls) {
        w.classId = cls->integerId;
        if (w.className.empty()) w.className = cls->name;
    } else if (w.className.empty()) {
        warn.push_back("the build has no class tag and no ascendancy passive the tree data knows: the build names no class");
    } else {
        warn.push_back("the class \"" + Clip(w.className) + "\" is not in the passive tree data: the build names no class");
    }
    if (asc) {
        w.ascendancyId = asc->internalId;
        if (w.ascendName.empty()) w.ascendName = asc->name;
    } else if (!w.ascendName.empty()) {
        warn.push_back("the ascendancy \"" + Clip(w.ascendName) + "\" is not in the passive tree data: the build names no ascendancy");
    }
    return w;
}

// A pick on a choice passive: on a variant-choice node a SpecVariant, on an older tree's multiple-choice
// node the option node (added to `extraNodes`). false when nothing in the tree data matches.
bool ResolveChoice(const PassiveTree& tree, uint16_t nodeId, const std::string& optionSlug, std::vector<SpecVariant>& picks,
                   std::vector<uint16_t>& extraNodes) {
    const uint32_t index = tree.IndexOf(nodeId);
    if (index == kNoIndex || optionSlug.empty()) return false;
    const Node& node = tree.nodes[index];
    if (node.Is(kNodeVariantChoice)) {
        for (const GameOption& o : tree.game.choiceOptions) {
            if (MobalyticsPassiveSlug(o.stringId) != optionSlug || !node.ChoiceById(o.id)) continue;
            picks.push_back(SpecVariant{nodeId, o.id});
            return true;
        }
        return false;
    }
    if (node.Is(kNodeMultipleChoice)) {
        for (const Node& n : tree.nodes) {
            if (n.Is(kNodeMultipleChoiceOption) && n.choiceParent == index && !n.stringId.empty() &&
                MobalyticsPassiveSlug(n.stringId) == optionSlug) {
                extraNodes.push_back(n.id);
                return true;
            }
        }
    }
    return false;
}

// One variant -> one BuildSpec (false: it has no passives).
bool SpecFrom(const json* variant, const std::string& title, const Who& who, const PassiveTree* tree, BuildData& b, BuildSpec& sp,
              Dropped& drop) {
    sp = BuildSpec{};
    sp.title = Utf8Clamp(title, kMaxTitleBytes);
    sp.treeVersion = who.treeVersion;
    sp.classId = who.classId;
    sp.ascendancyId = who.ascendancyId;
    const json* pt = Member(variant, "passiveTree");
    const std::vector<uint16_t> main = NodeList(pt, "mainTree", drop), set1 = NodeList(pt, "set1Tree", drop),
                                set2 = NodeList(pt, "set2Tree", drop), asc = NodeList(pt, "ascendancyTree", drop);
    sp.nodes = Union(Union(main, set1), Union(set2, asc));
    if (sp.nodes.empty()) return false;

    // Picks on choice passives: the chosen variant, or (an older tree) the option node.
    std::vector<uint16_t> optionNodes;
    std::map<uint16_t, uint16_t> picks;
    if (const json* choices = Arr(pt, "choiceNodes")) {
        for (const json& c : *choices) {
            uint16_t node = 0;
            const std::string option = Str(&c, "optionSlug", kMaxSlugBytes);
            if (!NodeFromSlug(Str(&c, "nodeSlug", kMaxSlugBytes), node) || !Has(sp.nodes, node)) {
                ++drop.choices;
                continue;
            }
            if (!tree) {
                ++drop.choicesNoTree;
                continue;
            }
            std::vector<SpecVariant> one;
            if (!ResolveChoice(*tree, node, option, one, optionNodes)) ++drop.choices;
            for (const SpecVariant& v : one) picks[v.nodeId] = v.effectId;   // a later pick of a node wins
        }
    }
    if (!optionNodes.empty()) {
        std::sort(optionNodes.begin(), optionNodes.end());
        sp.nodes = Union(sp.nodes, optionNodes);
    }
    if (sp.nodes.size() > kMaxNodes) {
        drop.nodesOverCap += sp.nodes.size() - kMaxNodes;
        sp.nodes.resize(kMaxNodes);
    }
    for (const auto& [node, effect] : picks)
        if (Has(sp.nodes, node) && sp.variants.size() < kMaxSpecVariants) sp.variants.push_back(SpecVariant{node, effect});

    // Weapon set points: set 1 and set 2 minus what the main tree allocates, disjoint.
    sp.weaponSet1 = Minus(set1, main);
    sp.weaponSet2 = Minus(Minus(set2, main), sp.weaponSet1);
    const auto inNodes = [&sp](std::vector<uint16_t> v) {
        v.erase(std::remove_if(v.begin(), v.end(), [&sp](uint16_t id) { return !Has(sp.nodes, id); }), v.end());
        return v;
    };
    sp.weaponSet1 = inNodes(std::move(sp.weaponSet1));
    sp.weaponSet2 = inNodes(std::move(sp.weaponSet2));

    // Attribute choices: "str" / "dex" / "int" (a later entry of a node wins); "any" = not chosen.
    std::map<uint16_t, Attr> attrs;
    if (const json* list = Arr(pt, "attributeNodes")) {
        for (const json& a : *list) {
            uint16_t node = 0;
            const std::string what = Str(&a, "attribute", 16);
            if (!NodeFromSlug(Str(&a, "nodeSlug", kMaxSlugBytes), node) || !Has(sp.nodes, node)) {
                ++drop.attributes;
                continue;
            }
            if (what == "str") attrs[node] = Attr::Str;
            else if (what == "dex") attrs[node] = Attr::Dex;
            else if (what == "int") attrs[node] = Attr::Int;
            else if (what == "any") attrs.erase(node);
            else ++drop.attributes;
        }
    }
    for (const auto& [node, attr] : attrs)
        (attr == Attr::Str ? sp.attrStr : attr == Attr::Dex ? sp.attrDex : sp.attrInt).push_back(node);

    // Jewels in sockets: a unique by name, else the base; their mods are ids, no text. The sockets are
    // chosen first (a later jewel of a node wins, the first kMaxSpecSockets nodes are kept) and only
    // their jewels become items: an item nothing points at would only use up kMaxItems.
    std::map<uint16_t, const json*> jewelOf;
    if (const json* jewels = Arr(pt, "jewels")) {
        for (const json& j : *jewels) {
            uint16_t node = 0;
            if (!NodeFromSlug(Str(&j, "nodeSlug", kMaxSlugBytes), node) || Str(&j, "jewelSlug", kMaxSlugBytes).empty()) continue;
            jewelOf[node] = &j;
        }
    }
    for (const auto& [node, j] : jewelOf) {
        if (sp.sockets.size() >= kMaxSpecSockets) {
            ++drop.socketsOverCap;
            continue;
        }
        BuildItem it;
        const std::string name = NameFromSlug(Str(j, "jewelSlug", kMaxSlugBytes));
        const bool mods = (Arr(j, "prefixSlugs") && !Arr(j, "prefixSlugs")->empty()) || (Arr(j, "suffixSlugs") && !Arr(j, "suffixSlugs")->empty());
        if (Truthy(Member(j, "isUnique"))) {
            it.rarity = Rarity::Unique;
            it.name = name;
        } else {
            it.base = name;
            it.rarity = mods ? Rarity::Rare : Rarity::Normal;
            if (mods) ++drop.jewelMods;
        }
        const int index = AddItem(b, std::move(it), drop);
        if (index >= 0) sp.sockets.push_back(SpecSocket{node, index});
    }
    return true;
}

// The variant's skills -> one BuildSkillSet titled like its stage.
BuildSkillSet SkillSetFrom(const json* variant, const std::string& title, const GemList* list, const GemData* gems, Dropped& drop) {
    BuildSkillSet set;
    set.title = Utf8Clamp(title, kMaxTitleBytes);
    const json* entries = Arr(Member(variant, "skillGems"), "gems");
    if (!entries) return set;
    for (const json& e : *entries) {
        BuildSkillGroup g;
        g.source = Truthy(Member(&e, "grantedByWeaponSet")) ? GroupSource::Item : GroupSource::Gems;
        if (Truthy(Member(&e, "weaponSet"))) ++drop.skillWeaponSets;
        const json* active = Member(&e, "activeSkill");
        if (const std::string slug = Str(active, "gemSlug", kMaxSlugBytes); !slug.empty()) {
            int level = 0;
            if (const json* lv = Member(active, "level"); lv && lv->is_number_integer()) level = static_cast<int>(std::clamp<int64_t>(lv->get<int64_t>(), 0, 100));
            g.gems.push_back(ResolveGem(slug, Str(active, "name"), false, level, list, gems, drop));
        }
        if (const json* subs = Arr(&e, "subSkills")) {
            for (const json& s : *subs) {
                const std::string slug = Str(&s, "gemSlug", kMaxSlugBytes);
                if (slug.empty()) continue;
                if (g.gems.size() >= kMaxGems) {
                    ++drop.gemsOverCap;
                    continue;
                }
                g.gems.push_back(ResolveGem(slug, {}, Str(&s, "gemType", 32) == "SUPPORT", 0, list, gems, drop));
            }
        }
        if (g.gems.empty()) continue;
        if (set.groups.size() >= kMaxGroups) {
            ++drop.groupsOverCap;
            continue;
        }
        set.groups.push_back(std::move(g));
    }
    return set;
}

// The variant's equipment -> one BuildItemSet titled like its stage.
BuildItemSet ItemSetFrom(const json* variant, const std::string& title, BuildData& b, Dropped& drop) {
    BuildItemSet set;
    set.title = Utf8Clamp(title, kMaxTitleBytes);
    const json* eq = Member(variant, "equipment");
    for (const SlotKey& k : kSlots) {
        const json* slot = Member(eq, k.key);
        if (k.set[0] != '\0') slot = Member(slot, k.set);
        BuildItem it;
        if (!ItemFrom(Member(slot, "commonItem"), Member(slot, "runes"), it)) continue;
        if (const json* anoint = Member(slot, "anointment"); anoint && anoint->is_object() && !Str(anoint, "slug", kMaxSlugBytes).empty())
            ++drop.anointments;
        const int index = AddItem(b, std::move(it), drop);
        if (index >= 0) set.slots.push_back(BuildItemSlot{k.pobName, index});
    }
    return set;
}

void Warn(std::vector<std::string>& out, size_t n, const std::string& text) {
    if (n > 0) out.push_back(std::to_string(n) + " " + text);
}

// The static gem list: slug -> {urlSlug, name, isSupport}. Empty when the answer is not that list.
GemList ParseGemList(const std::string& body, std::string& why) {
    GemList list;
    if (!NestingWithin(body, kMobalyticsMaxJsonDepth)) {
        why = "the gem list is nested too deeply";
        return list;
    }
    const json d = json::parse(body.begin(), body.end(), nullptr, false);
    const json* rows = Arr(Member(Member(Member(Member(&d, "data"), "poe2"), "staticData"), "poe2Gems"), "data");
    if (d.is_discarded() || !rows) {
        why = "the gem list is not in the answer";
        return list;
    }
    for (const json& r : *rows) {
        if (list.size() >= kMaxGemListRows) break;
        const std::string slug = Str(&r, "slug", kMaxSlugBytes);
        if (slug.empty()) continue;
        StaticGem g;
        g.urlSlug = Str(&r, "urlSlug", kMaxSlugBytes);
        g.name = Str(&r, "name");
        if (const json* s = Member(&r, "isSupport"); s && s->is_boolean()) {
            g.support = s->get<bool>();
            g.hasSupport = true;
        }
        list.emplace(slug, std::move(g));
    }
    if (list.empty()) why = "the gem list is empty";
    return list;
}

bool Failed(ImportResult& r, ImportProblem p, std::string detail) {
    r.problem = p;
    r.detail = std::move(detail);
    return false;
}

// One POST through the seam: false with the problem of an answer that is no usable 200.
bool Post(const HttpFn& http, const HttpRequest& req, const std::atomic<bool>* cancel, ImportResult& r, HttpResult& h, const char* what) {
    if (cancel && cancel->load()) return Failed(r, ImportProblem::Cancelled, "cancelled");
    if (!http) return Failed(r, ImportProblem::MobalyticsDownload, "downloads are not available");
    h = http(req, kMobalyticsMaxBytes, kImportTimeoutMs, cancel);
    if (h.status > 0) r.httpStatus = h.status;
    if (h.error == "cancelled" || (cancel && cancel->load())) return Failed(r, ImportProblem::Cancelled, "cancelled");
    if (h.Ok()) {
        if (LooksLikeHtml(h.body)) return Failed(r, ImportProblem::MobalyticsFormat, std::string("Mobalytics answered the ") + what + " with a web page");
        return true;
    }
    const std::string why = !h.error.empty() ? h.error : "HTTP status " + std::to_string(h.status);
    // The cause alone: the player's text puts it into its own sentence about Mobalytics.
    // Status 200 with an error: the transport failed after the status line (a reset, a timeout while the
    // body came), a network problem; only an answer over the size cap is one this plugin cannot read.
    if (h.status == 200) return Failed(r, h.error == "response too large" ? ImportProblem::MobalyticsFormat : ImportProblem::MobalyticsDownload, why);
    if (h.status == 429) return Failed(r, ImportProblem::MobalyticsBusy, why);
    if (h.status == 0 || h.status >= 500) return Failed(r, ImportProblem::MobalyticsDownload, why);
    // 400 = the query was refused (a GraphQL validation error: the interface changed), 403 = a browser
    // check, a redirect or any other status: not an answer this plugin reads. Http keeps no body of a
    // status other than 200 (Http.h), so the status is all there is to say.
    return Failed(r, ImportProblem::MobalyticsFormat, std::string("Mobalytics refused the ") + what + ": " + why);
}

bool ImportImpl(const Classified& link, const std::atomic<bool>* cancel, const HttpFn& http, const GemData* gems, const PassiveTree* tree,
                ImportResult& r) {
    const DocumentQuery* q = QueryOf(link.kind);
    if (!q) return Failed(r, ImportProblem::Unrecognized, "not a Mobalytics build link");

    // 1. The document.
    HttpResult h;
    if (!Post(http, MobalyticsDocumentRequest(link), cancel, r, h, "build")) return false;
    if (!NestingWithin(h.body, kMobalyticsMaxJsonDepth)) return Failed(r, ImportProblem::MobalyticsFormat, "Mobalytics' answer is nested too deeply");
    json d = json::parse(h.body.begin(), h.body.end(), nullptr, false);
    h.body = std::string();
    if (d.is_discarded() || !d.is_object()) return Failed(r, ImportProblem::MobalyticsFormat, "Mobalytics' answer is not JSON");
    const json* field = Member(Member(Member(&d, "data"), "poe2"), "documents");
    field = Member(field, q->field);
    if (!field || !field->is_object()) {
        std::string codes;
        if (const json* errors = Arr(&d, "errors"))
            for (const json& x : *errors)
                if (const std::string code = Str(Member(&x, "extensions"), "code", 64); !code.empty() && codes.size() < 200)
                    codes += (codes.empty() ? "" : ", ") + Clip(code, 64);
        return Failed(r, ImportProblem::MobalyticsFormat,
                      std::string("Mobalytics' answer has no data.poe2.documents.") + q->field + (codes.empty() ? std::string() : " (errors: " + codes + ")"));
    }
    const json* err = Member(field, "error");
    const json* doc = Member(field, "data");
    if (!err || !doc) return Failed(r, ImportProblem::MobalyticsFormat, "Mobalytics' answer lacks the document's error or data");
    if (err->is_string() && !err->get_ref<const std::string&>().empty()) {
        const std::string code = Clip(err->get_ref<const std::string&>(), 64);
        if (code == "NOT_FOUND") return Failed(r, ImportProblem::MobalyticsNotFound, "Mobalytics has no build at this address (NOT_FOUND)");
        if (code == "UNAUTHORIZED" || code == "FORBIDDEN")
            return Failed(r, ImportProblem::MobalyticsPrivate, "the build is private or a draft (" + code + ")");
        return Failed(r, ImportProblem::MobalyticsFormat, "Mobalytics answered the error " + code);
    }
    if (!err->is_null()) return Failed(r, ImportProblem::MobalyticsFormat, "Mobalytics' answer has an error that is no text");
    if (doc->is_null()) return Failed(r, ImportProblem::MobalyticsNotFound, "Mobalytics has no build at this address (no document)");
    const json* tags = Member(doc, "tags");
    const json* content = Member(doc, "content");
    const json* values = Member(Member(Member(doc, "data"), "buildVariants"), "values");
    if (!doc->is_object() || !tags || !content || !values || !values->is_array())
        return Failed(r, ImportProblem::MobalyticsFormat, "Mobalytics' answer lacks the build's tags, content or data.buildVariants.values");

    // The variants in the author's order (the content block's childrenVariants), with their titles.
    std::vector<std::pair<std::string, std::string>> order;   // (id, title)
    if (content->is_array()) {
        for (const json& block : *content) {
            if (Str(&block, "__typename", 128) != kVariantsBlock) continue;
            if (const json* children = Arr(Member(&block, "data"), "childrenVariants"))
                for (const json& c : *children)
                    if (order.size() < kMaxVariants) order.emplace_back(Str(&c, "id", kMaxSlugBytes), Str(&c, "title", kMaxTitleBytes));
            break;
        }
    }
    std::vector<const json*> variants;
    std::vector<std::string> titles;
    std::vector<bool> taken(values->size(), false);
    const auto idOf = [](const json& v) {
        const json* id = Member(&v, "id");
        if (id && id->is_string()) return Utf8Clamp(id->get<std::string>(), kMaxSlugBytes);
        if (id && id->is_number_integer()) return std::to_string(id->get<int64_t>());
        return std::string();
    };
    // Each value's id once, then each listed id takes the first value of that id not taken yet: linear
    // in the answer (a scan of every value per listed id cost seconds on a hostile answer).
    std::unordered_map<std::string, std::vector<size_t>> valuesOf;
    for (size_t i = 0; i < values->size(); ++i)
        if (std::string id = idOf((*values)[i]); !id.empty()) valuesOf[std::move(id)].push_back(i);
    std::unordered_map<std::string, size_t> nextOf;
    for (const auto& [id, title] : order) {
        const auto it = id.empty() ? valuesOf.end() : valuesOf.find(id);
        if (it == valuesOf.end()) continue;
        size_t& next = nextOf[id];
        if (next >= it->second.size()) continue;
        const size_t i = it->second[next++];
        taken[i] = true;
        variants.push_back(&(*values)[i]);
        titles.push_back(title);
    }
    for (size_t i = 0; i < values->size() && variants.size() < kMaxVariants; ++i) {
        if (taken[i]) continue;
        variants.push_back(&(*values)[i]);
        titles.emplace_back();
    }
    for (size_t i = 0; i < titles.size(); ++i)
        if (titles[i].empty()) titles[i] = "Variant " + std::to_string(i + 1);

    // 2. Who the build is for (the tags through the tree data).
    std::vector<std::string> notes;
    if (!tree) notes.push_back("the passive tree data is not loaded: the class, the ascendancy and the picks on choice passives were not resolved");
    const Who who = ResolveWho(tags, variants, tree, notes);

    // 3. The stages: one tree, skill set and item set per variant with passives.
    BuildData b;
    b.className = who.className;
    b.ascendName = who.ascendName;
    Dropped drop;
    std::vector<size_t> kept;   // indices into `variants` of the stages
    for (size_t i = 0; i < variants.size(); ++i) {
        // Over the cap before anything of the variant is read: its jewels never become items.
        if (b.specs.size() >= kMaxSpecs) {
            ++drop.variantsOverCap;
            continue;
        }
        BuildSpec sp;
        if (!SpecFrom(variants[i], titles[i], who, tree, b, sp, drop)) {
            drop.emptyVariants.push_back(titles[i]);
            continue;
        }
        b.specs.push_back(std::move(sp));
        kept.push_back(i);
    }
    if (b.specs.empty())
        return Failed(r, ImportProblem::MobalyticsNoVariants,
                      "none of the build's " + std::to_string(variants.size()) + " variants has passive points");

    // 4. The gem list, when a kept variant has gems; without it gems resolve by name and kind.
    bool anyGems = false;
    for (const size_t i : kept)
        if (const json* g = Arr(Member(variants[i], "skillGems"), "gems"); g && !g->empty()) anyGems = true;
    GemList list;
    bool haveList = false;
    if (anyGems) {
        HttpResult g;
        ImportResult side;
        if (Post(http, MobalyticsGemListRequest(), cancel, side, g, "gem list")) {
            std::string why;
            list = ParseGemList(g.body, why);
            haveList = !list.empty();
            if (!haveList) notes.push_back(why + ": gems were matched by name, and a gem that shares its name with another may be the wrong one");
        } else if (side.problem == ImportProblem::Cancelled) {
            return Failed(r, ImportProblem::Cancelled, "cancelled");
        } else {
            notes.push_back("the gem list of Mobalytics could not be read (" + side.detail +
                            "): gems were matched by name, and a gem that shares its name with another may be the wrong one");
        }
    }
    if (cancel && cancel->load()) return Failed(r, ImportProblem::Cancelled, "cancelled");

    for (const size_t i : kept) {
        b.skillSets.push_back(SkillSetFrom(variants[i], titles[i], haveList ? &list : nullptr, gems, drop));
        b.itemSets.push_back(ItemSetFrom(variants[i], titles[i], b, drop));
    }

    // 5. Everything dropped, once each.
    if (!drop.emptyVariants.empty()) {
        std::string names;
        for (const std::string& t : drop.emptyVariants) names += (names.empty() ? "\"" : ", \"") + Clip(t) + "\"";
        notes.push_back(std::to_string(drop.emptyVariants.size()) + " variants without passive points skipped: " + names);
    }
    Warn(notes, drop.variantsOverCap, "variants over the limit of " + std::to_string(kMaxSpecs) + " dropped");
    Warn(notes, drop.badNodeSlugs, "passive entries that are no passive id dropped");
    Warn(notes, drop.nodesOverCap, "passives over the limit of " + std::to_string(kMaxNodes) + " per tree dropped");
    Warn(notes, drop.choices, "picks on choice passives that match no option of the passive tree data dropped");
    Warn(notes, drop.choicesNoTree, "picks on choice passives dropped (no passive tree data)");
    Warn(notes, drop.attributes, "attribute choices on passives the tree does not allocate (or of an unknown attribute) dropped");
    Warn(notes, drop.jewelMods, "jewels imported without their mods (Mobalytics names them by id, not by text)");
    Warn(notes, drop.anointments, "anointments not imported");
    Warn(notes, drop.skillWeaponSets, "skills tied to one weapon set imported without the weapon set");
    Warn(notes, drop.gemsUnknown, "gems the gem table does not know kept by name only");
    Warn(notes, drop.groupsOverCap, "skill groups over the limit of " + std::to_string(kMaxGroups) + " per set dropped");
    Warn(notes, drop.gemsOverCap, "gems over the limit of " + std::to_string(kMaxGems) + " per group dropped");
    Warn(notes, drop.itemsOverCap, "items over the limit of " + std::to_string(kMaxItems) + " dropped");
    Warn(notes, drop.socketsOverCap, "jewel sockets over the limit of " + std::to_string(kMaxSpecSockets) + " per tree dropped");
    for (std::string& n : notes) r.warnings.push_back(std::move(n));
    r.build = std::move(b);
    return true;
}

} // namespace

HttpRequest MobalyticsDocumentRequest(const Classified& link) {
    HttpRequest req;
    try {
        const DocumentQuery* q = QueryOf(link.kind);
        if (!q) return req;
        json input = json::object();
        if (link.kind == InputKind::MobalyticsById) {
            input["id"] = link.docId;
        } else if (link.kind == InputKind::MobalyticsBySlug) {
            input["authorProfileName"] = link.author;
            input["slugifiedName"] = link.docId;
            input["type"] = "builds";
        } else {
            input["slug"] = link.docId;
            input["type"] = "builds";
        }
        const json body = {{"query", std::string("query BP($input: ") + q->inputType + "!) { poe2 { documents { " + q->field +
                                         "(input: $input) { " + kDocumentSelection + " } } } }"},
                           {"variables", {{"input", input}}}};
        req.method = "POST";
        req.url = kMobalyticsApiUrl;
        req.contentType = kMobalyticsContentType;
        req.body = body.dump(-1, ' ', false, json::error_handler_t::replace);
    } catch (...) {
        req = HttpRequest{};
    }
    return req;
}

HttpRequest MobalyticsGemListRequest() {
    HttpRequest req;
    try {
        const json body = {{"query", kGemListQuery}, {"variables", {{"f", {{"page", {{"all", true}}}}}}}};
        req.method = "POST";
        req.url = kMobalyticsApiUrl;
        req.contentType = kMobalyticsContentType;
        req.body = body.dump();
    } catch (...) {
        req = HttpRequest{};
    }
    return req;
}

std::string MobalyticsPassiveSlug(std::string_view gameId) {
    std::string out = "passive-";
    for (const char c : gameId) out.push_back(c == '_' ? '-' : LowerAscii(c));
    return out;
}

bool ImportMobalytics(const Classified& link, const std::atomic<bool>* cancel, const HttpFn& http, const GemData* gems,
                      const PassiveTree* tree, ImportResult& r) {
    try {
        if (ImportImpl(link, cancel, http, gems, tree, r)) return true;
    } catch (const std::bad_alloc&) {
        Failed(r, ImportProblem::MobalyticsFormat, "out of memory while reading Mobalytics' answer");
    } catch (...) {
        Failed(r, ImportProblem::MobalyticsFormat, "Mobalytics' answer could not be read");
    }
    r.build = BuildData{};
    return false;
}

} // namespace bp
