# Build status

## Version 1.1.1 CommonLibF4RD API correction

The previous source included `RE/T/TESCellAttachDetachEvent.h` and attempted to subscribe to a `TESCellAttachDetachEvent` carrying a reference pointer. That header/type is not present in the pinned `Zzyxz/CommonLibF4RD` checkout. Its supported event API is declared in `RE/Bethesda/Events.h`.

This revision:

- includes `RE/Bethesda/Events.h`;
- subscribes to `RE::TESObjectLoadedEvent::GetEventSource()`;
- resolves loaded reference IDs through `RE::TESForm::GetFormByID<RE::TESObjectREFR>()`;
- removes the unsupported `TESObjectREFR::IsDisabled()` call (deleted references are still filtered);
- tracks processed world reference IDs so a missed roll is not rerolled on every later cell reload;
- retains the existing per-instance inventory path and the 25% / 80% INI defaults.

## Independent probabilities

- `NormalSkinChance=25`
- `LegendarySkinChance=80`

Legendary status is identified from the weapon instance's `ap_Legendary` attachment slot. Values are clamped to 0-100.

## Validation status

- Compared the event class, event source, loaded-reference form lookup, and `AttachModToReference` declarations against the actual `Zzyxz/CommonLibF4RD` headers.
- Source scan: no remaining `TESCellAttachDetachEvent` or `RE/T/` include references.
- ZIP integrity: checked when packaged.
- Windows MSVC build: not run in this environment. This revision is a targeted fix for the reported missing-header error; subsequent API/compiler errors may still appear.
- In-game test: not run. Verify successful applications in `REW_UniversalWeaponSkinRandomizer.log` after installing the rebuilt DLL.


## Version 1.2.0: persistent world-reference attempt history

- Registered F4SE serialization callbacks using the CommonLibF4RD `SerializationInterface`.
- Stable plugin serialization UID: `UWSR`; record type `WREF`, format version 1.
- Saves the processed world weapon reference FormIDs and restores them through `ResolveFormID`.
- Save load replaces the in-memory history; revert/new-game clears it.
- World-reference claiming is protected by a mutex so save snapshots cannot race with event insertion.
- Failed probability rolls and already-skinned/slot-blocked references remain processed after save/load.
- This is a source change only. Windows MSVC compilation and in-game save/reload validation are still required.


## Version 1.2.1: serialization registration constness fix

The first 1.2.0 Windows build reached `SkinRandomizer.cpp` and failed at `SetUniqueID` with MSVC C2662. CommonLibF4RD returns a `const F4SE::SerializationInterface*` from `GetSerializationInterface()`, but its `SetUniqueID` wrapper is not declared `const`. The code now applies a narrowly scoped `const_cast` only for this registration call. `SetUniqueID` forwards to F4SE's registration function and does not mutate the wrapper object. Save/load/revert callback registration continues through the original const pointer.

- Version bumped to 1.2.1 in CMake and F4SE plugin metadata.
- Source-level check: the C2662 call site now uses a non-const wrapper pointer.
- ZIP integrity: to be checked after packaging.
- Windows MSVC build: not run in this environment; subsequent compiler diagnostics remain possible.
- In-game serialization test: not run.


## Version 1.2.2: crash fix and hardening

- **Crash fix:** `BGSInventoryList::BuildFromContainer` was hooked with `Trampoline::write_branch<5>()` at a function entry. That API returns the branch destination encoded at the patch site (valid only for an existing CALL/JMP), not a callable copy of the overwritten prologue, so the stored "original" pointer was invalid and the first inventory build crashed. The hook now uses MinHook (vcpkg `minhook`), which relocates the real prologue; the gateway is published before the detour is enabled.
- The hook is a no-op until `OnGameDataReady` has finished initialising.
- RNG and the unmatched-weapon log set are now mutex-protected (inventory builds and object-load events can run on different threads).
- INI: negative chances (`-5`) now clamp to 0 instead of wrapping to 100; UTF-8 BOM is ignored.
- vcpkg manifest version synchronised and `minhook` added.
- Not compiled or tested in-game here (no Windows toolchain/network available). Build with the GitHub workflow and test on a backup save.

### 1.2.2 field log review

The supplied log shows the MinHook inventory hook installing and the game running without a crash; world-reference rolls, "already skinned" detection and serialization all ran. The `failed to get next record info` warning on the first load is CommonLib reporting that the save has no UWSR record yet; it is expected. No inventory-pass lines appeared in that short session, so a diagnostic line now logs when `BuildFromContainer` is first called (and at 100/1000 calls) to confirm the inventory path fires.


## Version 1.2.3: inventory-path diagnostics

- Logs (first 3 of each) why an inventory list was skipped: owner not yet assigned, player-owned, or no eligible weapon stack.
- `g_initialized` is now atomic; removed the unused `AllocTrampoline` call (hooks use MinHook).
- Not compiled or tested in-game here; build with the GitHub workflow.


## Version 1.3.0: inventory path rework, attach-point fixes

- **Removed the `BGSInventoryList::BuildFromContainer` hook and MinHook.** The hook ran before the list had an owner, so inventories were skipped. Actor and container inventories are now handled from `TESObjectLoadedEvent` (non-player actors and containers) and `TESActivateEvent` (containers that build their inventory when opened). Decisions are made under the list's read lock; writes go through `BGSInventoryList::FindAndWriteStackDataForItem` and are verified by re-reading the stack.
- **Slot and legendary detection no longer use `ObjectIndexData::index`.** That byte is the engine's attach index (normally 0), not the weapon's attach-parent position. Occupancy and legendary status are now decided by looking up each attached OMOD and comparing its attach-point keyword.
- **Skins are attached with attach index 0**, as Papyrus `AttachMod` / `AttachModToInventoryItem` do, instead of the attach-parent position.
- **New `CosmeticOnly` INI setting (default 1):** only OMODs whose properties are all material swaps and that include no other mods are candidates. Rejections are counted in the log. The legendary attach point is never used as a skin slot.
- F4SE version data now declares Address Library (1.11.137) address independence instead of signature scanning.
- INI parsing strips Windows `\r` line endings.
- The `UWSR`/`WREF` save record is unchanged; existing saves load as before.
- Not compiled or tested in-game here; build with the GitHub workflow and test on a backup save.


## Version 1.3.1: save-load timing, diagnostics

- **Fix:** while a save loads, object-loaded events fire before F4SE restores this plugin's save record, so world weapons the save had already marked as processed were rolled again (seen in the 1.3.0 field log: reference 0303D767 was rerolled). Events between `kPreLoadGame` and `kPostLoadGame` are now queued and processed after the save record is restored.
- Logs each OMOD rejected by `CosmeticOnly` with its plugin file and property targets/ops, a per-plugin summary of skin sources, and the plugin file of every applied skin.
- Not tested in-game here.


## Version 1.3.2: skin-to-weapon matching

- **Fix:** paints were matched to weapons they were not made for (a field report saw a skin listed on a laser rifle with no visual change). An OMOD's target keywords (MNAM, e.g. `ma_LeverGun` + a shared "has skins" keyword) are Mod Association keywords (KYWD type 5), but CommonLibF4RD declares that array as `kInstantiationFilter` (type 4), so the code resolved the indices in the wrong keyword table. At startup the plugin now checks which table holds the vanilla `ma_` keywords, resolves target keywords there, and logs the choice. A weapon must still carry every target keyword.
- Logs every skin OMOD with its plugin, attach point, resolved target keywords and how many weapons it matches. A weapon-specific paint should match one or a few weapons.
- 1.3.1's CI failure was a vcpkg download error for `fmt`, not a compile error.
- Not tested in-game here.


## Version 2.0.0: correct matching, stable rolls, your own things left alone

- **Correction to 1.3.2.** The 1.3.2 note above is wrong. The keyword list this plugin
  read (`filterKeywords`) is the OMOD's *Filter Keywords* (FNAM), which paints leave
  empty. The weapon keywords are the *Target OMOD Keywords* (MNAM), which CommonLibF4RD
  does not expose. So every version up to 1.3.2 matched by attach point only: in the 100%
  field log, all 23 applied paints stayed inside their attach-point group regardless of
  weapon. Changing the keyword table in 1.3.2 could not fix that.
- **Fix:** target keywords are read at startup from the plugin files (MNAM of each OMOD
  record, from the file that wins the record, with form IDs mapped through that file's
  master list). A weapon must carry all of them. Paints without readable target keywords
  are not used.
- **Deterministic rolls** from a per-save seed, the holder, the weapon and its mods, using
  load-order-independent IDs. Reloading no longer rerolls inventories, and the list of
  processed world references is gone (the old `WREF` record is ignored).
- **Your own things:** actors and containers you put an item into are remembered in the
  save and never rolled; containers you built and dropped world weapons are skipped.
- All work now runs on F4SE's main-thread task queue instead of inside engine event
  callbacks.
- CommonLibF4RD is pinned to commit b092bcc.
- Not tested in-game. The startup log shows how many weapons each paint fits.


## Version 3.0.0: inventories are checked whenever they change, without adding extra skins

- **Checked once per session only (fixed).** 2.0.x looked at an inventory once and then
  skipped it unless the game replaced its inventory list, so weapons that arrived later
  (death items, items added by scripts, things an NPC picked up) were never rolled. Now an
  inventory is checked when its owner loads, when it is activated, when its owner dies and
  whenever a weapon that has skins is added to it by something other than the player.
- **Identical weapons gained skins after a reload (fixed).** A skinned copy dropped out of
  the count, so the next identical copy took over its roll. Identical weapons are now a
  group with one fixed roll per copy, and copies that already have a skin use rolls up. A
  skin handed out by this plugin is no longer part of a weapon's identity, so the weapon is
  the same weapon before and after. Rolls of weapons without a skin are unchanged from
  2.0.x, so existing saves keep their answers.
- **Stacked weapons were skipped (fixed).** The game's own inventory write splits one weapon
  off a stack (`shouldSplitStacks`, on by default in the engine's write functor). The plugin
  now uses that, one weapon per pass, re-reading the inventory after each split, and not
  while a container or barter menu is open. The log warns if the game changes a whole stack
  instead. `SkinStackedWeapons=0` turns this off.
- A skin counts as applied when the number of copies carrying it went up, instead of
  checking one stack position.
- **World weapons:** the log says whether the model was already built when the skin was
  attached. `RefreshWorldWeapons=1` (off by default, untested) then calls the game's
  `UpdateReference3D`.
- **Less work per event:** events only add a reference to a list; one task per frame works
  through it, and several events for the same reference are handled once.
- **Not done:** checking NPCs when their cell attaches, before the model is built.
  CommonLibF4RD at the pinned commit does not expose that event, so held weapons still
  rely on `RefreshHeldWeapons`.
- Not tested in-game.


## Version 3.1.0: every weapon that can be found gets its roll

- **Containers nobody has looked into (quick loot).** An owner without an inventory is put
  on a watch list. A timer (every 150 ms) checks the list on the main thread and handles the
  owner as soon as the game has built the inventory, then twice more shortly after. Only
  the inventory pointer is read; no new game function is called.
- **Vendor stock.** The stock container is found through the vendor's faction when the
  vendor loads or is activated, and from all vendor factions at startup. Selling to a
  vendor no longer marks that container as yours. `SkinVendorStock=0` restores the old
  behaviour.
- **Cells are checked when they attach** (`CellAttachDetachEvent`, pre- and post-attach), so
  actors, containers and placed weapons are usually handled before their models are built.
  3.0.0's notes said the library does not expose this event; it does, under this name.
  `CheckCellsOnAttach=0` turns it off. Whether the check always comes before the model is
  not confirmed: `DebugHeldWeapons=1` shows it per actor.
- **Respawns and restocks in the same session** were skipped by 3.0.0's session memory. A
  group is now decided again when it has the same size but fewer skins.
- The limit of 32 rolled copies per pile is gone (1024 remains as a guard against damaged
  data); a large pile is continued on the next frame.
- Weapons whose own record swaps materials are no longer left out (`SkinWeaponsWithOwnSwap`).
- **Considered and rejected:** a saved count of skins handed out per group. It would have
  stopped respawned enemies and restocked vendors from ever getting skins again.
- Not tested in-game.


## Version 3.2.0: log summary, fresh vendor rolls, skip lists

- Every applied skin is logged with what made the plugin look (cell attached, model
  loaded, activated, weapon added, death, watched, vendor, menu closed, save loaded), and
  with the owner's base form. A summary line with looks and skins per trigger is written
  at every save.
- A vendor's last restock day (from its faction) is part of the roll for its stock.
- `SkipSkins`, `SkipWeapons` and `SkipPlugins` leave paints, weapons or whole plugins out.
- World weapons: the 3.1.0 field log shows one placed weapon getting the same skin twice
  in one session, with its model already built both times. The log now says whether the
  weapon carries the skin right after attaching, and whether the same reference was
  skinned before in the session.
- Field log 3.1.0 (17 minutes): no crash with the cell-attach listener and 152 vendor
  containers; 8 skins applied. `DebugHeldWeapons` was off, so held weapons are still
  unconfirmed.


## Version 3.2.2: null mod-list crash fix, rolls in the log summary

- **Crash fix (from the killeplays-web/psychic-train 3.2.1 changes):** an ObjectInstance extra
  on an inventory stack can have a null mod list; `BGSObjectInstanceExtra::GetIndexData()`
  (`values->GetBuffer(0)`) then reads address 0. All five reads of an extra's mods go through
  `SafeIndexData()`, which treats a null list as "no mods" and logs a one-time warning. Differs
  from 3.2.1 in using the public `values` member instead of a raw offset.
- The 3.2.1 field log (about 1 hour) shows the warning once, right after the save loaded, and
  no crash.
- The save summary now includes how many weapons were rolled and how many won, so the share
  can be compared with the chance in the INI, and is only written when it changed.
- Not tested in-game.


## Version 3.2.3: no skins on weapons whose parts are not built yet

- **Bug:** weapons from leveled lists (Lever-Action, Radium Rifle and others) could end up with
  no barrel, grip or receiver: invisible parts, empty slots at the workbench. With
  `CheckCellsOnAttach=1` the plugin looks at a cell's actors, containers and placed weapons
  before their models are built. At that point such a weapon may have no mod list yet (or a
  null one, the 3.2.2 warning); the game applies the weapon's default template when it first
  needs the instance. Attaching the skin first created a mod list holding only the skin, so
  the template was never applied.
- **Fix:** `InspectAttachedMods()` counts the weapon's parts (enabled mods that are neither a
  skin nor the legendary effect). A weapon with no parts is left alone, in both the world-weapon
  path (`ChooseSkin`) and the inventory planner; a later trigger (model loaded, activated,
  added) looks again once the parts exist. Logged once per session.
- Weapons already left without parts stay that way; attaching parts at a workbench repairs them.
- Not compiled or tested in-game here.

## Version 3.2.4: more paints count as cosmetic

With `CosmeticOnly=1`, a paint used to be turned away if it had any property besides its
material swap. Many real paints also carry two harmless extras:

- a small sale-value change (property 0x1D), e.g. Gunmetal's Gold/Brass/Polished finishes and
  the Service Rifle stickers;
- an added `dn_HasMaterial…` keyword, which only lets the naming rules put "Gold", "Stained",
  "Military" and so on in the weapon's name (the vanilla bat stains, Nuka-World Handmade
  paints, Chinese grenade launcher and Service Rifle paints).

These now count as cosmetic. Anything else still disqualifies an OMOD: included mods, damage,
weight, ammo, projectiles, enchantments, and any other keyword (FeaturedItem,
UnscrappableObject, HasLegendary_…, animation keywords). On the reference load order this
adds about 81 paints. The 80 3DScopes reticles that target `ma_LaserMusket_Muzzle` are scope
reticles, not paints, and stay unused.

## Version 3.2.5: partless weapons are described in the log

Every weapon found without parts (its default template not applied) is now logged once per
holder (first 60): the weapon and its plugin, the reference / actor / container holding it, that
holder's base object and cell with their plugins, and whether the weapon has no mod list yet
(normal before the game builds it) or a mod list that holds no parts (already broken before REW
saw it). When one of those weapons is later found with its parts built, that is logged too. This
tells apart weapons the game builds later from weapons a plugin or another mod placed broken.

## Version 3.3.3 and StuckActorFix 1.3.0

- Includes the 3.2.5 partless checks. Discovery indexes target keywords and caches ordered
  matches before the per-paint material filter. The diagnostic set tracks at most 60 pairs.
- Both DLLs use the F4SE v2 recurring task callback (F4SE 0.7.9). They coalesce pending
  references, prioritize interaction events, and retire timers on save changes.
- The randomizer uses a 500 microsecond soft budget and up to 96 queued references and
  64 due inventory probes per update. StuckActorFix uses 250 microseconds and 64 references.
  An individual game operation can exceed the budget.
- CI runs portable C++20 tests for matching order, stack accounting, queue promotion and
  timer cancellation. In-game checks still needed for quick-loot timing, huge stacks,
  held models, save transitions and NPC recovery.
