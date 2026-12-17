# Changelog

## 1.0.8

- Path of Exile 2 patch 1.0.0c: the passive data follows the game, where the Pathfinder's Path Seeker is a multiple choice passive again. A Mobalytics build that still names one of its two old options is imported without that pick, and the import says so.

## 1.0.7

- New: hints on the game's Gemcutting window (when you use an Uncut Support Gem). A card beside the window lists the build's supports for the skill you select there, or what each skill of the build still lacks on All Gems, and the gems the build wants are marked in the window: plus to add, arrow for another tier of one, tick for one already socketed. The card also says how to let the game itself filter that window by the build. Display tab: "Hints on the Gemcutting window".

## 1.0.6

- A skill gem socketed in a meta gem (Bone Cage in Cast on Critical, a curse in Blasphemy) is shown under it with the supports, and marked to add when it is not socketed yet.

## 1.0.5

- Mobalytics build links are imported. In 1.0.4 every Mobalytics link was refused with "Mobalytics changed its format": the request the plugin sent was malformed.

## 1.0.4

- Path of Exile 2 1.0: the 1.0 passive tree with the Duelist and the Shadow and their new ascendancies, and the 1.0 gems.
- "Update tree data" works again: it reads Path of Building's 1.0 tree data. A tree you downloaded under an earlier version gives way to the newer one the plugin brings.
- Characters who took an ascendancy choice passive (Path Seeker, Bannerlord, Lessons in War and the others) or a quest-reward passive are read again. The tree marks a choice passive where you picked another option than the build, and its tooltip names the build's option.
- Path of Building 1.0 builds: Duelist and Shadow builds and the options they pick on choice passives are imported.
- Game hotfix 1.0.0.2.6: characters are read again, also a new character without passive points.
- Master at Arms with Manifold Master: passives taken with the third weapon set are read, and the free points count all three sets.
- Lessons in War: a build that names no warband gets the one its warband passives need, and a warband passive of another warband than yours is no longer numbered as a next point.
- Free points match the game's count in more cases, and an item that grants a passive the tree data does not know no longer hides your character.
- "Update tree data" keeps the data in use when a download lacks the options of choice passives, and says when a newer tree has choice options this version cannot match in a Mobalytics build.
- New: Mobalytics build links (build guides and builds on profiles) can be imported; each variant of the build becomes a stage.

## 1.0.3

- Path of Exile 2 1.0: the passive tree, your character's points, hovered items and the Skills panel are read from the new game version again.
- Free points count what the game counts: points granted by passives (main tree, weapon sets, ascendancy) and, new in 1.0, ascendancy passives taken with weapon set points.

## 1.0.2

- Built with the current plugin SDK headers (desktop 396: the Well of Souls offers; desktop 395: merchant tab listings and item granted skills). Nothing changes in what the plugin does.

## 1.0.1

- Importing a build that is already in your list follows that build instead of adding it a second time.
- A character of another class is no longer pointed to the build's ascendancy or told to refund passives first.
- Equipment: slot marks under the build item card no longer show through it.

## 1.0.0

- First release: a Path of Building build shown in the game.
- Passive tree: the next points in order, refunds, weapon set and attribute hints.
- Equipment: the build's item on every slot you hover, and a mark on each slot.
- Skills: the build's skills with their support gems, in a window and on the Skills panel.
- Imports build links and Path of Building codes; the hints show at once.
- Leveling builds: the stage that fits your level is followed by itself.
- Can write the stage you follow into the game's own Build Planner (experimental).
- Ten languages.
