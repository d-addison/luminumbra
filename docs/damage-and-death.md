# Damage, injury and death

Hits hurt animals and players for real. This page says which rules decide that, where the state lives and what each part reuses. Status: approved design, being built.

## Rules that hold everywhere

- Every world of a session computes the same result from the same tick. Nothing is decided by a client, and every number is a whole number.
- Health runs from 0 to 1,000,000. One point of `BodyImpact::damage` takes 10,000, so 100 points empty a person.
- `BodyEffects::Evaluate` stays the only place that turns a contact into damage. It already weighs speed, mass, body region, guard and protection.
- One hit counts once. A swing that meets an animal ends there, a swing that meets a person is recorded in its hit list, and a thrown item loses its flight on the first body it meets, by the distance it flew. Only an exact tie goes by the lower number.
- Resolve hand strikes by time of contact, with ties in the simulation's fixed contact order. Tied swings can interrupt each other. Then resolve animal strikes in creature number order, regardless of reporting order.
- Each block spends guard immediately. The blow that breaks a guard is blocked. Every later blow that reaches the body gets through, including another blow in the same tick.
- Hunter attacks validate contact direction, region, and shared force limits against the final pose (`CreatureAttackParams`), and hunters persist their own strike wait through `HunterAttacks::StrikeWaitCodec`.
- Cold, wet and hunger slow a player and slow healing. They never take health.

## Animals

An animal that was never hurt carries no new state. The first hit adds a `CreatureWoundComponent`: health left, the place the hit came from and the tick of the last hit. How long the animal flees and how far it has healed follow from that tick, so a distant animal needs no step of its own.

| Step | What happens |
| --- | --- |
| Hit | Health falls by the damage. The herd alarm rises as it does today. |
| Hurt | The animal flees for 10 s, predators too: from the attacker, or from the thrower of an item. If the thrower is unknown, it flees from the point of contact. Today a struck animal picks Flee but has no direction unless a predator is near. An animal that can fly may take off, because the flight step already starts on Flee. |
| Recovery | After 30 s without a hit, health returns in about 5 min. At full health the component goes away. |
| Death | `MortalComponent.dead` and `CreatureComponent.eaten`, exactly as in the lifespan step. The carcass, scavengers, decay and population counts follow from that. |

Health comes from an optional `health` number in the species file, scaled by the size gene. A species without one has 100 points. The component stays on the entity when a region becomes coarse or active again, and `CreaturePersistence` saves it as an optional record.

Thrown items test the path of each tick against the same animal volumes that a swing uses.

The three hunters (`gloomstalker`, `mire_lurker`, `ridgeback_stalker`) may also attack players. This work supplies the strike: an animal that hits an avatar body goes through `BodyEffects::Evaluate` like any other contact, so guard, protection, region and reaction count. When a hunter attacks is described in [Hunters that attack players](hunter-attacks.md).

## Players

A session module, `BodyHealthModule`, follows `BodyNeedsModule`: one record for each avatar body, saved, hashed, checkpointed and replicated through its component codec.

| Record field | Meaning |
| --- | --- |
| `health` | 0 to 1,000,000 |
| `leg_ticks` | time left on a leg injury |
| `down_ticks` | time until a dead player returns, 0 while alive |
| `safe_ticks` | time left in which nothing hurts a returned player |
| `start_mm` | where the body first had ground under its feet in this world |
| last fire | the hearth the player last rested at: its id and its position |
| rest | the hearth at which the player rests now, and for how long |
| `gear` | whether the gear of this death still has to be settled |
| `suspended`, `pushed` | the body waits for its owner; a push that may not hurt is still going on |
| `death_cost` | the choice of this player |

**Injury.** A leg injury walks at 70 % speed, and health below 30 % walks at 85 %. The worst of needs and health decides, through the existing `BodyCondition`. A guest's forecast must use the same condition as the step. The body profile and its authority hash do not change.

**Recovery.** After 10 s without a hit, health returns in about 10 min. Rest near a fire doubles the rate. Low food, warmth or dryness slows it to a quarter, never to zero.

**Death.** The body lies down for 8 s and ignores all input. `BodyCondition` gains a `down` flag for this, so a guest predicts it too. Then the player returns.

Death or suspension ends a swing or charged throw, releases any carried prop and closes a container when no active player remains at it. The body ignores movement and turning until the player can act again. A queued interaction also requires an active player when it runs.

**What death costs.** Each player chooses, and the choice is saved with the player:

1. *Drop your gear* (default). The pack goes into one `dropped_pack` at the body through `BodyPacks::PutDown`. What the hands and arms hold falls beside it.
2. *Keep your gear.*
3. *Lose your gear.* The pack and the held item are gone.

Gear is never lost by accident. Dropping waits, while the body is down, until the body rests on ground and is not under water. Hand transfers use `TransferHeldItem` so a refused ground or pack destination leaves the grip intact rather than dropping the item. When a player leaves the world, `ChangeBodyOwners` releases their grip atomically to `SessionActions::Depart`, which places items into the pack (for suspended or epoch-0 departures), onto the ground, or into the persisted `SessionActions::m_waiting` queue (`RetryDrops`) when the ground is full; unplaced packs wait in `BodyPacks::m_pending` (`RetryPlacement`). If a dead `Lose` player leaves before gear settles, `BodyHealthModule::Leave` pays the death cost once, destroys the departing grip and slots, empties the pack, and `Forget`s the record so no later player inherits it. Gear is settled once for each death, and a saved world remembers whether that has happened.

**Return.** The body keeps its key and control epoch; input given while it was down is discarded and held movement clears. The place is the first free one in a fixed ring beside the last campfire the player rested at. A fire that is out still counts. If that fire is gone, no place beside it is free, or the player never rested at one, the search uses the start place and the ring around it. No place lies in the burning area of a fire (within 1.5 m horizontally and 2.5 m vertically). Terrain height and collision are sampled from the simulation, as for a joining player, so all worlds agree without the ground being loaded for drawing. A place counts as free if the body fits outside terrain, has ground under it, touches no other body and is not in deep water. If none is free, the player stays down and the search repeats each second. A returned player has full health, no injury, at least half of each need, and 10 s in which nothing hurts them: no player, no animal and no fall. A strike or thrown hit of their own ends that time early.

**Resting at a campfire.** A player rests at a hearth after standing still for 5 s within its warm reach of 3 m, while it gives heat and no wall is between them. The nearest such hearth becomes the last fire, and moving to a different hearth resets the count.

**Leaving while dead.** While a player is suspended their record waits in place: they do not heal, count down, settle gear, or return, and cannot be struck. When they depart for good, `Leave` settles any pending `Lose` cost once and `Forget` removes the record so a later player who reuses the body number never inherits wounds, needs, or packs.

## Rules

Each is one named constant or world rule.

| Rule | Default |
| --- | --- |
| Players hurt each other | on; whoever creates the world can turn it off, and it is saved (`health.players_hurt`) |
| Hunters attack players | on; whoever creates the world can turn it off, and it is saved (`hunters.attack_players`) |
| Thrown items hurt animals | on |
| Animals attack players | the three hunters can |
| Return place | beside the last campfire the player rested at, else the start place |
| Death cost | drop, keep or lose; each player chooses, drop is the default |
| Hard falls hurt | on: from 8 m/s, where a landing already knocks a player down, to deadly at 18 m/s (about 16 m) |

In a default world, other players, hunters and hard falls can hurt a player. Turning off the first rule leaves hunters and falls.

A fall counts only if the body was stepped in that tick. A body that is held in place keeps its last state, and the speed it lost there is not a landing.

## Feedback

- The needs panel gets a health bar with the same rule as the others: labelled, and shown only while low or changing. A dead player sees what happened and when they return.
- A struck player already shows the flinch, stagger and knockdown reactions of `MeleeClock`. A dead one lies prone.
- Sounds use the existing impact and animal voice events.
- The death choice, "When you die", is on the Controls page of the settings. The choice is a user setting, sent to each world the player enters.
- "Players can hurt each other" is with the other rules on the page that creates a world.

## Changes to formats

- New component `game.body_health`, version 1.
- New optional creature record for wounds. Saves without it load unchanged.
- One new `SessionAction` kind for the death choice, and one new result for a dead player's action. The action keeps its size.
