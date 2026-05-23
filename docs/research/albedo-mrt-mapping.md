# ALBEDO Hunt - FFXIV G-buffer MRT Mapping (v0.18.2)

**Status:** ALBEDO promoted as **partial coverage** - DecalNormals slot 2 captures
dynamic-object albedo (characters, foliage, props) in natural unlit color.
**Static environment albedo (walls, floor, terrain) remains unsolved** and
matches REST's own documented finding that no stable extraction point exists.

## What we know

Both `Normals` (Group 1) and `DecalNormals` (Group 3) have a 5-RT MRT pass
with an identical bound-RT signature at 4K:

```
(0, BGRA8, 3840x2160)   (1, BGRA8, 3840x2160)   (2, BGRA8, 3840x2160)
(3, RGBA16F, 3840x2160) (4, BGRA8, 3840x2160)
```

Field-mapped via the configurable `/api/v1/extraction/probe` with
`capture_mode=last` so the LAST writer of each frame wins (otherwise the
first-draw probe captures the cleared-RT pre-state):

### DecalNormals (decal pass - modifies G-buffer for dynamic geometry)

| Slot | Format  | Contents                                                                   |
| ---- | ------- | -------------------------------------------------------------------------- |
| 0    | BGRA8   | Decal normals - REST's `DECALS` semantic                                   |
| 1    | BGRA8   | Yellow/green encoded G-buffer (likely packed material)                     |
| 2    | BGRA8   | **Dynamic albedo - characters + foliage + props in natural unlit color** ✓ |
| 3    | RGBA16F | Detail mask (blue/pink) - likely emissive/highlight                        |
| 4    | BGRA8   | Encoded world-space normals (different encoding from slot 0)               |

### DecalNormalsWaterOnly (water-decal variant - same MRT shape)

Slot 2 same shape as DecalNormals slot 2 - dynamic albedo only, no walls.

### Normals (G-buffer normals pass - applies to environment too)

Has both a SINGLE-RT variant (slot 0 RGBA16F = pure normals output) AND the
SAME 5-RT MRT signature. When probing the MRT variant with `capture_mode=last`:

| Slot | Format  | Last-writer content (across all matching draws)                                                          |
| ---- | ------- | -------------------------------------------------------------------------------------------------------- |
| 0    | BGRA8   | Detail normals - fine character details (eyes/eyebrows/earrings) in orange/green                         |
| 1    | BGRA8   | Hair-detail encoded (green strands)                                                                      |
| 2    | BGRA8   | Gray detail mask (eyes/eyebrows/earrings only)                                                           |
| 3    | RGBA16F | Blue/pink detail mask (same elements)                                                                    |
| 4    | BGRA8   | Full geometry normals - character cyan/green, walls olive/yellow (different encoding per material class) |

**Slot 4 is the only Normals MRT slot where environment walls appear**, but
they're encoded normals, not natural color. No slot of the multi-RT Normals
pass holds natural-color albedo.

## What we couldn't find

**Environment (wall/floor/terrain) albedo as natural-color in any MRT slot.**

Hypotheses for where it actually lives:

1. **Sampled inline during the lighting pass** and never stored as a separate
   G-buffer slot. Most likely - matches REST's documented finding.
2. **Stored in an unclassified single-RT pass** that REST never named. To find
   this we'd need to add a diagnostic that records every pixel shader hash
   binding a 4K BGRA8 RT to slot 0 alone, then probe the unclassified hashes.

The "stale RTV" reading at Normals slot 1 in `capture_mode=first` showed
background-in-puky-colors - that was the previous pass's leftover RTV bound
to slot 1 before Normals' bind. **That previous pass is the strongest
candidate for hypothesis (2)** but identifying its shader hash requires the
above diagnostic.

## Shipping decision

- `ALBEDO` semantic → `DecalNormals` group, MRT slot 2. Partial coverage:
  dynamic objects only. Documented as such in `kSemanticTable`.
- `texAlbedo : ALBEDO` exposed to community shaders. Shaders that consume it
  should expect zero/black values on static environment pixels.
- Static env albedo remains as a v0.19+ research deliverable. Specific next
  experiment: add unclassified-RT-writer diagnostic, probe the hashes that
  bind 4K BGRA8 single-RT pre-Normals.

## Tools used

- `/api/v1/diagnostics/draw-bindings` - surveys every classified group's
  bound-RT signature. Critical for spotting that Normals also has a 5-RT
  variant (the first 5 captures-per-group cap was masking it; reset to
  re-sample).
- `/api/v1/extraction/probe` with `capture_mode=last` - added in v0.18.2
  specifically for this hunt. Without it, multi-RT MRT slots all read black
  on the first draw because RTs are cleared at pass start.
- `Shadingway_Probe.fx` view modes 9-11 (Probe RGB / RGBA / alpha-only) - the
  shader-side surface for inspecting whatever RT the probe is currently bound
  to. Switch view modes in ReShade overlay; no rebuild needed.
