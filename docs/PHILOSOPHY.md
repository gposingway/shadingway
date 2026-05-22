# Shadingway philosophy

> **Everything has a signature, everything has a shape.
> Discover the shape and take note.
> When things change, name by shape.**

This is the principle every persistent identifier in Shadingway is organised
around. It applies recursively: from shader hashes down to descriptor slot
indices, anything we look up by *name* should have a *shape-based* fallback
when the name proves brittle.

## The pattern

A **signature** is a fast, primary-key identifier — usually a number or a
short tuple. Examples: a CRC32 hash, a `(root_param, slot)` pair, a resource
handle. It's the cheap thing we use on the hot path.

A **shape** is the structural description of *what the thing is*. Examples:
"compute shader with a 2-channel float UAV at screen resolution," "constant
buffer variable at offset 0 with 4-float layout," "texture with
`R16G16_FLOAT` format and swap-chain dimensions." Shapes are more expensive
to evaluate but vastly more stable.

Signatures change every patch. Shapes change every renderer rewrite.

## The recursive principle

For every primary key in the codebase we ask:

| Question                                                  | If yes               |
| --------------------------------------------------------- | -------------------- |
| Could a patch / driver / build invalidate this key?       | shape fallback owed  |
| Have we documented what the shape would be?               | comment in code      |
| Have we implemented the shape lookup?                     | runtime discovery    |
| Do we promote the discovered shape back to a primary key? | back to fast path    |
| Do we cache the promotion across sessions?                | exe-version-keyed    |

The answers compose into a layered identity system: cheap names on the hot
path, structural recovery on the cold path, and a persistent record so the
next session begins on the fast path again.

## Where it lives today

| Domain          | Signature (cheap)                | Shape (robust)                              |
| --------------- | -------------------------------- | ------------------------------------------- |
| Shaders         | CRC32 hash → group               | DXBC RDEF + ISGN signature → group          |
| Constants       | canonical name (`g_View` etc.)   | `(cb_slot, offset, size, rows, columns, type)` |
| Engine textures | `(stage, root_param, slot)`      | `(kind, format, dimensions, ordinal)`       |
| Resources       | `resource_handle`                | `(format, width, height, usage)`            |
| Game version    | PE FileVersion string            | (renderer-fingerprint observations)         |
| CB resources    | `resource_handle` in filter set  | "small dynamic buffer mapped frame-rate"    |

Signatures that are stable across the things we care about → fast path.
Shapes are how we get back to a signature after the world moves.

## Where the pattern is fully implemented

- **Shader hashes**: Layer 1 = CRC32 cache. Layer 3 = signature matching
  against parsed DXBC. When the hash changes (patch), the shape gets us
  back, and we promote the new hash into Layer 1 + cache.
- **Constants**: `pipeline::constant_discovery` aggregates RDEF
  observations until the same `(slot, offset, size, type)` shape fires
  across enough draws — then promotes to a named primary key.

## Where it's only partial

- **Engine-texture layouts** (`extraction_manager`): v0.16.11 hardcoded
  MOTIONVECTORS to `(stage=compute, rp=3, slot=0)` based on observed
  FFXIV 1.0.0.0 bindings. v0.16.12 generalises this — see
  `extraction::LayoutDiscoverer`. Future expansions / regional builds /
  driver changes won't need a code change.

- **Interesting CB resources** (`constant_extraction`): today filled by
  observing `push_descriptors` of type constant_buffer. The shape — "small
  buffer, dynamically mapped once per frame, contents change every frame"
  — would be a stronger filter. Not yet built.

## Where it isn't built yet

- **RT-side extraction** (NORMALS, MATERIAL, DECALS): pixel-shader render
  targets come through `bind_render_targets` events. We've never had a
  layout discovery phase here. The shape would be "RT at MRT slot N for
  this pixel-shader group, format ∈ {RGBA16_*, RGBA8_*}, swap-chain
  dimensions." Sketched, not coded.

- **Effect runtime identity**: when ReShade swaps runtimes (edge case),
  shape-match would let us re-bind without re-discovering. Today we just
  null the runtime pointer and hope.

## Style: comment your blind spots

Anywhere we look up something by an identifier without a shape fallback,
write a comment that says so. Example:

```cpp
// v0.16.11: hardcoded for FFXIV 1.0.0.0 at 4K. The shape — UAV at compute
// stage with RG16F format at swap-chain dimensions — would be the right
// recovery path if this layout drifts. Tracked by LayoutDiscoverer in
// v0.16.12.
constexpr int kMV_root_param = 3;
constexpr int kMV_slot       = 0;
```

The comment doesn't change behaviour, but it makes the *missing shape* an
explicit known. Tomorrow's contributor (or future you) sees the gap.

## Style: name discoverers, not discoveries

Code that *finds* a shape and promotes it is the durable artefact — the
specific discovered values (`(rp=3, slot=0)`) are session-local data, not
canon. Name your modules after the discovery they perform, not the result
they happen to produce on this build:

✓ `LayoutDiscoverer`, `ConstantDiscovery`, `SignatureMatcher`
✗ `MotionVectorsAtSlot3`, `Cb0Constants`

## The mantra, once more

> Everything has a signature, everything has a shape.
> Discover the shape and take note.
> When things change, name by shape.

When in doubt about an identifier — primary key or shape? — bias toward
implementing both. Cheap by default, robust when it matters.
