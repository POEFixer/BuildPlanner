#pragma once
// Reads files of the game's own Build Planner (*.build) into a build: the files build sites offer for download
// ("Build Planner Export" on Mobalytics, also Maxroll and poe.ninja). Writing such a file is BuildFile.h. No SDK,
// no network, never throws.
//
// Format: GGG's developer documentation (pathofexile.com/developer/docs/game, "Build Planner", version 1). Read:
//   name, author, link, ascendancy (the tree data's internalId "Monk3", else an ascendancy's name)
//   passives         a PassiveSkills Id, or { id, weapon_set, level_interval, additional_text, variant_effect_id
//                    (Path of Building's own addition) }. An Id the tree data lacks is dropped and counted
//                    (ImportResult::unknownPassives): a file made for an older game version has some. An Id
//                    listed more than once counts once: without a weapon set when one entry has none, else with
//                    the lowest set.
//   skills           a gem's BaseItemTypes Id, or { id, level_interval, additional_text, support_skills }
//   inventory_slots  { inventory_id, slot_x, level_interval, unique_name, additional_text }. Charms come as
//                    Flask1 x 2..4 (the game's own place), Trinket1 x 2..4 (Maxroll) or Charm1 x 0..2
//                    (Mobalytics); a second flask as Flask1 x 1 or Flask2.
// The format has no field for the rest, so it is taken from additional_text where the text is plain:
//   - the attribute of a "+5 to any Attribute" passive when the text names exactly one of the three in English,
//     the option of a choice passive when a line is the option's name; any other text becomes the passive's note.
//     Maxroll says the attribute by a colour, and its text also names ANOTHER passive ("Next node: ...") and an
//     order of its own: those are left out;
//   - an item: Path of Building writes its name and base type in the rarity's colour, Mobalytics and Maxroll the
//     base type as the first line (Maxroll with its attributes, "Twin Bow (Dex Base)"); the other lines are its mods ("1. " numbering and ruler lines removed). In any
//     other file the first line is the author's words ("Any Belt", "Rare Prismatic Ring", a sentence): it becomes
//     the item's NAME with no base, and GearMatch compares nothing (shown::DescribedOnly).
//
// Level ranges. Most files give every entry "from its required level to 100": that says nothing about stages and
// the file is one stage. A file is split into stages when the range of a passive, a skill or a support ends below
// 100, or when one slot has items of ranges that follow one another. Every level at which one of them or an item ends
// then ends a stage, and a stage holds what is in use at its last level ("Level 15-23"), but for what only starts
// there: that belongs to the next one.
//
// Several files. A site gives one file per variant of a build: together they become one build with a stage per
// file, the one with the fewest passives first; stages whose names say a level or an act keep that order among
// themselves. A file without passives (a shopping list) is left out. Mobalytics names a file "<variant> - <build>"
// and cuts it at 40 characters, the others "<build> - <variant>": the stages and the build are named from the halves.
//
// The files are untrusted: size, nesting and every list are capped, a value of an unexpected type counts as absent.
// Threads: stateless; the App calls everything here on its job thread.
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "PobImport.h"

namespace bp {

struct PassiveTree;   // TreeData.h
class GemData;        // GemData.h

struct BuildFileText {
    std::string fileName;   // without the folder, for messages and as the build's name when it has none; may be ""
    std::string json;
};

inline constexpr size_t kMaxBuildFilesAtOnce = 32;   // files of one import

// Does this (trimmed) text look like the content of a .build file: does it start with '{'?
bool LooksLikeBuildFile(std::string_view text);

// The files named by a text that is nothing but full paths ("C:\...") of .build files: one path, several lines, or
// paths in double quotes (Explorer's "Copy as path"). Empty for any other text, and for more than
// kMaxBuildFilesAtOnce. Each path once, in the text's order.
std::vector<std::filesystem::path> BuildFilePaths(std::string_view text);

// The files as one build. Fills r.build, r.name, r.source, r.unknownPassives and r.warnings; false with r.problem
// (BuildFileParse, BuildFileEmpty, BuildFileNoTree, Cancelled) and r.detail (English).
bool ImportBuildFiles(const std::vector<BuildFileText>& files, const GemData* gems, const PassiveTree* tree, ImportResult& r,
                      const std::atomic<bool>* cancel = nullptr);

// Reads the files and imports them; BuildFileRead when one cannot be read.
bool ImportBuildFilePaths(const std::vector<std::filesystem::path>& files, const GemData* gems, const PassiveTree* tree,
                          ImportResult& r, const std::atomic<bool>* cancel = nullptr);

// ---- The files on the disk (the Builds tab's list) ----

struct BuildFileEntry {
    std::filesystem::path path;
    uint64_t size = 0;
    int64_t time = 0;                   // last write, unix seconds
    std::string name, author, link, ascendancy;   // as the file has them
    bool read = false;                  // false: it could not be opened, the next look tries again
    bool usable = false;                // a build file with passives that this plugin did not write
};

struct FoundBuild {
    std::string name, author;
    std::vector<std::filesystem::path> files;   // newest first, at most kMaxBuildFilesAtOnce
    int64_t time = 0;                           // of the newest file
};

inline constexpr size_t kMaxFoundBuildFiles = 64;   // the newest ones are read, the others ignored

// Where a downloaded build file usually is: the user's Downloads folder and the game's BuildPlanner folder.
std::vector<std::filesystem::path> BuildFileFolders();

// The .build files directly in these folders, newest first. A file that `known` (the previous answer) lists with
// the same size and time is not read again. Only names ending in ".build" are ever opened, and a folder given as
// "\\server\share" is left out.
std::vector<BuildFileEntry> ScanBuildFiles(const std::vector<std::filesystem::path>& folders, const std::vector<BuildFileEntry>& known,
                                           const std::atomic<bool>* cancel);

// The usable files as builds, newest first. Files of one page of Mobalytics or Maxroll with the same author and
// ascendancy belong to one build, and of several with the same name only the newest counts: a copy, or the file
// before its author changed the build. Any other file is a build of its own; two with the same name and size are
// copies.
std::vector<FoundBuild> GroupBuildFiles(const std::vector<BuildFileEntry>& files);

// The text that imports these files (each path in double quotes): what BuildFilePaths reads.
std::string BuildFilePathsText(const std::vector<std::filesystem::path>& files);

} // namespace bp
