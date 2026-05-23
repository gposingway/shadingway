# Shadingway - Shader Discovery & Patch Survival

> A walk-through of how Shadingway identifies FFXIV's shaders, and how it
> repairs itself after every patch without anyone curating a hash list by
> hand.
>
> Audience: the curious tinkerer, the preset author, the tool developer.
> If you've read [TUTORIAL.md](TUTORIAL.md), you have all the background
> you need. If you haven't, start there.

---

## The problem this document explains

Every time Final Fantasy XIV patches, the game's shaders change.

Sometimes it's a real change - a new feature, a renderer tweak. Often it's
just a recompile that produces functionally identical code with different
bytes. Either way, the **CRC32 fingerprints** that REST and Shadingway
use to recognize shaders are no longer valid for those shaders.

The traditional consequence of this, every patch day:

1. Players' presets stop working - depth of field bleeds into the HUD,
   motion blur paints over chat windows.
2. The community waits, sometimes for days, while a kind soul opens the
   game, captures the new shader hashes, and pushes an updated REST
   `.ini` to GitHub.
3. Everyone redownloads. Until next month.

Shadingway is built so that step 2 never has to happen. The addon walks
in on patch day, looks around, and resolves the new hashes on its own.

This document explains how.

---

## A quick refresher: what _is_ a shader hash?

A shader is a small program the GPU runs to color in pixels (or to do
compute work between draws). The game ships these programs as **DXBC** -
"DirectX Bytecode," a compiled binary blob. When the game asks the GPU
to use one, ReShade sees the bytecode go by.

A **shader hash** is just a CRC32 - a 4-byte fingerprint of those bytes.
Compute it once, store it in a table, and the next time you see the same
shader you can recognize it instantly without re-examining the contents.
It's the same trick a content-addressed file system uses.

The trouble: the fingerprint is computed over the _bytes_, not over what
the shader _does_. Change a single byte - and a recompile can change
thousands of them, even when the resulting program is identical - and
the fingerprint changes completely.

So fingerprints are wonderfully fast. But they are also wonderfully
fragile.

---

## The two ways to identify a shader

The project's [PHILOSOPHY.md](PHILOSOPHY.md) phrases it as a mantra:

> **Everything has a signature, everything has a shape.**
> Discover the shape and take note.
> When things change, name by shape.

A **signature** in this sense is the cheap, primary-key fingerprint - the
CRC32. Use it on the hot path; it costs you a hash lookup.

A **shape** is the structural description of what the shader _is_. A
pixel shader that writes a single render target in `float4` format, reads
three texture coordinates from the vertex stage, and has a bytecode size
between 4 and 8 kilobytes. That description is more expensive to
evaluate, but vastly more stable. It survives recompiles. It usually
survives patches. It even survives a renderer rewrite.

Shadingway uses **both**, in layers, and lets the shapes teach the
signatures when the world moves.

---

## Layer 1 - the fast cache (CRC32 table)

The first layer is a static table of about ten thousand known CRC32s,
each mapped to one of FFXIV's shader groups. The groups mirror REST's
own organization, one-for-one:

| Group                                        | What it is                                        |
| -------------------------------------------- | ------------------------------------------------- |
| `MotionVectors`                              | The compute shader that computes per-pixel motion |
| `Normals`                                    | Pixel shaders that write G-buffer surface normals |
| `Material`                                   | Pixel shaders that write G-buffer material data   |
| `DecalNormals`                               | Decal-application pixel shaders (dynamic objects) |
| `UI` / `UI_2`                                | The UI compositor shaders                         |
| `BeforeEffects` / `BeforeWaterEnvFogEffects` | Pipeline gates                                    |
| (a few more)                                 | -                                                 |

The table is **seeded from
[4lex4nder/ReshadeEffectShaderToggler-FFXIV](https://github.com/4lex4nder/ReshadeEffectShaderToggler-FFXIV)'s
INI** - the same community-curated hash list REST has been using for
years. Shadingway compiles it in at build time. Credit where it's due:
without that list, the whole project starts cold.

When the addon sees a shader for the first time, it computes the CRC32
and asks Layer 1 "do you know this one?" If yes, the shader is
classified instantly and we move on. This is the fast path. Almost every
running shader, in a healthy build, gets resolved here.

But the moment the table goes stale - patch day - Layer 1's hit rate
collapses, and we need something stronger.

---

## Layer 2 - the structural matcher (DXBC signatures)

This is where the project earns its name.

For every shader Shadingway captures, a background worker parses the
DXBC blob and extracts two small but powerful pieces of metadata:

- **The input signature (ISGN)** - what data the shader receives from
  the previous stage. For a pixel shader, this is "the things the vertex
  shader sent me": texture coordinates, color, normal, world position,
  and so on. Each entry has a semantic name (`TEXCOORD0`, `COLOR`) and
  a data type.
- **The output signature (OSGN)** - what data the shader produces. For
  a pixel shader, this is "which render targets I write to and with
  what data type." A G-buffer normals shader writes one RT in
  `float4`; an MRT G-buffer fill writes five RTs with a specific mix
  of formats. These shapes are remarkably distinctive.

Shadingway maintains a library of **structural signatures** - predicates
that describe what each group _looks like_. A simplified example:

```
GroupSignature {
    group       = GroupId::UI,
    name        = "UI compositor (single RT, two texcoords)",
    rationale   = "FFXIV's UI shaders write one BGRA target and sample
                   from exactly two texture coordinates",
    shader_type = Pixel,
    exact_output_count = 1,
    required_outputs = [
        { semantic_name = "SV_Target", register_index = 0,
          component_type = Float32, label = "BGRA-format output" }
    ],
    required_inputs = [
        { semantic_name = "TEXCOORD", register_index = 0 },
        { semantic_name = "TEXCOORD", register_index = 1 },
    ],
    min_bytecode_size = 800,
    max_bytecode_size = 4096,
    confidence = 100,
}
```

For each captured shader, the matcher evaluates every signature in the
library against the parsed DXBC. Predicates are AND-combined within a
signature; signatures compete OR-style across the library, and the
highest-confidence match wins. Multiple signatures can describe variants
of the same group - the dual-RT pattern beats a less-specific single-RT
pattern when both fit, because confidence is higher.

When the matcher finds a confident match, it does two things:

1. **Classifies the shader** into the group its shape says it belongs
   to - the same answer Layer 1 _would_ have given before the patch.
2. **Promotes the (new) CRC32 → group mapping** into the runtime
   override table, so the next time this hash shows up, Layer 1 finds
   it instantly. The shape did the work once; the signature now coasts.

This is the self-healing layer. The shape library is curated by hand
today (with room to grow it from confirmed positive examples in the
future), but each signature describes something structural about
FFXIV's renderer - not about a particular compile of it. As long as the
renderer keeps producing G-buffer normal shaders that write `float4` to
slot 0 with the right inputs, the signature finds them, regardless of
how the bytes shift underneath.

---

## Layer 3 - the live probe

Sometimes neither the static table nor the signature library knows what
something is - most often during reverse-engineering of an
unclassified-but-interesting render target. For that, Shadingway exposes
a **user-configurable live probe** that captures a specific RT or SRV
during the draws of a specific classified group, and writes the result
into an owned texture you can sample from a `.fx` shader.

This isn't part of the automated discovery loop; it's an investigation
tool. But the probe is how new signatures get discovered in the first
place - you observe an unknown writer, confirm it's the thing you were
looking for, and contribute a new structural signature back to Layer 2.

---

## The state machine - when discovery runs

A keen reader will ask: parsing DXBC and running predicates against ten
thousand shaders isn't free. When does all this actually happen?

Shadingway runs the discovery pipeline as a **state machine**, gated by
how well the fast Layer 1 cache is currently doing. Four states:

```
   ┌──────────────┐
   │  Layer1Only  │  start of session; no discovery yet
   └──────┬───────┘
          │ first shader captured
          ▼
   ┌──────────────┐
   │   Settling   │  observe for ~600 frames, no decision yet
   └──────┬───────┘
          │ measure rolling hit-rate
          ▼
     ┌────┴────┐
     │         │
   ≥50%       <5%
     │         │
     ▼         ▼
┌─────────┐ ┌────────────┐
│ Settled │ │ Discovering│  background workers active
└────┬────┘ └─────┬──────┘
     │            │
     │ hit rate   │ no more handles
     │ drops <5%  │ needing analysis
     └─────◄──────┘
     ─────►
```

In **Layer1Only**, nothing is happening - the addon has just loaded.

In **Settling**, the addon is watching the game's binds for the first
600 frames or so, building a hit-rate sample. It does _not_ spend CPU
on DXBC parsing yet. This grace period is important: starting discovery
during a loading screen wastes work, since most of the shaders you'll
need haven't even been seen.

After Settling, the addon makes a decision:

- If the hit rate is healthy (≥50%) - meaning Layer 1 is doing its job -
  it goes to **Settled** and stays there. No background work. The render
  thread does only the cheap CRC32 lookups it would do anyway.
- If the hit rate is poor (<5%) - meaning either the game just patched
  or the user has run into an unknown scene - it goes to **Discovering**.

In **Discovering**, three background workers come alive in sequence:

1. **Hashing** - computes SHA-256 of each unhashed shader. Rate-limited
   to five shaders per frame via a token bucket, so it can't stall the
   game.
2. **DxbcParsing** - drains the queue of hashed-but-unparsed shaders
   and extracts their ISGN/OSGN. No rate limit; the work is fast.
3. **SignatureMatching** - drains the queue of parsed-but-unclassified
   shaders, runs them against the signature library, and promotes
   confirmed matches into the runtime override table.

The system stays in Discovering until every captured handle has been
analyzed, at which point it returns to Settled. If the hit rate ever
falls below the threshold again - for example, if you change zones into
an area whose shaders haven't been seen this session - the addon
re-enters Discovering on its own.

You don't see any of this. It happens in worker threads, gated to never
spike the frame time, and the only visible artifact is the readout in
the addon's overlay pane and the API endpoint `/api/v1/pipeline/stats`.

---

## Promotion - how a discovered shape becomes a fast hash

The bridge between Layer 2's shape work and Layer 1's hot path is the
**hash override table**:

```cpp
class HashOverrides {
    void set(uint32_t hash, ffxiv::GroupId group, bool is_compute);
    GroupId resolve_pixel(uint32_t hash) const;
    GroupId resolve_compute(uint32_t hash) const;
    // ...
};
```

When the matcher confirms a shape, it calls `set()`. The next time the
render thread sees that hash, it consults overrides _before_ the static
table - so a fresh discovery always beats a stale built-in. The override
table is read on the hot path under a shared lock; writes are rare
enough that even an exclusive lock for promotion doesn't measurably
impact frame time.

This means once a patch lands and the addon has done its discovery pass,
the new hashes are operating at full speed. The shape did the work
_once_. After that, you're back on the cheap path forever.

---

## Patch day, narrated

Imagine the day after a Final Fantasy XIV patch. You launch the game.
Here is what happens, second by second:

> **Seconds 0–10.** The game starts; ReShade loads; Shadingway loads.
> The addon enters `Layer1Only`. Nothing has been captured yet.
>
> **Seconds 10–20.** The first cutscene begins. The game compiles its
> first batch of shaders; Shadingway sees them go by. None of the CRC32s
> match Layer 1 - the table is from last patch. The addon enters
> `Settling`.
>
> **Seconds 20–30.** Six hundred frames go by. The rolling hit rate is
> measured at 3%. Below threshold. The addon transitions to
> `Discovering`.
>
> **Seconds 30–90.** Three background workers spin up. Hashing computes
> SHA-256 for the captured shaders at five-per-frame. DxbcParsing chews
> through ISGN/OSGN data. SignatureMatching runs each parsed shader
> against the library. As matches confirm, hash overrides are written
> and the render thread starts seeing hits again.
>
> **Seconds 90–120.** Hit rate climbs through 20%, then 35%, then 60%.
> The discoveries queue drains. The addon transitions back to `Settled`.
> Background workers go idle.
>
> **From here on.** You log in, you play the game, you press Home, your
> presets work. You never noticed any of this happened.

In an ideal patch, the user's experience is: "did it patch? I can't
tell." That is the goal.

---

## When automatic discovery isn't enough

The signature library covers the common shader groups well, but it isn't
omniscient. A patch could introduce a brand-new shader category whose
shape no existing signature describes. Or the renderer could shift
something subtle - say, change a pixel shader's input layout - and a
signature that depended on that input could stop matching.

For these cases, Shadingway provides three human escape hatches, all
reachable while the game is running. **You do not need to restart the
game to use any of these.**

### 1. Edit the signature file and reload

The signature library lives on disk at `shadingway-signatures.json`,
next to the addon. Edit it in any text editor - add a new signature,
relax a predicate that's too strict, raise the confidence on one that
needs to win against another - then:

```
POST http://127.0.0.1:48756/api/v1/signatures/reload
POST http://127.0.0.1:48756/api/v1/jobs/re-resolve/start
```

The first call reloads the JSON. The second clears the matcher's
previous decisions and re-runs every captured shader against the new
library. Within a few seconds, the corpus is re-classified and
overrides are rewritten.

### 2. Manually promote a hash

If you know a specific CRC32 belongs to a specific group - perhaps from
RenderDoc, perhaps from observing the live probe - you can promote it
directly:

```
POST /api/v1/pipeline/promote-hash
{ "hash": "0xDEADBEEF", "group": "Normals", "is_compute": false }
```

This skips discovery entirely. The override table is written; the next
bind uses the new mapping. Useful during reverse-engineering sessions,
or as a quick fix while you write the proper signature that should
catch this and similar shaders.

### 3. Capture and study with the live probe

Configure the probe to copy from any render target during any
classified group's draws. Sample the result in a `.fx` shader. Confirm
your hypothesis about what the shader does. Then write the signature
that catches it permanently.

The full investigation workflow - edit signatures → reload → re-resolve

- is designed to be a fast loop. Most signature refinements take a few
  minutes of iteration against a running game.

---

## Why this matters

The point of all this machinery is a single promise to the shader
authors who build on top of Shadingway:

> **Target our signatures, not our hashes.**
>
> If you write a preset that asks for `MOTIONVECTORS`, or that gates
> on `GroupId::Normals`, your preset doesn't care which CRC32 the
> current patch happened to assign to those shaders. The discovery
> pipeline finds them by shape, promotes them to fast lookups, and
> hands you the data under the same names you asked for.

For the user, this looks like:

- Patch day stops being a community fire drill.
- Old presets keep working.
- New presets target a stable API.

For the project, it means the maintenance burden of "the FFXIV hash
list" - historically carried by the community on REST's GitHub - gets
absorbed by the addon itself, layer by layer, every time the matcher
runs.

That's the deeper meaning of the mantra. Names are cheap and fragile.
Shapes are durable. Keep both. When the world moves, let the shapes
teach the names what they are now.

---

## Where to read next

- [TUTORIAL.md](TUTORIAL.md) - the friendly introduction to what
  Shadingway _does_, for context.
- [PHILOSOPHY.md](PHILOSOPHY.md) - the signature-vs-shape principle
  applied throughout the codebase, not just to shaders.
- [STATE.md](STATE.md) - the architectural map of the addon, including
  the full HTTP API surface and the threading model.
- The signature definitions themselves live in
  [`ffxiv/group_signatures.cpp`](../ffxiv/group_signatures.cpp); the
  matcher in [`group_signatures.h`](../ffxiv/group_signatures.h); the
  pipeline orchestrator in
  [`pipeline/resolution_pipeline.h`](../pipeline/resolution_pipeline.h);
  the override table in
  [`pipeline/hash_overrides.h`](../pipeline/hash_overrides.h).
