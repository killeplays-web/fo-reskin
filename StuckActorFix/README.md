# StuckActorFix

F4SE plugin, no `.esp` required. Fixes the vanilla bug where an NPC killed while
paralyzed (pulse/stun weapons, paralysis criticals) or frozen (cryo weapons, mines,
grenades) respawns after a cell reset lying on the ground: alive and hostile, but limp
and unresponsive.

## How it works

The broken NPC keeps a leftover **Paralysis** actor value (`000002F2`), and for cryo
sometimes a collapsed **AnimationMult** (`000002D2`). The usual console fix is to bring
paralysis back to 0 and then `disable` / `enable` the NPC.

One rule decides everything: **a value is stuck when it is set but no running effect on
the NPC accounts for it.**

- A stun or freeze that is really in progress is never touched, so the plugin cannot
  upset the game's own bookkeeping when that effect ends.
- NPCs that a mod keeps paralyzed with a spell or effect are left alone.
- Stuck values are removed exactly (the base value and each modifier). Nothing is
  counter-offset, so NPCs can still be stunned and frozen normally afterwards.

The rule is applied:

1. when an actor has finished dying (its corpse is cleaned);
2. when an actor's 3D loads. This is where a broken respawn shows up, and it also repairs
   NPCs that were already broken before installing. A repaired living NPC is
   disabled/enabled once to drop the limp state;
3. again 2, 6 and 15 seconds later, but only for actors that still had a paralysis or
   freeze effect attached, in case the value changes when that effect ends.

The player is never touched. NPCs in a scene are cleared but not disabled/enabled, and no
NPC is disabled/enabled more than once every two minutes.

No game code is hooked by default.

### Optional: Resurrect hook

`ResurrectHook=1` also checks an NPC the moment the game revives it. It replaces one entry
in the game's `Actor` function table. Before writing, the plugin checks that the table is
in `Fallout4.exe`'s read-only data, is not the player's, and that the entry still points
into `Fallout4.exe`'s code; otherwise it does nothing and logs why. It cannot check the
entry's position (slot `0xCC`), which comes from CommonLibF4RD's headers. A wrong position
could crash, so this is off by default and meant for testing.

Works alongside Community Fixes Merged / CryoFix, which fix the cryo freeze script
itself; this plugin also covers stun/paralysis and repairs NPCs that are already broken.

## Install

Copy `StuckActorFix.dll` and `StuckActorFix.ini` to `Data/F4SE/Plugins/`.
Requires F4SE and Address Library for F4SE Plugins (Fallout 4 1.11.x).

## Settings (`StuckActorFix.ini`)

| Key | Default | Meaning |
|---|---|---|
| `CleanCorpses` | 1 | Clear stuck values from actors that have finished dying. |
| `RepairLivingActors` | 1 | Repair living NPCs that load in stuck. |
| `FixAnimationMult` | 1 | Also restore a frozen-solid animation speed. |
| `ResetRepairedActors` | 1 | Disable/enable a repaired living NPC (not in a scene, at most once per two minutes). |
| `ResurrectHook` | 0 | Also check NPCs as the game revives them (see above). |
| `VerboseLog` | 0 | Log every corpse cleaned and every NPC left alone. |

## Log

`Documents/My Games/Fallout4/F4SE/StuckActorFix.log` lists every repaired NPC with its
values before and after, and totals at each save.

## Known limits

- An NPC that a mod paralyzes by setting the value directly from a script (no spell or
  effect) looks stuck and is released. Set `RepairLivingActors=0` if that happens.
- Not tested in-game yet. How the game leaves the value behind is inferred from player
  reports; the log shows what is actually found.

## Changes

- 1.3.0 batches duplicate load events, prioritizes death and revival checks and
  schedules delayed checks on the main thread. Up to 64 references are handled
  per F4SE update with a soft 250 microsecond budget. Build from the full checkout
  so the shared headers are available.
- 1.2.1: a paralysis value below zero is no longer treated as stuck. 1.2.0 "repaired" and
  disabled/enabled two creatures from a mod that carried -1, which does not paralyze.
- 1.2.0: a value is only cleared when no running effect accounts for it (1.1.0 could clear
  a value that a running effect still held, leaving it off by one when the effect ended).
  Load repair is on again, now using that rule. Later re-checks while an effect is
  attached. Reset cooldown. The Resurrect hook is off by default and only queues a check.
- 1.1.0: Resurrect hook.
- 1.0.0: first version.
