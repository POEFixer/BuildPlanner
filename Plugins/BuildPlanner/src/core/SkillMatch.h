#pragma once
// BuildPlanner - the character's skills and supports vs the build's skill set
// SkillMatch.h - the build's skill set against the character's skills and their socketed supports: one data
// source for the Skills panel marks, the "Build skills" window, the Skills tab and the Gemcutting card.
// Pure, deterministic, no SDK, never throws.
//
// What a "group" shows: its main skill = the enabled meta gem of the group when the gem table knows one
// (GemInfo::meta: in the game it is the skill gem and the skill it triggers sits in its socket, whichever of
// them the author selected in Path of Building to see its damage; of several the mainActive one), else the
// mainActive-th of the group's non-support gems, disabled ones counted (Types.h), else (that one disabled
// or the index out of range) the first enabled non-support gem; a group without an enabled non-support gem
// is left out. Its supports = the group's other enabled gems, in PoB order: the support gems and an active
// gem the build keeps in a meta gem's socket (Bone Cage in Cast on Critical). Disabled groups are left out;
// granted groups (GroupSource other than Gems) only when `includeGranted`, and Path of Building's generated
// copy of a skill another group is about (a granted group of nothing but the skill gem) only when the
// character has a further copy of that skill.
//
// Matching a build gem to a character gem: by gem id (NormalizeGemId of BuildGem::gemId against
// CharGem::gemId: the same string in PoB and in the game); when the build gem has no id, by its English
// name (case-insensitive) against CharGem::name, which is English on an English client only. Several groups
// or several copies of one skill: the pairs that fit best go first: the most gems of the group socketed
// (another tier counts half), then a group and a skill of the same source (granted with item-granted, own
// with own), then PoB's group order; of the copies left for one group the one that is exactly the group's,
// then the character's skill order. Generated copies take what is left.
//
// Sockets of a matched skill, each filled socket once, in this order:
//   1. InBuild    the socketed gem is one of the group's enabled gems OTHER than the main one, an active
//                 gem in a meta gem's socket included. Each build gem stands for one socket at most: a
//                 second socketed copy is NotInBuild;
//   2. OtherTier  it is another tier of a support of the group that is not matched yet
//                 (SameGemOtherTier over GemData; without gem data: SplitGemTier of the two English
//                 names, when the character gem has one): "Multishot I" where the build has
//                 "Multishot II". Never across gems of one family ("Wildshards" is not a tier of
//                 "Multishot");
//   3. NotInBuild everything else.
// A support of the build is "to add" only when no socket matched it either way; one matched as
// OtherTier is "to upgrade".
//
// Threads: stateless; the App calls MatchSkills on the render thread when the selected skill set or
// the character's skills (SkillsState::skillsSerial) change.
#include <string>
#include <vector>

#include "GemData.h"
#include "SkillsReader.h"
#include "Types.h"

namespace bp {

enum class Have : uint8_t {
    Unknown = 0,   // the character's skills are not known (not in game)
    Yes,
    No
};

struct SupportAdvice {
    int gem = -1;                 // index into the group's BuildSkillGroup::gems
    std::string name;             // BuildGem::name
    Attr color = Attr::None;
    Have have = Have::Unknown;    // socketed into the matched character skill (this very gem)
    bool otherTier = false;       // have == No, but another tier of it is socketed ("Other tier")
    std::string haveName;         // otherTier: the name of the tier that is socketed (game language)
};

// One skill group of the build, ready to draw.
struct GroupAdvice {
    int group = -1;               // index into BuildSkillSet::groups
    int mainGem = -1;             // index into that group's gems (the main skill)
    std::string name;             // the main skill's name
    std::string label;            // the group's label ("" none)
    int level = 0, quality = 0;   // the main gem's
    Attr color = Attr::None;      // the main gem's colour (GemData; None unknown)
    bool granted = false;         // GroupSource != Gems
    Have have = Have::Unknown;    // the character has this skill
    std::vector<SupportAdvice> supports;   // the group's enabled gems but the main one, PoB order
};

// What to mark on one support socket of one of the character's skills.
enum class SocketMark : uint8_t {
    None = 0,        // an empty socket, or a skill the build does not have
    InBuild,         // this gem is in the build's group (green tick)
    OtherTier,       // the build uses another tier of this support (amber arrow: "Other tier")
    NotInBuild       // this gem is not in the build's group (red cross)
};

// One skill of the character (parallel to SkillsState::skills).
struct CharSkillAdvice {
    int group = -1;                    // index into SkillAdvice::groups of the build group it matches, -1 none
    std::vector<SocketMark> sockets;   // one per socket of the skill (CharSkill::supports order)
    std::vector<int> add;              // indices into that group's supports: in the build, matched by NO
                                       // socket (neither InBuild nor OtherTier), PoB order
    std::vector<int> upgrade;          // indices into that group's supports: matched only as OtherTier
    std::vector<int> notInBuild;       // socket indices marked NotInBuild
    // The compact card beside a Skills panel block: "In the build" when all three lists are empty.
    bool Complete() const { return group >= 0 && add.empty() && upgrade.empty() && notInBuild.empty(); }
};

struct SkillAdvice {
    int skillSet = -1;                 // the skill set matched, -1 = the build has none
    bool charKnown = false;            // the character's skills were known
    std::vector<GroupAdvice> groups;   // the groups to show, PoB order
    std::vector<CharSkillAdvice> charSkills;   // parallel to SkillsState::skills (empty when !charKnown)
    std::vector<int> missing;          // indices into `groups`: skills the character does not have at all
};

// `skillSet` out of range (or -1) gives an empty advice. `skills` null or !skills->skillsKnown gives
// Have::Unknown everywhere and no charSkills. `gems` (may be null) supplies colours and tiers.
SkillAdvice MatchSkills(const BuildData& build, int skillSet, const SkillsState* skills, const GemData* gems,
                        bool includeGranted);

// Is `have` the gem `want` (see the matching rules above)? !have.present -> false.
bool SameGem(const BuildGem& want, const CharGem& have);

// Is `have` another TIER of the support `want` (rule 2 above)? false when it is the same gem, when
// either side has no tier, or when nothing tells (`gems` null and no English name to split).
bool OtherTierOf(const BuildGem& want, const CharGem& have, const GemData* gems);

} // namespace bp
