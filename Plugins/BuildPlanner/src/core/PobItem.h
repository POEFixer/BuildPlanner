#pragma once
// Path of Building's raw item text (the body of an <Item> element) -> BuildItem. Format: Path of Building's
// Item:ParseRaw (src/Classes/Item.lua). Pure, no SDK, never throws.
//
// Threads: stateless; safe from any thread.
#include <string>
#include <string_view>

#include "Types.h"

namespace bp {

// The variant selection an <Item> element carries in its attributes (`variant`, `variantAlt`,
// `variantAlt2`..`variantAlt5`; 0 = absent). The text's own "Selected Variant" / "Selected Alt
// Variant[ Two..Five]" lines win over these. Without either, Path of Building selects the LAST
// "Variant:" line (the current version of a unique), and so does ParsePobItem.
struct PobItemVariants {
    int variant = 0;
    int alt[5] = {0, 0, 0, 0, 0};
};

// Parses one item text. Rules:
//   - "Rarity: NORMAL|MAGIC|RARE|UNIQUE|RELIC" (an "Item Class:" first line and "--------" separators
//     are skipped); without it the item is a unique (Path of Building's default), and a unique with "Foil
//     Unique" in its text is a relic. Rare / unique / relic: the next line is the name, the one after it the
//     base. Normal / magic: one line, kept whole in BuildItem::base (name stays "").
//   - "Quality: n", "Sockets: ...", "Rune: <name>" (None dropped), "LevelReq: n", "Item Level: n",
//     trailer "Corrupted" / "Twice Corrupted" -> the matching fields. Other header lines are ignored.
//   - "Implicits: N" starts the mod lines: the next N lines (lines of other variants count) go to `implicits`,
//     the rest to `explicits`. A rune, enchant or "(implicit)" line is an implicit wherever it stands, also
//     without an "Implicits:" line. Every implicit gets kModImplicit plus its own tag.
//   - A mod line's {...} prefixes become ModTag bits ({rune}, {enchant}, {crafted}, {fractured},
//     {desecrated}, {mutated}, {custom}); {range:..}, {tags:..} and unknown prefixes are dropped. A
//     {variant:a,b} line that lists neither the selected variant nor a selected alternate one is left out.
//     The same words as trailing markers, " (crafted)", are removed and tag the line too.
//   - Caps of Types.h: kMaxModLines per list, kMaxRunes, kMaxModBytes per line, kMaxNameBytes;
//     BuildItem::raw keeps the first kMaxRawItemBytes of the text (cut on a character boundary).
// Returns false (and leaves `out` default) when the text has neither a rarity line nor a name line.
bool ParsePobItem(std::string_view text, BuildItem& out, const PobItemVariants& fromXml = {});

// "RARE" -> Rarity::Rare (ASCII case-insensitive). false for an unknown word.
bool RarityFromPob(std::string_view word, Rarity& out);

} // namespace bp
