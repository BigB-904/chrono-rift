# Optional art

Chrono Rift needs nothing in this folder. Without art it draws:
- a starfield backdrop split by a glowing rift
- polygon emblems for units: hexagons for your party, a different shape for each enemy slot
- weapon initials

It also uses your system's DejaVu or Liberation fonts.

To use your own art, add any of these files. Anything missing falls back to the built-in look.

| Path | Used for |
| --- | --- |
| `fonts/title.ttf` | Headings |
| `fonts/body.ttf` | All other text |
| `images/background.jpg` (or `.png`) | Battlefield background, scaled to fill 1100×800 |
| `images/player1.png` to `player4.png` | Party members |
| `images/enemy1.png` to `enemy9.png` | Enemies, one per slot |
| `images/weapons/<name>.png` | Weapon icons: `solar_core`, `lunar_blade`, `eclipse_relic`, `iron_halberd`, `venom_dagger`, `thunderstaff`, `obsidian_axe`, `frostbow`, `splinter` |

Sprites are scaled to fit a 76-pixel circle, so square images with transparent backgrounds look best.

Only commit art you have the right to share: your own work, or assets under a license such as CC0, or CC-BY with credit given.
