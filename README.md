# Shadingway

<!--
  Hero image placeholder. Drop a 1200x400-ish banner image into the repo
  (suggested path: assets/banner.png) and replace this comment with:
  <div align="center"><img src='assets/banner.png'></div>
-->

**Shadingway is a ReShade toolkit addon for Final Fantasy XIV. It makes
your effects look the way they're supposed to in-game, keeps the HUD
sharp through every effect, and survives every game patch on its own.**
No more depth of field blurring your chat log. No more presets breaking
on update day. Just drop it in next to ReShade and play.

---

**Currently supported**: ReShade 6.3+ with add-on support, FFXIV (DX11)

<a href='https://github.com/gposingway/shadingway/releases/latest'>
  <img src='https://img.shields.io/badge/Download-latest%20release-blue?style=for-the-badge&logo=github' alt='Download latest release'>
</a>

---

[![Version](https://img.shields.io/github/v/release/gposingway/shadingway)](https://github.com/gposingway/shadingway/releases/latest) &nbsp;
[![Downloads](https://img.shields.io/github/downloads/gposingway/shadingway/total?style=flat&logo=instacart&logoColor=23bbea&color=1182c3)](https://github.com/gposingway/shadingway/releases) &nbsp;
[![Last commit](https://img.shields.io/github/last-commit/gposingway/shadingway)](https://github.com/gposingway/shadingway/commits/main) &nbsp;
[![Forks](https://img.shields.io/github/forks/gposingway/shadingway?style=social)](https://github.com/gposingway/shadingway/network/members) &nbsp;
[![Stars](https://img.shields.io/github/stars/gposingway/shadingway?style=social)](https://github.com/gposingway/shadingway/stargazers)

---

## What you get

- **Effects that look right.** Modern effects — ambient occlusion, depth of field, motion blur, volumetric fog — work much better when they know what the game is actually rendering. Shadingway gives them that information, so they stop guessing and start producing the look they're meant to.
- **A sharp HUD, always.** Effects render *underneath* the FFXIV interface. No more blurred chat logs, no more smeared hotbars, no more yellow tint on menu text.
- **Survives every game patch.** FFXIV updates often, and updates usually break presets until someone in the community publishes a fix. Shadingway recognizes the game's shaders by what they *do*, not by their fingerprint, so it keeps working through patches that would normally take your effects offline.

## Installation

1. Install [ReShade 6.3+ with Add-on Support](https://reshade.me/) (the unsigned variant).
2. Drop `Shadingway.addon` next to `ffxiv_dx11.exe` from the [latest release](https://github.com/gposingway/shadingway/releases/latest).
3. Start the game. The Shadingway pane appears in ReShade's addon settings — no configuration required for typical use.

If you also have [REST](https://github.com/4lex4nder/ReshadeEffectShaderToggler)
+ [REST-FFXIV](https://github.com/4lex4nder/ReshadeEffectShaderToggler-FFXIV)
installed, Shadingway detects them and cooperates automatically — no conflicts.

## Already have REST installed? That's fine.

If you're already using REST (the addon many FFXIV ReShade users have),
Shadingway notices and gets out of its way — they cooperate automatically.
No conflicts, no extra setup, nothing to choose.

If you *don't* have REST, you don't need it. Shadingway can stand alone
and covers the same ground; the shaders that ask for REST's data will
get Shadingway's instead, with no changes needed.

Either way, you don't have to pick.

## For shader authors

The surface matches REST's exactly — community shaders work unmodified
under either addon:

```hlsl
texture texNormals       : NORMALS;
texture texMotionVectors : MOTIONVECTORS;
uniform float4x4 matProj < source = "mat_Proj"; >;
uniform float4x4 matView < source = "mat_View"; >;
// + ProjInv, ViewInv, ViewProj, ViewProjInv

#ifdef ADDON_SHADINGWAY_ACTIVE
    // enhanced code path when Shadingway is active
#endif
```

Reference implementations in
[REST-FFXIV/Shaders/](https://github.com/4lex4nder/ReshadeEffectShaderToggler-FFXIV/tree/main/Shaders).

## For tool developers

The HTTP API on `127.0.0.1:48756` is the integration surface (loopback-only by default):

```bash
curl http://127.0.0.1:48756/api/v1/status
curl http://127.0.0.1:48756/api/v1/extraction/status
curl http://127.0.0.1:48756/api/v1/constants/discovered
```

Full endpoint reference is in **[docs/API.md](docs/API.md)** — every
endpoint, parameter, and response shape. Threat model in
[STATE.md](docs/STATE.md).

## Documentation

- [TUTORIAL](docs/TUTORIAL.md) — frame-by-frame walk-through, no graphics background required.
- [DISCOVERY](docs/DISCOVERY.md) — how Shadingway recognizes shaders and survives patches.
- [STATE](docs/STATE.md) — architecture reference.
- [PHILOSOPHY](docs/PHILOSOPHY.md) — the *signature vs. shape* design principle the codebase is organized around.
- [API](docs/API.md) — HTTP API reference for tool developers (every endpoint, parameter, response shape).
- [ADR 0001](docs/adr/0001-progressive-training-lifecycle.md) — roadmap for v0.22+ (unified training lifecycle, automated signature derivation).

## Build

```bat
build.bat Release x64
```

Requires VS2022 Build Tools, vcpkg (cpp-httplib, nlohmann-json, stb), and
the vendored ReShade SDK headers in `includes/`. Produces
`dist/shadingway.addon`.

## Contributing

Open an issue describing the use case before opening a PR — many things
in the codebase are intentional consequences of the
[philosophy doc](docs/PHILOSOPHY.md) and the
[training-lifecycle ADR](docs/adr/0001-progressive-training-lifecycle.md),
and a quick conversation can save a redesign.

## Credits

Standing on the shoulders of giants: **[4lex4nder](https://github.com/4lex4nder)** for
[REST](https://github.com/4lex4nder/ReshadeEffectShaderToggler) and the
FFXIV configuration · **[Frans Bouma](https://github.com/FransBouma)** for the
original ShaderToggler · **[crosire](https://github.com/crosire)** for
[ReShade](https://reshade.me/) and the addon API ·
**[Marty McFly / Pascal Gilcher](https://github.com/martymcmodding)** for
[iMMERSE](https://github.com/martymcmodding/iMMERSE) and the
community-defining work on what's possible when ReShade gets real engine
data.

## License

MIT. Same as the [REST upstream](https://github.com/4lex4nder/ReshadeEffectShaderToggler)
this project seeds from.
