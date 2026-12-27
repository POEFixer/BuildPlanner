// BuildPlanner - the build on the support Gemcutting window
// GemcutMatch.cpp - see GemcutMatch.h.
//
// Decisions the header leaves open:
//  - A build gem's id is BuildGem::gemId, else the gem table's id for its English name (a build that
//    names a gem without an id); its table row the same way. A tile's row is the table's for its id.
//  - The entity path needs the character's skills (SkillsState::skillsKnown) and an advice made with
//    them (SkillAdvice::charKnown): the two come from the same view in the App.
//  - A tab's entity is the character's when SkillsReader lists it (gem.present, any skill, matched to a
//    group or not): such a tab is SkillMatch's to pair, never the tabs'.
#include "GemcutMatch.h"

#include <algorithm>
#include <unordered_map>

namespace bp {
namespace {

// The normalized id of a build gem: its own, else the table's for its name; "" unknown.
std::string BuildGemKey(const BuildGem& g, const GemData* gems) {
    if (!g.gemId.empty()) return NormalizeGemId(g.gemId);
    if (gems && !gems->Empty() && !g.name.empty())
        if (const GemInfo* info = gems->FindByName(g.name)) return info->id;
    return {};
}

const GemInfo* BuildGemInfo(const BuildGem& g, const GemData* gems) {
    if (!gems || gems->Empty()) return nullptr;
    const GemInfo* info = g.gemId.empty() ? nullptr : gems->Find(g.gemId, g.variantId);
    if (!info && !g.name.empty()) info = gems->FindByName(g.name);
    return info;
}

int Rank(GemcutMark m) {
    switch (m) {
    case GemcutMark::Socketed: return 3;
    case GemcutMark::Add: return 2;
    case GemcutMark::OtherTier: return 1;
    case GemcutMark::None:
    default: return 0;
    }
}

// The tiles of the window by gem, with their table rows and the mark each has so far.
struct Tiles {
    const GemData* gems;
    std::unordered_map<std::string, std::vector<int>> byGem;
    std::vector<const GemInfo*> info;
    std::vector<GemcutMark> mark;

    Tiles(const GemcutState& s, const GemData* g) : gems(g) {
        if (!s.tilesKnown) return;
        info.assign(s.tiles.size(), nullptr);
        mark.assign(s.tiles.size(), GemcutMark::None);
        for (size_t i = 0; i < s.tiles.size(); ++i) {
            const std::string key = NormalizeGemId(s.tiles[i].gemId);
            if (key.empty()) continue;
            byGem[key].push_back(static_cast<int>(i));
            if (gems && !gems->Empty()) info[i] = gems->Find(key);
        }
    }
    void Mark(size_t i, GemcutMark m) {
        if (i < mark.size() && Rank(m) > Rank(mark[i])) mark[i] = m;
    }
    // `m` on the tile of the gem itself; with `otherTiers` OtherTier on every tile of another tier of it. Returns
    // whether the gem has a tile.
    bool MarkGem(const BuildGem& g, GemcutMark m, bool otherTiers) {
        if (mark.empty()) return false;
        const std::string key = BuildGemKey(g, gems);
        const auto it = key.empty() ? byGem.end() : byGem.find(key);
        const bool has = it != byGem.end();
        if (has)
            for (const int i : it->second) Mark(static_cast<size_t>(i), m);
        if (!otherTiers) return has;
        const GemInfo* want = BuildGemInfo(g, gems);
        if (!want || want->tier <= 0) return has;
        for (size_t i = 0; i < info.size(); ++i)
            if (info[i] && info[i] != want && SameGemOtherTier(*want, *info[i])) Mark(i, GemcutMark::OtherTier);
        return has;
    }
    void Collect(GemcutAdvice& a) const {
        for (const GemcutMark m : {GemcutMark::Add, GemcutMark::Socketed, GemcutMark::OtherTier})
            for (size_t i = 0; i < mark.size() && a.tiles.size() < kMaxGemcutMarks; ++i)
                if (mark[i] == m) {
                    a.tiles.push_back({static_cast<int>(i), m});
                    a.wantedTiles.push_back(static_cast<int>(i));
                }
    }
};

void SortChips(std::vector<GemcutChip>& chips) {
    const auto order = [](GemcutMark m) { return m == GemcutMark::Add ? 0 : m == GemcutMark::OtherTier ? 1 : 2; };
    std::stable_sort(chips.begin(), chips.end(), [&](const GemcutChip& x, const GemcutChip& y) { return order(x.mark) < order(y.mark); });
}

// A skill the character may have although SkillsReader does not see it (GemcutReader.h): never called missing.
// The others of its kind (default attacks, Parry, Raise Shield) are no gems to cut.
bool UnreadSkill(const std::string& gemId) { return NormalizeGemId(gemId) == NormalizeGemId("Metadata/Items/Gems/SkillGemBloodHarvestReservation"); }

const BuildGem* GemOf(const BuildSkillSet& set, const GroupAdvice& ga, int gem) {
    if (ga.group < 0 || static_cast<size_t>(ga.group) >= set.groups.size()) return nullptr;
    const BuildSkillGroup& g = set.groups[static_cast<size_t>(ga.group)];
    return (gem >= 0 && static_cast<size_t>(gem) < g.gems.size()) ? &g.gems[static_cast<size_t>(gem)] : nullptr;
}

// The support the window can cut, or null (an active gem in a meta gem's socket, an index out of range).
const BuildGem* SupportOf(const BuildSkillSet& set, const GroupAdvice& ga, const SupportAdvice& sup) {
    const BuildGem* g = GemOf(set, ga, sup.gem);
    return (g && g->support) ? g : nullptr;
}

// The tabs of the column the character's skill list lacks, paired with the build's groups (the header).
struct TabPairs {
    std::vector<int> groupOfTab;       // parallel to GemcutState::tabs: the group it took, -1 none
    std::vector<uint8_t> taken;        // parallel to SkillAdvice::groups: a tab took it

    TabPairs(const BuildSkillSet& set, const SkillAdvice& advice, const SkillsState* skills, const GemData* gems,
             const GemcutState& state) {
        taken.assign(advice.groups.size(), 0);
        if (!state.tabsKnown) return;
        groupOfTab.assign(state.tabs.size(), -1);
        const bool read = skills && skills->skillsKnown && advice.charKnown;
        std::vector<std::string> mainKey(advice.groups.size());
        for (size_t gi = 0; gi < advice.groups.size(); ++gi)
            if (const BuildGem* main = GemOf(set, advice.groups[gi], advice.groups[gi].mainGem)) mainKey[gi] = BuildGemKey(*main, gems);
        for (size_t k = 0; k < state.tabs.size(); ++k) {
            const GemcutTab& tab = state.tabs[k];
            if (read && std::any_of(skills->skills.begin(), skills->skills.end(), [&](const CharSkill& c) {
                    return c.gem.present && c.gem.entity == tab.entity;
                }))
                continue;
            const std::string key = NormalizeGemId(tab.gemId);
            if (key.empty()) continue;
            for (size_t gi = 0; gi < advice.groups.size(); ++gi)
                if (!taken[gi] && advice.groups[gi].have != Have::Yes && mainKey[gi] == key) {
                    taken[gi] = 1;
                    groupOfTab[k] = static_cast<int>(gi);
                    break;
                }
        }
    }
    int GroupOfEntity(const GemcutState& state, uint64_t entity) const {
        for (size_t k = 0; k < groupOfTab.size() && k < state.tabs.size(); ++k)
            if (state.tabs[k].entity == entity) return groupOfTab[k];
        return -1;
    }
};

} // namespace

SkillAdvice GemcutSkillAdvice(const BuildData& build, int skillSet, const SkillsState* skills, const GemData* gems) {
    return MatchSkills(build, skillSet, skills, gems, /*includeGranted*/ true);
}

GemcutAdvice MatchGemcut(const BuildData& build, const SkillAdvice& advice, const SkillsState* skills, const GemData* gems,
                         const GemcutState& state) {
    GemcutAdvice a;
    try {
        a.tilesSerial = state.tilesSerial;
        a.selectedEntity = state.selectedEntity;
        if (state.selection == GemcutSelection::None) return a;
        if (advice.skillSet < 0 || static_cast<size_t>(advice.skillSet) >= build.skillSets.size()) return a;
        const BuildSkillSet& set = build.skillSets[static_cast<size_t>(advice.skillSet)];
        Tiles tiles(state, gems);
        if (state.skillGems) {
            // An Uncut Skill or Spirit Gem: the skill gems of the build the character lacks and this window can cut. What
            // has no tile here is no gem to cut (a weapon's default attack), or one of the other window.
            if (!advice.charKnown || !state.tilesKnown) return a;
            a.card = GemcutCard::MissingSkills;
            const auto need = [&](const BuildGem* g, const std::string& name, Attr color) {
                if (!g || g->support || UnreadSkill(g->gemId) || !tiles.MarkGem(*g, GemcutMark::Add, false)) return;
                const GemcutAdvice::Gem gem{name, color};
                if (std::find(a.missing.begin(), a.missing.end(), gem) == a.missing.end()) a.missing.push_back(gem);
            };
            // A gem for a meta gem's socket the character has already, worn as a skill of its own that is no group's: it
            // is to be moved, not cut. Each such skill stands for one gem.
            std::vector<uint8_t> used(skills ? skills->skills.size() : 0, 0);
            const auto worn = [&](const BuildGem* g) {
                for (size_t i = 0; g && i < used.size() && i < advice.charSkills.size(); ++i)
                    if (!used[i] && advice.charSkills[i].group < 0 && !skills->skills[i].itemGranted && SameGem(*g, skills->skills[i].gem)) {
                        used[i] = 1;
                        return true;
                    }
                return false;
            };
            for (const GroupAdvice& ga : advice.groups) {
                if (ga.granted) continue;
                if (ga.have != Have::Yes) need(GemOf(set, ga, ga.mainGem), ga.name, ga.color);
                for (const SupportAdvice& sup : ga.supports) {
                    const BuildGem* g = GemOf(set, ga, sup.gem);
                    if (g && !g->support && sup.have != Have::Yes && !worn(g)) need(g, sup.name, sup.color);
                }
            }
            tiles.Collect(a);
            return a;
        }
        const TabPairs pairs(set, advice, skills, gems, state);

        if (state.selection == GemcutSelection::AllGems) {
            a.card = GemcutCard::AllGems;
            for (size_t gi = 0; gi < advice.groups.size(); ++gi) {
                const GroupAdvice& ga = advice.groups[gi];
                if (std::none_of(ga.supports.begin(), ga.supports.end(), [&](const SupportAdvice& sup) { return SupportOf(set, ga, sup) != nullptr; }))
                    continue;   // nothing of it to cut
                if (advice.charKnown && ga.have != Have::Yes && !pairs.taken[gi]) {
                    ++a.missingSkills;
                    continue;
                }
                GemcutRow row;
                row.group = static_cast<int>(gi);
                for (size_t si = 0; si < ga.supports.size(); ++si) {
                    const SupportAdvice& sup = ga.supports[si];
                    const BuildGem* g = SupportOf(set, ga, sup);
                    if (!g || sup.have == Have::Yes) continue;
                    row.chips.push_back({static_cast<int>(si), sup.otherTier ? GemcutMark::OtherTier : GemcutMark::Add});
                    tiles.MarkGem(*g, GemcutMark::Add, false);
                }
                if (row.chips.empty()) {
                    ++a.completeSkills;
                    continue;
                }
                SortChips(row.chips);
                a.rows.push_back(std::move(row));
            }
            tiles.Collect(a);
            return a;
        }

        // One skill: its group by the entity, else by its tab, else by the gem id.
        int group = -1, charSkill = -1;
        bool byGemId = false;
        if (skills && skills->skillsKnown && advice.charKnown && state.selectedEntity != 0) {
            for (size_t ci = 0; ci < skills->skills.size(); ++ci)
                if (skills->skills[ci].gem.present && skills->skills[ci].gem.entity == state.selectedEntity) {
                    charSkill = static_cast<int>(ci);
                    break;
                }
            if (charSkill >= 0 && static_cast<size_t>(charSkill) < advice.charSkills.size()) {
                const int g = advice.charSkills[static_cast<size_t>(charSkill)].group;
                if (g >= 0 && static_cast<size_t>(g) < advice.groups.size()) group = g;
            }
        }
        if (group < 0 && state.selectedEntity != 0) {
            group = pairs.GroupOfEntity(state, state.selectedEntity);
            byGemId = group >= 0;
        }
        if (group < 0) {
            const std::string key = NormalizeGemId(state.selectedGemId);
            for (size_t gi = 0; gi < advice.groups.size() && !key.empty(); ++gi) {
                const BuildGem* main = GemOf(set, advice.groups[gi], advice.groups[gi].mainGem);
                if (main && BuildGemKey(*main, gems) == key) {
                    group = static_cast<int>(gi);
                    byGemId = true;
                    break;
                }
            }
        }
        if (group < 0) {
            a.card = GemcutCard::NotInBuild;
            a.name = state.selectedName;
            if (a.name.empty() && charSkill >= 0) a.name = skills->skills[static_cast<size_t>(charSkill)].gem.name;
            a.color = GemColorOf(gems, state.selectedGemId, {});
            return a;
        }

        const GroupAdvice& ga = advice.groups[static_cast<size_t>(group)];
        a.card = GemcutCard::Skill;
        a.group = group;
        a.byGemId = byGemId;
        a.name = ga.name;
        a.color = ga.color;
        a.complete = true;
        for (size_t si = 0; si < ga.supports.size(); ++si) {
            const SupportAdvice& sup = ga.supports[si];
            const BuildGem* g = SupportOf(set, ga, sup);
            if (!g) continue;
            const GemcutMark mark = byGemId                 ? GemcutMark::Add
                                    : sup.have == Have::Yes ? GemcutMark::Socketed
                                    : sup.otherTier         ? GemcutMark::OtherTier
                                                            : GemcutMark::Add;
            a.chips.push_back({static_cast<int>(si), mark});
            if (mark != GemcutMark::Socketed) a.complete = false;
            if (mark == GemcutMark::Socketed) tiles.MarkGem(*g, GemcutMark::Socketed, false);
            else tiles.MarkGem(*g, GemcutMark::Add, true);
        }
        SortChips(a.chips);
        tiles.Collect(a);
    } catch (...) {
        const uint64_t serial = state.tilesSerial, entity = state.selectedEntity;
        a = GemcutAdvice{};
        a.tilesSerial = serial;
        a.selectedEntity = entity;
    }
    return a;
}

} // namespace bp
