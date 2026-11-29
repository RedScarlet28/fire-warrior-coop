# Host-authoritative NPC sync for Fire Warrior co-op

This is the working manual for how campaign characters (NPCs) are synchronised between the host
and the client. Part 1 is the general method that networked action games use. Part 2 maps it onto
this engine, with the addresses it depends on. Part 3 is the wire protocol. Part 4 lists the
known limits and what to check when testing.

---

## Part 1 - The standard method

### 1.1 Who decides: one authority

A networked game needs one place where the truth lives. Fire Warrior's own multiplayer, Quake 3,
Source, Unreal and most modern shooters use a **client-server, server-authoritative** model:

- The **server (host)** runs the simulation for everything that is shared: AI decisions, movement
  of non-player characters, health, damage, deaths and mission logic.
- Each **client** sends its *inputs and intentions* ("I fired and hit guard #23 for 40") and
  draws what the server reports.
- Clients never decide shared outcomes themselves. If two machines both simulate the same guard,
  they drift apart within seconds, because tiny timing differences change AI choices. After that,
  kills, script triggers and positions disagree, and you get double damage, ghosts and crashes.

The alternative, **lockstep** (every machine runs the identical simulation from identical inputs,
as in RTS games), only works when the engine is fully deterministic. Fire Warrior is not: it uses
floating point, frame-time-dependent AI and its own random numbers. So lockstep is ruled out.

### 1.2 Entity identity

Both machines must agree which object a message is about. The usual tools:

- a **network id** given by the server when the object is created, or
- a **stable index** when both sides create the same objects in the same order from the same
  data (map entities loaded from the same file).

Fire Warrior's own network ids are 7 bits (0..126) and the 84 multiplayer objects already use most
of them, so campaign characters cannot get one. The type-7 actor list is NOT in the same order on
both copies (first test: 28708 mismatches), so the key is the **hash of the character's name plus
its ordinal among characters with the same name**. The client rebuilds a map "my list index ->
host list index" every 500 ms; characters without a host record keep their own AI.

### 1.3 State replication: snapshots

The server periodically sends a **snapshot**: the current state of every replicated entity.
These rules come from Quake 3 / Source practice and Glenn Fiedler's "Snapshot Interpolation":

- Send at a fixed rate. 15-30 Hz is typical; we use **20 Hz** (every 50 ms).
- Use **UDP**, not TCP. A lost snapshot is simply superseded by the next one. With TCP, one lost
  packet would stall every later one (head-of-line blocking).
- Send **state, not commands**: position, orientation, animation, health, alive/dead, plus
  counters for events.
- Keep datagrams under the typical safe size (about **1200 bytes**) so they are never IP-fragmented.
  Split a big snapshot into several datagrams; each one is independently useful.
- Number every packet (a **sequence**) and drop anything older than what was already applied.
- Optimisations used once the basics work: delta compression against an acknowledged baseline,
  quantising floats, sending only entities that changed or are near the player (interest
  management). Not needed for two players on a LAN or one PC.

### 1.4 Showing remote entities: interpolation

Snapshots arrive in steps, 50 ms apart, with jitter. Drawing each one as it arrives looks jerky.
The standard fix is to **render remote entities slightly in the past** and blend between the two
snapshots around that time:

```
render_time = now - interpolation_delay      (one snapshot interval, ~50-100 ms)
alpha       = (render_time - t_prev) / (t_cur - t_prev)    clamped to 0..1
position    = lerp(prev.position, cur.position, alpha)
orientation = slerp / normalised lerp of the rotation
```

Discrete things (animation index, alive/dead, visible) are not blended. They switch when the
newer snapshot takes over. If no new snapshot arrives, hold the last state: optionally
**extrapolate** a little, but never far.

### 1.5 Actions: events and authority over hits

Things that happen once (a shot, a hit, a death) are **events**:

- **Client hits an NPC**: the client sends a hit event (who, how much). The **server applies
  it** and the result comes back in the next snapshot (health, death). The client does not
  subtract health itself. This is "client reports, server decides". Large games add
  **lag compensation** (the server rewinds positions to what the client saw). On a LAN with
  50-100 ms of interpolation that is not needed. The client aims at what the server sent, so it is
  already close.
- **NPC shoots**: it happens on the server, including the damage it does to players. The client
  is told "NPC #23 fired" so it can play the muzzle flash, sound and tracer, but on the client
  that shot must **do no damage**. Otherwise damage is counted twice.
- **Death**: the server's alive/dead flag is the truth. When a snapshot says dead and the client
  still has the character alive, the client runs the game's own death routine once. That plays
  the animation and fires the death-triggered mission scripts.

Events that must not be lost (hits) are sent with a unique id and repeated. The receiver
**de-duplicates** by id. Events that are fine to lose (shots for visuals) ride in the snapshot as
a counter: the client fires as many times as the counter went up.

### 1.6 The local player is different

Each player's own character is driven locally for responsiveness. That is "client-side
prediction", and the game's multiplayer already does it for the players. NPC sync does not touch
the player characters (type-7 actors 0..7).

### 1.7 Further reading (standard references)

- Glenn Fiedler, *Networking for Game Programmers* and *Snapshot Interpolation*
  (gafferongames.com).
- Valve, *Source Multiplayer Networking* and *Latency Compensating Methods in Client/Server
  In-game Protocol Design and Optimization* (Yahn Bernier) - interpolation, lag compensation.
- Gabriel Gambetta, *Fast-Paced Multiplayer* (gabrielgambetta.com) - prediction,
  reconciliation, entity interpolation, with diagrams.
- The Quake 3 network model (John Carmack's notes and Fabien Sanglard's code review) - snapshots,
  delta against acknowledged state, UDP only.
- *1500 Archers on a 28.8* (Age of Empires) - the lockstep alternative, and why it needs
  determinism.

---

## Part 2 - How this maps onto Fire Warrior

### 2.1 Who is host

- Boot mode `[0x7BE8D0]`: 11 = started with `-host`, 10 = `-client <ip>`. Game type `[0x7BE7F8]`
  is 4 on both in a co-op network game.
- The host is the authority for every campaign character: type-7 actors at list index **8 and
  up**. Indices 0..7 are the player actors, which the game's own network code handles.

### 2.2 Data that is replicated (per character)

| Field | Address | Notes |
|---|---|---|
| world matrix | actor+0x04 .. +0x40 | rows +0x04 / +0x14 / +0x24, position +0x34 ([actor+0x44] points here) |
| previous matrix | actor+0x48 .. +0x84 | written equal to the current one, so collision does not sweep |
| health | actor+0x1A8 | |
| dead | actor+0x1B0 (byte) | set by the death routine |
| spawned / visible | actor+0x200 (byte) | |
| state | actor+0x11C | |
| AI active | actor+0x3C4 (byte) | think runs only when set |
| animation layers | actor+0x148, +0x14C | indices into the animation set at actor+0x144; -1 = none |
| animation speeds | controller+0x144, +0x148 (float) | used when actor+0x154 is set |
| current weapon | actor+0x188 | index into the weapon slots at actor+0x174 |
| shots fired | counter kept by the proxy | incremented on the host each time an NPC weapon fires |

### 2.3 Engine hooks

| Hook | Address | Host | Client |
|---|---|---|---|
| AI think | 0x459F54 (actor update; `call [controller vtable+0xC]` at 0x459F5E) | runs | **skipped** for synced campaign characters |
| after movement | 0x459F71 (after FUN_00458670) | builds a snapshot every 50 ms | **writes** the interpolated transform and animation fields |
| weapon fire branch | 15 sites (0x4A4E6A ...) | NPC weapons fire directly; the shot counter goes up | NPC weapons fire directly (visual only, see damage) |
| reload / grenade / weapon switch | 0x49AEDD, 0x49F438, 0x45B64C | single-player path for NPCs (no packet; no network slot) | same |
| NPC hit on a player | 0x45D921 (FUN_0045D880 attacker branch) | packet without attacker, damage x `npc_damage`, applied if the victim is local, else sent to the victim's machine | (filtered before) |
| direct damage | 0x45D832 | NPC victims: single-player damage | NPC victim: nothing applied; **send HIT** only when the attacker is this client's own player (scripted damage runs on the host too). Attacker is an NPC: **drop** |
| splash damage | 0x45D3AC | NPC victims: single-player damage | same rule as direct damage |
| death | FUN_0045DBC0 (esi victim, eax info, info+8 weapon) | runs normally | called by the proxy once when the snapshot says dead |

The client shows shots by setting the weapon's trigger byte (weapon+0x14C), which the weapon's
own per-frame update (vtable 3, e.g. 0x4A5880 -> 0x4A4DA0) turns into a shot. The weapon owner
is weapon+0x124.

Damage rule on the client, in one line: **characters never lose health on the client.** Hits
by the client's own player become HIT messages; everything else is the host's business.

### 2.4 Mission scripts

Scripts keep running on both copies. Most triggers are about player positions, and those agree.
Triggers on NPC deaths fire on the client when the proxy replays the host's death through the
game's own death routine. Scripts that only steer AI (patrol, attack orders) have no effect on
the client, because AI think is skipped there. Fully host-driven scripts would be the next step if
the two copies still disagree on mission progress.

---

## Part 3 - Wire protocol (UDP, little-endian, packed)

Port: `sync_port` in coop.ini (default 6510). The host binds it. The client sends to
`<host ip>:sync_port`, using the IP from `-client <ip>` (override: `sync_host` in coop.ini).

Header (16 bytes):

| off | type | field |
|---|---|---|
| 0 | u32 | magic `'FWCS'` |
| 4 | u8 | version (1) |
| 5 | u8 | message type |
| 6 | u16 | payload bytes |
| 8 | u32 | sequence (per sender, per type) |
| 12 | u32 | sender time (ms) |

Messages:

- **1 HELLO** client -> host, once a second until snapshots arrive. Payload: u32 level hash,
  u32 actor count. The host takes the sender address as the client.
- **2 SNAP** host -> client, 20 Hz, split into datagrams of at most 14 records. Payload: u32 level
  hash, u32 snapshot id, u16 part, u16 records, then records:

  | off | type | field |
  |---|---|---|
  | 0 | u16 | actor index |
  | 2 | u16 | flags: 1 visible, 2 dead, 4 AI active, 8 actor+0x154 |
  | 4 | u32 | name hash |
  | 8 | i32 | health |
  | 12 | f32 x 12 | matrix rows 0..2 (x, y, z, w) skipped -> 9 floats, then position 3 floats |
  | 60 | i32 | animation layer 0 (actor+0x148) |
  | 64 | i32 | animation layer 1 (actor+0x14C) |
  | 68 | f32 | animation speed 0 |
  | 72 | f32 | animation speed 1 |
  | 76 | u16 | shots fired (wrapping counter) |
  | 78 | u16 | current weapon |
  | 80 | u32 | state (actor+0x11C) |

  84 bytes per record. 14 records + 16 header + 12 = 1204 bytes.

- **3 HIT** client -> host. Payload: u32 hit id, u16 actor index, u16 kind (0 direct,
  1 splash), u32 name hash, i32 damage. Sent 3 times. The host keeps the last 256 ids to
  de-duplicate.

## Part 4 - Limits and test checklist

Known limits of this first version:

- NPC orientation is blended with a normalised lerp of the rows (fine at 20 Hz).
- Animation time inside a clip is not sent, only which clip plays. Clips start on the client when
  the index changes, so they can be a few frames out of phase.
- Aim pitch of an NPC's weapon on the client follows the client's own (idle) controller, so
  tracers on the client may not point exactly where the host's did. The damage comes from the
  host, so this is visual only.
- Mission scripts still run on both copies (see 2.4).
- Hits the client forwards bypass the NPC's own reaction code on the host (it takes the damage
  but may not "notice" the shooter the way it notices the host's player).
- Two players. More clients would need per-client addresses and acks.

Test checklist (log lines to look for in `coop_logs\proxy_<pid>.log`):

1. `npc sync: host listening on UDP <port>` / `npc sync: client -> <ip>:<port>`.
2. `npc sync: client connected from ...` on the host, `npc sync: first snapshot ...` on the client.
3. NPCs move the same on both screens, and the client's NPCs do not wander on their own.
4. Client shoots an NPC: `npc sync: hit sent` on the client, `npc sync: hit applied` on the host,
   and the NPC dies on both screens.
5. NPCs shoot the client's player: damage arrives once, from the host. The client logs
   `npc sync: dropped damage from NPC` for its own visual shots.
6. Every 10 s a status line: snapshots sent/received, records, mismatches, hits.
