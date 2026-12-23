# Fonts

This folder is where Nakagawa Recomp looks for fonts. In the source tree it holds only this file. A build copies the
folder next to the program (for example `build/font/`) and adds the project's own fonts to it.

## The project's own fonts

The build makes 18 fonts in the PSP's font format (`.pgf`) from open fonts, one for each of the PSP's 18 system
fonts, with the project's converter `tools/ttf2pgf.py`:

| File | Stands in for | Made from | Licence |
| --- | --- | --- | --- |
| `nkjpn.pgf` | `jpn0`, Japanese text | Noto Sans JP Regular, and M PLUS 1p Regular for the 341 characters of its set Noto Sans JP lacks (`≒` among them) | SIL Open Font License 1.1 |
| `nkltn.pgf`, `nkltn4.pgf` | `ltn0` and `ltn4`, sans-serif regular and bold Latin text at the PSP's larger size | Geist Regular and Geist SemiBold, and Liberation Sans Regular and Bold for the 110 characters of their set Geist lacks | SIL Open Font License 1.1 |
| `nkltns.pgf`, `nkltn12.pgf` | `ltn8` and `ltn12`, the same at the PSP's smaller size | The same faces | SIL Open Font License 1.1 |
| `nkltn1.pgf` to `nkltn3.pgf`, `nkltn5.pgf` to `nkltn7.pgf` | `ltn1` to `ltn3` and `ltn5` to `ltn7`, the other Latin styles at the PSP's larger size | Liberation Serif Regular, Italic, Bold and Bold Italic, and Liberation Sans Italic and Bold Italic | SIL Open Font License 1.1 |
| `nkltn9.pgf` to `nkltn11.pgf`, `nkltn13.pgf` to `nkltn15.pgf` | `ltn9` to `ltn11` and `ltn13` to `ltn15`, the same at the PSP's smaller size | The same six faces | SIL Open Font License 1.1 |
| `nkkr.pgf` | `kr0`, Korean text | Gowun Dodum Regular | SIL Open Font License 1.1 |

Each Latin file has the family and style of the PSP font it stands in for, in the PSP's order: within each size,
sans-serif regular, serif regular, sans-serif italic, serif italic, sans-serif bold, serif bold, sans-serif bold
italic and serif bold italic. The regular and bold sans-serif styles are Geist, the player's own interface font
(#1300), whose SemiBold draws the bold styles; the italic and bold italic sans-serif styles and all serif styles stay
Liberation, because the project ships no Geist italic or serif.

Each font comes with its licence text (`nkjpn-OFL.txt` and so on) and a manifest (`nkjpn.json` and so on) that names
its exact source file and the converter settings. Where a font draws from two source fonts (`nkjpn.pgf`, and the
four Geist fonts), its licence text carries both licences and its manifest names both sources. The source fonts are pinned in
[`tests/fixtures/fonts/`](../tests/fixtures/fonts/): each pin file gives the file's SHA-256 and where it came from. Geist
and Noto Sans JP are the player's interface fonts in [`assets/fonts/ui/`](../assets/fonts/ui/), recorded with their
SHA-256 and origin in its `manifest.json`. Generated
fonts are never committed.

These fonts are stand-ins. They let a game draw its text when you have not imported your PSP's fonts, but they look
different from the PSP's. They are sized and spaced to come close: their nominal sizes are the PSP's (10.125 points
for Japanese and Korean, and the PSP's two Latin sizes), and their x-height, cap height, stem width,
horizontal-stroke weight and spacing are set from aggregate measurements of the PSP fonts they stand in for.
Their vertical metrics, which a game that sets text in columns would read, follow the PSP fonts' rule: each letter
centred on the column, the PSP font's vertical advance, and the same top position (#1300). No letter shape comes
from those fonts.

Round letters such as `e`, `o` and `s` end on the same rows as flat ones such as `R`, `l` and `x`. Their outlines
dip below the baseline and rise above the x-height and cap height by up to a third of a pixel at the PSP's sizes,
which would otherwise be drawn as a faint extra row; the converter sets those overshoots on the flat letters'
heights (`--snap-overshoot`, [the converter specification](../docs/cleanroom/PGF_CONVERTER_SPEC.md)).

The sans-serif faces set their x-height, and the bold ones their cap height, on the PSP font's rows. The Geist faces
(`ltn0`, `ltn4`, `ltn8`, `ltn12`) are drawn wider than Geist (`--scale-x`, 15 % for `ltn0`, 12.5 % for `ltn4`, 20 % for
`ltn8`, 25 % for `ltn12`) with tighter spacing, the SemiBold ones one pixel smaller than the Liberation faces of their
size and thickened in both directions to the PSP bold faces' ink; the Liberation italic sans-serif faces are drawn slightly wider than
Liberation Sans (3 % for `ltn10`, 8 % for `ltn6`, 10.5 % for `ltn14`). The PSP's letters at those sizes fill more
of their width. Those settings were tuned on 2026-11-19 against a private comparison with one PSP's own fonts
(#1300).

Each letter's image is cut to its ink, as in the PSP's fonts, with no blank column or row around it (rule 15 of the
converter specification). Some games place each letter one pixel after the previous letter's image rather than by
its advance; in such a game, Hot Shots Tennis for one, a line drawn with a stand-in is as long as the letters' ink.
Liberation Sans leaves more space beside its letters than the PSP's fonts do, so in those games its lines came out 8
to 11 % shorter than on a PSP; that is why the regular and bold sans-serif styles are Geist. `ltn10`, Liberation Sans
Italic, still draws such lines shorter.

The Geist faces also take, for each character the PSP font of the same index has, three numbers from that font: how
far the letter moves the pen (its advance), how wide its image is and where the image starts (rule 18 of the
converter specification). These numbers were measured on the maintainer's own PSP-3000 (firmware 6.61), by reading
its fonts `ltn0`, `ltn4`, `ltn8` and `ltn12` with the player's own font reader, and are published, with the
maintainer's approval, as numbers only in
[`assets/fonts/psp_measured_latin_metrics.json`](../assets/fonts/psp_measured_latin_metrics.json), labelled
PSP-measured; none of them comes from PPSSPP. No letter shape is taken: each letter is still Geist's own outline,
drawn narrower or wider to the PSP letter's width without moving its rows. A game therefore lays out text with the
Geist faces where it does with the PSP's fonts: each advance and starting point is the PSP's, and each image width is
the PSP's except for a few characters per font whose outline cannot be drawn that narrow without moving a row (`l`, the
underscore, the braces, the en dash and the per mille sign among them), which stay up to two pixels wider; the
conversion manifest lists them. The two lines of Hot Shots Tennis's auto-save dialog come out 215 and 186 pixels long
against the PSP's 214 and 185, and the copyright lines of Kurulin Fusion's title screen break and line up as on a PSP.

The small regular Latin stand-in (`ltn8`) also lightens the right edge of some letters where the boxes nearly
touch. This leaves more visible room between letters without moving them or changing the space character.
The converter keeps each adjusted letter's ink within 2% of its original amount and checks how the strokes
join at half coverage (rule 19 of the converter specification).

## Without your PSP's fonts: what changes

You don't need a PSP to play. Missing PSP fonts never stop a game from starting: the fonts above stand in, and the
game draws its text with them. **Settings > PSP fonts** says how many of the PSP's 18 fonts are your own and which ones are
stand-ins, and the player's checks before a game starts say the same. These fonts, and the open replacement fonts
other programs ship in place of a PSP's, are recognised even when imported, so they are never counted as your own
([docs/SETUP.md](../docs/SETUP.md#what-the-user-supplies)). In Authentic, a game's page says in one line that its
text uses stand-in fonts, with the way to get your PSP's.

What stays the same:

- **Characters.** Each stand-in's characters follow a rule over public standards, computed from its source fonts'
  own character maps when the build makes it; no list of characters comes from the PSP's fonts
  ([the converter specification](../docs/cleanroom/PGF_CONVERTER_SPEC.md) gives every block and code page and why
  it is in or out). The Latin stand-ins have the 556 characters of the Unicode blocks Basic Latin, Latin-1
  Supplement, Latin Extended-A, Spacing Modifier Letters, General Punctuation and Letterlike Symbols and of the
  Windows code pages for Western, Central European, Turkish, Baltic and Cyrillic text, ISO 8859-16 and Mac Cyrillic
  that Liberation draws (Geist with Liberation Sans for what Geist lacks draws the same): Latin text of most European languages, the Cyrillic alphabets, `™`, `№` and `€`. The
  Japanese stand-in has every character of Shift JIS as PSP games write it (Microsoft's code page 932), including
  all 6,355 kanji of JIS X 0208 levels 1 and 2, every character of JIS X 0213 and of 23 further Unicode blocks (kana,
  radicals, kanji outside JIS, enclosed and squared characters, symbols, box drawing) that Noto Sans JP or M PLUS 1p
  draws: 15,631 characters. The Korean stand-in has all 11,172 Hangul syllables.
- **Sizes and line lengths.** Each Latin stand-in has its PSP font's family, style and nominal size, and the two
  test lines measured below (one sentence and one menu line) come out within 3 % of their width on a PSP in each of
  the 16 Latin faces. Other text can differ more. Digits in the sans-serif
  faces all have the PSP's width. Japanese kana and kanji are 18 pixels wide, as on a PSP, and Hangul syllables
  18.3 pixels on average against the PSP's 18.4.

What changes:

- **Letter shapes.** The text looks like Geist, Liberation Sans and Liberation Serif (Latin), Noto Sans JP (Japanese)
  or Gowun Dodum (Korean), not the PSP's fonts. The 191 Korean-font characters Gowun Dodum draws wider than a
  full-width cell (squared units such as `㎒`, circled and parenthesized letters and numbers, `℡`) are narrowed to
  one cell, as the PSP's Korean font draws them.
- **Capitals against small letters.** The Geist faces (`ltn0`, `ltn4`, `ltn8`, `ltn12`) give every character the
  PSP font's advance, so their small letters, capitals, digits, sentences and menu lines are as wide as the PSP's
  (within 0.02 %, the rounding of the sums). In Liberation's faces capitals are wider, compared with small letters,
  than in the PSP's, and the spacing splits the difference.
- **Weight of the serif faces.** The serif stand-ins (`ltn1`, `ltn3`, `ltn5`, `ltn7` and the same four of the
  smaller size) carry 6 % to 30 % more ink per letter than the PSP's, because the PSP's serif faces are lighter than
  Liberation Serif. Measured on 2026-11-07 on the PSP-3000's files described under "Measured differences" below.
- **Weight of the sans-serif faces.** The sans-serif stand-ins carry the PSP fonts' ink per letter within 2 %, with
  their x-height and cap height on the PSP font's rows.
- **Japanese weight and Latin letters in Japanese text.** The Japanese stand-in is Noto Sans JP's regular weight;
  its stroke weight has not been compared with the PSP font's. Latin letters drawn with the Japanese font come from
  Noto Sans JP and are about 18 % narrower than the PSP's (9.7 pixels on average against 11.8).
- **Missing characters.** A character the stand-in lacks is drawn as the font library's replacement character: an
  underscore, unless the game chooses another. Where the stand-in lacks that one too, nothing is drawn. The Latin
  stand-ins lack 6 of the PSP Latin fonts' 322 characters: four combining accents, `Ӏ` and `∙`. The Japanese
  stand-in lacks 47 of the PSP Japanese font's 9,773: mathematical operators, punctuation, combining marks and
  letters of blocks the rule leaves out, and three characters neither source font draws. The Korean
  stand-in lacks 512 of the PSP Korean font's 11,836, all in U+1200 to U+12FF and U+1400 to U+14FF; Gowun Dodum has
  none of them.

### Measured differences

Measured on 2026-11-04 at `9ea3cc410` by reading each of the 18 fonts of one PSP-3000 (firmware 6.61) and the
stand-in that serves it through the player's own font reader (`src/rt/pgf_public.c`), with the stand-ins built by
`tools/ttf2pgf.py` with the Makefile's settings. Widths are the sum of the characters' advances, without spaces.
"Sentence" is `The quick brown fox jumps over the lazy dog.`; "menu line" is `NEW GAME  CONTINUE  OPTIONS  0123456789`.
The "2026-11-04" columns compare the stand-ins of that date with those recorded PSP widths (#2005); the "Earlier" columns are
the measurement of the stand-ins before them. Since 2026-11-19 the stand-ins' characters follow the public rule above
(#1300): the Japanese stand-in lacks 47 of the 9,773 instead of the "2026-11-04" column's 2,202, and among the characters
it gained is the trade mark sign `™` that games write in "Memory Stick™"; the Latin stand-ins lack 6 of 322. The faces
retuned on 2026-11-19 (`ltn0`, `ltn4`, `ltn8` and `ltn12`, now Geist, and `ltn6`, `ltn10` and `ltn14`) keep every
sentence and menu line within 3 % of those recorded widths (`tools/test_ttf2pgf.py`); their per-class numbers in the
table predate that change.

| PSP fonts | Earlier: characters lacking | Earlier: width against the PSP font | 2026-11-04: characters lacking | 2026-11-04: width against the PSP font |
| --- | --- | --- | --- | --- |
| `ltn0` to `ltn7` (larger Latin size) | 111 of 322: 95 Cyrillic letters; the symbols `№ ∆ ∙ √ ∞ ≈ ≠ ≤ ≥`; `ƒ ˆ ˜` and four combining accents (U+0301, U+0306, U+0308, U+0338) | One face for all eight. Sans-serif regular (`ltn0`): sentence −2.0 %, menu line −7.3 %. Serif faces (odd numbers): sentence +6.0 % to +13.8 %. Sans-serif bold (`ltn4`, `ltn6`): sentence −6.2 %, menu line −9.3 %. Capitals average 1.05 px narrower and digits 1.91 px narrower. | None | A face per font. Every sentence and menu line within 3 %: sans-serif regular and italic −1.7 % and +2.9 %, serif −2.1 % to +2.8 %, sans-serif bold and bold italic +0.4 % and −0.3 %. In `ltn0`, small letters average 0.27 px narrower and capitals 0.28 px wider; digits have the PSP's width. |
| `ltn8` to `ltn15` (smaller Latin size) | The same 111 of 322 | Sans-serif regular (`ltn8`): sentence −0.2 %, menu line −5.5 %. Serif faces: sentence +7.9 % to +15.9 %. Sans-serif bold (`ltn12`, `ltn14`): sentence −4.5 %, menu line −7.5 %. | None | Every sentence and menu line within 3 %: sans-serif regular and italic −1.1 % and +2.8 %, serif −2.0 % to +2.8 %, sans-serif bold and bold italic +0.2 % and −0.2 %. In `ltn8`, small letters average 0.14 px narrower and capitals 0.17 px wider; digits have the PSP's width. |
| `jpn0` | 6,128 of 9,773: 4,953 of the 7,919 kanji (the stand-in had the 2,965 level-1 kanji of JIS X 0208 and none of level 2), 263 enclosed and squared characters, 365 symbols, 84 Latin-1 and 71 other Latin and Greek letters, and smaller groups | Kana and kanji 6.00 px narrower each on average. Nominal size 12 points where the PSP font gives 10.125. | 2,202 of 9,773, all outside code page 932 | Kana and kanji the PSP's 18 px. Nominal size 10.125 points, as on the PSP. |
| `kr0` | 512 of 11,836, all in U+1200 to U+12FF and U+1400 to U+14FF | Hangul syllables 7.44 px narrower each on average. Nominal size 12 points where the PSP font gives 10.125. | The same 512 | Hangul syllables 0.04 px narrower on average. Nominal size 10.125 points, as on the PSP. |

## Your PSP's own fonts

For the PSP's original look, import the system fonts from your own PSP: the setup wizard's fonts step does it, and so
does `python tools/nk_cli.py fonts import <folder>` (see [System fonts](../docs/SETUP.md#system-fonts)). Imported fonts
are kept in your user data folder (`<user data>/fonts/v2`), not here. The project never includes, downloads or uploads
the PSP's fonts.

## How a game finds its fonts

When a game asks for one of the PSP's system fonts, it gets your imported copy of that font first. A Latin font you
have not imported is served by your nearest imported font of the same size, and otherwise by the project's face for
that font (`nkltn5.pgf` for `ltn5`, `nkltns.pgf` for `ltn8`, and so on); a Japanese or Korean font you have not
imported is served by `nkjpn.pgf` or `nkkr.pgf`. The full order, and how to see which file serves each font, is in
[System fonts](../docs/SETUP.md#system-fonts). The log has one `flash0: game opened` line for each font a game opens,
with the file that serves it.

The `SR_FONTDIR` environment variable points the runtime at another folder instead of the one next to the program. A
folder that is missing or cannot be read is reported as an error; nothing quietly takes its place.

## The earlier comparison with PPSSPP's fonts

Before the project made its own fonts, it compared the replacement fonts that PPSSPP ships. This project does not use,
copy or distribute those files. Their origins (conversions of Source Han Sans and Ume Gothic, renamed to match the
PSP's font names) and the exact bytes compared are recorded in
[docs/provenance/FONT_ORIGINS.md](../docs/provenance/FONT_ORIGINS.md).
