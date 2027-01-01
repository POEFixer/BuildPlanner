#pragma once
// Turns what the user pastes into a build: a Path of Building (PoE2) export code, raw PoB XML, or a link to a
// build site (a Mobalytics build: Mobalytics.h). Pure except ImportFromText, which may download through the
// HttpFn it is given. No SDK. Nothing here throws.
//
// Formats (real builds in tests/fixtures/builds):
//   PoB code  = base64(zlib(XML)) with '-' '_' for '+' '/', padding optional, whitespace ignored.
//               The decoder also accepts raw deflate; the output is capped at 16 MiB.
//   PoB XML   = root <PathOfBuilding2> (<PathOfBuilding> accepted, except a Path of Exile 1 build: that
//               root with every tree on a version whose major number is 2 or more, "3_25", is refused
//               with a Parse error that says so): <Build>, <Tree>/<Spec> with the PoE2 children
//               WeaponSet1/2/3, Overrides/AttributeOverride, Overrides/VariantOverride (the pick on a
//               variant-choice passive, BuildSpec::variants; malformed ones are dropped with a warning),
//               Sockets, Notes, <Skills>/<SkillSet>/<Skill>/<Gem>, <Items>/<Item>/<ItemSet>/<Slot>; legacy
//               layouts (a <Spec> directly under the root, a <Skill> under <Skills>, a <Slot> under
//               <Items>). The literal "nil" is an absent value. A Spec without `nodes` falls back to its
//               <URL> tree link. Not read and no error: an AttributeOverride's <other id dn> children
//               (attribute choices of another kind). Slots the plugin has no equipment slot for (jewels,
//               limbs, "Weapon 1 Set 3", "Weapon 2 Set 3", "Prospero's Coin 1/2") are kept only with an item,
//               under PoB's name.
//   Links     = the table at InputKind; what is recognised: ClassifyInput.
//
// Class and ascendancy of a <Spec>. BuildSpec::classId is the tree data's integerId and
// BuildSpec::ascendancyId its internalId; PobImport has no tree data, so it carries the maps itself:
//   - `classInternalId` / `ascendancyInternalId` win when present (and are not "nil").
//   - else legacy `classId`: for treeVersion 0_1..0_3 through Path of Building's legacyClassIdMap
//     (0_1 {0=2,1=6,2=9,3=1,4=7,5=10}; 0_2 and 0_3 {0=2,1=8,2=6,3=9,4=1,5=7,6=10}); from 0_4 on it is TAKEN
//     as the integerId, as Path of Building's own loader does, when that version's list has the class (a
//     version newer than the table: any 1..255). Do not build a 0_4 map from real builds: 0_4 trees saved by
//     its releases 0.13-0.15 hold the 0-based list position there, later ones the integerId; every release
//     with that tree also writes classInternalId, which wins. ClassIdFromLegacy.
//   - else legacy `ascendClassId` (1-based index into the class's ascendancy list of THAT tree
//     version, 0 = none): the lists differ per version, and only the newest tree ships with the plugin,
//     so PobImport.cpp embeds the internalId lists of 0_1..1_0 per class (taken from Path of Building's
//     src/TreeData/<version>/tree.json or tree.lua "classes"). AscendancyIdFromLegacy. An unknown
//     version uses the newest list.
//   - a missing treeVersion is "0_1" (Path of Building's default).
//
// Skill groups: a <Skill removed="true"> (a granted group the author hid) is dropped. A group is enabled when
// `enabled` or the legacy `active` is "true" (neither = disabled, as in Path of Building). A <Gem> without
// `gemId` gets it from GemData (by `skillId`, then by `nameSpec`) when `gems` is given, so the stored build
// matches the game by id and the .build file keeps the gem.
// the game by id and the .build file keeps the gem.
// The main skill: Path of Building's `mainActiveSkill` (1-based, absent or below 1 = 1) indexes the
// group's list of ACTIVE SKILLS, not of gems (Modules/CalcSetup.lua, the group's displaySkillList):
// every ENABLED gem adds, in gem order, one entry per active skill it grants (GemInfo::activeSkills:
// Galvanic Shards two, most supports none, but Living Lightning I, a support, four; a gem the table does not
// know adds one unless it is a support); a disabled gem adds none. PobImport stores the gem that owns that
// entry as BuildSkillGroup::mainActive, its index among ALL the group's non-support gems (Types.h). A value
// past the list names its last entry (Path of Building clamps it so). When the entry belongs to a support
// gem, or the list is empty, the first enabled non-support gem is stored (0 when there is none).
//
// Threads: every function is stateless and safe from any thread. ImportFromText blocks while it
// downloads: the App calls it on the job thread only.
#include <atomic>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "Http.h"
#include "Types.h"

namespace bp {

class GemData;        // GemData.h
struct PassiveTree;   // TreeData.h

enum class InputKind : uint8_t {
    Empty = 0,
    PobCode,             // a bare export code
    PobXml,              // pasted XML (starts with '<')
    PobbinLink,          // pobb.in/<id>                         -> GET https://pobb.in/<id>/raw
                         // pobb.in/u/<user>/<id>                -> GET https://pobb.in/u/<user>/<id>/raw
    PoeNinjaLink,        // poe.ninja/poe2/pob/<id>, poe2.ninja/pob/<id>, .../pob/raw/<id>
                         //                                      -> GET https://poe.ninja/poe2/pob/raw/<id>
    MaxrollPobLink,      // maxroll.gg/poe2/pob/<id>             -> GET https://maxroll.gg/poe2/api/pob/<id>
    Poe2dbLink,          // poe2db.tw/pob/<id>                   -> GET https://poe2db.tw/pob/<id>/raw
    PastebinLink,        // pastebin.com/<id>, pastebin.com/raw/<id> -> GET https://pastebin.com/raw/<id>
    PoeNinjaCharacter,   // poe.ninja/poe2/builds/<league>/character/<account>/<name>: two JSON requests
                         // (index-state for the snapshot name, then the character; pathOfBuildingExport)
    MaxrollGuide,        // maxroll.gg/poe2/build-guides/... or /poe2/planner/...: NOT importable; the
                         // UI tells the user to paste the guide's Path of Building link instead
    // Mobalytics (Mobalytics.h): two POSTs of its GraphQL endpoint (kMobalyticsApiUrl = fetchUrl).
    MobalyticsFeatured,  // mobalytics.gg/poe-2/builds/<slug>                      (a featured guide)
    MobalyticsById,      // mobalytics.gg/poe-2/profile/<author>/builds/<uuid>     (a community build)
    MobalyticsBySlug,    // mobalytics.gg/poe-2/profile/<author>/builds/<slug>     (a community build by name)
    MobalyticsNotBuild,  // any other mobalytics.gg/poe-2/... page (a guide, the planner, a list, a
                         // profile): NOT importable; the UI asks for a build's address
    MobalyticsPoe1,      // mobalytics.gg/poe/...: a Path of Exile 1 page; NOT importable
    BuildFileText,       // the content of a file of the game's Build Planner (starts with '{'): BuildFileImport.h
    BuildFilePath,       // full paths of such files, "C:\...\x.build" (one, or several of one build)
    Unknown
};

struct Classified {
    InputKind kind = InputKind::Unknown;
    // The URL to fetch for the five *Link kinds that hold a code and the three Mobalytics build kinds
    // (its API endpoint); "" otherwise. Always https on a host of kImportHosts.
    std::string fetchUrl;
    // PoeNinjaCharacter only: the path parts, percent-decoded, as pasted.
    std::string league, account, character;
    // The Mobalytics build kinds: the build's slug or uuid (uuid in lower case), and for
    // MobalyticsBySlug its author's profile name ("" otherwise).
    std::string docId, author;
};

// Classifies trimmed input (a UTF-8 BOM is ignored). A known link in angle brackets ("<https://pobb.in/x>",
// as Discord writes links) is that link. Order: '<' first -> PobXml; '{' first -> BuildFileText; nothing but paths of
// .build files -> BuildFilePath; a link when the text is at most
// 16 KiB, has no whitespace or control characters and names a known host (http://, https:// or no
// scheme; "www." optional; query and fragment dropped; ids and user names [A-Za-z0-9_-]{1,64}; a
// Mobalytics build slug [a-z0-9-]{1,128}, a uuid 8-4-4-4-12 hex digits); at least 64 base64url
// characters -> PobCode; else Unknown. Path keywords are case-sensitive.
Classified ClassifyInput(std::string_view text);

// true for the kinds an import can start from by itself: a code, XML, a *Link kind, a poe.ninja
// character page, a Mobalytics build, a build file or its path. The Builds tab starts the import on a paste when this is true.
bool StartsImport(InputKind kind);

// The hosts the import may contact (lower case). The App binds HttpSend to this list.
inline constexpr std::string_view kImportHosts[] = {"pobb.in", "poe.ninja", "maxroll.gg", "poe2db.tw", "pastebin.com", "mobalytics.gg"};

inline constexpr size_t kImportMaxBytes = 8u << 20;    // one download
inline constexpr uint32_t kImportTimeoutMs = 15000;
inline constexpr size_t kMaxXmlBytes = 16u << 20;      // a decoded code (the zip-bomb guard)

// base64 with either alphabet, whitespace ignored, padding optional. false on a character outside the
// alphabet or an impossible length.
bool Base64UrlDecode(std::string_view text, std::vector<uint8_t>& out);

// code -> XML. false with `error` (English, may be null): "the code is incomplete (it looks cut off)",
// "the code expands to more than 16 MiB (refused)", "the code is not valid base64", ...
bool DecodePobCode(std::string_view code, std::string& xml, std::string* error);

// XML -> build. `gems` (may be null) resolves BuildGem::support; without it the id heuristic of
// IsSupportGem (GemData.h) decides. Applies every cap of Types.h (`warnings`, English, may be null, names the
// dropped trees, passives, sets, groups, gems and items). false with `error` when the XML is malformed or not
// UTF-8, the root is neither PathOfBuilding2 nor PathOfBuilding, or it is a Path of Exile 1 build. A build
// without any tree still parses (ImportFromText refuses it as NoSpecs).
bool ParsePobXml(std::string_view xml, BuildData& out, std::string* error, const GemData* gems = nullptr,
                 std::vector<std::string>* warnings = nullptr);

// "^7" / "^xRRGGBB" colour codes removed.
std::string StripPobColors(std::string_view text);

// Legacy <Spec classId> -> the tree data's integerId (see the header comment); -1 when the map of
// that version has no such entry. `treeVersion` "" = "0_1".
int ClassIdFromLegacy(std::string_view treeVersion, int legacyClassId);
// Legacy <Spec ascendClassId> (1-based, 0 = none) of a class (integerId) -> the ascendancy's
// internalId ("Sorceress3") by that tree version's own list; "" for 0, an unknown class or an index
// past the list.
std::string AscendancyIdFromLegacy(std::string_view treeVersion, int classIntegerId, int ascendClassId);

enum class ImportProblem : uint8_t {
    None = 0,
    Empty,           // nothing pasted
    Unrecognized,    // neither a code, XML nor a known link
    MaxrollGuide,    // a maxroll guide / planner link: ask for the Path of Building link
    Download,        // the download failed (`detail` has the cause: the network's, or the HTTP status)
    NotFound,        // the site answered 404: the paste is gone or the link is wrong
    Decode,          // not a complete Path of Building code
    Parse,           // the XML could not be read
    NoSpecs,         // no tree of the build has an allocated passive
    Cancelled,       // the user cancelled
    // A Mobalytics link (Mobalytics.h "Failure is closed"):
    MobalyticsPoe1,        // a Path of Exile 1 page: ask for a Path of Exile 2 build
    MobalyticsNotBuild,    // a page that is no build: ask for a build's address or a Path of Building code
    MobalyticsNotFound,    // no build at this address (removed, renamed, an incomplete link)
    MobalyticsPrivate,     // a private build or a draft only its author sees
    MobalyticsFormat,      // an answer this plugin cannot read (Mobalytics changed it)
    MobalyticsDownload,    // Mobalytics could not be reached (`detail` has the cause)
    MobalyticsNoVariants,  // no variant of the build has passive points
    MobalyticsBusy,        // Mobalytics limits the requests (HTTP 429): wait and import again
    MobalyticsBrowserCheck,   // Mobalytics lets only web browsers in (HTTP 403): import the build's file instead
    // A .build file (BuildFileImport.h; `detail` names the file and the cause):
    BuildFileRead,         // it could not be opened or read
    BuildFileParse,        // it is no build file, or a damaged one
    BuildFileEmpty,        // it has no passive, or none the current tree has
    BuildFileNoTree        // the plugin's own passive tree data is not loaded
};

struct ImportResult {
    bool ok = false;
    InputKind kind = InputKind::Unknown;
    ImportProblem problem = ImportProblem::None;
    BuildData build;                      // valid when ok
    std::string source;                   // the link the user pasted (trimmed, <= kMaxSourceBytes),
                                          // or "PoB code" / "PoB XML"; of a .build file its "link", else its name
    std::string name;                     // the build's name when its file gives one (a .build file), else ""
    size_t unknownPassives = 0;           // a .build file: passives the tree data does not know, left out
    std::string detail;                   // English cause for the log and the red line's "(...)"; "" when ok
    std::vector<std::string> warnings;    // English; caps applied, ids dropped (ok may still be true)
};

// The whole import: classify -> download when it is a link -> decode -> parse (a Mobalytics build:
// ImportMobalytics, Mobalytics.h). `http` performs the downloads (never called for a code or XML; at
// most twice for a poe.ninja character or a Mobalytics build); it must honour `cancel`. A set `cancel`
// gives Cancelled. A BuildFilePath reads the files it names from the disk. `gems` and `tree` may be null; a
// Mobalytics build resolves its class, ascendancy and choice passives through `tree`, and a .build file cannot
// be read without it. A failed import has an empty `build`.
ImportResult ImportFromText(std::string_view text, const std::atomic<bool>* cancel, const HttpFn& http,
                            const GemData* gems = nullptr, const PassiveTree* tree = nullptr);

} // namespace bp
