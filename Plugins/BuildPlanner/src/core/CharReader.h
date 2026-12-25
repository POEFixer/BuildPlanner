#pragma once
// The character's allocated passives, weapon sets, picks, points and level, read from the passive
// allocation object behind the PlayerServerData (valid while the tree is closed too). The path, the fields,
// their checks and the bounded fallback scans, and how to find them again after a patch: docs/OFFSETS.md
// section 4.2.
//
// WATCHER thread only (2 Hz, 10 Hz while the tree is open: App decides). Publishes an immutable CharState.
//
// VALIDATION, all of it on every read; a failure publishes valid == false with a problem code and the
// overlay of that part draws nothing: the self-pointer pair of the object, the vtable inside the module
// image, vector headers sane (count <= 400, 4-byte entries, ids strictly ascending, the weapon set byte
// 0..3: ordinary points or Weapon Set I..III), >= 90 % of the ids known to the tree data (quest-reward
// passives left out of the share), level 1..100 and equal to the SDK's player level, quest points and points
// from passives 0..60, weapon set points and those from passives 0..100 each, ascendancy points and those
// from passives 0..16 each, free points >= 0 (main tree, weapon sets and ascendancy). With the tree open the
// node state bytes (Offsets::nodeState over TreeTable::nodes) cross-check the list.
// VARIANTS: the vector at Offsets::objAttributes is the game's store of variant choices, attribute choices
// among them: one u32 per allocated passive whose effect the player picks, low u16 the node, high u16 the
// option's graph id, kept sorted by node (the game inserts at lower_bound and reads it with a binary
// search). Its torn-read guard is that order: nodes strictly ascending. Per entry, checked in this order:
//   - a tree attribute node: the option is Str / Dex / Int (CharState::attributes) or one of the
//     Pathfinder's alternates of GamePassives (CharState::variants, no attribute), else BadList;
//   - a tree kNodeVariantChoice node: the option is one of its Node::choices (CharState::variants),
//     else BadList;
//   - a quest-reward variant passive of GamePassives: one of its options (CharState::variants), else
//     BadList;
//   - a tree kNodeMultipleChoice node: one of its option nodes is a pick from before the game made the
//     passive a multiple-choice one (Path Seeker, 1.0.0c): skipped, counted (variantsStale); else BadList;
//   - any other node the tree data knows: BadList (a known node with no options);
//   - a node nobody knows: skipped, counted (variantsUnknown).
// A checked entry of a node that is not allocated is skipped and counted (variantsStale).
// QUEST-REWARD PASSIVES (GamePassives::quest): the game lists a taken one in the allocated list like
// any passive (weapon set byte 0, else BadList). They cost no point. Every taken one is in
// CharState::questPassives; in `allocated` too only when the tree data has a node for it (Path of Building's
// 1_0 tree since 2026-12-18; free: PassiveTree::AttachGame), where the open-tree cross-check leaves it out.
// One in the granted list is skipped and counted.
// GRANTED (Offsets::objGranted: the server's list of item-granted passives) and JEWEL SOCKETS
// (Offsets::objJewelSockets: the allocated ones): only a malformed header or more than 400 / 64 entries
// refuses. An id the tree data does not know is skipped and counted (grantedUnknown, jewelUnknown): the
// data may be behind the game, and nothing downstream uses either list (a change of one does not move
// `serial`).
// A CHARACTER WITH NO PASSIVE whose block moved (a hotfix put a member before it): the vector scan needs
// a list to find. When the object at the configured slots validates, its read fails and the vector scan
// finds no list (whatever the configured place holds: a move can put any member there), the reader
// tries the vector scan's shifts and takes one only when the whole read passes there AND its anchors
// hold: the allocated, expansion and variant lists empty, the from-passives values and the five
// counters (Offsets::objCounters) exactly 0, the class byte's low 5 bits the host player's class (its
// high 3 bits <= 6); and no other shift passes too. Never tried without objClassByte and objCounters.
// The counters and the class byte refuse nothing else: CharState::questCounter / classByte show them.
// TOTALS are what the game allows (its own validation of an allocation, PoE2 1.0): main tree
// (level - 1) + quest points + points from passives; each weapon set its points + those from
// passives; ascendancy its points + those from passives. A "from passives" field whose offset is 0
// is not read (0.5.5 has no ascendancy one). An ascendancy node can be taken with weapon set points: of
// those only the largest set counts, as on the main tree. Sets I..III count alike (only a Master at Arms
// with Manifold Master has the third).
// EXPANSION: the u16 list at Offsets::objExpansion (0 = not read) holds passives the game allocates
// itself; its ids are the game's, never validated: a malformed header or more than 400 entries
// refuses (BadList), and each entry costs a main-tree point (the game's main-tree spend adds the count).
// Its header is part of the object block: it costs no read.
// POINTS: only nodes with Node::CostsPoint() spend one. "isFreeAllocate" nodes and the options of a
// multiple-choice node (Pathfinder, Deadeye, Acolyte of Chayula, Gemling Legionnaire) are allocated
// but cost nothing: counting them as spent makes "ascendancy allocated <= total" fail for every such
// character (BadScalars, and the tree overlay goes dark).
// IDS: every id read from the game goes through PassiveTree::BaseId, so the lists below hold BASE
// ids also when the game lists the variant id of a kNodeSwitchable node (TreeData.h); "known to the
// tree data" means PassiveTree::IndexOf finds it.
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "Game.h"
#include "Offsets.h"
#include "Planner.h"     // AllocatedNode, ChosenAttr
#include "TreeData.h"
#include "TreeReader.h"  // TreeTable (the open-tree cross-check)
#include "Types.h"

namespace bp {

enum class CharProblem : uint8_t {
    None = 0,
    NotInGame,
    NoTreeData,        // the plugin's tree data is not loaded (ids cannot be validated)
    NoUiRoot,
    NoPlayerData,      // no PlayerServerData pointer validates (slot and scan both failed)
    NoPassiveObject,   // the PSD holds no object with the self-pointer signature
    BadList,           // the allocated vector is malformed (a torn read, or the layout moved)
    UnknownIds,        // under 90 % of the allocated ids are in the tree data: wrong data version or wrong vector
    BadScalars,        // level / points fail their range checks (the scalar tail moved)
    LevelMismatch,     // the level read differs from the SDK's player level
    ReadFailed
};

// The character's passives as of one read. Immutable once published.
struct CharState {
    CharProblem problem = CharProblem::NotInGame;
    bool valid = false;                        // true = every field below passed validation

    std::vector<AllocatedNode> allocated;      // BASE ids, sorted by id, unique; as the game lists it:
                                               // ascendancy nodes included, class start and ascendancy start NOT
    std::vector<ChosenAttr> attributes;        // sorted by node: the attribute chosen on allocated attribute nodes
    std::vector<ChosenVariant> variants;       // sorted by node: every other pick of the store (VARIANTS above) on
                                               // an allocated passive (base ids; quest-reward ones included)
    std::vector<uint16_t> questPassives;       // allocated quest-reward passives, sorted (no point; in
                                               // `allocated` too only when the tree data has a node for one)
    std::vector<uint16_t> granted;             // nodes granted by items (not paid with points), sorted
    std::vector<uint16_t> jewelSockets;        // allocated jewel socket ids, sorted

    int level = 0;                             // 1..100
    int questPoints = 0;                       // passive points from quests
    int pointsFromPassives = 0;                // passive points granted by passives (main tree)
    int weaponSetPoints = 0;                   // weapon set points, the TOTAL per set (from passives included)
    int ascPointsTotal = 0;                    // ascendancy points, the TOTAL (from passives included)

    // Derived (the formulas: docs/OFFSETS.md section 4.2). Every counter here but expansionCount counts only
    // nodes that cost a point (Node::CostsPoint()):
    int mainAllocated = 0;                     // allocated main-tree nodes (any set)
    int ascAllocated = 0;                      // ascendancy points spent: nodes with ordinary points
                                               // + the largest of the weapon sets' ascendancy nodes
    int set1Count = 0, set2Count = 0;          // main-tree nodes allocated with Weapon Set I / II points
    int set3Count = 0;                         // ... with Weapon Set III points
    int expansionCount = 0;                    // entries of the expansion list (EXPANSION above), 0 when not read
    int freePoints = 0;                        // (level - 1) + questPoints + pointsFromPassives - (main nodes
                                               // with ordinary points + max(set1Count, set2Count, set3Count)
                                               // + expansionCount)
    int freeSet1 = 0, freeSet2 = 0, freeSet3 = 0;   // weaponSetPoints - set1Count / set2Count / set3Count
                                               // (freeSet3 = all of them for a character without the third set)
    int freeAscPoints = 0;                     // ascPointsTotal - ascAllocated

    // Who the character is, in the tree data's terms:
    int classId = -1;                          // ClassInfo::integerId, -1 unknown
    std::string className;                     // ClassInfo::name, "" unknown
    std::string ascendancy;                    // AscendancyInfo::nodesName (the Node::ascendancy of its nodes), "" none.
                                               // Two ascendancies can share their nodes: an Abyssal Lich has only
                                               // Lich nodes and reads as "Lich"
    // Derivation: the ascendancy from the allocated ascendancy nodes (its class follows; of several
    // ascendancies with that nodesName the first in class order); without one, the class from the
    // player entity's path (PlayerInfo::path, a table in CharReader.cpp), cross-checked against the
    // class start node that has an allocated neighbour.

    // Diagnostics:
    uint64_t psd = 0, object = 0;              // the addresses used
    bool psdViaScan = false, objectViaScan = false;   // found by a fallback scan, not at the configured slot
                                               // (objectViaScan also when only the fields are shifted: fieldShift)
    bool uiChecked = false;                    // the open-tree cross-check ran on this read
    int uiDiffers = 0;                         // nodes whose state byte disagrees with the list (0 = agree)
    int unknownIds = 0;                        // allocated ids the tree data does not know (quest-reward passives
                                               // of the game list excluded)
    int variantEntries = 0;                    // entries of the store of variant choices read
    int variantsUnknown = 0;                   // of those: of a node neither the tree data nor the game list knows
    int variantsStale = 0;                     // of those: of a node that is not allocated, or that has
                                               // option nodes now (VARIANTS above)
    int questGranted = 0;                      // quest-reward passive ids found in the granted list (skipped)
    int grantedUnknown = 0;                    // other granted ids the tree data does not know (skipped)
    int jewelUnknown = 0;                      // jewel socket ids the tree data does not know (skipped)
    int questCounter = -1;                     // the game's own count of allocated quest-reward passives
                                               // (Offsets::objCounters [2]), -1 not read; shown, never checked
    int classByte = -1;                        // the byte at Offsets::objClassByte, -1 not read; shown
    int32_t fieldShift = 0;                    // the object's lists and scalars were read this far from the
                                               // offsets in use (a scan found them moved; 0 = where configured)
    uint64_t serial = 0;                       // moves only when the CONTENT changed (the App's plan key)

    // Sorted ids only (for Loadouts::StageContext::allocated).
    std::vector<uint16_t> AllocatedIds() const {
        std::vector<uint16_t> ids;
        ids.reserve(allocated.size());
        for (const AllocatedNode& a : allocated) ids.push_back(a.id);
        return ids;
    }
};

// WATCHER thread only. Holds references: `game` must outlive the reader.
class CharReader {
public:
    CharReader(IGame& game, const Offsets& offsets);

    void SetTree(std::shared_ptr<const PassiveTree> tree);   // null = NoTreeData
    void Kick();                                             // retry the slot discovery now
    void Reset();

    // One read. `table` (may be null) and `treeOpen` enable the UI cross-check. Returns the previous
    // pointer when nothing changed (same content -> same serial), a new CharState otherwise; never
    // null. The cached slots are tried first; the bounded scans (Offsets psdScanFrom..vecScanTo) run
    // only when they fail and the retry timer allows it.
    std::shared_ptr<const CharState> Tick(const WatchTick& t, const TreeTable* table, bool treeOpen);

private:
    IGame& m_game;
    Offsets m_off;
    std::shared_ptr<const PassiveTree> m_tree;
    std::shared_ptr<const CharState> m_state;
    RetryTimer m_retry;
    uint64_t m_areaSerial = 0;
    uint32_t m_psdSlot = 0, m_objSlot = 0;     // slots found by a scan (0 = use the configured ones)
    uint64_t m_nextSerial = 1;
    int32_t m_fieldShift = 0;                  // the object's vectors and scalars moved by this (vector scan)
    bool m_haveArea = false;
    int64_t m_lastUiCheckMs = 0;               // the open-tree cross-check: when it last ran,
    bool m_uiCheckValid = false;               // whether its result is current,
    int m_uiDiffers = 0;                       // what it found,
    int m_uiRefusals = 0;                      // how many checks in a row refused (0 = the last one passed),
    std::vector<AllocatedNode> m_uiCheckedList;   // and for which list
    uint64_t m_uiCheckedTable = 0;             // ... and which table serial
    friend struct CharReaderImpl;   // helpers live in CharReader.cpp
};

} // namespace bp
