# Changelog

## 1.1.2

- New: build files (`.build`) are imported. Build sites offer them for download, for example Mobalytics ("Build Planner Export" in a guide). A downloaded file appears on the Builds tab under "Downloaded build files" by itself; one press imports it. The files of a guide's variants become one build with a stage per file, and a file with level ranges becomes a stage per range. The path of a file, or its text, can also be pasted into the import field.
- Mobalytics links: the site now checks for a web browser, which a plugin cannot pass, so its links do not import any more. The Builds tab says that and how to import the build's file instead; before, it only advised to update the plugin.

## 1.1.1

- The plugin sees the game's own tooltips of passives, gems, sockets and backpack items again, with the mouse and with a controller; since Path of Exile 2 1.0 it saw only those of worn items. Rings, marks and cards no longer lie on top of them: the card of a passive opens where the game's tooltip is not, normally below the passive, and what would cover a tooltip is hidden while it shows.
- With a controller the cards beside the Skills window and the Gemcutting window stay visible as before, because there the game always shows the tooltip of what is selected.

## 1.1.0

- Controller support. With a controller the game shows other windows, and nothing beyond the import of a build worked there. Now your character and skills are read, and the hints show on the passive tree, the equipment, the Skills window and the Gemcutting window. They follow the controller's focus, and the mouse still works too. If you set "psdSlot" in config/offsets.json as a workaround, delete that file (thanks @ali-ee)
- New: when you use an Uncut Skill Gem or an Uncut Spirit Gem, a card lists the skills of the build that you can cut there and do not have yet, and their gems are marked in the window. With mouse and keyboard and with a controller (thanks @ali-ee)

## 1.0.9

- Path of Exile 2 1.0.1: the current passive tree and gems. Passives of a Stormweaver or a Pathfinder that were shown as "cannot be reached" are planned again.
- "Update tree data" works again. Tree data you downloaded under an older version gives way to the newer data this version brings.
- Master at Arms: the passives a Path of Building build takes with the third weapon set are imported. Import such a build again to get them. A Weapon Mastery taken with another weapon set than the build is marked.
- Quest-reward passives are never marked to take or to refund. A build that lists them, or a passive a game patch removed, no longer holds the automatic stage.
- The passive tree hints no longer miss passives, follow passives that an item grants, and come back at once after a refund.
- Skills: two groups of the same skill, and meta gems such as Cast on Critical and Blasphemy, are matched correctly. One gem that could not be read no longer hides all skills for the area.
- Charms count in any charm slot. With a controller the warning "The equipment slots were not recognized" no longer stands over the game.
- A code pasted with Ctrl+V is imported once, and one pasted during another task waits its turn. A download cut off by the connection is reported as a connection problem.
- "Keep it updated" no longer writes another stage during loading screens, and the file written for the game's Build Planner can be removed after its build was deleted.
- The "Build skills" window no longer opens while its key is being set or typed.
- Your settings and the followed build are kept when their file is locked or damaged at the start.
- Fixed a rare crash when the plugin was turned off, updated or reloaded during a download. Saving builds no longer makes the overlay stutter.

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
