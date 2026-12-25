#pragma once
// TreeData.h - the PoE2 passive tree as a graph: Path of Building (PoE2)'s tree.json -> PassiveTree.
// The plugin ships a stripped copy as data/tree.json (tools/strip_tree.py); the loader reads an
// unstripped PoB tree.json too ("Update tree data", which turns a tree.lua into that JSON form first:
// LuaData.h). Pure: no SDK, no ImGui.
//
// Node POSITIONS ON SCREEN come from the live UI (TreeReader.h), never from here: Path of Building
// relocates the ascendancy areas, so Node::x / y of an ascendancy node are not the game's. x / y are
// kept for the main tree (they equal the game's group coordinates) and for tests.
//
// Threads: a PassiveTree is immutable after ParseTree. The App loads it on the job thread and
// publishes it as shared_ptr<const PassiveTree>; any thread may read it.
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "GamePassives.h"
#include "Http.h"
#include "Types.h"

namespace bp {

enum NodeFlag : uint32_t {
    kNodeNotable = 1u << 0,
    kNodeKeystone = 1u << 1,
    kNodeJewel = 1u << 2,                 // "isJewelSocket"
    kNodeClassStart = 1u << 3,            // has "classesStart": the class art, not an allocatable node
    kNodeAscStart = 1u << 4,              // "isAscendancyStart"
    kNodeOnlyImage = 1u << 5,             // "isOnlyImage": decorative mastery art; does not exist for planning
    kNodeAttribute = 1u << 6,             // "isAttribute": "+5 to any Attribute" (Node::options)
    kNodeMultipleChoice = 1u << 7,        // "isMultipleChoice": the parent of choice options
    kNodeMultipleChoiceOption = 1u << 8,  // "isMultipleChoiceOption": needs its parent (Node::choiceParent)
    kNodeFreeAllocate = 1u << 9,          // "isFreeAllocate": costs no point
    kNodeSwitchable = 1u << 10,           // "isSwitchable": another class or ascendancy sees another passive
                                          // in this place (Node::variants)
    kNodeConstrained = 1u << 11,          // has "unlockConstraint" (Node::unlockNodes)
    kNodeVariantChoice = 1u << 12,        // "isMultipleChoiceVariant": allocated as usual, and the player picks
                                          // what it does from Node::choices (1.0: 14 ascendancy notables such
                                          // as Lessons in War, and 7 quest-reward passives)
    kNodeVariantRequired = 1u << 13       // has "variantRequirement": exists only while a kNodeVariantChoice
                                          // node has a choice (Node::requiredVariantNode / requiredVariant)
};

// One option of an attribute node, in PoB's override order (index 0 Str, 1 Dex, 2 Int).
struct AttrOption {
    uint16_t id = 0;        // the option's passive graph id (26297 / 14927 / 57022 in 0_5): what the
                            // game stores as the chosen option. NOT a tree node.
    Attr attr = Attr::None;
};

// One option of a kNodeVariantChoice node (the tree data's "options" list of an "isMultipleChoiceVariant"
// node), in the data's order. The game keeps a character's pick as the pair (the node's id, effectId)
// in its store of variant choices, the store attribute nodes use too.
struct VariantChoice {
    uint16_t effectId = 0;            // the option's own passive graph id (PassiveSkills): what the game
                                      // stores as the pick. NOT a tree node: IndexOf never accepts it
    std::string name;                 // "Path of the Sorceress"
    std::vector<std::string> stats;   // what the option does (may be empty)
};

// What a kNodeSwitchable node is for one class or one ascendancy (the tree data's "options" of an
// "isSwitchable" node). Keyed by a CLASS name ("Witch", "Druid"): the class that shares its start with
// another one sees its own passive there, with its own id, name and stats. Keyed by an ASCENDANCY name:
// "Abyssal Lich" reuses the 19 Lich nodes. 175 nodes in 1_0, 78 in 0_5.
struct NodeVariant {
    std::string key;                  // a ClassInfo::name or an AscendancyInfo::name (display name)
    uint16_t id = 0;                  // the variant's own passive graph id, 0 = it has none (the base id is
                                      // used). NOT a tree node: PassiveTree::aliasOf maps it to the base node
    std::string name;                 // "" = the base node's name
    std::vector<std::string> stats;   // used when hasStats (may be an empty list)
    bool hasStats = false;            // false = the base node's stats
};

// Node::drawnOrbit value of a link the tree data marks as a plain straight line (orbit 2147483647).
inline constexpr int8_t kLinkStraight = 127;

struct Node {
    uint16_t id = 0;                  // "skill" = PassiveSkillGraphId: the id PoB and the game use
    std::string stringId;             // PassiveSkills.dat Id ("witch_sorceress_notable2"): the .build format's id
    std::string name;
    uint32_t flags = 0;               // NodeFlag
    uint32_t group = kNoIndex;        // index into PassiveTree::groups
    int orbit = 0;
    int orbitIndex = 0;
    float x = 0.0f, y = 0.0f;         // centre in tree-data units (see the header comment)
    float angle = 0.0f;               // radians on its orbit, 0 = up, clockwise (x = sin, y = -cos)
    float orbitRadius = 0.0f;         // tree units; 0 on orbit 0
    // The ascendancy the node belongs to, as the tree data writes it ("ascendancyName": the DISPLAY
    // name, e.g. "Disciple of Varashta"); "" on the main tree.
    std::string ascendancy;
    std::vector<NodeVariant> variants;       // kNodeSwitchable only, sorted by key
    std::vector<std::string> classesStart;   // kNodeClassStart: the class names that start here
    // Adjacent node INDICES, both directions, deduplicated, sorted. Everything the game lets a path
    // cross is here: also links between the main tree and an ascendancy and links from class starts.
    // kNodeOnlyImage nodes are never in it.
    std::vector<uint32_t> links;
    // The subset of `links` that is DRAWN as a line (both ends on the main tree or in one ascendancy,
    // no class start). Sorted. The overlay draws lines only along these.
    std::vector<uint32_t> drawnLinks;
    // Parallel to drawnLinks: how the game draws that line (the tree data's connection "orbit", read
    // the way Path of Building's PassiveTree.lua BuildConnector reads it):
    //   0              no orbit given: an arc along the shared orbit when both ends are in the same
    //                  group on the same orbit (> 0), else a straight line;
    //   +-1 .. +-9     an arc of radius orbitRadii[|v|] through both ends. The sign picks the side of
    //                  the chord the centre is on, for the direction THIS node -> the linked node
    //                  (the linked node's own entry holds the negated value, so both give one centre):
    //                    d = |p2 - p1|, r = the radius; when d >= 2 r the line is straight; else
    //                    h = sqrt(r * r - d * d / 4) * sign(v)
    //                    centre = p1 + (p2 - p1) / 2 + h * ((p2.y - p1.y) / d, -(p2.x - p1.x) / d)
    //                  (y grows downwards, in tree units and on screen alike);
    //   kLinkStraight  the data says 2147483647: always a straight line, also on a shared orbit.
    // About a third of the drawn links carry a non-zero value (0_5: 1867 of 5149, 135 of them
    // 2147483647): the "same group, same orbit" rule alone draws them wrong.
    std::vector<int8_t> drawnOrbit;
    AttrOption options[3];            // kNodeAttribute only
    uint32_t choiceParent = kNoIndex; // kNodeMultipleChoiceOption: the kNodeMultipleChoice node it hangs off
    std::vector<uint32_t> unlockNodes;       // kNodeConstrained: every one must be allocated first
    std::vector<VariantChoice> choices;      // kNodeVariantChoice only, in the data's order (at most 16)
    // kNodeVariantRequired: the kNodeVariantChoice node whose pick decides whether this node exists, and
    // the VariantChoice::effectId that pick must be (0 = any pick). In 1_0 the 16 warband passives of
    // Master at Arms: 12 need one warband of "Lessons in War", 4 any warband. A requirement the data
    // cannot resolve (an unknown node, a node without choices, an effectId that is none of its choices)
    // is dropped with its flag.
    uint32_t requiredVariantNode = kNoIndex;
    uint16_t requiredVariant = 0;
    std::vector<std::string> stats;   // notables, keystones, jewel sockets, ascendancy nodes (the strip
                                      // tool drops the stats of plain small nodes)

    bool Is(uint32_t f) const { return (flags & f) != 0; }
    bool IsAscendancy() const { return !ascendancy.empty(); }
    // Does allocating it spend a point? Not for "isFreeAllocate" nodes and not for the options of a
    // multiple-choice node (Path of Building's CountAllocNodes), nor for the start nodes and the art,
    // which are never allocated at all.
    bool CostsPoint() const {
        return !Is(kNodeFreeAllocate | kNodeMultipleChoiceOption | kNodeClassStart | kNodeAscStart | kNodeOnlyImage);
    }
    // The variant a character sees: the one keyed by its class name, else the one keyed by its
    // ascendancy's display name (Path of Building's order); nullptr = the base node as it is.
    const NodeVariant* VariantFor(std::string_view className, std::string_view ascendancyName) const {
        for (const NodeVariant& v : variants)
            if (!className.empty() && v.key == className) return &v;
        for (const NodeVariant& v : variants)
            if (!ascendancyName.empty() && v.key == ascendancyName) return &v;
        return nullptr;
    }
    // The name and the stats to show to that character (tooltips, the Passives tab): the variant's
    // where it has its own, else the base node's.
    const std::string& NameFor(std::string_view className, std::string_view ascendancyName) const {
        const NodeVariant* v = VariantFor(className, ascendancyName);
        return (v && !v->name.empty()) ? v->name : name;
    }
    const std::vector<std::string>& StatsFor(std::string_view className, std::string_view ascendancyName) const {
        const NodeVariant* v = VariantFor(className, ascendancyName);
        return (v && v->hasStats) ? v->stats : stats;
    }
    // The option of a kNodeVariantChoice node with this effectId; nullptr when it has none such.
    const VariantChoice* ChoiceById(uint16_t effectId) const {
        if (effectId == 0) return nullptr;
        for (const VariantChoice& c : choices)
            if (c.effectId == effectId) return &c;
        return nullptr;
    }
    // The game has a node element for it that can be allocated (not art, not a class start).
    bool Allocatable() const { return !Is(kNodeOnlyImage | kNodeClassStart); }
    // A node the planner routes to: notable, keystone or jewel socket.
    bool IsObjective() const { return Is(kNodeNotable | kNodeKeystone | kNodeJewel); }
};

struct Group {
    float x = 0.0f, y = 0.0f;
};

struct AscendancyInfo {
    std::string name;                 // display name ("Abyssal Lich")
    std::string internalId;           // "Witch3b": what a BuildSpec::ascendancyId holds
    // The Node::ascendancy value its nodes carry: the name itself, except for an ascendancy that
    // reuses another one's switchable nodes ("Abyssal Lich" -> "Lich": the data's "replace", else the
    // nodes holding a variant keyed by its name). Two ascendancies with one nodesName cannot be told
    // apart by a character's allocated nodes: whenever one side comes from the game, compare
    // ascendancies by nodesName, never by internalId.
    std::string nodesName;
};

struct ClassInfo {
    std::string name;                 // "Sorceress"
    int integerId = -1;               // what a BuildSpec::classId holds
    std::vector<AscendancyInfo> ascendancies;   // tree-data order (index + 1 = PoB's legacy ascendClassId)
};

struct PassiveTree {
    // bp_meta of the stripped file. An unstripped PoB tree.json names no version at all: source and
    // commit are then "" and treeVersion is the `versionHint` given to ParseTree / LoadTreeFile.
    std::string source, treeVersion, commit;
    std::vector<Node> nodes;
    std::vector<Group> groups;
    std::vector<ClassInfo> classes;
    std::vector<int> orbitRadii;
    std::vector<int> skillsPerOrbit;
    std::unordered_map<uint16_t, uint32_t> indexById;   // Node::id -> node index (base ids only)
    // NodeVariant::id -> the index of the node it is a variant of (169 ids in 1_0, none of them a
    // Node::id), and the game list's class variants the tree data lacks (AttachGame). Path of Building
    // lists the BASE id of such a passive, and so does the game's allocated list (seen with a Duelist);
    // what the tree panel names for one is not captured yet. So every id that comes from outside
    // (a build, the character's list, a node element) goes through IndexOf / BaseId, which accept both.
    std::unordered_map<uint16_t, uint32_t> aliasOf;
    // AttrOption::id -> its attribute (filled by ParseTree; AttrOfOption falls back to a scan of the
    // attribute nodes when it is empty, e.g. for a tree built by hand).
    std::unordered_map<uint16_t, Attr> attrOfOption;
    // What the game's own tables add (GamePassives.h: quest-reward passives, the Pathfinder's alternate
    // attribute options, the options' game Ids). Not filled by ParseTree: the App loads
    // data/game_passives.json next to whichever tree it uses and hands it to AttachGame. IndexOf / Find
    // accept a quest-reward passive only when the tree data has a node for it, and never an option.
    GamePassives game;

    // Passives (Node::id, art left out) that earlier data of this same treeVersion had and this data has no
    // longer, sorted: Path of Building keeps one version folder across game patches, so a build of the same
    // version can name one (18849, gone with PoE2 1.0.1). The character can never take it. Read from
    // bp_meta.removedIds (tools/strip_tree.py --previous); a downloaded tree gets them from InheritRemoved.
    std::vector<uint16_t> removedIds;
    bool IsRemoved(uint16_t id) const;
    // Adds what `bundled` (the plugin's own data) knows and this tree does not to removedIds: its nodes and
    // its own removedIds. Only for two trees of one treeVersion: a tree of a newer version already has a rule
    // for the ids of older ones (Loadouts.h NeverListedIds).
    void InheritRemoved(const PassiveTree& bundled);

    // Sets `game`. A quest-reward passive this tree data lists gets kNodeFreeAllocate: the game never
    // charges a point for one, whatever the data says, so the reader's counts, the planner's costs and
    // the stages agree with the game. A class variant the tree data does not know is added to aliasOf
    // when its node is in the tree.
    void AttachGame(GamePassives list);

    bool Empty() const { return nodes.empty(); }
    // The node of a base id OR of a variant id; kNoIndex / nullptr when unknown.
    uint32_t IndexOf(uint16_t id) const;
    const Node* Find(uint16_t id) const;
    // The base id (Node::id) of a base or variant id; the id itself when the tree does not know it.
    // CharState::allocated, TreeNodeUi::id and everything the planner compares hold base ids.
    uint16_t BaseId(uint16_t id) const;

    const ClassInfo* ClassById(int integerId) const;             // nullptr when unknown
    const ClassInfo* ClassByName(std::string_view name) const;   // ASCII case-insensitive
    // The ascendancy with this internalId ("Sorceress3"); nullptr when unknown or "". *owner (optional)
    // gets its class.
    const AscendancyInfo* AscendancyById(std::string_view internalId, const ClassInfo** owner = nullptr) const;
    // The ascendancy whose nodes carry this Node::ascendancy value and, of those, the first in class
    // order (for "Lich": Lich, not Abyssal Lich). nullptr when unknown.
    const AscendancyInfo* AscendancyByNodesName(std::string_view nodesName, const ClassInfo** owner = nullptr) const;

    // The class start node of a class name ("Sorceress"); a start node is shared by two classes.
    // kNoIndex when unknown.
    uint32_t ClassStartNode(std::string_view className) const;
    // The start node of the ascendancy whose nodes carry `nodesName`. kNoIndex when unknown.
    uint32_t AscendancyStartNode(std::string_view nodesName) const;
    // Which attribute an option id of an attribute node means; Attr::None when it is no option id.
    Attr AttrOfOption(uint16_t optionId) const;
    // The option node of the kNodeMultipleChoice node at index `parent` with this id (the id of the node
    // itself, never a variant id); kNoIndex when `id` is no option of it.
    uint32_t OptionNode(uint32_t parent, uint16_t id) const;
    // Ids that Path of Building lists in a tree but the game never lists as allocated: every class
    // start and ascendancy start node. Sorted ascending.
    std::vector<uint16_t> StartNodeIds() const;
    // How many nodes the game has a node element for when `nodesName` is the character's ascendancy
    // ("" = none): every Allocatable main-tree node plus that ascendancy's nodes. TreeReader's
    // coverage test divides by it.
    int AllocatableCount(std::string_view nodesName) const;
};

// The option nodes a build picks without listing them (sorted, usually none): a pick of BuildSpec::variants
// on a passive that is a kNodeMultipleChoice one in this tree data and has that option as a node. A build
// saved before the game changed such a passive names the pick only that way (Path Seeker, up to 1.0.0b).
// An option of the passive the build lists itself wins, as in Path of Building.
std::vector<uint16_t> PickedOptionNodes(const PassiveTree& tree, const BuildSpec& spec);

// Parses a PoB-PoE2 tree.json, stripped or not. On failure returns false, leaves `out` empty and
// names the problem in `error` (English, may be null). Requirements: at least 1000 nodes and 6
// classes, every node's group known. `versionHint` ("0_5") becomes PassiveTree::treeVersion when the
// text has no bp_meta.treeVersion of its own (an unstripped PoB file names no version): the update
// job knows the version folder it downloaded from and the App keeps it in
// Settings::treeDownloadedVersion. Never throws.
bool ParseTree(std::string_view json, PassiveTree& out, std::string* error, std::string_view versionHint = {});

// The largest tree data file LoadTreeFile reads. "Update tree data" saves nothing larger: a tree.json
// download is capped below it (kTreeDownloadMaxBytes), and the JSON form LuaData makes of a tree.lua
// within LuaLimits stays under it (LuaData.h says how far a text can grow; tests pin both).
inline constexpr size_t kTreeFileMaxBytes = 64u << 20;

// Reads a file (at most kTreeFileMaxBytes) and parses it. Never throws.
bool LoadTreeFile(const std::filesystem::path& path, PassiveTree& out, std::string* error,
                  std::string_view versionHint = {});

// "Update tree data" (the App's job runs DownloadNewestTree with HttpSend bound to kTreeUpdateHosts)

// The hosts the update may contact.
inline constexpr std::string_view kTreeUpdateHosts[] = {"api.github.com", "raw.githubusercontent.com"};
inline constexpr size_t kTreeListingMaxBytes = 2u << 20;
inline constexpr uint32_t kTreeListingTimeoutMs = 20000;
inline constexpr size_t kTreeDownloadMaxBytes = 32u << 20;   // tree.json or tree.lua (1_0's tree.lua: 2.8 MB;
                                                              // LuaLimits caps what tree.lua may be)
inline constexpr uint32_t kTreeDownloadTimeoutMs = 60000;

// The GitHub API listing of Path of Building (PoE2)'s src/TreeData folder (JSON array of entries).
std::string TreeListingUrl();
// The newest version folder in that listing ("1_0": compared numerically part by part; folders that
// are not <digits>_<digits> are ignored). "" when the listing holds none or is not JSON.
std::string NewestTreeVersion(std::string_view listingJson);
// The raw tree.json of a version folder. "" when `version` is not <digits>_<digits> (nothing else
// may end up in the URL path).
std::string TreeFileUrl(std::string_view version);
// The raw tree.lua of a version folder (some folders ship no tree.json); "" as above.
std::string TreeLuaUrl(std::string_view version);
// Compares two version strings ("0_4" < "0_5" < "1_0"): -1, 0, 1. An unparsable one is the smaller.
int CompareTreeVersions(std::string_view a, std::string_view b);

// What DownloadNewestTree got.
struct TreeDownload {
    bool ok = false;
    bool cancelled = false;
    std::string version;       // the version folder ("1_0"), "" before the listing named one
    std::string fileName;      // "tree.json" or "tree.lua": the file the tree came from
    std::string jsonText;      // the tree in the JSON form (tree.json as served, or tree.lua through
                               // LuaDataToJson): what config/tree.json gets, so the loader stays JSON-only
    PassiveTree tree;          // ParseTree(jsonText, version as the hint)
    std::string error;         // English, "" when ok
    int httpStatus = 0;        // the last HTTP status seen, 0 = none
};

// "Update tree data" without the file write: the listing -> its newest version -> that folder's
// tree.json, or, when tree.json answers 404, its tree.lua read by LuaDataToJson (LuaData.h, default
// limits). A JSON form over kTreeFileMaxBytes is refused (the loader could not read it back), and the
// tree must parse before ok. Every request is a GET through `http` (the listing with
// kTreeListingMaxBytes / kTreeListingTimeoutMs, a file with kTreeDownloadMaxBytes /
// kTreeDownloadTimeoutMs); `cancel` (may be null) is checked between steps and handed to `http`. Runs
// on the job thread. Never throws.
TreeDownload DownloadNewestTree(const HttpFn& http, const std::atomic<bool>* cancel);

// At load: is a downloaded tree (config/tree.json) used rather than the bundled data/tree.json? A newer
// version is, an older one is not (CompareTreeVersions: a version that cannot be read is the older). Path
// of Building keeps one version across game patches, so of two trees of ONE version the download is used
// only while the plugin still brings the data it was made over: `downloadedOver` is the bundled
// PassiveTree::commit at that update (Settings::treeDownloadedOver; "" = not known, an update made before
// that setting existed). An update the user made stays, and never shadows the newer data of a later release.
bool DownloadedTreeWins(std::string_view downloadedVersion, std::string_view bundledVersion, std::string_view downloadedOver,
                        std::string_view bundledCommit);

// What "Update tree data" checks a download against before it replaces anything, the game list
// already attached to it (PassiveTree::AttachGame): the data the plugin brings must not lose what it
// holds, and what the game list cannot follow is said.
struct TreeDataCheck {
    // Passives that hold a pick in the plugin's own data (an attribute node, a kNodeVariantChoice node)
    // and are nodes of the download without one of those options (a format change upstream): the
    // character reader would refuse every character with a pick on one, so the App does not use such a
    // download (the data in use stays, and the player is told). An option of a kNodeVariantChoice node is
    // kept in either form the game gives a choice: in Node::choices, or as an option node of the passive
    // (a kNodeMultipleChoice one then, as Path Seeker is; the reader skips an old pick there).
    int lostChoices = 0;
    // Options of the download's choice passives that the game list names no game Id for
    // (GamePassives::choiceOptions; a newer tree's new choice passives) and that are no option of a
    // quest-reward passive it lists (those are never planned nor imported): the reader and the planner
    // follow them through the tree data, but a Mobalytics build's pick on one cannot be matched and is
    // not imported. The download is used, and the player is told.
    int unnamedOptions = 0;
};
TreeDataCheck CheckDownloadedTree(const PassiveTree& download, const PassiveTree& bundled);

} // namespace bp
