#pragma once
// BuildPlanner - the support Gemcutting window (reader)
// GemcutReader.h - the game's window for cutting a support gem (an Uncut Support Gem used): whether it is
// open, which skill its left column has selected (or "All Gems"), whether the game's own "Show Build
// Plan" button shows, every gem tile of its grid with the gem and tier it stands for, and per frame
// where the window, its column, its grid and the wanted tiles are. The offsets it reads (group
// "gemcut"), and how to find them again after a patch: docs/OFFSETS.md section 4.8. No SDK: everything
// goes through IGame.
//
// Two halves, two threads:
//   WATCHER thread   GemcutReader::Tick: discovery, the window's visible bit, the selection and the tile
//                    index. Publishes an immutable GemcutState.
//   RENDER thread    ReadGemcutFrame: this frame's visible bit and selection, the game's tooltip, the
//                    wanted tiles' visible bits and one rect batch.
//
// The window: the mouse GameUI (IGame::GameUiRoot) builds three gem cutting windows once, hidden, as
// fixed members: skill gems, SUPPORT gems ([GameUiRoot + gemcutWindowSlot]) and spirit gems. Opening one
// sets its visible bit; closing clears it and the object stays with stale members, so nothing but its
// visible bit is read while it is closed. The controller UI has no such windows: there the reader finds
// nothing (NoWindow).
// Identity (fail closed; the skill and spirit windows never pass): the window is a direct child of the
// GameUI, [W + gemcutPlanCombo] is an element named "BuildPlannerComboBox" (control name, locale-free)
// whose parent is [W + gemcutPlanButton], and that button's parents reach W within 4 steps. The skill
// and spirit gem windows build such a combo box too, under the same kind of parent chain, but hold no
// pointer to it at gemcutPlanCombo: that member alone tells the support window today. So the tile index
// checks the window a second time: most of its tiles must be SUPPORT gems (a gem Id whose last part
// starts with "Support"); a window whose tiles are not is refused for the rest of the area (NoWindow)
// and the discovery passes it over. A slot that does not pass: the GameUI's children (at most 512) are
// searched once per discovery attempt for the one that does (foundBySearch); none -> NoWindow, retried
// by the RetryTimer (500 ms, 2 s after ten).
//
// Selection, read every tick while the window is open (its members in one raw read; a failed read is
// MembersUnreadable for that tick):
//   E = [W + gemcutSelectedItem], T = [W + gemcutSelectedTab].
//   E == 0: T == [W + gemcutAllGemsTab]                                                    -> AllGems
//   E != 0: [T + gemcutTabItem] == E, T's parent == [W + gemcutTabs], and ItemRead(E).path starts
//           with "Metadata/Items/Gem" (two agreeing answers, kept while E and its EntityDetails stay) -> Skill
//   anything else -> None with SelectionUnknown (no card, no marks while it lasts).
// E is the gem's item entity: for a gem of the character it is the very pointer SkillsReader publishes
// (CharGem::entity). The column also lists skills SkillsReader does not read (the default attacks of
// the weapons, e.g. Sword Slash; Parry and Raise Shield, which a weapon or shield grants; Feasting
// Blade): those come as Skill with an entity no CharSkill has.
//
// The left column's tabs: the children of [W + gemcutTabs] (at most 64) in their order, each tab's skill
// gem ([tab + gemcutTabItem], its path by ItemRead as for the selection). Read on the opening tick and
// every 2 s while open (500 ms after a failure); one tab that does not read leaves them all unknown
// (tabsKnown false), never a partial list. They tell which skills the character has that SkillsReader
// does not read (GemcutMatch.h).
//
// Tile index: [W + gemcutTierRows] is a std::vector of tier rows (1..32 entries, each a readable element;
// live: 17, [0] empty, [1..5] the tiers I..V, then rows outside the tiers). A row's [+gemcutRowTiles] is
// the element (a child of the row) whose children are its tiles (at most 400): EVERY gem of that row; the
// window's filter (the selected skill, Recommended / All Valid / the build plan, the search text) only
// sets the tiles' own visible bits. A tile's gem: the UTF-16 Id at [[[tile + gemcutTileSkillGem] + skillGemsBaseItem] +
// baseItemId] (NUL-terminated, printable ASCII, at most 255 units, starting with "Metadata/Items/Gem":
// Path of Building's gemId byte for byte), read in chunks that never cross a 4 KiB page; its tier the u32
// [SkillGems row + skillGemsCraftingLevel] (1..9, else 0 = outside the tiers). A tile that fails is left
// out and read again alone at every spot check (never cached as failed; the index is rebuilt once it
// resolves); fewer than half of the tiles resolving -> TilesUnreadable. A rows vector or row that fails
// its checks -> NoTileRows.
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "Game.h"
#include "GearReader.h"   // TooltipSource, GameTooltip
#include "Offsets.h"
#include "Types.h"

namespace bp {

enum class GemcutProblem : uint8_t {
    None = 0,
    NotInGame,
    NoWindow,            // no GameUI child passes the identity check (slot and search failed; controller UI)
    MembersUnreadable,   // open, but the window's members did not read this tick (no card, no marks)
    SelectionUnknown,    // open, but the selection does not validate (no card, no marks)
    NoTileRows,          // open, the tier rows vector or one of its rows fails its checks (no marks)
    TilesUnreadable      // open, fewer than half of the tiles resolve to a gem (no marks)
};

enum class GemcutSelection : uint8_t {
    None = 0,            // closed, not found, or the selection does not validate
    AllGems,             // "All Gems": every skill
    Skill                // one skill gem (selectedEntity, selectedGemId)
};

// The most tiles ReadGemcutFrame reads in one frame; wanted indices beyond it answer "not visible".
inline constexpr size_t kMaxGemcutFrameTiles = 64;

// One gem tile of the grid.
struct GemTile {
    uint64_t element = 0;         // the tile element (rect, own visible bit)
    uint64_t row = 0;             // its tier row element (ReadGemcutFrame reads that row's visible bit too)
    int rowIndex = -1;            // the row's index in the window's rows vector (live: 1..5 = tiers I..V)
    int tier = 0;                 // SkillGems CraftingLevel 1..9; 0 = a row outside the tiers / unknown
    std::string gemId;            // the gem's path ("Metadata/Items/Gems/SupportGemBrutality") = PoB gemId
};

// One tab (skill) of the window's left column.
struct GemcutTab {
    uint64_t entity = 0;          // the skill gem's item entity (CharGem::entity for a gem SkillsReader reads)
    std::string gemId;            // ItemRead(entity).path = PoB gemId
    bool operator==(const GemcutTab&) const = default;
};

// The window as of one watcher tick. Immutable once published.
struct GemcutState {
    GemcutProblem problem = GemcutProblem::NotInGame;
    bool found = false;                     // the window passed the identity check (open or closed)
    bool foundBySearch = false;             // ... through the search, not the slot (diagnostics: the slot moved)
    bool open = false;                      // its own visible bit, as of this tick
    uint64_t window = 0;
    uint64_t column = 0;                    // background of the left skill column ([W + gemcutColumn])
    uint64_t grid = 0;                      // scroll area of the gem grid ([W + gemcutGridScroll]): the clip of tile marks
    uint64_t selectionSlot = 0;             // W + gemcutSelectedItem: what ReadGemcutFrame re-reads

    // ---- the selection (None unless open) ----
    GemcutSelection selection = GemcutSelection::None;
    uint64_t selectedEntity = 0;            // Skill: the gem's item entity; 0 otherwise
    uint64_t selectedTab = 0;               // the selected tab element (diagnostics)
    std::string selectedGemId;              // Skill: ItemRead(entity).path = PoB gemId
    std::string selectedName;               // Skill: ItemRead(entity).baseName (localized, at most kMaxNameBytes)
    bool planButtonShown = false;           // open: the game's "Show Build Plan" button is visible (the game's
                                            // own Build Planner has a plan loaded)

    // ---- the left column's tabs (none unless open) ----
    bool tabsKnown = false;                 // `tabs` may be used (every tab read)
    std::vector<GemcutTab> tabs;            // column order; EMPTY unless tabsKnown
    uint64_t tabsSerial = 0;                // moves only when tabsKnown or `tabs` changes; 0 = not known

    // ---- the tile index (kept while the window is closed; rebuilt as the header says) ----
    bool tilesKnown = false;                // `tiles` may be used for marks (never while !found)
    std::vector<GemTile> tiles;             // in row order, then child order; EMPTY unless tilesKnown
    int tierRows = 0;                       // diagnostics: rows in the vector
    int tilesTotal = 0;                     // diagnostics: tiles in the rows
    int tilesFailed = 0;                    // diagnostics: tiles left out at the last build

    uint64_t serial = 0;                    // moves when anything above changes
    uint64_t tilesSerial = 0;               // moves only when tilesKnown or `tiles` changes (the App's match key);
                                            // 0 = not known. The same tiles keep it across rebuilds and areas.
    // ---- the game's tooltip ----
    TooltipSource tooltipSource;            // for ReadGemcutFrame's `tooltip` (found while open, checked every 2 s)
};

// WATCHER thread only. Holds references: `game` must outlive the reader.
class GemcutReader {
public:
    GemcutReader(IGame& game, const Offsets& offsets);

    void Kick();     // try discovery now (a build was imported, the App wants a fresh look)
    void Reset();

    // One watcher tick. Out of game nothing is read. In game:
    //   - discovery when the window is not known and the RetryTimer allows (slot, then the search);
    //   - every tick ONE element read of the window (valid, parent == GameUI, visible bit): while it is
    //     closed that is all;
    //   - on the tick it opens, the identity again (1 read, 1 control name, about 6 element reads);
    //   - every tick while it is open: one raw read of its members in one block (from the rows vector
    //     header to the plan button: selection, tabs, All Gems tab, combo box), the tab's entity
    //     (1 read), the tab's parent (1 element read), the entity's EntityDetails (1 read), the plan
    //     button (1 element read); ItemRead twice only for an entity not asked yet this area (or whose
    //     EntityDetails moved); the tooltip source (3 reads) on the first open tick of an area and every 2 s;
    //   - the column's tabs on the opening tick and every 2 s while open (1 UiChildren), per tab its
    //     entity and that entity's EntityDetails (2 reads; ItemRead twice as above);
    //   - the tile index: built on the first open tick, rebuilt when the rows vector header moves, on an
    //     area change (everything but the gem cache starts again), when the spot check fails, and when a
    //     tile that failed at the build resolves. The spot check runs on the opening tick and every 2 s
    //     while open: the rows vector's entries (1 read), each row's children (UiChildren), the SkillGems
    //     row of 8 tiles spread over the index, and the tiles that failed at the build, read again alone. A
    //     build: per row 2 element reads, 1 pointer, 1 UiChildren; per tile 1 pointer read and 1 pointer
    //     read of its SkillGems row, then for a row not in the gem cache 1 pointer, 1..5 string chunks and
    //     the tier, and the row pointer and the tier again (kept only when both reads agree): about 4,300
    //     reads for the 595 tiles of 1.0 the first time after Reset, 1,300 later (the gem cache: the game's
    //     tables do not move while the game runs, and every use confirms the BaseItemTypes row).
    // The tiles and the tabs are copied into a state only when it is published (they changed, or
    // something else did); a tick that changes nothing compares no tile. Returns the previous pointer
    // when nothing changed; never null.
    std::shared_ptr<const GemcutState> Tick(const WatchTick& t);

private:
    IGame& m_game;
    Offsets m_off;
    std::shared_ptr<const GemcutState> m_state;
    RetryTimer m_retry;
    uint64_t m_areaSerial = 0;
    uint64_t m_nextSerial = 1;
    friend struct GemcutReaderImpl;   // helpers live in GemcutReader.cpp
    // ---- implementation state (defined in GemcutReader.cpp) ----
    std::shared_ptr<struct GemcutWork> m_work;
};

// The window on screen this frame.
struct GemcutFrame {
    bool ok = false;                        // false = nothing may be drawn (closed this frame, the selection
                                            // moved since the watcher read it, the window or grid rect unusable)
    Rect window;                            // the window element
    Rect column;                            // the left skill column (ok == false when unreadable: place by `window`)
    Rect clip;                              // the grid's scroll area: every tile mark must be clipped to it
    struct Tile {
        int index = -1;                     // the wanted index into GemcutState::tiles
        Rect rect;                          // ok == false when not read or unusable
        bool visible = false;               // the tile's own visible bit AND its row's: the game's filter shows it
    };
    std::vector<Tile> tiles;                // parallel to `wantedTiles`
    // ---- the game's tooltip ----
    // The tooltip the game shows now, whatever it belongs to (GearReader.h ReadGameTooltip): a gem tile's
    // shows while the tile is hovered. Nothing of ours may be drawn on it. Read whenever the window is
    // open this frame and the selection still holds (also when a rect failed).
    GameTooltip tooltip;
};

// RENDER thread, once per frame while state.found && state.open && state.selection != None:
//   1. UiRead(window): its own visible bit THIS frame (the state's is a watcher period old);
//   2. [state.selectionSlot] read again: it must equal state.selectedEntity (0 for All Gems);
//   3. ReadGameTooltip(game, state.tooltipSource);
//   4. per wanted tile one UiRead (its own visible bit), per distinct tier row among them one UiRead;
//   5. one UiRects batch: the window, the column, the grid and the wanted tiles.
// `wantedTiles` are indices into state.tiles (state.tilesKnown only: the tiles the App marks); at most
// kMaxGemcutFrameTiles of them are read, the rest and any index out of range answer not visible. Never
// throws.
GemcutFrame ReadGemcutFrame(IGame& game, const GemcutState& state, const std::vector<int>& wantedTiles);

// ---------------------------------------------------------------------------------------------
// What the App does with it (the reader decides nothing about the build):
//   - Watcher thread: one GemcutReader beside the other readers; Tick on every watcher tick in game.
//     While state.open the window counts as one of "our panels" (16 ms period). The reader resets itself
//     on an area change; Kick() after a build import is optional.
//   - The card: state.found && state.open && state.selection != None.
//       Skill    the character skill whose CharGem::entity == state.selectedEntity (SkillsState), else
//                the build's group whose main gem's id == state.selectedGemId; the name the game uses
//                is state.selectedName.
//       AllGems  every skill of the build.
//     state.tabs: the skills the column lists, the ones SkillsReader does not read included (GemcutMatch
//     pairs those with the build's groups); rebuild the match when state.tabsSerial changes.
//     state.planButtonShown: the game already filters the window by its own build plan (no hint).
//     state.problem names why nothing shows (Diagnostics only; never a warning over the game).
//   - Tile marks: only when state.tilesKnown; a tile's gem is state.tiles[i].gemId, its tier
//     state.tiles[i].tier. Rebuild the marks when state.tilesSerial or the selection changes.
//   - Render thread: ReadGemcutFrame(game, *state, wanted) once per frame while the card can show; draw
//     only when frame.ok; a mark only on frame.tiles[k].visible with a usable rect, clipped to
//     frame.clip, and never on frame.tooltip.rect.

} // namespace bp
