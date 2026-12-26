# Hunters that attack players

The gloomstalker, the mire lurker and the ridgeback stalker can attack a player who comes too close or is hurt. They do not track players across the map, and a warning always comes first. What a hit does is described in [Damage, injury and death](damage-and-death.md). The rules are in `HunterAttacks` (`src/luminumbra_common/world/HunterAttacks.h`).

All times are ticks at 30 per second. The numbers of a species are in an optional `attack` block of the species file. A species without the block never attacks a player. What holds for all species is in `HunterTuning`.

Whoever creates a world can turn this off with "Hunters attack players", next to "Players can hurt each other". It is on by default and is saved with the world. When it is off, hunters ignore players completely and give no warnings.

## The course of an attack

| Stage | What the hunter does | How it ends |
| --- | --- | --- |
| Calm | Hunts, drinks, rests as today | A player comes within notice range |
| Warn | Stands still, faces the player, lowers its head and growls | Attack, walk away, or Calm |
| Close in | Runs at the player at its hunting speed | In reach: Wind up. Too far or too long: Leave |
| Wind up | Stops, crouches, snarls. The direction is now fixed | One strike on the last tick |
| Recover | Stands open after the strike, hit or miss | Close in again, or Leave |
| Leave | Walks away and ignores all players for a while | Calm |

No strike can happen without a complete Warn stage against that same player and a complete Wind up before each strike.

**Notice.** Only an awake, grown, unhurt hunter in full simulation notices a player, within its notice range, with at most 3 m of height between them and no solid object in the way. Crouching halves the range and lying down quarters it. A sleeping hunter notices nobody.

**Never noticed.** Hunters ignore a player who is down, has not entered the world yet, has lost the connection while the body stays, or watches through the free camera. An attack in progress ends when the player goes down or leaves, starts watching, or loses the connection.

**Decision.** After the minimum warning the hunter adds up points each tick. It attacks at 1000.

| Reason | Points |
| --- | --- |
| Boldness | fixed for the species |
| Closeness | `close` × (1 − distance / notice range) |
| Injured player | `injured` × share of health that is missing |
| Hunger | `hungry` × hunger |
| Company | − `company` for each other standing player within 8 m of the target |

Hunger only shifts the distance: a fed hunter attacks too when a player comes very close. If the points are not reached within twice the minimum warning, the hunter leaves. A player who backs out of range ends the warning.

**Strike.** The strike goes in the direction fixed at the start of Wind up. It lands if the player is then in reach, within 45° of that direction, at most 1.2 m higher or lower, and nothing solid is between them. Stepping aside or back avoids it. A strike that lands calls `GameSession::StrikeAvatar` once, between the creature brains and the body step of the same tick. It always hits the body region, never the head or legs. A parry doubles the Recover stage.

**Several hunters.** At most two hunters are occupied with one player, and only one of them may close in or strike. The recovery after a strike counts as part of the attack. The other keeps warning. That one player is struck at most once in 45 ticks, whoever strikes. If two hunters could begin in the same tick, the one with more points does, then the one with the lower identity.

## Breaking off

- **Hurt.** Any hit that does damage makes it flee for 10 s, the existing rule for animals. It then leaves the player alone for its calm time. A hit without damage changes nothing. Below `min_health_ppm`, half its health for all three species, it does not attack until it has healed.
- **Escape.** It gives up when the player is farther away than the chase distance, or the chase time is over. `chase_ticks` counts from the first step towards the player until the hunter leaves, with all strikes in between.
- **Out of reach.** It looks one step ahead and does not enter water deeper than 0.5 m or climb a step higher than 0.7 m. If it moves less than 0.5 m in 45 ticks, it leaves. This covers water, cliffs, walls and a player who stands on something.
- **Death of the player.** It leaves at once. It does not eat the player or the dropped gear.
- **Fire.** A hearth that gives heat keeps hunters 10 m away. They do not warn, close in or strike if they or the player are within that distance. A strike already winding up is broken off. A fire that is out protects nobody.
- **After returning.** A player in the 10 safe seconds is ignored, and a hunter within 16 m walks away. This holds beside a cold fire too. When the time ends, or the player ends it early by striking, a hunter must still give a complete warning.

## Numbers

| Field | Gloomstalker | Mire lurker | Ridgeback stalker |
| --- | --- | --- | --- |
| Character | quick, looks for the weak | slow, strikes who steps on it | bold, defends its ground |
| `notice_mm` | 14,000 | 8,000 | 16,000 |
| `boldness` / `close` | 250 / 900 | 500 / 900 | 400 / 900 |
| `injured` / `hungry` / `company` | 700 / 300 / 350 | 300 / 200 / 200 | 400 / 300 / 250 |
| `warn_ticks` | 60 | 75 | 90 |
| `windup_ticks` / `recover_ticks` | 15 / 45 | 24 / 60 | 21 / 60 |
| `reach_mm`, centre to centre | 1,800 | 1,700 | 2,100 |
| `chase_ticks` / `chase_mm` | 240 / 20,000 | 120 / 8,000 | 360 / 30,000 |
| `calm_ticks` | 2,700 | 1,800 | 1,800 |
| `strike` | edge, 1,800 mm/s, 2,000 g | edge, 2,800 mm/s, 3,500 g | blunt, 4,200 mm/s, 3,000 g |
| Damage to an unprotected body | 18 of 100, flinch | 28 of 100, flinch | 29 of 100, stagger |

What the points mean, for a lone player who stands and does not crouch:

| Attacks from | Gloomstalker | Mire lurker | Ridgeback stalker |
| --- | --- | --- | --- |
| Player healthy, hunter fed | 2.3 m | 3.6 m | 5.3 m |
| Player healthy, hunter starving | 7.0 m | 5.3 m | 10.7 m |
| Player at 30 % health, hunter fed | 10.0 m | 5.4 m | 10.3 m |
| One healthy companion, hunter fed | never | 1.8 m | 0.9 m |

A hunter runs at about 4.5 m/s. A player walks at 3.6 m/s and sprints at 6 m/s, so sprinting gets away and walking does not. An unprotected healthy player who does nothing survives at least three strikes of any hunter.

## State, saving and joined worlds

- An optional component, `CreatureThreatComponent`, holds the stage, its start tick, the target's body key, the fixed direction, where the chase began and the tick until which the hunter is calm. It exists only outside Calm. A world without an encounter keeps its bytes and hashes.
- It is saved as an optional creature record, `Threat`, like `Wound`. Saves without it load unchanged. If the target is gone after loading, the hunter leaves.
- The time since a player was last struck comes from the records of the hunters, so the player needs no new field.
- Decisions use whole numbers, the body states of the previous step and hearths from the session, in order of creature identity. Nothing is random and nothing depends on the camera or on a client.
- A hunter that leaves full simulation goes to Leave. Distant hunters never attack. The record holds the last tick in which the hunter was seen, so a gap of any kind ends the attack and never leads to a strike.
- The world switch and the players in the free camera are saved in the session component `game.hunter_attacks`. It is empty in a world with the defaults.
- The cost follows the awake hunters near players. `HunterAttacks::considered()` counts them, and a test holds it at zero for 300 hunters that are too far away.
- The feature changes the simulation of every world with hunters, so it belongs to the rules revision of the damage rules, and the identity of the species data changes.

## What the player sees and hears

The engine plays only idle and walk for animals. Until the models have more, the client shows the stage with the joints it already moves. The hunter faces the player, its head goes down and its body gets lower, most of all in Wind up.

| Needed from the models | Length | Requirement |
| --- | --- | --- |
| Warn | loop, 1 to 2 s | feet stay in place, clearly different from idle at 15 m |
| Wind up | 15, 24 and 21 ticks | feet stay in place, ends ready to strike |
| Strike | 8 to 12 ticks | contact on the first tick, feet stay in place, reaches the distance above |
| Recover | loop or hold | visibly open |
| Hurt | about 10 ticks | can start from every other clip |
| Run | loop | for closing in and fleeing at 4.5 m/s |

The engine must then select a clip by stage and start it at the stage's tick. The stage is in `CreatureThreatComponent`.

Until there are real growls, a warning hunter gives the call of its species, `creature_<species>_call`, at once and at full strength. The surroundings also play that call at random. They leave it out while a hunter of that species warns, so that the warning is not taken for background.

| Needed sound, for each of the three species | Length | Requirement |
| --- | --- | --- |
| Growl for Warn | loop or 1 to 2 s with variants | used for nothing else, heard and located at 16 m |
| Snarl for Wind up | at most 0.5 s | clearly different from the growl, starts at once |
| Strike | at most 0.3 s | one for a hit and one for a miss |
| Giving up | about 1 s | tells the player that the danger is over |
