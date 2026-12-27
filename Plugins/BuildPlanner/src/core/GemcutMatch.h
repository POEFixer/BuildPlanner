#pragma once
// BuildPlanner - the build on the support Gemcutting window
// GemcutMatch.h - what the plugin says about the game's window for cutting a support gem
// (GemcutReader.h): the card beside the window and the marks on its gem tiles, from the skill
// advice (SkillMatch.h), the character's skills (SkillsReader.h), the gem table (GemData.h) and
// what the reader saw (the selection and the tile index). Pure, deterministic, no SDK, never throws.
//
// The column's tabs (GemcutState::tabs) the character's skill list lacks (a tab whose entity is no
// CharGem::entity; every tab while the character's skills are not known: the weapons' default attacks,
// Parry, Raise Shield, Feasting Blade) are paired with the build's groups by order alone (their sockets
// are not known, so SkillMatch's rule cannot be used): in column order, each such tab takes the first
// group, in PoB order, whose main gem has the tab's id (NormalizeGemId on both sides: "Gem/" and "Gems/"
// are one gem) and that neither a character's skill (GroupAdvice::have == Yes) nor an earlier tab took. A
// group a tab took is one the character has.
//
// The card follows the window's left column:
//   a skill selected   the build's group of that skill: the character's skill whose gem entity is the
//                      selected entity (CharGem::entity) and the group SkillMatch matched to it; else
//                      the group the selected tab took; else the first group whose main gem's id is
//                      the selected gem id (the tabs not known, or more tabs of one skill than groups).
//                      Found by the entity, a support's chip has the mark of the Skills tab (Socketed =
//                      socketed in that skill, OtherTier = another tier of it is socketed, Add =
//                      neither). Found otherwise (byGemId: a skill SkillsReader does not read, or a
//                      second copy of a skill) nothing socketed is known: every support is Add. No such
//                      group: NotInBuild, named as the game names it (GemcutState::selectedName, else
//                      the character's gem name).
//   "All Gems"         every group the character has (SkillMatch's, or a tab took it; every group
//                      while its skills are not known) whose supports are not all socketed: one row
//                      each with its Add and OtherTier chips; the others only count (completeSkills).
//                      The groups the character does not have count apart (missingSkills): the card
//                      never calls a build "complete" for skills it lacks. A group without a support
//                      gem is none of the three (nothing of it to cut: PoB's generated groups).
// Only SUPPORT gems are listed (BuildGem::support): an active gem the build keeps in a meta gem's socket
// (Bone Cage in Cast on Critical) cannot be cut from an Uncut Support Gem, so it is no chip and does not
// keep a skill from being complete here.
// An Uncut Skill or Spirit Gem (GemcutState::skillGems): the card MissingSkills, the skill gems the build needs, the
// character lacks and the window can cut: main skills and those in the socket of a meta gem. A gem without a tile
// is not listed, nor Feasting Blade, which the character may have unseen; their tiles get Add.
// Chip order: Add, then OtherTier, then Socketed; Path of Building's order inside each.
//
// Tile marks (only while GemcutState::tilesKnown; a tile's gem is GemTile::gemId):
//   a skill selected   Add on the tile of every support whose chip is Add or OtherTier (the tier the
//                      build wants); OtherTier on every tile that is ANOTHER tier of such a support
//                      (SameGemOtherTier over GemData: Brutality I where the build wants Brutality II;
//                      a gem the table does not know has no tier); Socketed on the tile of every
//                      support socketed in the skill. A tile that would get two marks keeps the
//                      first of Socketed, Add, OtherTier.
//   "All Gems"         Add on the tile of every support some listed row still needs. Nothing else.
//   NotInBuild         none.
// Marks are listed Add first, then Socketed, then OtherTier (tile order inside each) and cut at
// kMaxGemcutMarks (what ReadGemcutFrame reads in one frame).
//
// Threads: stateless. The App calls MatchGemcut on the render thread when the selection, the tabs, the
// tile index or the skill advice change, and passes `wantedTiles` to ReadGemcutFrame every frame.
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "GemData.h"
#include "GemcutReader.h"
#include "SkillMatch.h"
#include "SkillsReader.h"
#include "Types.h"

namespace bp {

// A mark on a support chip of the card or on a gem tile of the window (the Skills tab's marks).
enum class GemcutMark : uint8_t {
    None = 0,
    Add,         // plus: a support of the build that is not socketed; on a tile: that very gem
    OtherTier,   // arrow: chip = another tier of this support is socketed; tile = another tier of a
                 // support the build still needs
    Socketed     // tick: socketed in the selected skill
};

enum class GemcutCard : uint8_t {
    None = 0,      // nothing to show: no selection, or the build has no skill set to compare
    Skill,         // the selected skill is one of the build: group, chips, complete
    NotInBuild,    // the selected skill is not in the build: name only
    AllGems,       // "All Gems": rows, completeSkills
    MissingSkills  // an Uncut Skill / Spirit Gem window: the build's skills the character lacks and can cut there
};

struct GemcutChip {
    int support = -1;                     // index into the group's GroupAdvice::supports
    GemcutMark mark = GemcutMark::None;
};

// "All Gems": one skill of the build that still lacks supports.
struct GemcutRow {
    int group = -1;                       // index into SkillAdvice::groups
    std::vector<GemcutChip> chips;        // Add, then OtherTier
};

struct GemcutTileMark {
    int tile = -1;                        // index into GemcutState::tiles
    GemcutMark mark = GemcutMark::None;
};

inline constexpr size_t kMaxGemcutMarks = kMaxGemcutFrameTiles;

struct GemcutAdvice {
    GemcutCard card = GemcutCard::None;

    // Skill:
    int group = -1;                       // index into SkillAdvice::groups
    bool byGemId = false;                 // found by its tab or gem id, not by the entity: nothing socketed is known
    std::vector<GemcutChip> chips;        // every support of the group: Add, OtherTier, Socketed
    bool complete = false;                // no chip is Add or OtherTier (every support socketed)

    // Skill and NotInBuild: the skill's name as shown.
    std::string name;                     // Skill: the build's (GroupAdvice::name); NotInBuild: the game's
    Attr color = Attr::None;              // the skill gem's colour (GemData; None unknown)

    // AllGems:
    std::vector<GemcutRow> rows;          // PoB order
    int completeSkills = 0;               // skills the character has with every support socketed (no row)
    int missingSkills = 0;                // skills of the build the character does not have (no row)

    // MissingSkills: the skill gems to cut in this window, PoB order, each once; their tiles get Add. A group's main
    // skill, or a skill in the socket of a meta gem (a curse in Blasphemy).
    struct Gem {
        std::string name;
        Attr color = Attr::None;
        bool operator==(const Gem&) const = default;
    };
    std::vector<Gem> missing;

    // Tile marks:
    std::vector<GemcutTileMark> tiles;    // each tile at most once
    std::vector<int> wantedTiles;         // parallel to `tiles`: ReadGemcutFrame's `wantedTiles`
    uint64_t tilesSerial = 0;             // GemcutState::tilesSerial the marks index into
    uint64_t selectedEntity = 0;          // the selection they were made for (0 = All Gems)
};

// The skill advice MatchGemcut takes: MatchSkills with every granted group, because the window lists
// the skills items and passives grant like any other (the Skills tab's setting does not apply here).
SkillAdvice GemcutSkillAdvice(const BuildData& build, int skillSet, const SkillsState* skills, const GemData* gems);

// `advice` must be GemcutSkillAdvice's answer for `build` (its skillSet indexes build.skillSets).
// `skills` and `gems` may be null. A selection of None, or an advice without a skill set, gives card None.
GemcutAdvice MatchGemcut(const BuildData& build, const SkillAdvice& advice, const SkillsState* skills, const GemData* gems,
                         const GemcutState& state);

} // namespace bp
