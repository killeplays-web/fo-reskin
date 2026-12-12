# REW Universal Weapon Skin Randomizer

Version 3.3.3. An F4SE plugin that gives weapons on NPCs, in loot containers and placed in
the world a random paint that was made for that weapon. It uses the paints your installed
mods already provide (material-swap weapon OMODs). No ESP, no RobCo Patcher, no code hooks.

## What it does

At startup the plugin lists every paint and works out which weapons it fits. While you
play, it gives an unskinned weapon a chance to receive one of its paints:

- **NPCs:** when the actor's cell attaches, when the actor loads, when it dies, and whenever
  a weapon is added to its inventory (death items, items given by scripts, things it picks
  up).
- **Containers:** when the container's cell attaches, when it loads, when you open it, and
  whenever a weapon is added to it by something other than you. A container whose contents
  the game has not built yet is watched at 150 ms intervals initially, then 300 and 600 ms, and handled as
  soon as the contents exist, so quick-looting is covered too.
- **Vendors:** a vendor's stock is checked when the vendor loads or you talk to them
  (`SkinVendorStock`).
- **World:** weapons placed in the world by a plugin.

An inventory can be checked any number of times: the result is always the same (see
"Rolls never change").

Only the individual weapon is changed, never the shared weapon record. Weapons that
already have a skin, or whose paint slot is taken, are left alone. Legendary effects and
other attachments are untouched.

### How a paint is matched to a weapon

A paint fits a weapon when the weapon has the paint's attach point **and** carries every
one of the paint's "Target OMOD Keywords" (for example the hunting rifle's keyword). The
game does not keep those target keywords in memory in a readable form, so the plugin reads
them once at startup from the plugin files themselves (from whichever file wins each
record). A paint whose target keywords cannot be read, or that names a keyword that does
not exist, is not used.

Versions before 2.0 only compared attach points, which put paints on weapons they were
not made for (they showed in the mod list but changed nothing visible).

A paint that fits more than four weapons by keyword (some Creation Club paints ask only for the
generic "can take paints" keyword) is checked further: it is only used on weapons whose model
folder (for example `weapons\minigun`) appears among the material files the paint swaps. The
log lists these paints and which folders they kept. `AllowUniversalSkins=1` skips this check.

### Rolls never change

Whether a weapon gets a skin, and which one, is worked out from the save's seed, who holds
the weapon, which weapon it is and which mods it has. The same weapon always gets the same
answer, so reloading a save or re-entering an area never rerolls, and nothing is stored
per weapon. Changing your load order does not change the answers either.

Identical weapons in one inventory (same weapon, same mods) are a group with one fixed
roll per copy. A copy that already has a skin uses up a roll, so checking the inventory
again never adds skins beyond those rolls. Weapons the game keeps as one stack
("Pipe Pistol (2)") are rolled too: one weapon at a time is taken from the stack
(`SkinStackedWeapons`). This is not done while a container or barter menu is open; it
happens when the menu closes.

Respawned enemies and restocked vendors get new weapons under the same owner, and those
are rolled again. A vendor's restock day is part of the roll, so each restock gets new
answers. For a respawned enemy the roll depends only on the owner and the weapon, so the
same enemy with the same weapon gets the same answer each time.

One known exception: if the skinned copy of two identical weapons leaves an inventory
(for example you take it) and the inventory is checked again in a later session, the
copy left behind can receive the skin that roll gave. Within one session this does not
happen.

### Your own things are left alone

- Your inventory is never touched.
- Any actor or container you have put an item into is never touched again (companions you
  trade with, settlers you arm, your storage). This is tracked from 2.0 on and stored in
  the save.
- Containers you built are never touched.
- Your companions are never touched: any actor in a faction listed under `CompanionFactions`
  (default: the game's current-companion faction, which a recruited follower is in). They are
  remembered once seen, so they stay protected after you dismiss them. A companion you have
  not recruited yet is not covered until you recruit or trade with them.
- Weapons lying in the world that were dropped, not placed by a plugin, are never touched.

A companion or storage container that you filled *before* installing 2.0 is only known to
be yours once you put something into it again.

## Settings

`Data/F4SE/Plugins/REW_UniversalWeaponSkinRandomizer.ini`, read at game start.

| Key | Default | Meaning |
|---|---|---|
| `NormalSkinChance` | 25 | Chance (0-100) for an ordinary weapon. |
| `LegendarySkinChance` | 80 | Chance (0-100) for a weapon with a legendary effect. |
| `CosmeticOnly` | 1 | Only use OMODs that change nothing but the look: a material swap, plus at most a `dn_HasMaterial…` name keyword and a sale-value change. |
| `AllowUniversalSkins` | 0 | Use paints that fit many weapons on all of them, without the material check. |
| `SkinStackedWeapons` | 1 | Also give skins to weapons kept as one stack, one weapon at a time. |
| `SkinVendorStock` | 1 | Also give skins to vendor stock. Selling to a vendor then does not make the stock yours. |
| `CheckCellsOnAttach` | 1 | Check a cell's actors, containers and placed weapons when the cell attaches, before their models are built. |
| `SkinWeaponsWithOwnSwap` | 1 | Also give skins to weapons whose own record already swaps materials. |
| `SkipSkins`, `SkipWeapons` | empty | Paints or weapons never to use: `PluginFile\|FormID` (hex), comma separated. |
| `SkipPlugins` | empty | Plugin file names whose paints are never used, comma separated. |
| `RefreshHeldWeapons` | 1 | Take a held weapon off and on again after it gets a skin, so the skin shows. |
| `RefreshWorldWeapons` | 0 | Test setting: ask the game to rebuild a world weapon's model after it gets a skin. |
| `CompanionFactions` | `Fallout4.esm\|23C01` | Factions whose members are your companions. |
| `DebugHeldWeapons` | 0 | Log whether the model of a held weapon includes its skin. |
| `FrameBudgetUs` | 500 | Soft work budget per F4SE update in microseconds (100–5000). Active engine calls finish before yielding. |
| `VerboseLog` | 0 | Log every skin found, every inventory looked at, and more. |

Raising a chance later gives skins to more weapons; lowering it removes none.

## Log

`Documents/My Games/Fallout4/F4SE/REW_UniversalWeaponSkinRandomizer.log`

At startup it lists, per plugin, how many skins were found and how many weapon/skin pairs
they make (a paint normally fits one weapon, so the two numbers should be close). Paints
that fit no weapon or more than four are listed individually. During play each applied
skin is logged with the paint's plugin, the weapon, who holds it and what made the plugin
look. At every save one summary line says how often each trigger looked at something and
how many skins came of it.

The discovery line reports time spent reading files and matching skins separately.
The queue summary at save time includes peak backlog, probe count and longest batch
in microseconds. Warnings flush immediately. Routine logging flushes every three seconds
while the main loop is active and at save time.

## Save data

Stored in the F4SE co-save under the ID `UWSR`:

- `SEED`: the save's roll seed.
- `PTCH`: the actors and containers you have put items into.

The `WREF` record written by 1.x is ignored. Saves without this data get a new seed.
Removing the plugin leaves applied skins in place: they are ordinary weapon mods.

## Build

```powershell
cmake --preset vs2022-windows-vcpkg
cmake --build --preset vs2022-release
```

The GitHub Actions workflow uploads the DLL and INI. CommonLibF4RD is pinned to a fixed
revision in `CMakeLists.txt`.

## Notes

- Requires F4SE and Address Library for F4SE Plugins (Fallout 4 1.11.x).
- A weapon you sell to a vendor becomes vendor stock and can get a skin. Stock is replaced at
  the vendor's restock.
- Weapons lying in the world that were dropped (by anyone) are not rolled; they were rolled
  while they were in an inventory.
- A weapon lying in the world gets its skin when it loads. The log says for each one whether
  its model was already built at that moment. If such weapons do not show their skin, try
  `RefreshWorldWeapons=1` (not tested in-game).
- A weapon an NPC is already holding keeps the model it was built with, so after a skin is
  attached the plugin takes it off and puts it back on (`RefreshHeldWeapons=1`) once the
  actor has its 3D and is not in combat or a scene. If the weapon cannot be put back, it
  tries again and logs a warning. Set `RefreshHeldWeapons=0` if NPCs misbehave.
- A weapon replacer that swaps a vanilla gun's model makes that gun's vanilla paints
  invisible; the plugin cannot detect this.
- Compressed OMOD records cannot be read and their paints are not used (the log counts
  them).
- Test on a backup save.
