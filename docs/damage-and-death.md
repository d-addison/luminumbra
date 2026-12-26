# Damage, injury and death

Hits hurt animals and players for real. This page says which rules decide that, where the state lives and what each part reuses. Status: design, being built.

## Rules that hold everywhere

- Every world of a session computes the same result from the same tick. Nothing is decided by a client, and every number is a whole number.
- Health runs from 0 to 1,000,000. One point of `BodyImpact::damage` takes 10,000, so 100 points empty a person.
- `BodyEffects::Evaluate` stays the only place that turns a contact into damage. It already weighs speed, mass, body region, guard and protection.
- One hit counts once. A swing that meets an animal ends there, a swing that meets a person is recorded in its hit list, and a thrown item loses its flight on the first body it meets.
- Cold, wet and hunger slow a player and slow healing. They never take health.

## Animals

An animal that was never hurt carries no new state. The first hit adds a `CreatureWoundComponent`: health left, the place the hit came from, how long the animal keeps fleeing, and the tick of the last hit.

| Step | What happens |
| --- | --- |
| Hit | Health falls by the damage. The herd alarm rises as it does today. |
| Hurt | The animal flees from the place of the hit for 10 s, predators too. Today a struck animal picks Flee but has no direction unless a predator is near. An animal that can fly may take off, because the flight step already starts on Flee. |
| Recovery | After 30 s without a hit, health returns in about 5 min. At full health the component goes away. |
| Death | `MortalComponent.dead` and `CreatureComponent.eaten`, exactly as in the lifespan step. The carcass, scavengers, decay and population counts follow from that. |

Health comes from an optional `health` number in the species file, scaled by the size gene. A species without one has 100 points. The component stays on the entity when a region becomes coarse or active again, and `CreaturePersistence` saves it as an optional record.

Thrown items test the path of each tick against the same animal volumes that a swing uses.

No animal attacks a player. The predators that exist (`gloomstalker`, `mire_lurker`, `ridgeback_stalker`) only hunt other animals.

## Players

A session module, `BodyHealthModule`, follows `BodyNeedsModule`: one record for each avatar body, saved, hashed, checkpointed and replicated through its component codec.

| Record field | Meaning |
| --- | --- |
| `health` | 0 to 1,000,000 |
| `leg_ticks` | time left on a leg injury |
| `down_ticks` | time until a dead player returns, 0 while alive |
| `safe_ticks` | time left in which nothing hurts a returned player |
| `start_mm` | where the body first stood in this world |
| `death_cost` | the choice of this player |

**Injury.** A leg injury walks at 70 % speed, and health below 30 % walks at 85 %. The worst of needs and health decides, through the existing `BodyCondition`, so prediction already covers it. The body profile and its authority hash do not change.

**Recovery.** After 10 s without a hit, health returns in about 10 min. Rest near a fire doubles the rate. Low food, warmth or dryness slows it to a quarter, never to zero.

**Death.** The body lies down for 8 s and ignores all input. `BodyCondition` gains a `down` flag for this, so a guest predicts it too. Then the player returns.

**What death costs.** Each player chooses, and the choice is saved with the player:

1. *Drop your gear* (default). The pack goes into one `dropped_pack` at the body through `BodyPacks::PutDown`. What the hands and arms hold falls beside it.
2. *Keep your gear.*
3. *Lose your gear.* The pack and the held item are gone.

**Return.** The body keeps its key and gets a new control epoch, so no old key press counts. The place is the first free one in a fixed ring around the start place. Terrain height and collision are sampled from the simulation, as for a joining player, so all worlds agree without the ground being loaded for drawing. A place counts as free if the body fits, touches no other body and is not under water. If none is free, the player stays down and the search repeats each second. A returned player has full health, no injury, at least half of each need, and 10 s in which nothing hurts them. A strike of their own ends that time early.

**Leaving while dead.** The record stays, as needs do. The body returns to its owner in the same state on rejoining, and `down_ticks` counts only while the body takes part. The gear was dropped once, at the moment of death.

## Rules the owner may change

Each is one named constant or world rule.

| Rule | Default |
| --- | --- |
| Players hurt each other | off, chosen per world and saved (`health.players_hurt`) |
| Thrown items hurt animals | on |
| Animals attack players | off; no such behaviour exists |
| Return place | the start place of the player |
| Hard falls hurt | on: from 8 m/s, where a landing already knocks a player down, to deadly at 18 m/s (about 16 m) |

With the first and third rule off, a fall is the only thing in a default world that can hurt a player.

## Feedback

- The needs panel gets a health bar with the same rule as the others: labelled, and shown only while low or changing. A dead player sees what happened and when they return.
- A struck player already shows the flinch, stagger and knockdown reactions of `MeleeClock`. A dead one lies prone.
- Sounds use the existing impact and animal voice events.

## Changes to formats

- New component `game.body_health`, version 1.
- New optional creature record for wounds. Saves without it load unchanged.
- One new `SessionAction` kind for the death choice, and one new result for a dead player's action. The action keeps its size.
