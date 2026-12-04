# UI glyphs

The single source of small UI icons for the Qt frontend. Every file is a
[Lucide](https://lucide.dev) 1.84.0 SVG (ISC, see `LICENSE`), normalised to a
24x24 viewBox with `fill="none"` and a black stroke. `QtCommon::Icons` tints
that stroke at runtime from the current palette, so there are no light/dark
copies of a glyph.

Do not hand-edit these files. To add or change one, copy the matching Lucide
SVG, replace `currentColor` with `#000000`, and add it to `ui.qrc`. Keep the
file name equal to the semantic name passed to `QtCommon::Icons::Get()`.

## Files

| Name | Lucide source | Used for |
| --- | --- | --- |
| `folder` | `folder` | game directories |
| `bad_folder` | `folder-x` | missing game directories |
| `plus_folder` | `folder-plus` | empty game list |
| `list-add` | `plus` | add game directory |
| `star` | `star` | favourites |
| `sd_card` | `memory-stick` | SDMC directory |
| `chip` | `cpu` | NAND directories |
| `no_avatar` | `circle-user` | players without an avatar |
| `checked` | `check` | valid account fields |
| `failed` | `x` | invalid account fields |
| `connected` | `wifi` | connected to a room |
| `connected_notification` | `wifi` + dot | unread room messages |
| `disconnected` | `wifi-off` | not connected |
| `lock` | `lock` | password protected room |
| `view-refresh` | `refresh-cw` | game list refresh |
| `user-trash` | `trash-2` | clear data |
| `upload` | `upload` | import data |
| `download` | `download` | export data |
| `info` | `info` | informational affordances |
| `languages` | `languages` | per-language title metadata |
| `customize` | `sliders-horizontal` | home screen customisation |
| `paintbrush` | `paintbrush` | edit artwork |
| `close` | `x` | panel and filter close buttons |

## Control glyphs

`control/` holds the six images that Qt style sheets cannot tint. They keep the
existing `@check-ink@` substitution from `widgets.qss`: `check-dark`,
`check-light`, `mixed-dark` and `mixed-light` carry the ink colour baked in, and
the chevrons use the neutral `#8a9097` of the old PNGs.
