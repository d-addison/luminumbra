# Hearth, spit, pot and food {#hearth-cooking}

This page is the contract for the things around a fire: what the hearth, the spit and the
pot are, how they are used, what they sound like and show, and how food changes on them. It
says what exists today (stand-ins) and what a final model or recording must provide. It is
the page a producer reads before making the pictures and models; the rules live in code and
data named below, and a tool or a test checks them, not this text.

## Parts

| Thing | Rules and data | Stand-in today (`app/HearthDraws.cpp`) | A final model provides |
| --- | --- | --- | --- |
| Hearth | `world/Hearths.h`, `systems/FuelBedSystem.h`; one record of `engine.hearth` | Ring of eleven stones, an ash bed that glows by ember strength, one log per fuel slot, a pile of up to eight logs beside it | Stone ring and ash bed whose glow follows `FuelBedReadings`; log slots at the four fuel slot positions; a pile place |
| Spit | Holder `spit` in `data/common/items/cooking.json`, place 1 | Two stakes and a bar over the flames, drawn while the spit or the pot holds food; the food hangs from the bar | Two stakes and a bar, one hanging point for one item |
| Embers | Holder `embers`, place 2 | No shape; food lies on the ash bed | A flat place on the bed for two items |
| Pot | Holder `pot`, place 3 | Open pot hanging from the bar; the items show over its rim | A pot with a rim, a hanging point and room to show up to four items |
| Food | `data/common/items/items.json` and the `cooking.json` recipes | One short log shape per item, coloured raw, done or burnt | One model per item and per stage (raw, dish, burnt), each with its pack picture |

Stand-in names in a draw snapshot: `ring`, `ash`, `slot_N`, `pile_N`, `rig_stake_0/1`,
`rig_bar`, `cook_<place>_<n>`, `cook_2_pot`. A kit replaces these by node name.

A new thing that can hold food is a new holder in `cooking.json`, not new code: a holder
names its slots (1 to 4) and whether it needs flames or also cooks on embers. A new dish is
a recipe: its inputs (sorted item types), the holder, the dish, what it burns to and the
heat that cooks and burns it. Food, dishes and what burns are items in `items.json`.
`CookingTable::parse` refuses a recipe that cannot work and the whole table is part of the
item catalogue digest, so a host and its visitors cook alike.

## Controls

The hearth is used with the use key and a second key, by the hearth within 2 m of the feet
(`app/HearthUse.h`). The prompt is made from a trial of the same rules that the command runs
on, so it cannot offer what the simulation would refuse.

| Hands | Use key | Held use key (2 s) | Second key |
| --- | --- | --- | --- |
| Empty | Add a log from the pile | Light the fire | Collect a finished dish; if there is none, put out a burning fire; if not, take a log back |
| A log | Lay that log on the bed; its dryness stays as it was | Light the fire | As above, except a dish |
| Food that a place takes | Put it where the rules choose first (spit, embers, pot) | Light the fire | Put it where the most food can go together |

Each offer is shown in the prompt only when the trial of the rules accepts it.

Food that the fire does not take, or that has gone off, is not offered; the prompt says why.
Nothing is lost on a refusal: the item stays in the hand, the dish is in the world before
the fire lets it go, and a full hand means the dish is put on the ground.

## What happens to food

- Heat is counted in heat units, 30 000 per second under a full flame. A flame gives 1000
  per tick; embers give the table's `ember_heat_milli` and cook only on a holder that takes
  embers.
- A place cooks the items that lie on it as one dish. Raw until the recipe's `cook_units`,
  done until `cook_units + burn_units`, burnt after.
- Changing what lies on a place starts its heat again. Taking back raw food gives the same
  food with its age.
- A dish is a new item at the moment it is taken, so cooked food starts fresh and spoils
  later than raw food (`items.json`). This is by design: cooking is a change of item, not a
  repair of the old one.
- Rain weakens the fire and heavy rain puts it out within the rules of `FuelBedRules`; the
  food only has the heat of the fire that is left, and none once it is out.
- Fire spread beyond the hearth is unchanged; the hearth only holds its own bed.

## Sounds

| Moment | Event | Today |
| --- | --- | --- |
| Live fire, by strength | `fire_burn` / `fire` through `HearthFires` | Exists |
| Rain hissing on a fire | Fire sound with rain input | Exists |
| Food laid on, taken off, dish set down | Item put and take sounds of the item (`items.json` sound class) | Uses the item's own sound |
| Food cooking (sizzle), the pot simmering | Not authored | Open: needs recordings and two events |
| Eating | Not authored for cooked food | Open |

## Effects

Flames, sparks, smoke and steam are `data/common/particles/fire_*.json`, driven by the fire
state, and the nearest eligible fire casts moving shadows
(`docs/campfire-shadow-design.md`). No effect is added for cooking in this change: steam from a
pot and fat spitting on the flames are open work that needs an owner decision on the look.

## Where the first hearths come from

A world that a player starts by hand gets one or two hearths on dry bank within reach of
open water, laid once after the world is open by `LayHearthSites`. The sites come from the
terrain and `data/common/game/hearth_sites.json`; both are plain integer rules that are
refused when unknown or out of range. It is not world creation, so the world hash and the
rule that new worlds have no fire stand. Worlds made by scripted runs, benchmarks and the
dedicated server get none; their hearths come from the `hearth.place` command.
