# Lucide icons attribution

This addon ships with rasterized bitmap renderings of selected Lucide icons,
embedded as a sprite atlas in `src/overlay/icons_data.h`. The original SVG
sources live alongside this file under `icons/` and are re-rasterized by
`tools/bake_icons.py` whenever the icon set changes.

## Source

- Project: [Lucide](https://lucide.dev)
- Repository: [lucide-icons/lucide](https://github.com/lucide-icons/lucide)
- Version pinned: SVG sources fetched from `main` branch on 2026-05-07.
  Re-fetch with `python tools/bake_icons.py --refresh` (the script downloads
  the listed slugs from the canonical raw-content URL).

## License

Lucide ships a single `LICENSE` file containing both notices (we have a
verbatim copy alongside this attribution):

- **ISC** for icons authored by the Lucide project itself.
- **MIT** for ~100 icons originally derived from
  [Feather](https://feathericons.com) by Cole Bemis. The Lucide LICENSE
  file enumerates the Feather-derived slugs.

Of the 15 icons currently bundled, the following are Feather-derived
(MIT, © 2013-present Cole Bemis, per the upstream LICENSE):
`chevron-down`, `chevron-up`, `info`, `lock`, `square`, `x`. The
remaining are ISC, © 2026 Lucide Icons and Contributors.

Both licenses permit redistribution including derivative forms (e.g. our
rasterized atlas) provided the copyright + permission notices accompany
the distribution. Shipping `LICENSE` alongside the binary satisfies
both; no separate notice files needed.

## Bundled icons

The 15 icons currently included in the sprite atlas are listed in
`tools/bake_icons.py`. Each is fetched as `icons/<slug>.svg` and packed
into the 16-slot atlas (one slot reserved for future additions).

## How to add or update an icon

1. Add the slug to the `ICONS` list in `tools/bake_icons.py`.
2. Run `python tools/bake_icons.py` (requires `resvg-py` and `Pillow`; see
   the script's docstring for install notes). The script will download the
   SVG into `icons/`, rasterize all icons at 24 x 24 RGBA, and regenerate
   `src/overlay/icons_data.h`.
3. Add a matching enum entry in `icons_data.h`'s `Icon` enum. The bake
   script already emits the entry; just confirm.
4. Commit the regenerated header alongside the SVG.

If the slug has been renamed or removed upstream, the bake script will
fail with a clear message naming the slug. Check
[Lucide's icon list](https://lucide.dev/icons) for the current slug.
