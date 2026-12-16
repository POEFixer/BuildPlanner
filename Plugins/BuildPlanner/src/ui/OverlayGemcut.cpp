// BuildPlanner - the Gemcutting window overlay
// BP_TESTS_EXCLUDE: ImGui + the plugin SDK; not built into tests/.
// OverlayGemcut.cpp - hints on the game's window for cutting a support gem (an Uncut Support Gem
// used): a card beside the window with the build's supports for the skill selected in the window's
// left column (every skill of the build that still lacks supports on "All Gems"), and a mark on every
// gem tile of the window's grid that the build wants (core/GemcutMatch.h: plus = to add, arrow =
// another tier of a support to add, tick = socketed in the selected skill).
//
// The card, from App::Gemcut() and the window's rects of this frame (GemcutFrame):
//   - beside the window's frame (its grid plus the frame's border; the window element is wider: it
//     holds the header's side ornaments), level with the top of the frame: right of the frame when a
//     card with text 8 em wide (up to 18) fits inside the client there; else left of the skill column;
//     else the same two with text 6 em wide (a small client: the window stays clear, long chip names
//     are cut); else inside the client at the frame's top right. A place that touches our "Build
//     skills" window or the build item card is skipped; with no place left there is no card.
//   - a tooltip of the game on it (a gem tile's, while one is hovered) leaves the card out for that
//     frame; it never moves for one (the Skills overlay's rule).
//   - the game's own "Show Build Plan" button hidden (no build plan in the game): one closing hint
//     that the game can filter the window by the build itself.
//   - "All Gems" lists as many skills as fit the client's height, then "Skills not shown: n", the
//     skills that are complete and those of the build the character does not have (counts). "Every
//     support of the build is socketed" only when no skill of the build is missing; a character with
//     none of them gets its own sentence. A card still taller than the client loses the hint, and one
//     that does not fit even then is not drawn. Each text width is fitted once per frame, the rows by
//     halving (a card grows with the skills it lists).
//   Its box goes to theme::GemcutCardBox().
// The tile marks: in the tile's top LEFT corner (the game draws its own "!" at the top right of a gem
// that is socketed already or cannot be cut yet), only on tiles the game shows (GemcutFrame: the
// tile's and its row's visible bits), clipped to the grid's scroll view, never under a tooltip of the
// game, the card, our window or the build item card. A tile to add also gets a thin outline in the
// mark's colour, so it reads among the hundreds of "All Gems".
#include "Theme.h"
#include "Ui.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace bp {
namespace {

using theme::Card;
using theme::Em;
using theme::Mark;

Mark MarkOf(GemcutMark m) {
    switch (m) {
    case GemcutMark::Add: return Mark::Plus;
    case GemcutMark::OtherTier: return Mark::Arrow;
    case GemcutMark::Socketed: return Mark::Tick;
    case GemcutMark::None:
    default: return Mark::None;
    }
}

// Pops the draw list's clip rectangle on every path.
struct ClipScope {
    ImDrawList* dl;
    ClipScope(ImDrawList* list, const ImVec2& a, const ImVec2& b) : dl(list) { dl->PushClipRect(a, b, true); }
    ~ClipScope() { dl->PopClipRect(); }
    ClipScope(const ClipScope&) = delete;
    ClipScope& operator=(const ClipScope&) = delete;
};

void AddChips(Card& card, const GroupAdvice& group, const std::vector<GemcutChip>& chips) {
    card.Chips({});
    for (const GemcutChip& c : chips)
        if (c.support >= 0 && static_cast<size_t>(c.support) < group.supports.size()) {
            const SupportAdvice& sup = group.supports[static_cast<size_t>(c.support)];
            card.AddChip(theme::GemLabel(sup.name), theme::GemColor(sup.color), MarkOf(c.mark));
        }
}

// The card's rows; `maxRows` (All Gems) = the most skills listed, the rest counted in one line.
// Layout (the "Build skills" window's): a skill's name led by its colour dot, and what belongs to it
// (its chips, the lines about it) indented to where the name starts; the skills of a list a little
// apart; the lines with a mark (a tick) at the dot's place. A narrow card (`indent` false) keeps the
// indent's width for the chip names.
void BuildCard(Card& card, const GemcutAdvice& a, const SkillAdvice& skills, bool hint, bool indent, size_t maxRows) {
    const float skillGap = 0.3f;   // em between two skills of the All Gems list
    switch (a.card) {
    case GemcutCard::Skill: {
        card.Caption(I18n::Tr("gc_caption_skill"));
        if (a.group < 0 || static_cast<size_t>(a.group) >= skills.groups.size()) break;
        const GroupAdvice& group = skills.groups[static_cast<size_t>(a.group)];
        card.DotLine(theme::GemLabel(a.name), theme::GemColor(a.color));
        if (a.complete) {
            card.MarkLine(Mark::Tick, I18n::Tr("gc_all_socketed"), theme::kGood);
        } else {
            card.Indent(indent);
            AddChips(card, group, a.chips);
            if (a.byGemId) card.Small(I18n::Tr("gc_sockets_unknown"));
            card.Indent(false);
        }
        break;
    }
    case GemcutCard::NotInBuild:
        card.Caption(I18n::Tr("gc_caption_skill"));
        if (!a.name.empty()) {
            card.DotLine(a.name, theme::GemColor(a.color));
            card.Indent(indent);
        }
        card.Small(I18n::Tr("ov_skills_not_in_build"));
        card.Indent(false);
        break;
    case GemcutCard::AllGems: {
        card.Caption(I18n::Tr("gc_caption_all"));
        if (a.rows.empty() && a.missingSkills == 0) {
            card.MarkLine(Mark::Tick, I18n::Tr("gc_all_socketed"), theme::kGood);   // every skill of the build
            break;
        }
        if (a.rows.empty() && a.completeSkills == 0) {
            card.Small(I18n::Tr("gc_no_build_skills"));   // the character has none of the build's skills
            break;
        }
        const size_t shown = std::min(a.rows.size(), std::max<size_t>(maxRows, 1));
        bool first = true;
        for (size_t i = 0; i < shown; ++i) {
            const GemcutRow& row = a.rows[i];
            if (row.group < 0 || static_cast<size_t>(row.group) >= skills.groups.size()) continue;
            const GroupAdvice& group = skills.groups[static_cast<size_t>(row.group)];
            if (!first) card.Space(skillGap);
            first = false;
            card.DotLine(theme::GemLabel(group.name), theme::GemColor(group.color));
            card.Indent(indent);
            AddChips(card, group, row.chips);
            card.Indent(false);
        }
        // Under the list: the skills it leaves out, the complete ones, the ones the character lacks.
        if (!first && (shown < a.rows.size() || a.completeSkills > 0 || a.missingSkills > 0)) card.Space(skillGap);
        if (shown < a.rows.size()) {
            card.Indent(indent);   // under the names
            card.Small(I18n::TrF("gc_more_skills", {{"n", std::to_string(a.rows.size() - shown)}}));
            card.Indent(false);
        }
        if (a.completeSkills > 0)
            card.MarkLine(Mark::Tick, I18n::TrF("ov_win_folded", {{"n", std::to_string(a.completeSkills)}}), theme::kTextDim);
        if (a.missingSkills > 0) {
            card.Indent(indent);
            card.Small(I18n::TrF("gc_missing_skills", {{"n", std::to_string(a.missingSkills)}}));
            card.Indent(false);
        }
        break;
    }
    case GemcutCard::None:
    default: return;
    }
    if (hint) {
        card.Separator();
        card.Small(I18n::Tr("gc_hint"));
    }
}

// Where the card goes this frame and how wide its text may be; ok == false: nowhere.
struct Placed {
    bool ok = false;
    ImVec2 pos, size;
};

void DrawGemcut(App& app) {
    theme::GemcutCardBox() = Rect{};   // no card yet this frame
    const Settings& s = app.Config();
    if (!s.showGemcut) return;
    const OverlayFrame& f = app.Frame();
    if (!f.DrawGemcut() || !app.Active().build) return;
    const GemcutAdvice& advice = app.Gemcut();
    const GemcutState& state = *f.gemcut;
    if (advice.card == GemcutCard::None || !(f.clientW > 0.0f) || !(f.clientH > 0.0f)) return;
    ImDrawList* dl = OverlayDrawList(app);
    if (!dl) return;
    const GemcutFrame& gf = f.gemcutFrame;
    if (!gf.window.ok || !gf.clip.ok) return;

    const float em = Em();
    const float margin = PluginUi::SnapPx(em * 0.25f), gap = PluginUi::SnapPx(em * 0.5f);
    const float padX2 = PluginUi::PanelPadding().x * 2.0f;
    const float fullText = em * 18.0f, leastText = em * 8.0f, narrowText = em * 6.0f;
    const float maxHeight = f.clientH - margin * 2.0f;

    // The frame the player sees: the grid plus the border between it and the skill column (the window
    // element is wider than that by the header's ornaments). Its left: the skill column's. The frame's
    // outer ornament reaches about 1.6 borders beyond the grid on the right (the 1.0 client at 800x600
    // and 1904x993: the game scales both with the client), so the card keeps `gap` clear of it.
    const float border = (gf.column.ok && gf.column.Right() <= gf.clip.x + 0.5f && gf.clip.x - gf.column.Right() <= em * 2.0f)
                             ? std::max(0.0f, gf.clip.x - gf.column.Right())
                             : PluginUi::SnapPx(em * 0.5f);
    const float frameRight = gf.clip.Right() + border * 1.6f;
    const float frameLeft = gf.column.ok ? std::min(gf.column.x, gf.clip.x - border) : gf.clip.x - border;
    const float top = gf.column.ok ? std::min(gf.column.y, gf.clip.y) : gf.clip.y;

    // What nothing here may touch: the game's tooltips; our own window and the build item card.
    const theme::Avoid tips = theme::GameTooltips(f.pose, f.gearFrame, f.skillsFrame, gf);
    theme::Avoid own;
    own.Add(theme::SkillsWindowBox());
    own.Add(theme::HoverCardBox());

    const SkillAdvice& skills = app.GemcutSkills();
    const bool hint = !state.planButtonShown;
    // A card for a text width, shortened to the client's height: All Gems drops skills from the end,
    // then the hint goes; false = not even that fits (no card: nothing is drawn past the client). The
    // placements below ask some widths twice: each is fitted once. All the rows first; else the most
    // that fit, by halving (below all of them the "Skills not shown" line is always there, so the card
    // grows with every row).
    struct Fit {
        float width = 0.0f;
        bool ok = false, withHint = false;
        size_t rows = 0;
    };
    std::vector<Fit> fitted;
    const size_t allRows = std::max<size_t>(advice.rows.size(), 1);
    const auto fitsAt = [&](float textWidth, bool withHint, size_t rows) {
        Card c(textWidth);
        BuildCard(c, advice, skills, withHint, textWidth >= leastText, rows);
        return c.Size().y <= maxHeight;
    };
    const auto fit = [&](float textWidth) {
        for (const Fit& f : fitted)
            if (f.width == textWidth) return f;
        Fit f;
        f.width = textWidth;
        for (int pass = hint ? 0 : 1; pass < 2 && !f.ok; ++pass) {
            const bool withHint = pass == 0;   // the pass without the hint only when there is one
            if (fitsAt(textWidth, withHint, allRows)) {
                f = {textWidth, true, withHint, allRows};
                break;
            }
            size_t lo = 1, hi = allRows - 1;
            while (lo <= hi) {
                const size_t mid = lo + (hi - lo) / 2;
                if (fitsAt(textWidth, withHint, mid)) {
                    f = {textWidth, true, withHint, mid};
                    lo = mid + 1;
                } else {
                    hi = mid - 1;   // mid >= 1: never below 0
                }
            }
        }
        fitted.push_back(f);
        return f;
    };
    const auto make = [&](float textWidth, Card& out) {
        const Fit f = fit(textWidth);
        if (!f.ok) return false;
        out = Card(textWidth);
        BuildCard(out, advice, skills, f.withHint, textWidth >= leastText, f.rows);
        return true;
    };

    Placed placed;
    Card card(fullText);
    // Right of the frame / left of the skill column, with text at least `least` wide.
    const auto right = [&](float least) {
        const float left = PluginUi::SnapPx(frameRight + gap);
        const float textWidth = std::min(fullText, f.clientW - margin - left - padX2);
        if (textWidth < least || !make(textWidth, card)) return;
        const ImVec2 size = card.Size();
        const ImVec2 pos = theme::ClampToClient(ImVec2(left, top), size, f.clientW, f.clientH);
        if (pos.x >= frameRight && !own.Hits(pos, size)) placed = {true, pos, size};
    };
    const auto leftOfColumn = [&](float least) {
        const float edge = PluginUi::SnapPx(frameLeft - gap);
        const float textWidth = std::min(fullText, edge - margin - padX2);
        if (textWidth < least || !make(textWidth, card)) return;
        const ImVec2 size = card.Size();
        const ImVec2 pos = theme::ClampToClient(ImVec2(edge - size.x, top), size, f.clientW, f.clientH);
        if (pos.x + size.x <= frameLeft && !own.Hits(pos, size)) placed = {true, pos, size};
    };
    // 1. Right of the frame, 2. left of the skill column, each with room for a comfortable text width;
    // 3. the same with a narrow one (a small client: long chip names are cut, the window stays clear);
    // 4. inside the client at the frame's top right, on the window (a font too large for the client).
    right(leastText);
    if (!placed.ok) leftOfColumn(leastText);
    if (!placed.ok) right(narrowText);
    if (!placed.ok) leftOfColumn(narrowText);
    if (!placed.ok && make(std::min(fullText, f.clientW - margin * 2.0f - padX2), card)) {
        const ImVec2 size = card.Size();
        const ImVec2 pos = theme::ClampToClient(ImVec2(frameRight + gap, top), size, f.clientW, f.clientH);
        if (!own.Hits(pos, size)) placed = {true, pos, size};
    }
    // A tooltip of the game on its place: no card this frame (it does not jump around the tooltip).
    if (placed.ok && tips.Hits(placed.pos, placed.size)) placed.ok = false;
    if (placed.ok) theme::GemcutCardBox() = Rect{placed.pos.x, placed.pos.y, placed.size.x, placed.size.y, true};

    // The marks, under nothing of ours or the game's, inside the grid's scroll view.
    if (state.tilesKnown && advice.tilesSerial == state.tilesSerial && gf.tiles.size() == advice.tiles.size()) {
        theme::Avoid avoid = tips;
        avoid.Add(theme::GemcutCardBox());
        avoid.Add(theme::SkillsWindowBox());
        avoid.Add(theme::HoverCardBox());
        const ClipScope clip(dl, ImVec2(gf.clip.x, gf.clip.y), ImVec2(gf.clip.Right(), gf.clip.Bottom()));
        for (size_t k = 0; k < gf.tiles.size(); ++k) {
            const GemcutFrame::Tile& t = gf.tiles[k];
            if (!t.visible || !t.rect.ok || t.rect.w < 4.0f || t.rect.h < 4.0f) continue;
            if (t.index != advice.tiles[k].tile) continue;
            const Mark mark = MarkOf(advice.tiles[k].mark);
            if (mark == Mark::None) continue;
            const Rect& r = t.rect;
            const float radius = std::max(4.0f, std::min(std::min(r.w, r.h) * 0.13f, em * 0.62f));
            const float inset = radius * 0.45f;
            const ImVec2 centre(r.x + inset + radius, r.y + inset + radius);   // the top left corner
            if (avoid.HitsDisc(centre, radius + 1.0f)) continue;
            if (mark == Mark::Plus && !avoid.Hits(ImVec2(r.x, r.y), ImVec2(r.w, r.h))) {
                const float w = std::max(1.5f, em * 0.1f);
                dl->AddRect(PluginUi::SnapPx(ImVec2(r.x + w, r.y + w)), PluginUi::SnapPx(ImVec2(r.Right() - w, r.Bottom() - w)),
                            theme::WithAlpha(theme::MarkColor(mark), 0.7f), PluginUi::SnapPx(em * 0.2f), 0, w);
            }
            theme::DrawMark(dl, centre, radius, mark);
        }
    }

    if (placed.ok) card.Draw(dl, placed.pos, s.cardOpacity);
}

} // namespace

void DrawGemcutOverlay(App& app) {
    try {
        DrawGemcut(app);
    } catch (...) {
        // The only scope opened here is a draw-list clip rectangle, popped by its guard: balanced.
    }
}

} // namespace bp
