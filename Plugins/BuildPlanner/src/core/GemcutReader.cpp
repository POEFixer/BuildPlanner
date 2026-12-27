// BuildPlanner - the support Gemcutting window (reader)
// GemcutReader.cpp - see GemcutReader.h. Reads the game READ-ONLY through IGame; every count, pointer
// and string that comes from the game is checked before it is used.
//
// tools/make_fixture.py (record_gemcut) mirrors these reads: a read added here is missing in the captures
// until it is added there. What one tick reads, and when: GemcutReader::Tick in the header.
#include "GemcutReader.h"
#include "RootLayout.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <unordered_map>

namespace bp {
namespace {

constexpr const char* kComboName = "BuildPlannerComboBox";
constexpr const char* kGemPrefix = "Metadata/Items/Gem";
constexpr size_t kMaxRootChildren = 512;
constexpr int kButtonSteps = 4;                 // the plan button's parents reach the window within this many
constexpr uint64_t kMaxTierRows = 32;
constexpr size_t kMaxRowTiles = 400;
constexpr size_t kMaxGemIdUnits = 255;
constexpr uint64_t kStringChunk = 128;          // bytes per string read (never past a 4 KiB page)
constexpr uint64_t kPage = 0x1000;
constexpr uint32_t kMaxTier = 9;
constexpr size_t kSpotTiles = 8;
constexpr int64_t kSpotMs = 2000, kTooltipSourceMs = 2000;
constexpr size_t kMaxCachedGems = 4096;
constexpr size_t kMaxCachedItems = 256;
constexpr size_t kMaxColumnTabs = 64;
constexpr int64_t kTabsRetryMs = 500;           // the column's tabs that did not read are tried again after this
constexpr size_t kMaxFailedTiles = 64;          // failed tiles the spot check reads again alone (more: a rebuild)
constexpr size_t kMaxRejected = 8;              // windows refused for an area (their tiles are no support gems)
constexpr uint64_t kMaxMemberSpan = 0x200;      // the member block is one read when its span is at most this
// The controller's window and the skill gem windows (ListTick).
constexpr const char* kPadWindow = "skill_crafter_window";
constexpr size_t kMaxPadTiles = 1024;           // the controller's one list: every gem and the tier headers
constexpr size_t kSkillWindowKids = 8;
constexpr int64_t kSkillWindowLookMs = 300, kSkillWindowListMs = 2000;
constexpr int64_t kListSpotMs = 250;

bool StartsWith(const std::string& s, const char* prefix) { return s.rfind(prefix, 0) == 0; }

bool IsGemPath(const std::string& path) { return StartsWith(path, kGemPrefix) && path.size() <= kMaxGemIdUnits; }

// A support gem's Id: its last part starts with "Support" ("Metadata/Items/Gems/SupportGemBrutality"); the
// skill and spirit gem windows show skill gems ("SkillGem...").
bool IsSupportId(const std::string& id) {
    const size_t slash = id.rfind('/');
    return id.compare(slash == std::string::npos ? 0 : slash + 1, 7, "Support") == 0;
}

// A skill or spirit gem's Id ("Metadata/Items/Gems/SkillGemEviscerate").
bool IsSkillId(const std::string& id) { return id.find("/SkillGem") != std::string::npos; }

// At most `max` bytes of a UTF-8 text, never ending inside a character.
std::string CapUtf8(const std::string& s, size_t max) {
    if (s.size() <= max) return s;
    size_t n = max;
    while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0u) == 0x80u) --n;
    return s.substr(0, n);
}

// Pointer-sized fields at base + each offset: one read over their span when it is small (the reference
// layout), else one read per field. Offsets are 64-bit here: one near the top of the 32-bit range must not
// wrap the span.
bool ReadQwords(IGame& g, uint64_t base, std::initializer_list<uint64_t> offs, uint64_t* out) {
    uint64_t lo = UINT64_MAX, hi = 0;
    for (const uint64_t o : offs) {
        lo = std::min(lo, o);
        hi = std::max(hi, o + 8);
    }
    size_t i = 0;
    if (hi > lo && hi - lo <= kMaxMemberSpan) {
        uint8_t buf[kMaxMemberSpan] = {};
        if (!g.Read(base + lo, buf, static_cast<size_t>(hi - lo))) return false;
        for (const uint64_t o : offs) std::memcpy(&out[i++], buf + (o - lo), 8);
        return true;
    }
    for (const uint64_t o : offs)
        if (!g.Get(base + o, out[i++])) return false;
    return true;
}

// A NUL-terminated UTF-16 gem Id (the header's rules); false for anything else. The chunks never cross a
// 4 KiB page: a read into the next page can fail where the string itself is readable.
bool ReadGemId(IGame& g, uint64_t at, std::string& out) {
    out.clear();
    if (!PlausiblePtr(at) || (at & 1u) != 0) return false;
    const uint64_t limit = at + (kMaxGemIdUnits + 1) * 2;   // the NUL must come before this
    uint64_t a = at;
    while (a < limit) {
        const uint64_t n = std::min({kStringChunk, kPage - (a & (kPage - 1)), limit - a});
        uint16_t buf[kStringChunk / 2] = {};
        if (!g.Read(a, buf, static_cast<size_t>(n))) return false;
        for (uint64_t k = 0; k < n / 2; ++k) {
            const uint16_t u = buf[k];
            if (u == 0) return StartsWith(out, kGemPrefix);
            if (u < 0x20 || u > 0x7E) return false;
            out.push_back(static_cast<char>(u));
        }
        a += n;
    }
    return false;   // no NUL within the cap
}

bool SameTile(const GemTile& a, const GemTile& b) {
    return a.element == b.element && a.row == b.row && a.rowIndex == b.rowIndex && a.tier == b.tier && a.gemId == b.gemId;
}

bool SameTiles(const std::vector<GemTile>& a, const std::vector<GemTile>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i)
        if (!SameTile(a[i], b[i])) return false;
    return true;
}

// Everything but the tiles and the tabs themselves: their serials stand for them (a serial is reused
// only for the same content), so a tick that changes nothing compares no tile.
bool SameState(const GemcutState& a, const GemcutState& b) {
    return a.problem == b.problem && a.found == b.found && a.foundBySearch == b.foundBySearch && a.open == b.open &&
           a.window == b.window && a.column == b.column && a.grid == b.grid && a.selectionSlot == b.selectionSlot &&
           a.selection == b.selection && a.selectedEntity == b.selectedEntity && a.selectedTab == b.selectedTab &&
           a.selectedGemId == b.selectedGemId && a.selectedName == b.selectedName && a.planButtonShown == b.planButtonShown &&
           a.tabsKnown == b.tabsKnown && a.tabsSerial == b.tabsSerial && a.tilesKnown == b.tilesKnown &&
           a.tilesSerial == b.tilesSerial && a.tierRows == b.tierRows && a.tilesTotal == b.tilesTotal &&
           a.tilesFailed == b.tilesFailed && a.tooltipSource == b.tooltipSource && a.skillGems == b.skillGems;
}

// A SkillGems row seen since the game was attached: its BaseItemTypes row (confirmed on every later use),
// gem and tier. The game's tables do not move while it runs.
struct CachedGem {
    uint64_t baseItem = 0;
    std::string gemId;
    int tier = 0;
};

// An item entity asked of the host this area: the EntityDetails it had (the answer holds while it stays)
// and the two agreeing answers' path and name.
struct CachedItem {
    uint64_t details = 0;
    std::string path;
    std::string name;         // at most kMaxNameBytes
    RetryTimer nameRetry;     // a gem without a name: when the host is asked for it again

    bool Nameless() const { return name.empty() && IsGemPath(path); }
};

// The window's elements the identity check found.
struct Shape {
    uint64_t combo = 0, button = 0, column = 0, grid = 0;
    uint64_t list = 0;        // the controller's window: the tile list; a skill gem window: the parent of the tier rows
    uint64_t planFrame = 0;   // the controller's window: the build plan filter (0 = none)
};

enum class WindowKind : uint8_t {
    Support,      // mouse and keyboard, an Uncut Support Gem
    SkillGems,    // mouse and keyboard, an Uncut Skill or Spirit Gem
    Controller    // the controller's window, every gem kind
};

// The members read in one block while the window is open.
struct Members {
    uint64_t selected = 0, tab = 0, tabs = 0, allGems = 0, combo = 0, button = 0, rowsBegin = 0, rowsEnd = 0;
};

} // namespace

struct GemcutWork {
    bool haveArea = false;
    uint64_t root = 0;
    // The window.
    uint64_t window = 0;
    bool bySearch = false;
    Shape shape;
    bool open = false, wasOpen = false;
    std::vector<uint64_t> rejected;             // windows whose tiles are no support gems (this area, this GameUI)
    // The selection.
    GemcutSelection selection = GemcutSelection::None;
    bool membersBad = false;                    // the member block did not read this tick
    bool selectionBad = false;
    uint64_t entity = 0, tab = 0;
    std::string gemId, name;
    bool planShown = false;
    std::unordered_map<uint64_t, CachedItem> items;   // entity -> ItemRead answer (selection and tabs, per area)
    // The column's tabs.
    bool tabsKnown = false;
    std::vector<GemcutTab> tabs;
    uint64_t tabsGen = 0;                       // the tabsSerial `tabs` is published under (0 = not known)
    int64_t lastTabsMs = 0, nextTabsMs = 0;
    // The tile index.
    uint64_t indexWindow = 0;                   // the window the index was built for
    bool indexBuilt = false;                    // the last build accepted the rows (tiles may still be unusable)
    bool indexTried = false;
    bool notSupport = false;                    // the last build's tiles are mostly no support gems
    GemcutProblem indexProblem = GemcutProblem::None;
    int64_t nextIndexMs = 0;                    // a failed build is tried again from then on
    int64_t lastSpotMs = 0;
    uint64_t rowsBegin = 0, rowsEnd = 0;
    std::vector<uint64_t> rows, containers;
    std::vector<std::vector<uint64_t>> rowKids;
    std::vector<GemTile> tiles;                 // what resolved (published only when tilesKnown)
    std::vector<uint64_t> tileGems;             // parallel to `tiles`: the SkillGems row read
    std::vector<uint64_t> failedTiles;          // the tile elements that did not resolve (at most kMaxFailedTiles)
    int total = 0, failed = 0;
    bool tilesKnown = false;
    uint64_t tilesGen = 0;                      // the tilesSerial `tiles` is published under (0 = not known)
    std::unordered_map<uint64_t, CachedGem> gems;   // SkillGems row -> gem (kept until Reset)
    TooltipSource tooltipSource;
    bool sourceDue = true;
    int64_t lastSourceMs = 0;
    WindowKind kind = WindowKind::Support;      // of `window`
    uint64_t selElement = 0;                    // Controller: the item element of the selected skill
    uint64_t listEntity = 0;                    // ... and the skill `tiles` were last looked at with
    bool skillGems = false;                     // `tiles` are skill gems (never of the support window)
    int64_t lastLookMs = INT64_MIN / 2, lastListMs = INT64_MIN / 2;   // DiscoverSkillWindow
    std::vector<uint64_t> rootKids, lookAt;     // ... the GameUI's children, and those with the window's child count
};

struct GemcutReaderImpl {
    static GemcutWork& Work(GemcutReader& r) {
        if (!r.m_work) r.m_work = std::make_shared<GemcutWork>();
        return *r.m_work;
    }

    // The identity check of the header. `root` is the GameUI.
    static bool Validate(GemcutReader& r, uint64_t w, uint64_t root, Shape& out) {
        IGame& g = r.m_game;
        const Offsets& o = r.m_off;
        out = Shape{};
        if (!PlausibleObject(w)) return false;
        const uint64_t combo = g.Ptr(w + o.gemcutPlanCombo);
        if (!PlausibleObject(combo) || g.UiControlName(combo) != kComboName) return false;
        const UiElem we = g.UiRead(w);
        if (!we.valid || we.parent != root) return false;
        const uint64_t button = g.Ptr(w + o.gemcutPlanButton);
        if (!PlausibleObject(button) || button == w) return false;
        const UiElem ce = g.UiRead(combo);
        if (!ce.valid || ce.parent != button) return false;
        uint64_t p = button;
        bool reached = false;
        for (int i = 0; i < kButtonSteps && !reached; ++i) {
            const UiElem e = g.UiRead(p);
            if (!e.valid || !PlausibleObject(e.parent)) break;
            p = e.parent;
            reached = p == w;
        }
        if (!reached) return false;
        out.combo = combo;
        out.button = button;
        out.column = g.Ptr(w + o.gemcutColumn);
        out.grid = g.Ptr(w + o.gemcutGridScroll);
        return PlausibleObject(out.column) && PlausibleObject(out.grid);
    }

    static void DropWindow(GemcutReader& r) {
        GemcutWork& w = Work(r);
        w.window = 0;
        w.bySearch = false;
        w.shape = Shape{};
        w.open = w.wasOpen = false;
        w.kind = WindowKind::Support;
        w.selElement = 0;
        ClearSelection(w);
    }

    static bool Rejected(const GemcutWork& w, uint64_t window) {
        return std::find(w.rejected.begin(), w.rejected.end(), window) != w.rejected.end();
    }

    static bool Discover(GemcutReader& r, uint64_t root) {
        IGame& g = r.m_game;
        GemcutWork& w = Work(r);
        Shape shape;
        uint64_t found = 0;
        bool bySearch = false;
        const uint64_t slot = g.Ptr(root + r.m_off.gemcutWindowSlot);
        if (PlausibleObject(slot) && !Rejected(w, slot) && Validate(r, slot, root, shape)) {
            found = slot;
        } else {
            const std::vector<uint64_t> kids = g.UiChildren(root);
            for (size_t i = 0; i < kids.size() && i < kMaxRootChildren && found == 0; ++i)
                if (PlausibleObject(kids[i]) && !Rejected(w, kids[i]) && Validate(r, kids[i], root, shape)) found = kids[i];
            bySearch = found != 0;
        }
        if (found == 0) return IsGamepadRoot(g, root) && DiscoverPad(r, root);
        TakeWindow(w, found, shape, WindowKind::Support, bySearch);
        return true;
    }

    // ---- the controller's window and the skill gem windows -------------------------------------------
    // The controller's window is the GameUI child named kPadWindow (made on its first open, then kept). Its [0]
    // "contents_frame" holds "scollable_frame" (the grid's clip) / [1] the tile list (children "new_option" = a gem,
    // [+gemcutPadTileSkillGem] its SkillGems row; "tier_page_frame" = a tier header, left out),
    // "skillgem_socket_frame" / [0] / [0] (the selected skill's icon: one child is an item element whose entity is the
    // skill gem) and "filter_bar_layout" / "build_planner_frame" (the game's build plan filter). It serves support and
    // skill gems, shows one skill at a time and has no column of tabs (tabsKnown stays false).
    static uint64_t ChildNamed(IGame& g, uint64_t el, const char* name) {
        for (const uint64_t k : g.UiChildren(el))
            if (g.UiControlName(k) == name) return k;
        return 0;
    }

    static std::vector<uint64_t> FirstChildsChildren(IGame& g, uint64_t el) {
        const std::vector<uint64_t> kids = el != 0 ? g.UiChildren(el) : std::vector<uint64_t>{};
        return kids.empty() ? kids : g.UiChildren(kids[0]);
    }

    static bool PadShape(GemcutReader& r, uint64_t win, Shape& out) {
        IGame& g = r.m_game;
        out = Shape{};
        const std::vector<uint64_t> wk = g.UiChildren(win);
        if (wk.empty() || g.UiControlName(wk[0]) != "contents_frame") return false;
        const uint64_t scroll = ChildNamed(g, wk[0], "scollable_frame");   // the game's spelling
        const std::vector<uint64_t> sk = scroll != 0 ? g.UiChildren(scroll) : std::vector<uint64_t>{};
        if (sk.size() < 2 || g.UiControlName(sk[1]) != "scrollable_frame_contents") return false;
        out.grid = scroll;
        out.column = scroll;   // no column: the card is placed by the grid
        out.list = sk[1];
        const uint64_t filter = ChildNamed(g, wk[0], "filter_bar_layout");
        out.planFrame = filter != 0 ? ChildNamed(g, filter, "build_planner_frame") : 0;
        return true;
    }

    // Mouse and keyboard: an Uncut Skill Gem and an Uncut Spirit Gem open a window of their own each, a GameUI child
    // known by its shape: kSkillWindowKids children; [3] / [1] the grid's clip; its [0] / [2] the tier rows; a row's
    // [2] holds its tiles (the gem at gemcutTileSkillGem, as in the support window), and they are skill gems; [4] the
    // left column, category tabs here.
    static bool SkillWindowShape(GemcutReader& r, uint64_t win, Shape& out) {
        IGame& g = r.m_game;
        out = Shape{};
        const std::vector<uint64_t> wk = g.UiChildren(win);
        if (wk.size() != kSkillWindowKids) return false;
        const std::vector<uint64_t> a = g.UiChildren(wk[3]);
        if (a.size() != 2) return false;
        const std::vector<uint64_t> b = g.UiChildren(a[1]);
        if (b.size() != 1) return false;
        const std::vector<uint64_t> c = g.UiChildren(b[0]);
        if (c.size() != 3) return false;
        const std::vector<uint64_t> rows = g.UiChildren(c[2]);
        if (rows.empty() || rows.size() > kMaxTierRows) return false;
        for (const uint64_t row : rows) {
            const std::vector<uint64_t> rk = g.UiChildren(row);
            const std::vector<uint64_t> tiles = rk.size() < 3 ? std::vector<uint64_t>{} : g.UiChildren(rk[2]);
            if (tiles.empty()) continue;
            GemTile t;
            uint64_t gemRow = 0;
            if (!TileOf(r, tiles[0], r.m_off.gemcutTileSkillGem, t, gemRow) || !IsSkillId(t.gemId)) return false;
            out.grid = a[1];
            out.column = wk[4];
            out.list = c[2];
            return true;
        }
        return false;
    }

    // bySearch: the support window was not at its slot (diagnostics). The other windows have no slot of ours.
    static void TakeWindow(GemcutWork& w, uint64_t window, const Shape& shape, WindowKind kind, bool bySearch = false) {
        if (window != w.indexWindow) ResetIndex(w);   // another window: its tiles are other elements
        w.window = window;
        w.bySearch = bySearch;
        w.shape = shape;
        w.kind = kind;
        w.open = w.wasOpen = false;
        w.selElement = 0;
    }

    static bool DiscoverPad(GemcutReader& r, uint64_t root) {
        IGame& g = r.m_game;
        const std::vector<uint64_t> kids = g.UiChildren(root);
        for (size_t i = 0; i < kids.size() && i < kMaxRootChildren; ++i) {
            Shape shape;
            if (!PlausibleObject(kids[i]) || g.UiControlName(kids[i]) != kPadWindow || !PadShape(r, kids[i], shape)) continue;
            TakeWindow(Work(r), kids[i], shape, WindowKind::Controller);
            return true;
        }
        return false;
    }

    // An open skill gem window, looked for every kSkillWindowLookMs while the support window is not open (that one
    // stays found while it is closed). A look costs the GameUI's child list and one read of each child that has the
    // window's child count; which ones have is read again when the list changed, or after kSkillWindowListMs.
    static bool DiscoverSkillWindow(GemcutReader& r, uint64_t root, int64_t now) {
        IGame& g = r.m_game;
        GemcutWork& w = Work(r);
        if (now - w.lastLookMs < kSkillWindowLookMs && now >= w.lastLookMs) return false;
        w.lastLookMs = now;
        std::vector<uint64_t> kids = g.UiChildren(root);
        if (kids != w.rootKids || now - w.lastListMs >= kSkillWindowListMs || now < w.lastListMs) {
            w.lastListMs = now;
            w.rootKids = std::move(kids);
            w.lookAt.clear();
            for (size_t i = 0; i < w.rootKids.size() && i < kMaxRootChildren; ++i) {
                const uint64_t k = w.rootKids[i];
                if (PlausibleObject(k) && g.UiRead(k).childCount == static_cast<int>(kSkillWindowKids)) w.lookAt.push_back(k);
            }
        }
        for (const uint64_t k : w.lookAt) {
            const UiElem e = g.UiRead(k);
            Shape shape;
            if (!e.valid || !e.visible || e.parent != root || !SkillWindowShape(r, k, shape)) continue;
            TakeWindow(w, k, shape, WindowKind::SkillGems);
            return true;
        }
        return false;
    }

    // The controller's selected skill: the icon's child whose [+itemElEntity] is a gem entity. Read again on every
    // tick, from the socket frame on: another skill shows through another child, and the old one keeps its entity, so
    // a visible child wins over a hidden one.
    static void PadSelection(GemcutReader& r, int64_t now) {
        IGame& g = r.m_game;
        GemcutWork& w = Work(r);
        ClearSelection(w);
        w.selectionBad = true;
        w.selElement = 0;
        const std::vector<uint64_t> wk = g.UiChildren(w.window);
        const uint64_t socket = wk.empty() ? 0 : ChildNamed(g, wk[0], "skillgem_socket_frame");
        const std::vector<uint64_t> icon = FirstChildsChildren(g, socket);
        uint64_t entity = 0;
        bool shown = false;
        for (const uint64_t k : icon.empty() ? icon : g.UiChildren(icon[0])) {
            const uint64_t e = g.Ptr(k + r.m_off.itemElEntity);
            if (!PlausibleObject(e)) continue;
            const UiElem ke = g.UiRead(k);
            const bool visible = ke.valid && ke.visible;
            if (w.selElement != 0 && (shown || !visible)) continue;
            w.selElement = k;
            entity = e;
            shown = visible;
        }
        if (w.shape.planFrame != 0) {
            const UiElem pe = g.UiRead(w.shape.planFrame);
            w.planShown = pe.valid && pe.visible;
        }
        if (entity == 0) return;
        const CachedItem* item = ItemOf(r, entity, now, /*nameWanted*/ true);
        if (!item || !IsGemPath(item->path)) return;
        w.selection = GemcutSelection::Skill;
        w.selectionBad = false;
        w.entity = entity;
        w.gemId = item->path;
        w.name = item->name;
    }

    // The tile lists of the window: one for the controller, one per tier row else. rows, containers and kids are
    // parallel, as in GemcutWork.
    static void TileLists(GemcutReader& r, std::vector<uint64_t>& rows, std::vector<uint64_t>& containers,
                          std::vector<std::vector<uint64_t>>& kids) {
        IGame& g = r.m_game;
        const GemcutWork& w = Work(r);
        const auto add = [&](uint64_t row, uint64_t container, size_t most) {
            std::vector<uint64_t> k = g.UiChildren(container);
            if (k.size() > most) k.resize(most);
            rows.push_back(row);
            containers.push_back(container);
            kids.push_back(std::move(k));
        };
        if (w.kind == WindowKind::Controller) return add(w.shape.list, w.shape.list, kMaxPadTiles);
        for (const uint64_t row : g.UiChildren(w.shape.list)) {
            if (rows.size() >= kMaxTierRows) break;
            const std::vector<uint64_t> rk = g.UiChildren(row);
            if (rk.size() >= 3) add(row, rk[2], kMaxRowTiles);
        }
    }

    // The tile index: read again when the lists or a tile's gem changed, looked at every kListSpotMs. The
    // controller's one list is compared on every tick: the game may fill it anew for the next skill, and the marks of
    // that skill must not land on the old tiles.
    static void ListIndex(GemcutReader& r, bool opened, int64_t now) {
        IGame& g = r.m_game;
        GemcutWork& w = Work(r);
        const bool tried = w.indexTried && w.indexWindow == w.window;
        const bool pad = w.kind == WindowKind::Controller;
        const bool rest = tried && !opened && now >= w.lastSpotMs && now - w.lastSpotMs < kListSpotMs;
        if (rest && !pad) return;
        const uint32_t gemAt = pad ? r.m_off.gemcutPadTileSkillGem : r.m_off.gemcutTileSkillGem;
        std::vector<uint64_t> rows, containers;
        std::vector<std::vector<uint64_t>> kids;
        TileLists(r, rows, containers, kids);
        const bool sameLists = tried && w.rows == rows && w.rowKids == kids;
        if (rest && sameLists && w.entity == w.listEntity) return;   // the next skill may refill the same tiles
        w.listEntity = w.entity;
        bool same = sameLists && w.tilesKnown;
        for (size_t i = 0; same && i < w.tiles.size(); ++i) same = g.Ptr(w.tiles[i].element + gemAt) == w.tileGems[i];
        for (size_t i = 0; same && i < w.failedTiles.size(); ++i) {   // one that reads now belongs into the index
            GemTile t;
            uint64_t gemRow = 0;
            same = !TileOf(r, w.failedTiles[i], gemAt, t, gemRow);
        }
        w.lastSpotMs = now;
        if (same) return;
        const std::vector<GemTile> before = std::move(w.tiles);
        const bool beforeKnown = w.tilesKnown;
        const uint64_t beforeGen = w.tilesGen;
        ResetIndex(w);
        w.indexWindow = w.window;
        w.indexTried = w.indexBuilt = true;
        w.lastSpotMs = now;
        size_t supports = 0, skills = 0;
        for (size_t i = 0; i < rows.size(); ++i) {
            for (const uint64_t tile : kids[i]) {
                if (pad && g.UiControlName(tile) != "new_option") continue;
                ++w.total;
                GemTile t;
                uint64_t gemRow = 0;
                if (!TileOf(r, tile, gemAt, t, gemRow)) {
                    ++w.failed;
                    if (w.failedTiles.size() < kMaxFailedTiles) w.failedTiles.push_back(tile);
                    continue;
                }
                supports += IsSupportId(t.gemId) ? 1 : 0;
                skills += IsSkillId(t.gemId) ? 1 : 0;
                t.row = rows[i];
                t.rowIndex = pad ? t.tier : static_cast<int>(i);
                w.tiles.push_back(std::move(t));
                w.tileGems.push_back(gemRow);
            }
        }
        w.rows = std::move(rows);
        w.containers = std::move(containers);
        w.rowKids = std::move(kids);
        const bool resolved = w.total > 0 && static_cast<int>(w.tiles.size()) * 2 >= w.total;
        w.skillGems = resolved && skills * 2 > w.tiles.size();
        w.tilesKnown = resolved && (w.skillGems || supports * 2 >= w.tiles.size());
        w.indexProblem = w.tilesKnown ? GemcutProblem::None : GemcutProblem::TilesUnreadable;
        if (!w.tilesKnown) return;
        const GemcutState* last = r.m_state.get();
        if (beforeKnown && SameTiles(before, w.tiles)) w.tilesGen = beforeGen;
        else if (last && last->tilesKnown && SameTiles(last->tiles, w.tiles)) w.tilesGen = last->tilesSerial;
        else w.tilesGen = r.m_nextSerial++;
    }

    // One tick of the controller's window or a skill gem window. `we` = its element, read on this tick.
    static std::shared_ptr<const GemcutState> ListTick(GemcutReader& r, const WatchTick& t, uint64_t root, const UiElem& we) {
        IGame& g = r.m_game;
        GemcutWork& w = Work(r);
        const bool pad = w.kind == WindowKind::Controller;
        const bool opened = we.visible && !w.wasOpen;
        w.open = w.wasOpen = we.visible;
        Shape shape;
        // A closed skill gem window is let go: the next one to open may be the other, or the support window.
        if ((!pad && !we.visible) || (opened && !(pad ? PadShape(r, w.window, shape) : SkillWindowShape(r, w.window, shape)))) {
            DropWindow(r);
            r.m_retry.Kick();
            return Publish(r, Compose(r, true));
        }
        if (opened) w.shape = shape;
        if (!w.open) {
            ClearSelection(w);
            return Publish(r, Compose(r, true));
        }
        if (w.sourceDue || t.nowMs - w.lastSourceMs >= kTooltipSourceMs || t.nowMs < w.lastSourceMs) {
            w.tooltipSource = FindTooltipSource(g, r.m_off, root);
            SetFocusMode(g, w.tooltipSource, root, pad);
            w.lastSourceMs = t.nowMs;
            w.sourceDue = false;
        }
        if (pad) PadSelection(r, t.nowMs);
        ListIndex(r, opened, t.nowMs);
        if (w.skillGems) {
            // No skill to select: every skill of the build counts (the card lists the missing ones).
            const bool planShown = w.planShown;
            ClearSelection(w);
            w.planShown = planShown;
            w.selElement = 0;
            w.selection = GemcutSelection::AllGems;
        }
        return Publish(r, Compose(r, true));
    }

    static void ClearSelection(GemcutWork& w) {
        w.selection = GemcutSelection::None;
        w.membersBad = false;
        w.selectionBad = false;
        w.entity = w.tab = 0;
        w.gemId.clear();
        w.name.clear();
        w.planShown = false;
    }

    static void ReadSelection(GemcutReader& r, const Members& m, int64_t now) {
        IGame& g = r.m_game;
        const Offsets& o = r.m_off;
        GemcutWork& w = Work(r);
        ClearSelection(w);
        w.selectionBad = true;
        w.tab = PlausibleObject(m.tab) ? m.tab : 0;
        if (m.selected == 0) {
            if (PlausibleObject(m.tab) && m.tab == m.allGems) {
                w.selection = GemcutSelection::AllGems;
                w.selectionBad = false;
            }
            return;
        }
        if (!PlausibleObject(m.selected) || !PlausibleObject(m.tab) || m.tab == m.allGems || !PlausibleObject(m.tabs)) return;
        if (g.Ptr(m.tab + o.gemcutTabItem) != m.selected) return;
        const UiElem te = g.UiRead(m.tab);
        if (!te.valid || te.parent != m.tabs) return;
        const CachedItem* item = ItemOf(r, m.selected, now, /*nameWanted*/ true);
        if (!item || !IsGemPath(item->path)) return;
        w.selection = GemcutSelection::Skill;
        w.selectionBad = false;
        w.entity = m.selected;
        w.gemId = item->path;
        w.name = item->name;
    }

    // What the host says an item entity is: the answer kept this area while its EntityDetails stays, else
    // ItemRead twice (kept when the two agree, gem or not, so a selection that is no gem is not asked
    // again every tick). null: unreadable, or two answers that differ (asked again next time). A gem caught
    // without a name is kept like any other; with `nameWanted` the host is asked again when its nameRetry is
    // due, and the kept answer stands until a new one is there.
    static const CachedItem* ItemOf(GemcutReader& r, uint64_t entity, int64_t now, bool nameWanted) {
        IGame& g = r.m_game;
        GemcutWork& w = Work(r);
        if (!PlausibleObject(entity)) return nullptr;
        const uint64_t details = g.Ptr(entity + r.m_off.entityDetails);
        if (!PlausibleObject(details)) return nullptr;
        const auto it = w.items.find(entity);
        CachedItem* kept = it != w.items.end() && it->second.details == details ? &it->second : nullptr;
        if (kept && !(nameWanted && kept->Nameless() && kept->nameRetry.Due(now))) return kept;
        const ItemInfo a = g.ItemRead(entity), b = g.ItemRead(entity);
        if (!a.valid || !b.valid || a.path != b.path || a.baseName != b.baseName) {
            if (kept) kept->nameRetry.Failed(now);
            return kept;
        }
        CachedItem c;
        if (kept) c.nameRetry = kept->nameRetry;
        else if (w.items.size() >= kMaxCachedItems) w.items.clear();
        c.details = details;
        c.path = a.path;
        c.name = CapUtf8(a.baseName, kMaxNameBytes);
        if (c.Nameless()) c.nameRetry.Failed(now);
        return &(w.items[entity] = std::move(c));
    }

    // The tabs of the left column and the skill gem of each; false (tabs unknown) when the container, a
    // tab or its gem does not read: never a partial list.
    static bool ReadTabs(GemcutReader& r, const Members& m, int64_t now) {
        IGame& g = r.m_game;
        GemcutWork& w = Work(r);
        const auto fail = [&] {
            w.tabsKnown = false;
            w.tabs.clear();
            w.tabsGen = 0;
            return false;
        };
        if (!PlausibleObject(m.tabs)) return fail();
        const std::vector<uint64_t> kids = g.UiChildren(m.tabs);
        if (kids.size() > kMaxColumnTabs) return fail();
        std::vector<GemcutTab> tabs;
        tabs.reserve(kids.size());
        for (const uint64_t tab : kids) {
            if (!PlausibleObject(tab)) return fail();
            const uint64_t entity = g.Ptr(tab + r.m_off.gemcutTabItem);
            const CachedItem* item = ItemOf(r, entity, now, /*nameWanted*/ false);
            if (!item || !IsGemPath(item->path)) return fail();
            tabs.push_back({entity, item->path});
        }
        // The same content keeps its serial: this read's, else the last published one's.
        const GemcutState* last = r.m_state.get();
        uint64_t gen = 0;
        if (w.tabsKnown && w.tabs == tabs) gen = w.tabsGen;
        else if (last && last->tabsKnown && last->tabs == tabs) gen = last->tabsSerial;
        else gen = r.m_nextSerial++;
        w.tabs = std::move(tabs);
        w.tabsKnown = true;
        w.tabsGen = gen;
        return true;
    }

    static void UpdateTabs(GemcutReader& r, const Members& m, bool opened, int64_t now) {
        GemcutWork& w = Work(r);
        if (!opened && now >= w.lastTabsMs && now < w.nextTabsMs) return;
        w.lastTabsMs = now;
        w.nextTabsMs = now + (ReadTabs(r, m, now) ? kSpotMs : kTabsRetryMs);
    }

    static void ResetIndex(GemcutWork& w) {
        w.indexWindow = 0;
        w.indexBuilt = w.indexTried = false;
        w.notSupport = false;
        w.skillGems = false;
        w.indexProblem = GemcutProblem::None;
        w.nextIndexMs = 0;
        w.lastSpotMs = 0;
        w.rowsBegin = w.rowsEnd = 0;
        w.rows.clear();
        w.containers.clear();
        w.rowKids.clear();
        w.tiles.clear();
        w.tileGems.clear();
        w.failedTiles.clear();
        w.total = w.failed = 0;
        w.tilesKnown = false;
        w.tilesGen = 0;
    }

    // One tile: its SkillGems row (at tile + gemAt), then the gem and its tier (from the cache when that row's
    // BaseItemTypes row is the same). false leaves it out of the index (and out of the cache).
    static bool TileOf(GemcutReader& r, uint64_t tile, uint32_t gemAt, GemTile& out, uint64_t& gemRow) {
        IGame& g = r.m_game;
        const Offsets& o = r.m_off;
        GemcutWork& w = Work(r);
        if (!PlausibleObject(tile)) return false;
        gemRow = g.Ptr(tile + gemAt);
        if (!PlausiblePtr(gemRow)) return false;
        const uint64_t baseItem = g.Ptr(gemRow + o.skillGemsBaseItem);
        if (!PlausiblePtr(baseItem)) return false;
        if (const auto hit = w.gems.find(gemRow); hit != w.gems.end() && hit->second.baseItem == baseItem) {
            out.gemId = hit->second.gemId;
            out.tier = hit->second.tier;
        } else {
            // Kept until Reset, so only when a second read of the BaseItemTypes row and the tier agrees.
            const uint64_t id = g.Ptr(baseItem + o.baseItemId);
            std::string gemId;
            uint32_t tier = 0, tierAgain = 0;
            if (!ReadGemId(g, id, gemId) || !g.Get(gemRow + o.skillGemsCraftingLevel, tier)) return false;
            if (g.Ptr(gemRow + o.skillGemsBaseItem) != baseItem || !g.Get(gemRow + o.skillGemsCraftingLevel, tierAgain) ||
                tierAgain != tier)
                return false;
            out.gemId = std::move(gemId);
            out.tier = tier >= 1 && tier <= kMaxTier ? static_cast<int>(tier) : 0;
            if (w.gems.size() >= kMaxCachedGems) w.gems.clear();
            w.gems[gemRow] = CachedGem{baseItem, out.gemId, out.tier};
        }
        out.element = tile;
        return true;
    }

    // The rows vector and every row; false (and NoTileRows) when they fail their checks.
    static bool ReadRows(GemcutReader& r, uint64_t begin, uint64_t end, std::vector<uint64_t>& rows) {
        IGame& g = r.m_game;
        rows.clear();
        if (!PlausibleObject(begin) || end <= begin || (end - begin) % 8 != 0 || (end - begin) / 8 > kMaxTierRows) return false;
        rows.resize(static_cast<size_t>((end - begin) / 8));
        if (!g.Read(begin, rows.data(), rows.size() * 8)) return false;
        for (const uint64_t row : rows)
            if (!PlausibleObject(row)) return false;
        return true;
    }

    static void BuildIndex(GemcutReader& r, const Members& m, int64_t now) {
        IGame& g = r.m_game;
        GemcutWork& w = Work(r);
        // What the index held: the same tiles again keep their serial.
        const std::vector<GemTile> before = std::move(w.tiles);
        const bool beforeKnown = w.tilesKnown;
        const uint64_t beforeGen = w.tilesGen;
        ResetIndex(w);   // keeps the gem cache
        w.indexWindow = w.window;
        w.indexTried = true;
        w.lastSpotMs = now;
        w.rowsBegin = m.rowsBegin;
        w.rowsEnd = m.rowsEnd;
        const auto fail = [&] {
            w.rows.clear();
            w.containers.clear();
            w.rowKids.clear();
            w.indexProblem = GemcutProblem::NoTileRows;
            w.nextIndexMs = now + kSpotMs;
        };
        std::vector<uint64_t> rows;
        if (!ReadRows(r, m.rowsBegin, m.rowsEnd, rows)) return fail();
        std::vector<uint64_t> containers;
        std::vector<std::vector<uint64_t>> kids;
        int total = 0;
        for (const uint64_t row : rows) {
            const UiElem re = g.UiRead(row);
            if (!re.valid) return fail();
            const uint64_t container = g.Ptr(row + r.m_off.gemcutRowTiles);
            if (!PlausibleObject(container)) return fail();
            const UiElem ce = g.UiRead(container);
            if (!ce.valid || ce.parent != row || ce.childCount > static_cast<int>(kMaxRowTiles)) return fail();
            std::vector<uint64_t> k = ce.childCount > 0 ? g.UiChildren(container) : std::vector<uint64_t>{};
            if (k.size() > kMaxRowTiles) return fail();
            total += std::max(ce.childCount, static_cast<int>(k.size()));
            containers.push_back(container);
            kids.push_back(std::move(k));
        }
        int failed = total;
        size_t supports = 0;
        for (size_t i = 0; i < rows.size(); ++i) {
            for (const uint64_t tile : kids[i]) {
                GemTile t;
                uint64_t gemRow = 0;
                if (!TileOf(r, tile, r.m_off.gemcutTileSkillGem, t, gemRow)) {
                    if (w.failedTiles.size() < kMaxFailedTiles) w.failedTiles.push_back(tile);
                    continue;
                }
                supports += IsSupportId(t.gemId) ? 1 : 0;
                t.row = rows[i];
                t.rowIndex = static_cast<int>(i);
                w.tiles.push_back(std::move(t));
                w.tileGems.push_back(gemRow);
                --failed;
            }
        }
        w.indexBuilt = true;
        w.rows = std::move(rows);
        w.containers = std::move(containers);
        w.rowKids = std::move(kids);
        w.total = total;
        w.failed = failed;
        w.tilesKnown = total > 0 && static_cast<int>(w.tiles.size()) * 2 >= total;
        w.notSupport = w.tilesKnown && supports * 2 < w.tiles.size();
        w.indexProblem = w.tilesKnown ? GemcutProblem::None : GemcutProblem::TilesUnreadable;
        if (!w.tilesKnown) w.nextIndexMs = now + kSpotMs;
        if (w.tilesKnown) {
            const GemcutState* last = r.m_state.get();
            if (beforeKnown && SameTiles(before, w.tiles)) w.tilesGen = beforeGen;
            else if (last && last->tilesKnown && SameTiles(last->tiles, w.tiles)) w.tilesGen = last->tilesSerial;
            else w.tilesGen = r.m_nextSerial++;
        }
    }

    // The spot check: false when the index no longer describes the window, or a tile that failed at the
    // build resolves now (read again alone; more failed tiles than are kept: rebuild to read them).
    static bool SpotCheck(GemcutReader& r) {
        IGame& g = r.m_game;
        GemcutWork& w = Work(r);
        if (w.failed > static_cast<int>(w.failedTiles.size())) return false;
        std::vector<uint64_t> rows;
        if (!ReadRows(r, w.rowsBegin, w.rowsEnd, rows) || rows != w.rows) return false;
        for (size_t i = 0; i < w.containers.size(); ++i) {
            if (g.UiChildren(w.containers[i]) != w.rowKids[i]) return false;
        }
        const size_t n = w.tiles.size();
        for (size_t k = 0; k < kSpotTiles && n > 0; ++k) {
            const size_t i = k * n / kSpotTiles;
            if (g.Ptr(w.tiles[i].element + r.m_off.gemcutTileSkillGem) != w.tileGems[i]) return false;
        }
        for (const uint64_t tile : w.failedTiles) {
            GemTile t;
            uint64_t gemRow = 0;
            if (TileOf(r, tile, r.m_off.gemcutTileSkillGem, t, gemRow)) return false;   // its gem is cached now: the rebuild is cheap
        }
        return true;
    }

    static void UpdateIndex(GemcutReader& r, const Members& m, bool opened, int64_t now) {
        GemcutWork& w = Work(r);
        const bool headerMoved = w.indexTried && (m.rowsBegin != w.rowsBegin || m.rowsEnd != w.rowsEnd);
        if (!w.indexTried || headerMoved) return BuildIndex(r, m, now);
        if (!w.indexBuilt || !w.tilesKnown) {
            if (now >= w.nextIndexMs || now < w.lastSpotMs) BuildIndex(r, m, now);
            return;
        }
        if (opened || now - w.lastSpotMs >= kSpotMs || now < w.lastSpotMs) {
            w.lastSpotMs = now;
            if (!SpotCheck(r)) BuildIndex(r, m, now);
        }
    }

    static GemcutState Compose(GemcutReader& r, bool inGame) {
        GemcutWork& w = Work(r);
        GemcutState s;
        if (!inGame) return s;
        s.found = w.window != 0;
        s.foundBySearch = w.bySearch;
        s.open = w.open;
        s.window = w.window;
        s.column = w.shape.column;
        s.grid = w.shape.grid;
        s.selectionSlot = w.window != 0 ? w.window + r.m_off.gemcutSelectedItem : 0;
        if (w.kind != WindowKind::Support) s.selectionSlot = w.selElement != 0 ? w.selElement + r.m_off.itemElEntity : 0;
        s.skillGems = w.window != 0 && w.skillGems && w.tilesKnown;
        s.tooltipSource = w.tooltipSource;
        if (w.open) {
            s.selection = w.selection;
            s.selectedEntity = w.entity;
            s.selectedTab = w.tab;
            s.selectedGemId = w.gemId;
            s.selectedName = w.name;
            s.planButtonShown = w.planShown;
            s.tabsKnown = w.tabsKnown;
            s.tabsSerial = w.tabsKnown ? w.tabsGen : 0;
        }
        s.tilesKnown = w.window != 0 && w.tilesKnown;   // an index kept for a window being found again is not shown
        s.tilesSerial = s.tilesKnown ? w.tilesGen : 0;
        s.tierRows = static_cast<int>(w.rows.size());
        s.tilesTotal = w.total;
        s.tilesFailed = w.failed;
        if (w.window == 0) s.problem = GemcutProblem::NoWindow;
        else if (w.open && w.membersBad) s.problem = GemcutProblem::MembersUnreadable;
        else if (w.open && w.selectionBad) s.problem = GemcutProblem::SelectionUnknown;
        else s.problem = w.indexProblem;
        return s;
    }

    // `s` comes from Compose: no tiles and no tabs yet. They are copied only into a state that is
    // published.
    static std::shared_ptr<const GemcutState> Publish(GemcutReader& r, GemcutState&& s) {
        const GemcutState* last = r.m_state.get();
        if (last && SameState(*last, s)) return r.m_state;
        const GemcutWork& w = Work(r);
        if (s.tilesKnown) s.tiles = w.tiles;
        if (s.tabsKnown) s.tabs = w.tabs;
        auto n = std::make_shared<GemcutState>(std::move(s));
        n->serial = r.m_nextSerial++;
        r.m_state = std::move(n);
        return r.m_state;
    }

    static std::shared_ptr<const GemcutState> TickImpl(GemcutReader& r, const WatchTick& t) {
        IGame& g = r.m_game;
        const Offsets& o = r.m_off;
        GemcutWork& w = Work(r);
        if (!t.status.inGame) {
            if (w.haveArea || w.window != 0) StartAgain(w);
            return Publish(r, Compose(r, false));
        }
        if (!w.haveArea || t.status.areaSerial != r.m_areaSerial) {
            StartAgain(w);
            w.haveArea = true;
            r.m_areaSerial = t.status.areaSerial;
            r.m_retry.Kick();
        }
        const uint64_t root = g.GameUiRoot();
        if (!PlausibleObject(root)) {
            DropWindow(r);
            ResetIndex(w);
            w.rejected.clear();
            w.root = 0;
            return Publish(r, Compose(r, true));
        }
        if (root != w.root) {
            DropWindow(r);
            ResetIndex(w);
            w.rejected.clear();
            w.root = root;
            r.m_retry.Kick();
        }
        const bool lookForSkillWindow = !IsGamepadRoot(g, root);
        if (w.window == 0 && !(lookForSkillWindow && DiscoverSkillWindow(r, root, t.nowMs))) {
            if (!r.m_retry.Due(t.nowMs)) return Publish(r, Compose(r, true));
            if (!Discover(r, root)) {
                r.m_retry.Failed(t.nowMs);
                // The controller's window is made on its first open: the player waits for the card then.
                if (!lookForSkillWindow) r.m_retry.nextAtMs = t.nowMs + RetryTimer::kFastMs;
                return Publish(r, Compose(r, true));
            }
            r.m_retry.Succeeded();
        }
        UiElem we = g.UiRead(w.window);
        if (!we.valid || we.parent != root) {
            DropWindow(r);
            r.m_retry.Kick();
            return Publish(r, Compose(r, true));
        }
        if (w.kind == WindowKind::Support && !we.visible && lookForSkillWindow && DiscoverSkillWindow(r, root, t.nowMs))
            we = g.UiRead(w.window);
        if (w.kind != WindowKind::Support) return ListTick(r, t, root, we);
        const bool opened = we.visible && !w.wasOpen;
        w.wasOpen = we.visible;
        w.open = we.visible;
        if (opened) {
            Shape shape;
            if (!Validate(r, w.window, root, shape)) {
                DropWindow(r);
                r.m_retry.Kick();
                return Publish(r, Compose(r, true));
            }
            w.shape = shape;
        }
        if (!w.open) {
            ClearSelection(w);
            return Publish(r, Compose(r, true));
        }
        if (w.sourceDue || t.nowMs - w.lastSourceMs >= kTooltipSourceMs || t.nowMs < w.lastSourceMs) {
            w.tooltipSource = FindTooltipSource(g, o, root);
            w.lastSourceMs = t.nowMs;
            w.sourceDue = false;
        }
        uint64_t v[8] = {};
        if (!ReadQwords(g, w.window,
                        {o.gemcutSelectedItem, o.gemcutSelectedTab, o.gemcutTabs, o.gemcutAllGemsTab, o.gemcutPlanCombo,
                         o.gemcutPlanButton, o.gemcutTierRows, uint64_t{o.gemcutTierRows} + 8},
                        v)) {
            ClearSelection(w);
            w.membersBad = true;
            return Publish(r, Compose(r, true));
        }
        const Members m{v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7]};
        if (m.combo != w.shape.combo || m.button != w.shape.button) {
            // The identity's elements moved: check the window again on the next tick.
            DropWindow(r);
            r.m_retry.Kick();
            return Publish(r, Compose(r, true));
        }
        ReadSelection(r, m, t.nowMs);
        const UiElem be = g.UiRead(m.button);
        w.planShown = be.valid && be.visible;
        UpdateTabs(r, m, opened, t.nowMs);
        UpdateIndex(r, m, opened, t.nowMs);
        if (w.notSupport) {
            // Another gem cutting window passed the identity check: refused for the area.
            if (w.rejected.size() < kMaxRejected) w.rejected.push_back(w.window);
            DropWindow(r);
            ResetIndex(w);
            r.m_retry.Kick();
        }
        return Publish(r, Compose(r, true));
    }

    // A new area, or out of game: everything read from the window goes but the gem cache.
    static void StartAgain(GemcutWork& w) {
        auto gems = std::move(w.gems);
        w = GemcutWork{};
        w.gems = std::move(gems);
    }
};

GemcutReader::GemcutReader(IGame& game, const Offsets& offsets) : m_game(game), m_off(offsets) {
    m_state = std::make_shared<const GemcutState>();
    m_work = std::make_shared<GemcutWork>();
}

void GemcutReader::Kick() { m_retry.Kick(); }

void GemcutReader::Reset() {
    m_state = std::make_shared<const GemcutState>();
    m_retry = RetryTimer{};
    m_areaSerial = 0;
    m_work = std::make_shared<GemcutWork>();
}

std::shared_ptr<const GemcutState> GemcutReader::Tick(const WatchTick& t) {
    try {
        return GemcutReaderImpl::TickImpl(*this, t);
    } catch (...) {
        return m_state;   // out of memory: keep the last state
    }
}

GemcutFrame ReadGemcutFrame(IGame& game, const GemcutState& state, const std::vector<int>& wantedTiles) {
    GemcutFrame f;
    try {
        if (!state.found || !state.open || state.selection == GemcutSelection::None || state.window == 0 || state.grid == 0 ||
            (state.selectionSlot == 0 && !state.skillGems))
            return f;
        const UiElem we = game.UiRead(state.window);
        if (!we.valid || !we.visible) return f;
        uint64_t selected = 0;
        if (!state.skillGems && (!game.Get(state.selectionSlot, selected) || selected != state.selectedEntity)) return f;
        f.tooltip = ReadGameTooltip(game, state.tooltipSource);

        f.tiles.resize(wantedTiles.size());
        std::vector<uint64_t> addrs;
        std::vector<size_t> rectOf;   // f.tiles index -> addrs index (SIZE_MAX = not read)
        addrs.reserve(3 + std::min(wantedTiles.size(), kMaxGemcutFrameTiles));
        addrs.push_back(state.window);
        addrs.push_back(state.column);
        addrs.push_back(state.grid);
        rectOf.assign(wantedTiles.size(), SIZE_MAX);
        std::vector<std::pair<uint64_t, bool>> rows;   // tier row -> its own visible bit (read once)
        size_t read = 0;
        for (size_t k = 0; k < wantedTiles.size(); ++k) {
            const int i = wantedTiles[k];
            f.tiles[k].index = i;
            if (i < 0 || static_cast<size_t>(i) >= state.tiles.size() || read >= kMaxGemcutFrameTiles) continue;
            ++read;
            const GemTile& t = state.tiles[static_cast<size_t>(i)];
            const UiElem te = game.UiRead(t.element);
            if (!te.valid) continue;
            auto row = std::find_if(rows.begin(), rows.end(), [&](const auto& p) { return p.first == t.row; });
            if (row == rows.end()) {
                const UiElem re = game.UiRead(t.row);
                rows.emplace_back(t.row, re.valid && re.visible);
                row = rows.end() - 1;
            }
            f.tiles[k].visible = te.visible && row->second;
            rectOf[k] = addrs.size();
            addrs.push_back(t.element);
        }
        std::vector<Rect> rects(addrs.size());
        game.UiRects(addrs.data(), addrs.size(), rects.data());
        const auto usable = [](const Rect& r) {
            return r.ok && std::isfinite(r.x) && std::isfinite(r.y) && std::isfinite(r.w) && std::isfinite(r.h) && r.w >= 0.0f &&
                   r.h >= 0.0f && std::fabs(r.x) < 1e6f && std::fabs(r.y) < 1e6f && r.w < 1e6f && r.h < 1e6f;
        };
        const auto take = [&](size_t i) { return usable(rects[i]) ? rects[i] : Rect{}; };
        f.window = take(0);
        f.column = take(1);
        f.clip = take(2);
        if (!f.window.ok || !f.clip.ok || f.clip.w <= 0.0f || f.clip.h <= 0.0f) {
            const GameTooltip tooltip = f.tooltip;
            f = GemcutFrame{};
            f.tooltip = tooltip;
            return f;
        }
        for (size_t k = 0; k < f.tiles.size(); ++k) {
            if (rectOf[k] == SIZE_MAX) continue;
            f.tiles[k].rect = take(rectOf[k]);
            if (!f.tiles[k].rect.ok) f.tiles[k].visible = false;
        }
        f.ok = true;
    } catch (...) {
        f = GemcutFrame{};
    }
    return f;
}

} // namespace bp
