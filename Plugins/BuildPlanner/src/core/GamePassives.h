#pragma once
// GamePassives.h - data/game_passives.json: what the plugin takes from the game's own tables because
// Path of Building's tree data may lack it or does not say it. Pure: no SDK, no ImGui.
//
//   - Quest-reward passives (PassiveSkillQuestStaticRewards): a finished quest unlocks one, and the
//     player takes it on the tree for free. The game lists a taken one in the character's allocated
//     list like any passive; it costs no point and grants none. Seven of them are variant nodes: the
//     player picks one of their options, which the game keeps in its store of variant choices as the
//     pair (node, option), the store attribute nodes use too. The shipped tree has a node for each, an
//     older download may have none: PassiveTree::AttachGame makes such a node free, and CharReader keeps
//     a taken one among the quest-reward passives and, when the tree has its node, in the allocated list.
//   - The Pathfinder's alternate attribute options: while Traveller's Wisdom is allocated the game
//     offers three more options on an attribute node ("Damage", "Defences", "Cost Efficiency") besides
//     Strength, Dexterity and Intelligence.
//   - The options of the choice passives (the tree data's kNodeVariantChoice nodes) with the game's own
//     PassiveSkills.Id: the tree data names an option by its graph id only (VariantChoice::effectId),
//     a build site by the game's Id (the Mobalytics import, Mobalytics.h).
//   - The class variants (ClassPassiveSkillOverrides, AscendancyPassiveSkillOverrides): the passive another
//     class of a shared start, or the Abyssal Lich, has in the place of a node, by its own graph id. Path of
//     Building's 1_0 tree names one class per node, so it lacks the ids of the Monk and the Mercenary:
//     PassiveTree::AttachGame adds what a tree lacks to its variant ids.
// Every id here is a PassiveSkillGraphId. Options, alternates and variants are never nodes of the shipped
// tree data (tests pin it).
//
// The list rides on the tree data it was loaded with (PassiveTree::game): the App loads it next to
// whichever tree is in use, bundled or downloaded. Immutable once published, like the tree.
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace bp {

inline constexpr size_t kMaxGamePassives = 256;   // quest-reward passives in one file
inline constexpr size_t kMaxGameOptions = 16;     // options of one passive; attribute alternates
inline constexpr size_t kMaxGameChoiceOptions = 512;   // choice options in one file
inline constexpr size_t kMaxGameClassVariants = 4096;  // class variants in one file
inline constexpr size_t kMaxGameStringIdBytes = 128;
inline constexpr size_t kMaxGamePassivesFileBytes = 1u << 20;

// A passive's option: what the game stores as the pick in its store of variant choices.
struct GameOption {
    uint16_t id = 0;        // the option's PassiveSkillGraphId (no node of the passive graph)
    std::string name;       // the game's English name ("Kabala Clan Relic"), may be ""
    std::string stringId;   // choiceOptions only: the game's PassiveSkills.Id ("AscendancyMonk3Notable6"),
                            // [A-Za-z0-9_]{1,128}; "" in the other lists
};

struct QuestPassive {
    uint16_t id = 0;                    // a node of the game's passive graph
    std::string name;                   // "Head of the Winter Wolf", may be ""
    std::vector<GameOption> options;    // non-empty: a variant node (the player picks one); sorted by id
    const GameOption* OptionById(uint16_t optionId) const;   // nullptr when it is none of its options (or 0)
};

// What another class sees in the place of a passive.
struct ClassVariant {
    uint16_t id = 0;     // the variant's own PassiveSkillGraphId (no node of the passive graph)
    uint16_t node = 0;   // the node it stands in for
};

struct GamePassives {
    std::string gameVersion;                       // bp_meta.gameVersion ("1.0.0.2.6"), "" unknown
    std::vector<QuestPassive> quest;               // sorted by id, unique
    std::vector<GameOption> attributeAlternates;   // sorted by id: the Pathfinder's alternate options
    std::vector<GameOption> choiceOptions;         // sorted by id: the choice passives' options, with stringId
    std::vector<ClassVariant> classVariants;       // sorted by id

    bool Empty() const { return quest.empty() && attributeAlternates.empty() && choiceOptions.empty() && classVariants.empty(); }
    const QuestPassive* Quest(uint16_t id) const;  // nullptr when `id` is no quest-reward passive node
    bool IsQuest(uint16_t id) const { return Quest(id) != nullptr; }
    const GameOption* AttributeAlternate(uint16_t optionId) const;   // nullptr when none
    const GameOption* ChoiceOption(uint16_t optionId) const;         // nullptr when none
};

// Parses the file's text: one JSON object with a "questPassives" list of {"id", "name"[, "options"]}
// entries and, each optional, an "attributeAlternates" list of {"id", "name"}, a "choiceOptions" list of
// {"id", "stringId", "name"} and a "classVariants" list of {"id", "node"}. Refuses the whole file (out
// empty, *error English) when it has another shape, when an id is not 1..65535 or appears twice anywhere
// (a node, an option, an alternate, a choice option, a class variant; the "node" of a class variant is no
// entry of its own), when a choice option's stringId is not [A-Za-z0-9_]{1,128}, when an option list is
// empty or a list exceeds its cap. Unknown keys are ignored. Never throws.
bool ParseGamePassives(std::string_view json, GamePassives& out, std::string* error);

// Reads (at most kMaxGamePassivesFileBytes) and parses a file. Never throws.
bool LoadGamePassivesFile(const std::filesystem::path& path, GamePassives& out, std::string* error);

} // namespace bp
