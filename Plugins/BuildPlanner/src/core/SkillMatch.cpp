// BuildPlanner - the character's skills and supports vs the build's skill set
// SkillMatch.cpp - see SkillMatch.h.
//
// Decisions the header leaves open:
//  - Gem ids are compared by GemData.h's NormalizeGemId rule, applied here without allocating.
//  - OtherTier through gem data needs BOTH gems in the table; else the English names decide: the build
//    gem's name and the character gem's, each the table's when it knows the gem (another game language
//    without the table finds no tier match). Tier bases are compared ASCII case-insensitively.
#include "SkillMatch.h"

#include <algorithm>
#include <string_view>

namespace bp {
namespace {

constexpr std::string_view kGemSingular = "Metadata/Items/Gem/";
constexpr std::string_view kGemPlural = "Metadata/Items/Gems/";

char Lower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

bool EqualsNoCase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (Lower(a[i]) != Lower(b[i])) return false;
    return true;
}

std::string_view Trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
    return s;
}

// The id without its "Metadata/Items/Gem(s)/" folder, so both spellings compare equal.
std::string_view GemIdTail(std::string_view id) {
    if (id.substr(0, kGemPlural.size()) == kGemPlural) return id.substr(kGemPlural.size());
    if (id.substr(0, kGemSingular.size()) == kGemSingular) return id.substr(kGemSingular.size());
    return id;
}

bool SameGemId(std::string_view a, std::string_view b) {
    if (a.empty() || b.empty()) return false;
    const bool folderA = GemIdTail(a).size() != a.size(), folderB = GemIdTail(b).size() != b.size();
    return folderA == folderB && GemIdTail(a) == GemIdTail(b);
}

const GemInfo* InfoOfBuildGem(const GemData* gems, const BuildGem& g) {
    if (!gems || gems->Empty()) return nullptr;
    const GemInfo* info = g.gemId.empty() ? nullptr : gems->Find(g.gemId, g.variantId);
    if (!info && !g.name.empty()) info = gems->FindByName(g.name);
    return info;
}

// The index of a group's main skill (the header's rule), -1 none.
int MainGemOf(const BuildSkillGroup& g, const GemData* gems) {
    int ordinal = 0, active = -1, firstEnabled = -1, meta = -1;
    for (size_t k = 0; k < g.gems.size(); ++k) {
        const BuildGem& gem = g.gems[k];
        if (gem.support) continue;
        const bool isActive = ordinal++ == g.mainActive;
        if (!gem.enabled) continue;
        if (firstEnabled < 0) firstEnabled = static_cast<int>(k);
        if (isActive) active = static_cast<int>(k);
        if (meta < 0 || isActive)
            if (const GemInfo* info = InfoOfBuildGem(gems, gem); info && info->meta) meta = static_cast<int>(k);
    }
    return meta >= 0 ? meta : active >= 0 ? active : firstEnabled;
}

// The same gem on two sides of the build.
bool SameBuildGem(const BuildGem& a, const BuildGem& b) {
    if (!a.gemId.empty() && !b.gemId.empty()) return SameGemId(a.gemId, b.gemId);
    const std::string_view x = Trim(a.name), y = Trim(b.name);
    return !x.empty() && EqualsNoCase(x, y);
}

// The sockets of one character skill against one group: the marks, and for each socket the gem of the group
// it stands for (InBuild: that gem; OtherTier: the tier the build wants; -1 none).
struct SocketFit {
    std::vector<SocketMark> marks;
    std::vector<int> gem;
    int score = 0;        // 2 per InBuild, 1 per OtherTier
    bool exact = false;   // nothing to add, to upgrade or to take out
};

SocketFit FitSockets(const BuildSkillGroup& g, int main, const CharSkill& sk, const GemData* gems) {
    SocketFit fit;
    fit.marks.assign(sk.supports.size(), SocketMark::None);
    fit.gem.assign(sk.supports.size(), -1);
    std::vector<uint8_t> taken(g.gems.size(), 0);
    const auto open = [&](size_t j) { return static_cast<int>(j) != main && g.gems[j].enabled && !taken[j]; };
    const auto take = [&](size_t k, size_t j, SocketMark mark) {
        taken[j] = 1;
        fit.marks[k] = mark;
        fit.gem[k] = static_cast<int>(j);
    };
    int inBuild = 0, otherTier = 0, other = 0;
    // 1. InBuild
    for (size_t k = 0; k < sk.supports.size(); ++k)
        for (size_t j = 0; j < g.gems.size() && sk.supports[k].present; ++j)
            if (open(j) && SameGem(g.gems[j], sk.supports[k])) {
                take(k, j, SocketMark::InBuild);
                ++inBuild;
                break;
            }
    // 2. OtherTier, against the gems not matched yet; 3. NotInBuild
    for (size_t k = 0; k < sk.supports.size(); ++k) {
        if (!sk.supports[k].present || fit.marks[k] != SocketMark::None) continue;
        for (size_t j = 0; j < g.gems.size() && fit.gem[k] < 0; ++j)
            if (open(j) && OtherTierOf(g.gems[j], sk.supports[k], gems)) take(k, j, SocketMark::OtherTier);
        if (fit.gem[k] >= 0) {
            ++otherTier;
        } else {
            fit.marks[k] = SocketMark::NotInBuild;
            ++other;
        }
    }
    int wanted = 0;
    for (size_t j = 0; j < g.gems.size(); ++j) wanted += static_cast<int>(j) != main && g.gems[j].enabled ? 1 : 0;
    fit.score = 2 * inBuild + otherTier;
    fit.exact = inBuild == wanted && otherTier == 0 && other == 0;
    return fit;
}

// A group of the build that may be shown, and the character's skill it took.
struct Candidate {
    int group = -1, main = -1;   // index into the set's groups; index into that group's gems
    bool granted = false;
    bool copy = false;           // Path of Building's generated copy of a skill another group is about
    int skill = -1;
    SocketFit fit;               // against `skill`
};

// Path of Building writes a group for every skill an item or a passive grants and keeps it beside the group
// the author made for that skill. Such a group (granted, nothing but the skill gem) is a copy when another
// group has the same main gem and is the author's own, carries other gems, or is an earlier copy.
void FlagCopies(const BuildSkillSet& set, std::vector<Candidate>& cands) {
    const auto bare = [&](const Candidate& c) {
        const std::vector<BuildGem>& gems = set.groups[static_cast<size_t>(c.group)].gems;
        for (size_t k = 0; k < gems.size(); ++k)
            if (static_cast<int>(k) != c.main && gems[k].enabled) return false;
        return true;
    };
    const auto main = [&](const Candidate& c) -> const BuildGem& {
        return set.groups[static_cast<size_t>(c.group)].gems[static_cast<size_t>(c.main)];
    };
    for (size_t i = 0; i < cands.size(); ++i) {
        if (!cands[i].granted || !bare(cands[i])) continue;
        for (size_t j = 0; j < cands.size() && !cands[i].copy; ++j)
            cands[i].copy = j != i && SameBuildGem(main(cands[i]), main(cands[j])) && (j < i || !cands[j].granted || !bare(cands[j]));
    }
}

// Pairs the candidates (the copies, or all the others) with the character's unused skills of the same gem, the
// best fit of the sockets first (the header's order).
void Pair(const BuildSkillSet& set, bool copies, const std::vector<CharSkill>& skills, const GemData* gems,
          std::vector<Candidate>& cands, std::vector<uint8_t>& used) {
    struct Option {
        size_t cand = 0, skill = 0;
        bool sameSource = false;
        SocketFit fit;
    };
    std::vector<Option> options;
    for (size_t i = 0; i < cands.size(); ++i) {
        const Candidate& c = cands[i];
        if (c.copy != copies) continue;
        const BuildSkillGroup& g = set.groups[static_cast<size_t>(c.group)];
        for (size_t k = 0; k < skills.size(); ++k)
            if (!used[k] && SameGem(g.gems[static_cast<size_t>(c.main)], skills[k].gem))
                options.push_back({i, k, c.granted == skills[k].itemGranted, FitSockets(g, c.main, skills[k], gems)});
    }
    // `exact` only chooses between copies for one group: between groups it would hand a skill without supports
    // to the group that wants none, and the supports of the first group would never be named.
    std::sort(options.begin(), options.end(), [](const Option& a, const Option& b) {
        if (a.fit.score != b.fit.score) return a.fit.score > b.fit.score;
        if (a.sameSource != b.sameSource) return a.sameSource;
        if (a.cand != b.cand) return a.cand < b.cand;
        if (a.fit.exact != b.fit.exact) return a.fit.exact;
        return a.skill < b.skill;
    });
    for (Option& o : options) {
        if (cands[o.cand].skill >= 0 || used[o.skill]) continue;
        used[o.skill] = 1;
        cands[o.cand].skill = static_cast<int>(o.skill);
        cands[o.cand].fit = std::move(o.fit);
    }
}

} // namespace

bool SameGem(const BuildGem& want, const CharGem& have) {
    if (!have.present) return false;
    if (!want.gemId.empty()) return SameGemId(want.gemId, have.gemId);
    const std::string_view a = Trim(want.name), b = Trim(have.name);
    return !a.empty() && EqualsNoCase(a, b);
}

bool OtherTierOf(const BuildGem& want, const CharGem& have, const GemData* gems) {
    try {
        if (!have.present || SameGem(want, have)) return false;
        const GemInfo* w = InfoOfBuildGem(gems, want);
        const GemInfo* h = (gems && !gems->Empty() && !have.gemId.empty()) ? gems->Find(have.gemId) : nullptr;
        if (w && h) return w != h && SameGemOtherTier(*w, *h);
        std::string baseW, baseH;
        const int tierW = SplitGemTier(w ? std::string_view(w->name) : std::string_view(want.name), &baseW);
        const int tierH = SplitGemTier(h ? std::string_view(h->name) : std::string_view(have.name), &baseH);
        return tierW > 0 && tierH > 0 && tierW != tierH && !baseW.empty() && EqualsNoCase(baseW, baseH);
    } catch (...) {
        return false;
    }
}

SkillAdvice MatchSkills(const BuildData& build, int skillSet, const SkillsState* skills, const GemData* gems,
                        bool includeGranted) {
    SkillAdvice a;
    try {
        if (skillSet < 0 || static_cast<size_t>(skillSet) >= build.skillSets.size()) return a;
        a.skillSet = skillSet;
        const BuildSkillSet& set = build.skillSets[static_cast<size_t>(skillSet)];
        a.charKnown = skills && skills->skillsKnown;
        const Have unknownOrNo = a.charKnown ? Have::No : Have::Unknown;

        std::vector<Candidate> cands;
        for (size_t gi = 0; gi < set.groups.size(); ++gi) {
            const BuildSkillGroup& g = set.groups[gi];
            if (!g.enabled) continue;
            Candidate c;
            c.granted = g.source != GroupSource::Gems;
            if (c.granted && !includeGranted) continue;
            c.group = static_cast<int>(gi);
            c.main = MainGemOf(g, gems);
            if (c.main >= 0) cands.push_back(std::move(c));
        }
        FlagCopies(set, cands);
        if (a.charKnown) {
            std::vector<uint8_t> used(skills->skills.size(), 0);
            Pair(set, false, skills->skills, gems, cands, used);
            Pair(set, true, skills->skills, gems, cands, used);
            a.charSkills.resize(skills->skills.size());
            for (size_t ci = 0; ci < a.charSkills.size(); ++ci)
                a.charSkills[ci].sockets.assign(skills->skills[ci].supports.size(), SocketMark::None);
        }

        for (Candidate& c : cands) {
            if (c.copy && c.skill < 0) continue;   // the skill is listed by the other group
            const BuildSkillGroup& g = set.groups[static_cast<size_t>(c.group)];
            const BuildGem& mg = g.gems[static_cast<size_t>(c.main)];
            const int index = static_cast<int>(a.groups.size());
            GroupAdvice ga;
            ga.group = c.group;
            ga.mainGem = c.main;
            ga.name = mg.name;
            ga.label = g.label;
            ga.level = mg.level;
            ga.quality = mg.quality;
            ga.color = GemColorOf(gems, mg.gemId, mg.name);
            ga.granted = c.granted;
            ga.have = c.skill >= 0 ? Have::Yes : unknownOrNo;
            for (size_t k = 0; k < g.gems.size(); ++k) {
                const BuildGem& gem = g.gems[k];
                // Active gems too: one the build keeps in a meta gem's socket is shown and added like a support.
                if (static_cast<int>(k) == c.main || !gem.enabled) continue;
                SupportAdvice sa;
                sa.gem = static_cast<int>(k);
                sa.name = gem.name;
                sa.color = GemColorOf(gems, gem.gemId, gem.name);
                sa.have = unknownOrNo;
                ga.supports.push_back(std::move(sa));
            }
            if (c.skill < 0) {
                if (a.charKnown) a.missing.push_back(index);
                a.groups.push_back(std::move(ga));
                continue;
            }

            // The sockets of the skill it took.
            const CharSkill& sk = skills->skills[static_cast<size_t>(c.skill)];
            CharSkillAdvice& adv = a.charSkills[static_cast<size_t>(c.skill)];
            adv.group = index;
            for (size_t k = 0; k < c.fit.marks.size(); ++k) {
                if (c.fit.marks[k] == SocketMark::NotInBuild) adv.notInBuild.push_back(static_cast<int>(k));
                for (size_t si = 0; si < ga.supports.size(); ++si) {
                    SupportAdvice& sup = ga.supports[si];
                    if (c.fit.gem[k] < 0 || sup.gem != c.fit.gem[k]) continue;
                    if (c.fit.marks[k] == SocketMark::InBuild) {
                        sup.have = Have::Yes;
                    } else {
                        sup.otherTier = true;
                        sup.haveName = sk.supports[k].name;
                    }
                }
            }
            adv.sockets = std::move(c.fit.marks);
            for (size_t si = 0; si < ga.supports.size(); ++si) {
                const SupportAdvice& sup = ga.supports[si];
                if (sup.have == Have::Yes) continue;
                (sup.otherTier ? adv.upgrade : adv.add).push_back(static_cast<int>(si));
            }
            a.groups.push_back(std::move(ga));
        }
    } catch (...) {
        a = SkillAdvice{};
    }
    return a;
}

} // namespace bp
