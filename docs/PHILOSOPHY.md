# Shadingway philosophy

> **Everything has a signature, everything has a shape.
> Discover the shape and take note.
> When things change, name by shape.**

This is the principle every persistent identifier in Shadingway is organised
around. It applies recursively: from shader hashes down to descriptor slot
indices, anything we look up by _name_ should have a _shape-based_ fallback
when the name proves brittle.

## The pattern

A **signature** is a fast, primary-key identifier - usually a number or a
short tuple. Examples: a CRC32 hash, a `(root_param, slot)` pair, a resource
handle. It's the cheap thing we use on the hot path.

A **shape** is the structural description of _what the thing is_. Examples:
"compute shader with a 2-channel float UAV at screen resolution," "constant
buffer variable at offset 0 with 4-float layout," "texture with
`R16G16_FLOAT` format and swap-chain dimensions." Shapes are more expensive
to evaluate but vastly more stable.

Signatures change every patch. Shapes change every renderer rewrite.

## The recursive principle

For every primary key in the codebase we ask:

| Question                                                  | If yes              |
| --------------------------------------------------------- | ------------------- |
| Could a patch / driver / build invalidate this key?       | shape fallback owed |
| Have we documented what the shape would be?               | comment in code     |
| Have we implemented the shape lookup?                     | runtime discovery   |
| Do we promote the discovered shape back to a primary key? | back to fast path   |
| Do we cache the promotion across sessions?                | exe-version-keyed   |

The answers compose into a layered identity system: cheap names on the hot
path, structural recovery on the cold path, and a persistent record so the
next session begins on the fast path again.

## Where it lives

| Domain          | Signature (cheap)               | Shape (robust)                                 |
| --------------- | ------------------------------- | ---------------------------------------------- |
| Shaders         | CRC32 hash → group              | DXBC RDEF + ISGN signature → group             |
| Constants       | canonical name (`g_View` etc.)  | `(cb_slot, offset, size, rows, columns, type)` |
| Engine textures | `(stage, root_param, slot)`     | `(kind, format, dimensions, ordinal)`          |
| Resources       | `resource_handle`               | `(format, width, height, usage)`               |
| Game version    | PE FileVersion string           | (renderer-fingerprint observations)            |
| CB resources    | `resource_handle` in filter set | "small dynamic buffer mapped frame-rate"       |

Signatures that are stable across the things we care about → fast path.
Shapes are how we get back to a signature after the world moves.

Layer-by-layer coverage of the pattern (Shader Layer 1/3, ConstantDiscovery,
LayoutDiscoverer) lives in the modules themselves; reading the discoverers
is the source of truth, not a doc.

## Style: comment your blind spots

Anywhere we look up something by an identifier without a shape fallback,
write a comment that says so. Example:

```cpp
// Hardcoded for FFXIV at 4K. The shape - UAV at compute stage with RG16F
// format at swap-chain dimensions - is the recovery path if this layout
// drifts. Promoted via LayoutDiscoverer when the discoverer observes a
// confirming shape.
constexpr int kMV_root_param = 3;
constexpr int kMV_slot       = 0;
```

The comment doesn't change behaviour, but it makes the _missing shape_ an
explicit known. Tomorrow's contributor (or future you) sees the gap.

## Style: name discoverers, not discoveries

Code that _finds_ a shape and promotes it is the durable artefact - the
specific discovered values (`(rp=3, slot=0)`) are session-local data, not
canon. Name your modules after the discovery they perform, not the result
they happen to produce on this build:

- `LayoutDiscoverer`, `ConstantDiscovery`, `SignatureMatcher`
- not `MotionVectorsAtSlot3`, `Cb0Constants`

## The mantra, once more

> Everything has a signature, everything has a shape.
> Discover the shape and take note.
> When things change, name by shape.

When in doubt about an identifier - primary key or shape? - bias toward
implementing both. Cheap by default, robust when it matters.
