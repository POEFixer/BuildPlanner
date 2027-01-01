#pragma once
// Imports a Path of Exile 2 build from a Mobalytics build link (the kinds MobalyticsFeatured / ById / BySlug of
// ClassifyInput, PobImport.h) into the same BuildData a Path of Building import makes. Pure: no SDK, no
// ImGui; it downloads only through the HttpFn it is given.
//
// Transport. The site's own GraphQL endpoint (kMobalyticsApiUrl), never its pages (they sit behind a
// browser check): an ordinary GraphQL POST, Content-Type application/json, a JSON body {query, variables},
// the plugin's own User-Agent and what WinHTTP adds by itself (Http.h). Never a browser-only header. The
// query text is a constant; the variables are built from the link's checked parts with JSON escaping. After
// any change of either, run mobalytics_live_links_import (tests/TestMobalytics.cpp): only it shows that the
// site accepts the text.
//   1. The document, by link kind: userGeneratedDocumentBySlug {slug, type "builds"} (a featured
//      guide), userGeneratedDocumentById {id} (a community build by its uuid),
//      userGeneratedDocumentBySlugifiedNameV2 {authorProfileName, slugifiedName, type "builds"}.
//   2. The static gem list (slug -> urlSlug, the lower-cased granted effect id; name; isSupport), only
//      when a variant that is imported has gems. When it fails the import still succeeds: gems are
//      matched by name and kind (GemData::FindByName(name, support)) and a warning says so.
//
// Mapping (what is dropped is counted and named once in ImportResult::warnings, English):
//   - One BuildSpec per variant with passives, in the author's order (the content block's
//     childrenVariants; values it does not list follow in their own order), titled by the variant's
//     title ("Variant N" without one).
//     title ("Variant N" without one). A variant without passives is skipped with a warning.
//   - nodes = main + weapon set 1 + weapon set 2 + ascendancy ("node-<PassiveSkillGraphId>": base ids,
//     the tree data's own); weaponSet1 = set 1 minus main, weaponSet2 = set 2 minus main minus set 1.
//     The start nodes are not listed (the planner does not need them). kMaxNodes applies.
//   - attrStr / attrDex / attrInt from attributeNodes ("any" = the build does not say).
//   - A pick on a choice passive (choiceNodes {nodeSlug, optionSlug "passive-<game Id, lower case, '_'
//     as '-'>"}) is resolved against the tree data: on a kNodeVariantChoice node (1_0) the option whose
//     game Id (PassiveTree::game.choiceOptions, GamePassives.h) gives that slug and which is one of the
//     node's Node::choices becomes a SpecVariant (the field the Path of Building import fills from
//     <VariantOverride>); on a kNodeMultipleChoice node (older trees) the option NODE whose stringId
//     gives it is added to `nodes`. Anything else is dropped.
//   - classId / ascendancyId from the class and ascendancy tags through the tree data (ClassByName, the
//     class's ascendancy of that name; else the ascendancy nodes' Node::ascendancy); className /
//     ascendName are the tags' names. treeVersion "<a>_<b>" from the author's patch tag slug
//     "<a>-<b>[-...]" ("1-0-cow" -> "1_0"), else "" (unknown). Level 0 (not given).
//   - Jewels in sockets: a BuildItem per jewel (a unique by its name from the slug, else the base:
//     "Sapphire"); their mods come as ids without text and are dropped.
//   - One BuildSkillSet and one BuildItemSet per stage, titled like it (Loadouts link equal titles).
//     A group per gem entry (source Item when grantedByWeaponSet, else Gems): the active gem, then its
//     sub skills. A gem resolves through the gem list's urlSlug, then its own slug, as a granted effect
//     id in any case (GemData::FindBySkillIdAnyCase), then by name and kind; its name is GemData's, else
//     the list's, the entry's or the slug's. Items per slot (the slot table in Mobalytics.cpp): a unique
//     by name, any other by base with its explicit lines (Rare when it has any, else Normal); runes by
//     name from the slug. Dropped: anointments, the third weapon set (not asked), the weapon set a skill
//     belongs to, jewel mods.
//
// Failure is closed: a failed import changes nothing (ImportFromText) and names the cause:
//   - MobalyticsNotFound: error "NOT_FOUND", or no document;
//   - MobalyticsPrivate: error "UNAUTHORIZED" or "FORBIDDEN" (a private build or a draft);
//   - MobalyticsBrowserCheck: HTTP 403, a check only a web browser passes (the site has one in front of its
//     endpoint since 2027-01-01 at the latest); the text sends the player to the build's file (BuildFileImport.h);
//   - MobalyticsFormat: an answer this plugin cannot read: HTTP 4xx but 403 and 429 (400 = the query was
//     refused, a GraphQL validation error; Http keeps no body of such an answer, so the detail is its status), a redirect, an HTML page, no JSON, an answer over
//     kMobalyticsMaxBytes, GraphQL "errors" without the document, a path of the query missing from the
//     answer, another error code;
//   - MobalyticsDownload: no answer (the network), 5xx, or a transport failure after the status line
//     (a reset or a timeout while the body came: status 200 with an error);
//   - MobalyticsBusy: HTTP 429 (Mobalytics limits the requests: wait a minute);
//   - MobalyticsNoVariants: the document has no variant with passives;
//   - Cancelled.
//
// Threads: stateless; ImportMobalytics blocks while it downloads (the App's job thread).
#include <atomic>
#include <cstddef>
#include <string>
#include <string_view>

#include "Http.h"
#include "PobImport.h"

namespace bp {

struct PassiveTree;   // TreeData.h
class GemData;        // GemData.h

inline constexpr char kMobalyticsHost[] = "mobalytics.gg";
inline constexpr char kMobalyticsApiUrl[] = "https://mobalytics.gg/api/poe-2/v1/graphql/query";
inline constexpr char kMobalyticsContentType[] = "application/json";
inline constexpr size_t kMobalyticsMaxBytes = 2u << 20;   // one answer (a 7-variant guide ~65 KB, the gem list ~152 KB)
inline constexpr size_t kMobalyticsMaxSlugChars = 128;     // a build slug of a link
inline constexpr size_t kMobalyticsMaxJsonDepth = 64;      // nesting of an answer (the document's is 12)

// The POST of request 1 for a link of kind MobalyticsFeatured / ById / BySlug (Classified::docId and,
// for BySlug, Classified::author); a request with an empty url for any other kind.
HttpRequest MobalyticsDocumentRequest(const Classified& link);
// The POST of request 2: the static gem list.
HttpRequest MobalyticsGemListRequest();

// How Mobalytics names a passive option: "AscendancyMonk3Notable2_2" -> "passive-ascendancymonk3notable2-2"
// (ASCII lower case, '_' as '-').
std::string MobalyticsPassiveSlug(std::string_view gameId);

// The whole import of a Mobalytics build link of kind MobalyticsFeatured / ById / BySlug. Fills
// r.build and r.warnings; false with r.problem / r.detail (English) on failure. `gems`
// and `tree` may be null (then nothing is resolved through them, with a warning). Never throws.
bool ImportMobalytics(const Classified& link, const std::atomic<bool>* cancel, const HttpFn& http, const GemData* gems,
                      const PassiveTree* tree, ImportResult& r);

} // namespace bp
