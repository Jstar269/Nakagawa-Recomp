# Player UI design system

The visual spec for the native player's launcher UI (the only launcher since v0.0.1; the old renderer was removed
in #2071). It is the reference every
screen lane builds against: Library and Title detail (C5, built), Settings (C6), first run (C7) and error dialogs
(C8). The tokens and components it names live in code:

| Layer | File | Holds |
| --- | --- | --- |
| Tokens | `src/ui/nk_ui_theme.h`, `src/ui/nk_ui_theme.c` | colours, spacing, radii, borders, control sizes, layout grid, motion, font slots, type scale |
| Components | `src/ui/nk_ui_widgets.h`, `src/ui/nk_ui_widgets.c` | button, game card, add card, hero, status pill, tag, badge, eyebrow, card, divider, top bar, prompt bar, vector art |
| Core | `src/ui/nk_ui.h`, `src/ui/nk_ui.c` | layout (Clay), text runs, the focus ring, frame text storage, custom elements |
| Screens | `src/player/ui/scr_*.c` | compose components; never pick raw colours or sizes |

It follows the owner's interactive prototype (version 8) and the "Player" boards of the design canvas, both private.
Where this page and the code disagree, the code is current and this page is updated in the same change.

Read this page before you change anything the launcher or the in-game overlay draws. Every token is also listed in a
machine-readable block at the end, the [Token record](#token-record), with the source symbol it comes from and the
text-on-background pairs the UI draws. `PlayerUiDesignTokenTests` in `tests/native/test_player_ui.py` reads that
block and the C source and fails when they differ, when a colour literal in the UI source is missing from the
record, or when a pair falls below its [contrast](#contrast) target and is not a [known shortfall](#known-shortfalls).

## Principles

- **One family of surfaces.** The shelf and settings share a navy ground and mint actions.
  A game page picks its ink, ground and accent from a small sample of its picture. The picture covers the
  page, and the text and the buttons lie at the bottom left. The shade under them is painted into the picture
  once (`nk_ui_image_scene`), so the page draws one opaque image. A title too long for one line takes two
  before it gets smaller: the second starts after its colon, or both are about as long. Performance mode
  has the same game page and omits the shelf's waves.
- **Controller first.** Every action is reachable with a D-pad and two buttons, focus is always visible, and the
  prompt bar names the buttons that work on this screen. Nothing needs a pointer or hover.
- **Status is a word and a shape, then a colour:** `●` Ready, `▲` needs setup, `◆` experimental, `?` untested,
  `✕` unsupported. Colour never carries meaning alone. Without a record or a seen boot, the question mark and
  words use `muted` on library tiles, the game page and the add-disc card. On the tile's `surface_raised`, this
  gives 7.07:1 contrast. The disc ID uses the same muted colour. A seen boot keeps the violet experimental diamond.
- **Honest copy.** Words describe what the build does today. Compatibility words come from data
  (`docs/COMPATIBILITY.md`), never from layout code.
- **Bring your own game.** No game data, art, music or fonts ship with the player; placeholders say where the
  user's own disc art will appear.
- **Say it once, where the user decides.** The build tools question says what it downloads, from where
  and how big it is.
- **No console trade dress.** No PSP system icons, sounds or names, no XMB-style horizontal category bar. The
  waves, the palette and the seasonal arc are the project's own.
- **No key-file UI anywhere.** The player decrypts the user's own disc with built-in tables (#1494) and reads no key
  file. No screen, step, setting, dialog or path row asks for, finds or names a key file. A disc whose program
  is encrypted gets the plain note the host supplies ("Nakagawa decrypts this game's program from your own disc, on
  this device"), and one it can't decrypt gets the named reason.

## Tokens

### Colour

| Token (`NkUiTheme`) | Value | Use |
| --- | --- | --- |
| `surface` | `#081222` | page background |
| `surface_raised` | `#14243B` | cards, panels, prompt bar |
| `surface_high` | `#21354D` | chips, focused secondary button, focused row |
| `line` | `#34455D` | hairlines, card edges |
| `line_strong` | `#536780` | control and chip borders, focused card edge |
| `selected_neutral_edge` | `#889DB5` | neutral selected value and scroll thumb |
| `selected_neutral_edge_dimmed` | `#778AA3` | edge of an inert selected value |
| `paper` | `#F5F8FF` | primary text |
| `welcome_intro` | `#E3EAF2` | welcome tagline |
| `welcome_edge` | `#8A95A5` | secondary buttons on the welcome page |
| `muted` | `#B5C5DA` | secondary text and copy labels |
| `dim` | `#98A7BC` | disabled controls and footnotes |
| `accent_dark` | `#80F6DA` | primary actions, current selection and progress |
| `focus` | `#80F6DA` | keyboard and controller focus ring |
| `ink` | `#071927` | text on an accent fill |
| `accent_hover` | `#ACFFEB` | primary button under the pointer |
| `accent_pressed` | `#59CBB5` | pressed primary button |
| `pressed` / `pressed_danger` | `#21354D` / `#2A1A1C` | pressed secondary or row / danger button |
| `ready` | `#2DD4BF` | ready status |
| `warning` | `#FFDA87` | needs setup |
| `info` | `#C29AF4` | experimental features and notes |
| `error` | `#FF9D97` | unsupported, failed, remove |
| `scrim` | ground at 78% | over the frozen game frame behind the in-game overlay (`src/rt/gui.c`); the launcher's dialogs draw no scrim (see [Loose ends](#loose-ends-in-the-code)) |
| `art_scrim` | ground at 72% | under a badge on title art |
| `art_label` | `#C9D6E3` | captions over title art |
| `placeholder` | `#3A4552` | art placeholder outline, inactive glyph dots |
| `capture` | `#223046` | control waiting for input |
| `accent_light` | `#2F6FD0` | accent on a light surface, the website's light accent (4.9:1 on white; reserved, the UI has none) |

### Spacing, radii, borders

- Spacing is a 4 px scale: `NK_UI_SPACE_1` 4, `_2` 8, `_3` 12, `_4` 16, `_5` 20, `_6` 24, `_7` 32, `_8` 48, `_9` 64.
- Radii: chip 4 (pills, badges), control 8 (buttons, rows), tile 12 (cards, panels, hero), dialog 16, pill (full).
- Borders are 1 px hairlines (`NK_UI_BORDER_HAIRLINE`). Rounded borders draw straight runs plus antialiased quarter
  rings; every edge rounds to whole device pixels at every UI scale.
- Elevation is a colour step plus an edge: 0 page; 1 card (`surface_raised` + `line`); 2 control or focused row
  (`surface_high` + `line_strong`); 3 dialog (`surface_raised` + `line_strong` over the scrim).

### Type

Fonts are SIL OFL 1.1 files in `assets/fonts/ui/`, registered in nine slots (`NK_UI_FONT_*`); every face falls
back to Geist, then Noto Sans JP, then Noto Sans KR for the Hangul the others lack. The two Noto faces,
most of the set's bytes, are each read only when text first needs a character no loaded face has
(`nk_ui_ttf_add_font_deferred`, #4027). That text waits, so it draws with the face from its first frame.
Each deferred face keeps the copies from every folder: if one cannot be read, the next is tried (#5934).
A library of Latin names reads neither, and Japanese text never reads the Korean face. Sizes are logical px; tracking is CSS
letter-spacing (it follows every character).

| Role (`NK_UI_TYPE_*`) | Face | Size / line | Tracking | Use |
| --- | --- | --- | --- | --- |
| `DISPLAY_XL` | Chakra Petch Bold, caps | 40 / 44 | 0.04em | first-run headline |
| `DISPLAY` | Chakra Petch Bold, caps | 30 / 32 | 0.04em | screen names (LIBRARY, SETTINGS) |
| `WORDMARK` | Chakra Petch Bold, caps | 18 / 20 | 0.06em | NAKAGAWA RECOMP in the top bar |
| `TITLE_XL` | Geist SemiBold | 30 / 34 | 0 | a game's name on its page |
| `TITLE` | Chakra Petch Bold | 22 / 28 | 0 | dialog and panel titles |
| `HEADING` | Geist SemiBold | 17 / 24 | 0 | card headings |
| `TILE_TITLE` | Geist SemiBold | 15 / 18 | 0 | whole game names in the library |
| `BODY_L` | Geist | 17 / 26 | 0 | lead paragraphs |
| `BODY` | Geist | 15 / 22 | 0 | running text |
| `BODY_S` | Geist | 14 / 21 | 0 | card paragraphs |
| `CAPTION` | Geist | 13 / 19 | 0 | hints, counts, notes |
| `FOOTNOTE` | Geist | 12 / 16 | 0 | sources and fine print. Use `muted` on panels, including the in-game overlay, and `paper` over waves |
| `LABEL` | Geist SemiBold | 12 / 16 | 0 | buttons, prompts, tabs |
| `LABEL_L` | Geist SemiBold | 14 / 18 | 0 | the large primary button |
| `LABEL_S` | Geist SemiBold | 11 / 14 | 0 | chips, card meta rows |
| `EYEBROW` | Geist SemiBold, `muted` | 11 / 14 | 0 | section headers |
| `MICRO` | Geist Mono Medium, caps | 10 / 12 | 0.08em | badges over art |
| `TAB` | Geist Mono Medium | 17 / 22 | 0 | compact top bar tab |
| `TAB_WIDE` | Geist Mono Medium | 20 / 24 | 0 | compact top bar tab |
| `BRAND` | Chakra Petch Bold | 20 / 24 | 0.06em | compact top bar wordmark |
| `BRAND_WIDE` | Chakra Petch Bold | 24 / 28 | 0.06em | compact top bar wordmark |
| `DATA` | Geist Mono | 12 / 16 | 0 | disc IDs, figures, paths |

Labels, chips and eyebrows are drawn in caps (`nk_ui_caps`); the words stay sentence case in data.

### Text: wrapping and length

- **Which roles wrap.** `nk_ui_type` turns wrapping on for `TITLE_XL` through `FOOTNOTE` (titles, headings and
  running text) and off for the display roles, labels, `EYEBROW`, `MICRO` and `DATA`. A screen may turn it on for one
  run, as the error card does for its `DATA` details box.
- **Long text that can be read elsewhere** (a value with its own editor or detail page, a log
  line) is shortened with `nk_ui_text_clamp`: it keeps as many whole lines as the call allows and ends the last in
  an ellipsis.
- **Library titles** wrap in full with `nk_ui_text_wrap`. A word wider than its column breaks between letters.
  Each row takes the height of its tallest caption, including any file label. Moving focus leaves the row in place.
- **A path** wraps whole after its separators (`nk_ui_text_break_path`), or, where it has only so many lines, loses
  its middle and keeps its end, the file's name (`nk_ui_text_clamp_path`).
- **Text with nowhere else to be read** wraps whole, and the page or card it sits in scrolls when it is taller than
  the room between the bars (see [Layout grid](#layout-grid) for the cases at larger text sizes).
- Wrapped text stays inside its box and keeps its wrapped height when a column is overfull (see
  [Layout grid](#layout-grid)).
- **Pending.** A long value that wraps inside the Settings options detail panel, and a panel whose text scrolls when
  it is taller than its room, are in [#2754](https://github.com/Jstar269/nakagawa-recomp/pull/2754), a Draft
  that is not on `main`; this page describes `main`.
- The launcher ships one English catalog for screen and shared-widget text.
  [Adding launcher strings](../CONTRIBUTING.md#launcher-strings) describes the catalog and the pseudo-translation check.
  [#2953](https://github.com/Jstar269/Nakagawa-Recomp/issues/2953) tracks the in-game overlay and messages produced outside the launcher screens.

### Focus

- The ring is drawn by the core outside the focused element, so the layout never moves when focus moves: 3 px
  `focus`, 3 px gap, radius = the element's radius + 6, and a dark edge: the gap and 1 px outside the accent are filled
  with `surface`. It is drawn as Clay floating elements on the control, over everything else and clipped like the control, so a control half scrolled out of a list shows half a ring
  (`test_focus_ring_floats` in `tests/native/test_nk_ui_core.c`).
- The dark edge keeps the ring at 4.5:1 or more on any ground (#4573). It is counted by what touches what:
  - The accent touches only its dark edge, inside and outside: 14.4:1 on a wave, a panel, a picture or anything else.
  - On a light picture the edge must also stand out from the picture: 18.7:1 on white.
  - On a black picture or a panel the edge disappears and the accent is seen against the ground: 16.1:1 on black,
    12.0:1 on `surface_raised`, 9.6:1 on `surface_high`.

  Past the edge, the brightest wave is 6.2:1 from the accent. On a middle grey the ring is told by its own two colours. The ring reaches 7 px out, inside the 8 px
  (`NK_UI_FOCUS_RING_OUTSET`) that a scroll shows around a control. At every scale the edge,
  the accent and the gap are each a whole number of device pixels, at least one, counted from the control's drawn edge.
  The gap therefore never covers the control's own edge, and a primary button, which has the accent's own colour, never
  joins its ring; at half size, 640x480, the three are 1, 2 and 1 pixels, the whole 8 px. `test_focus_ring_contrast` in
  `tests/native/test_launcher_secret.c` computes the figures from the colours of every launcher theme and checks the
  edge and the gap round a primary button, in both rings, at eight window sizes, at every width from 640 to 1279 and at
  every display scale from 100 to 400 %; `test_focus_ring_shows_whole` in
  `tests/native/test_player_screens.c` checks lists' first and last rows and the library's tiles. The game's own
  dialogs, save list and keyboard (`ace_ui.c`) draw no ring: the
  chosen button, row or key has an accent fill and edge on their own panel, at least 4.5:1 over a white picture.
- The ring is one element whichever control has it, so when focus moves Clay sees it change parent and eases it
  across over `NK_UI_MOTION_FAST`. A control that was not on screen in the last frame, a new page's, gets a new ring
  at once rather than one flying in from the last page (`test_focus_ring_moves`).
- High-contrast focus (`NkUiPrefs.high_contrast_focus`): a 4 px white ring between 2 px black keylines, each a whole number of
  device pixels counted from the control's drawn edge, as in the standard ring. The
  launcher and the in-game menu draw it when Settings > Accessibility > Contrast is On, or Automatic while
  Windows uses a contrast theme. The launcher passes the choice to the game as `SR_HIGH_CONTRAST_FOCUS`
  (`on`, `off` or `system` for Automatic).
- While touch is the active input (`NkUiPrefs.touch`) no ring is drawn, the high-contrast one included: a tap moves
  no focus a person follows. Focus itself stays where it is, and the first key or pad press draws its ring again
  (`test_focus_ring_waits_for_keys_after_touch` in `tests/native/test_nk_ui_core.c`).
- A focusable control calls `nk_ui_register_button` and, when focused, `nk_ui_focus_ring(ui, id, radius)`. A focused
  secondary button also fills with `surface_high`; a focused card's edge becomes `line_strong`.
- Up and Down on the D-pad or arrow keys take the next row first, then use alignment and distance to choose a
  control on it. They visit the rows clipped at either end of a scrolling list before leaving it. For a button
  taller than the viewport they start at the near edge and scroll through to the other edge.
  Left and Right cross between parallel lists. Cards that scroll together, as in Controls, mark
  their buttons with `NK_UI_BUTTON_LEFT_COLUMN` or `NK_UI_BUTTON_RIGHT_COLUMN`. Vertical moves stay in that
  card until they reach a shared row, including the first row of actions when the buttons wrap.
  A row scrolled partly behind a tab strip counts as beside a tab only where the two are visible together.
- A named neighbour (`nk_ui_register_button_between`, `nk_ui_button_between`) takes precedence when it can take
  focus, even out of view. The move scrolls it in. For example, Down from each Enhanced tab enters the first
  row of the list (`NkUiSection.down`). On a game's page, Up from the next card visits the last line of actions
  when they wrap, including Build for other devices on its own line, or Play online below them when enabled.
- A control that a scroll container clips away whole is otherwise reached only from inside that container, whose
  rows scroll it into view, never from a control outside it. A scroll container knows the one it sits in
  (`NkUiFocusScroller.parent`), and a control in the inner one counts as inside the outer one: the last row of a
  list in a page that scrolls reaches the button under the list while the page has that button out of view
  (`test_nested_scrollers` in `tests/native/test_nk_ui_focus.c`).
- A control made of several pointer targets (a row of values) registers the row as the focus stop and each target
  with `NK_UI_BUTTON_POINTER_ONLY`: a press focuses a target and its release activates it, no move, Tab or first
  focus lands on it, and the screen hands focus back to the row.
- The pointer is the other way in: a press focuses the control under it, and the release on the same control
  activates it. Clay finds what is under the pointer from the last layout (`Clay_SetPointerState`, every frame),
  inside clip containers, so a control scrolled or clipped out of view takes no click, and only controls of the
  active scope respond: nothing under a dialog. A button with `NK_UI_BUTTON_ROW` keeps Left and Right in
  its row, so a row of actions under cards of different heights is walked end to end.
- When the screen changes and the old focus is gone, focus lands on the page's first enabled control that may be the
  default: the title page's PLAY or BUILD GAME, the new card after ADD TO LIBRARY. Top-bar tabs
  (`NK_UI_BUTTON_NOT_DEFAULT`) and danger buttons never are; a screen whose only control is a danger button (CANCEL
  BUILD while a build runs) starts with nothing focused, and a move reaches it. PLAY or BUILD GAME gets focus back
  when it comes back on after STARTING… or a package check, unless the user moved meanwhile.
- When the focused control goes or turns off and its page stays, one more press must not change something the player
  did not choose (#5914). Focus goes to the nearest control in the same scroll container, then in the one around it,
  that changes nothing: no switch, no control that owns Left and Right, none a screen names with
  `nk_ui_focus_changes` (a button that steps a value), no danger button and none that is `NK_UI_BUTTON_NOT_DEFAULT`.
  With none there, it is the page's default control, else its first one, that changes nothing
  (`test_stand_in_changes_nothing` in `tests/native/test_nk_ui_focus.c`).
- A button whose own action takes a while (REFRESH in the news) is `NK_UI_BUTTON_BUSY` meanwhile, not
  `NK_UI_BUTTON_DISABLED`: it looks turned off and a press does nothing, but it keeps the focus.
- Back from a page or a card, focus is on the row that opened it (`player_ui_flow_focus`).
- A page's Back is the arrow in its header (`scr_flow_back`), which takes the focus as a button does. A page with the
  arrow has no Back button of its own: where a section below lists BACK among such a page's buttons, it is the arrow.
  A question has no arrow and keeps its safe answer as a button, and a setup step keeps its Back.
- The list of games and files to add scrolls, and has all of them. Where one column cannot show every game, a wide
  window has as many columns as fit at 360 px each. Page Up, Page Down and the pad's triggers move by a screen, past the
  end to the button under the list; Home and End go to its first and last row (`player_ui_collection_window`).

### Scrolling

A list longer than its room is a scroll container (`NkUiLayout.scroll`), scrolled by Clay
(`Clay_UpdateScrollContainers`, every frame, with the time since the last one): a wheel notch over it moves it 48 px,
three of its 16 px lines; a drag with the mouse held, or a finger, moves it with the pointer and a fling keeps going a
moment. A press and a release on the same control are a click, however far the pointer went between, unless it scrolled
something by more than 8 px: that was a drag, and no click. The drag counts from where the pointer went down, and one
over before a frame could show it counts by what it would have scrolled. Where nothing can scroll, or the page is
already at the end the pointer pulls towards, nothing moved, so the click counts: ignored, it would look like a dead
button. A press on a list a fling still moves stops the list and does nothing else, focus included; a press elsewhere
acts as ever. A drag goes on from where the page puts itself (focus brought into view, a new line followed), and only
the pointer's own part, past the same 8 px, is the player's scrolling (`nk_ui_scrolled_by_player`). A control inside it
that takes focus, by key, pad or pointer, is scrolled fully into view, by the least it takes; a pointer's only when it
is let go (and not after a drag), since a control that scrolled away under a held press would lose its click. Focus
a page gives under a held press (`nk_ui_focus`, as a pressed value that hands it to its row) waits the same way. A page
that scrolls a list by itself, to show or to settle a row, waits for the release too (`nk_ui_pointer_held`). Where
scroll containers nest (a list inside a page that scrolls, up to `NK_UI_FOCUS_SCROLL_DEPTH` deep) every container around
the control scrolls, the innermost first, each to show what the one inside it shows of the control. A control can name
an element around it, such as its card (`nk_ui_focus_shows`): focus moved to it then shows the whole element where it
fits, else the control and as much of the element above it as fits. What lies above a page's first
control takes no focus, so a move or Tab to that control shows the page's top with it when both fit, and Up from there,
whether it leaves the page or finds nothing, scrolls the page to its top (#5337). A click never moves a page whose
control is whole in view, though the ring around it is cut (`nk_ui_focus_press`), and a layout that moves the control
after it, as a card that appears above does, is followed so the control stays under the pointer (#4833), or whole in
view where the same layout made the view too short for that (a window or text size change); a control the
edge cuts is shown alone. A move is judged on the layout
before it, and a page that describes its focused control changes height with the focus, so the two layouts after a
focus change bring the focused control into view again where they put it (`NK_UI_FOCUS_REVEAL_FRAMES`). Later, a
page can still change shape under the focused control on its own (a card appears above it, or a library refresh
moves the title page's Play mode beside PLAY): a focused control the screen showed whole that a layout moves out of
view is scrolled back into view, focus unchanged, while one the user scrolled away from stays where they scrolled.
When the focused control itself goes (a card replaced or removed under it) or turns off, focus falls back to a
stand-in (see Focus), and that control is scrolled into view as a move would scroll it.

A page opens at its top, its first line in view, whichever control its first focus is on (#4817): when the page
changes, the player calls `nk_ui_open_page`, which stops any glide, puts each container at its top and leaves focus where
it is, below the edge or not, until the user moves or presses. Coming back to a page is the exception: the control the
user left it by is scrolled into view (`nk_ui_focus_return`). What goes on below the edge shows a scroll bar, a card
page's card included. A card page whose buttons would lie under the edge keeps them in a foot that does not scroll
(`scr_flow_begin_footed`, `scr_flow_foot`), and Down takes each row of the card, cut off or not, before the foot. The
running build follows its newest line of output, even when that moves the title out of view. Scroll away
to read earlier lines. Scrolling back to the newest line or the end resumes following.

Online play and Local play keep the heading and the decision buttons in view. The text between them scrolls
in its own box, including the room search and its results on Local play. Page Up and Page Down or the pad's
triggers scroll the box. On the keyboard forms at 150% text, the small label sits beside the title so the
first line of help fits above the field, the reason for a refusal and the keys.

A button whose action can't be undone carries `NK_UI_BUTTON_FINAL` (#4318): it counts only a press that began once it
had been on the screen for a second (`NK_UI_FINAL_WAIT_S`), from the pointer, a finger, the keyboard and a controller
alike, so that nobody gives such an answer before they could read the question. An earlier press does nothing, and one
held from before does not count when it is let go. The button looks as it always does, and Cancel or Back answers at
once. A host that draws only when something changes says how late it is with `nk_ui_input_read`. DELETE EVERYTHING,
REMOVE (from the library), DELETE WITHOUT A BACKUP (#5807), REMOVE FONTS, REMOVE TOOLS, CLEAR SHARED LIBRARY CACHE,
STOP GAME, QUIT and the pause menu's quit question have it, and so has RESET AND KEEP A BACKUP, which moves all the
user's data away. DOWNLOAD COVER
ART and SHOW NEWS have it while they are off (`scr_wizard_online_switch`), because they let Nakagawa connect with no
further question; turning them off needs no wait. DOWNLOAD has it on the Cheat database page, in the build tools'
question and for a found update. Every other `DANGER` button stands in `FinalButtonSourceTests`
(`tests/native/test_player_ui.py`) with the reason why it needs none.

Page Up and Page Down (the pad's triggers) scroll a card page's card where the page has no other use for them.

The pad's right stick scrolls without moving focus, up to 1200 px a second in proportion to the push
(`NK_UI_EV_SCROLL`): the innermost container around the focused control that has room that way, or the largest one on
the screen when the focus is in none that scrolls, and never a page behind a card. The next move brings the focus back
into view, one with nowhere to go too.
A list that is only read (a game's achievements) is one focus stop (`NK_UI_BUTTON_READS`): Up and Down scroll it
through before they leave it at its ends, Up from below enters it at its end, and a click never focuses it. Page Up and
Page Down (the pad's triggers) scroll a game's page (#5916).
While a list, or anything else, still moves, the launcher draws at the display's own rate: after a frame it waits only
for what is left of the display's frame (`nk_ui_frame_wait_s`; 60 Hz where the rate is not known), then for input again
once everything has settled (`player_ui_nk_wait_ms`). A wheel over anything else is
the screen's own: the library turns its page with it. Only the lines a long list shows are laid out, with spacers
for the rest, so its length costs nothing (`test_scroll_container` in `tests/native/test_nk_ui_core.c`).
The library and the list of games to add draw only the rows near the screen. Scrolled further than that, by stick,
wheel or finger, the focus goes to the game in the middle of the screen (`nk_ui_focus_scrolled`) and nothing scrolls
back. Another window or text size keeps the focus on its game and scrolls to it. Up and Down from a control that is
scrolled out of view stay in its list, and do not go to the header or the footer that now lies under it.

The library pages instead of scrolling. Its pager is the controller's way through a large library (a trigger is a page,
and a page's cards are the D-pad's whole field), and only the page shown reads its disc icons and checks its packages,
so a page costs what a small library does; a scrolled grid would read every icon it passes.

### Hover and press

Hover and press are looks for the pointer, never needed to use the launcher. While the pointer is over a control
and was the last input, the control shows hover: a secondary, danger or tab control fills with `surface_high`, a
primary button with `accent_hover`, a card fills with `surface_high` and its edge becomes `line_strong`, and the
add card fills with `surface_raised`. Held down on the control it went down on, it shows press: `accent_pressed`,
`pressed_danger`, or `pressed` for every other control (the add card: `surface_high`). A key or a pad button hides hover until the pointer moves
again, and the pointer leaving the window clears it. A finger leaves after the tap or drag. A cancelled
touch never clicks. A pen can still hover. Hover never moves focus, and only the ring shows focus
(`test_pointer_hover_and_press` and `test_pointer_respects_clip` in `tests/native/test_nk_ui_core.c`).

### Layout grid

| Measure | Value |
| --- | --- |
| Top bar / prompt bar | 64 / 56 px, separated from the body by a `line` hairline |
| Page gutter | 32 px; 16 px below 900 px wide (`NK_UI_GUTTER`, `NK_UI_GUTTER_NARROW`) |
| Body padding | 24 px top, 16 px bottom; 16 px between blocks |
| Library grid | At 100% text aim for 177 px per column including a 20 px gap, 158 px including a 16 px gap on smaller windows. In portrait use two columns with a 14 px gap where they fit. In a window larger than 1280 x 800 columns and icons grow by the smaller of width / 1280 and height / 800, to the power 0.75 (`library_growth`), whatever the display's scale. |
| Game card | The disc icon and the full name share a left edge. Where the whole library fits on the page, its icons are as large as that allows, up to 288 by 160 px times the window's growth. With one to eight games the rows are centered. Only real copy information is shown. |
| Title detail | 520 px aside (at most 45% of the body) and a growing column, 32 px apart; hero at 480:272 |
| Minimum target | 44 px high (`NK_UI_CONTROL_HEIGHT`); large 52, small 34, or 44 while the player uses touch (`nk_ui_small_height`) |
| Safe area | nothing closer than 16 px to a window edge |

Layout is logical px; the UI scale (Auto follows the display, or 100/125/150/200%) gives the device density, and
the logical width decides the columns. The text size (`NkUiViewport.text_size_pct`) scales type
alone, on top of the density: each run is measured, given its letter spacing and line height, and drawn at
`size x density x text size`, while boxes, gaps, padding and the logical size keep the density alone, and the layout
reflows around the larger text. At 100% every screen is laid out exactly as before. A component designed around one
line of text (a button, chip, badge, tab, row) keeps its height while the line fits with a quarter of a line above
and below it, and grows past that (`nk_ui_line_box`); at 150% that is a chip or badge, never a button. Screens
reserve room for text from its own measurements (`nk_ui_text_width`, `nk_ui_button_width`, `nk_ui_line_height`),
not from constants. At a larger text size:

- a column sized for its words grows to the widest of them (check rows, the setting rows' button column, the licence
  card, the Controls page's CONTROLLER and KEYBOARD pair and stick button, and its two columns of bindings, for
  which the page's 1120 px column grows into the room beside it);
- a PSP control's name on the Controls page that still does not fit beside its binding wraps onto a second line, so no
  row is cut and no two rows read the same (#5354);
- a row of buttons wraps onto a second row when it would run past its column (`nk_ui_flow_begin`: the Settings
  actions, the title page's actions);
- the setting rows on Accessibility, the online options, Updates and build tools put each sentence under its
  button, at the full width, when beside it a sentence would be cut, and there it wraps whole;
- the Library's narrowest card grows with the text, so fewer columns fit and a page holds fewer cards
  (`player_ui_library_window`), and its heading row leaves the LIBRARY heading out when the row's controls
  would not fit beside it (the tab names the page);
- the prompt bar's hint ends in an ellipsis in the room the prompts leave;
- a page body (Library, title page, Settings, About) or a flow card taller than the room between the bars scrolls
  there, over the card's foot where it has one, and a control taking focus scrolls into view. The title page's body scrolls at any text size, because what
  a game's page shows varies (#2245); the screen tests check that its fullest form scrolls at 1280x720 with the
  prompt bar whole.

The launcher offers Text size under Settings > Accessibility. The in-game overlay stays at 100%.

The launcher checks the device and window each frame, including after a display or scale change.
`player_ui_compact` uses window pixels divided by display scale, before Interface size.

- Roomy starts at 1280 x 720. Desktop windows keep this layout even when they shrink. A larger window
  keeps its density and gains room. A phone or tablet with at least 1280 x 720 dp also uses Roomy.
- Compact starts at 960 x 540. TVs and smaller touch windows use it. A handheld uses it until the
  window fits Roomy and exceeds 1280 dp wide, which we treat as a docked monitor. Automatic fits the
  page to the safe area. Interface size can set the density in either layout up to the page limit.
- Compact cards start at 196 px. Names take one line with an ellipsis. After the heading, bars and demos,
  the art takes the remaining height in two rows. At 960 x 540 there are four columns, at 960 x 720 three,
  and at 1200 x 540 five. Larger text can cost a row or column.

The window used for layout is its safe area
(`SDL_GetWindowSafeArea`, `player_ui_safe_pixel_rect`): on Android the app draws edge to edge, so the launcher lays
out and draws inside the area the system bars, the gesture-navigation insets and a display cutout leave, and pointer
positions are taken from that area's corner (`nk_ui_sdl_input_set_event_origin`). The page colour still fills the
whole window. On the desktop the safe area is the whole window. Clay clips at most 100 containers per layout: shorten
long text with `nk_ui_text_clamp` instead of clipping it, but only text the player can read whole another way (a
value with its own editor or detail page); text with no other place to be read wraps whole on a page that scrolls.
One exception is by design: at the design text size a setting's sentence beside its button is clamped to two lines,
so the rows keep their side-by-side layout (Settings > Enhanced uses compact value rows and one focused-option detail panel instead). Settings > Online and developer is not part of that exception
(`WizardColumn.whole`): its sentences say what connects, so beside its button each wraps whole and its row grows
(#5833). Above the design text size, a sentence that would be cut makes the rows stack, and under its button the
sentence wraps whole.

A word wider than its whole box (a folder's name, a long identifier) would still run past it, as the layout wraps
only between words: text that can hold one goes through `nk_ui_text_break`, which breaks such a word across lines
of the box's width and leaves every other word to the layout.

Wrapped text stays inside its box. Clay adds a run up word by word, and a text backend measures in whole pixels, so
words measured one at a time, each with a lone space, fell short of the line as drawn (8 px for a ten-word line of
14 px Geist): a line was kept that ran into the padding beside it, and a one-line run's box was narrower than its
glyphs. `nk_ui_clay_measure` therefore counts a word as the growth of its line (the line up to the word's end, less
the line up to the end of the word before it, less the lone space Clay adds), measured from the line's start or, in a
long line, from a word at most 256 bytes back. The words of a line add up to what `nk_ui_text_clamp` and the
renderer measure for it.

Wrapped text keeps its wrapped height when its page is overfull. Clay took a paragraph's minimum height before
wrapping, as one line, so compressing an overfull column squeezed the paragraph back and the next block painted over
its later lines; the vendored `clay.h` carries the wrapped height into the minimum (`third_party/clay/PROVENANCE.md`).
Clay's layout errors are for developers: the launcher writes each one to the developer log (`ui` source) with Clay's
own text, and the in-game overlay writes it to stderr, once when it starts and not again while it repeats frame after
frame. A duplicate id, a floating element without its parent, or a percentage over 100% still lays out a whole frame,
so that frame is drawn. Every other error leaves elements, words or memory out of the layout; that frame is dropped and
the window shows the ground colour until a whole frame comes back (`test_layout_errors_reported` in
`tests/native/test_nk_ui_core.c`).

`test_every_screen_fits_the_window` in `tests/native/test_player_screens.c` lays every screen out in launcher windows
of 1280 x 720, 960 x 540, 1366 x 705 and 853 x 480 pixels and fails when a box or text run leaves the window or text
is painted over.

### Motion

Tokens are in seconds (`NK_UI_MOTION_*`): fast 0.12 (focus, press), base 0.20 (toast, tab rule), slow 0.50 (art
crossfade); art appears after a 0.6 s rest. The preview-music tokens (after 1.1 s, fading in over 1.0 s and out
over 0.45 s) are reserved: the player has no preview music. The waves step at 30 Hz. After 30 seconds without input
(`NK_UI_WAVES_REST_S`) they stop where they are and the launcher sets no wake for them; the next press, pointer move or
push of the stick moves them on from there, with no jump (#4027, `test_waves_rest_without_input`). Reduce motion (the setting, or
with it on Automatic, Windows' Animation effects turned off or Android's Remove animations on) makes every duration a cut and holds the waves on one
frame. Nothing ever needs motion to be understood.

The art rest: once focus has rested on a game's card for 0.6 s (`NK_UI_MOTION_ART_REST`), the player reads that
disc's PIC1 and it fades in behind the library over slow (`nk_ui_backdrop`), over the waves and under a scrim of the
page colour. Moving on fades it out, so browsing past cards reads no pictures and changes nothing behind them. The
scrim is solved for every step of the fade so that a white picture over the brightest waves stays as dark as the
waves' own limit, and every text colour keeps its contrast (`nk_ui_backdrop_scrim`, `test_backdrop_rests_and_fades`).
The demos (their art is the project's own drawing), the find box and Reduce motion leave it out: it is decoration.

The launcher's loop asks nk_ui how long it may wait for input (`nk_ui_wait_s`, `test_wait_follows_motion`): one
display frame while something moves, until the waves' next 30 Hz step while they play, else 50 ms. It used to wait
50 ms whenever nothing scrolled, so the waves stepped at 20 Hz.

Every wake lays the frame out, but the launcher presents it only when something changed (#4027), as the pause menu
does: when an event reached the loop (input, focus, a window, display or render-device change, a worker's result),
when the frame's draw list differs from the one the window shows (`nk_ui_draw_list_digest`, with the window's size
and ground colour), or once a second (`PLAYER_LAUNCHER_HEARTBEAT_MS`). A launcher left alone on a still screen
presents one frame a second instead of one a wake (`player_launcher_present_due`, `test_player_state.c`;
`test_idle_launcher_presents_only_its_heartbeat` in `tests/native/test_player_ui.py`).

Moves and colour changes are Clay transitions: a container's `NkUiStyle.transition` names what eases (its colours,
its box) and `transition_s` over how long, with Clay's ease-out, from its old value to its new one. A container's
first frame and its last are cuts. Under Reduce motion nk_ui leaves the transition out, so the change is a cut.

- The focus ring eases to the newly focused control over fast (see Focus).
- Hover, press and focus fills of buttons, game cards, the add card and tab labels ease over fast
  (`test_hover_fill_eases`).
- The 3 px tab rule is one element in the active tab's slot and slides to a newly active tab over base
  (`test_tab_rule_slides`).
- A disc's picture that arrives on a card already on screen, read after the card was drawn, or that changes in
  place, fades in over slow. One that comes with its card, on a new page, is there at once (`test_art_fades_in`).
  A picture is an nk_ui custom element, which Clay transitions cannot fade, so nk_ui eases the alpha it draws it
  with, on Clay's ease-out curve.

Clay counts a frame's time into a transition from the frame it starts on. The time since the last frame was idle when
nothing moved then, so a transition starting now is given one display frame of it (`NK_UI_MOTION_FRAME`) and starts
its course at the beginning. nk_ui gives Clay the layout's size at the start of every frame, as Clay's lifecycle asks:
Clay holds moves back on a frame whose size changed, and given the size only on a resize it took every frame for one.
The in-game overlay follows the player's Reduce motion choice too: the launcher exports it as `SR_REDUCE_MOTION`
(`on`, `off`, or `system` for Automatic, which the overlay resolves against Windows' setting as it draws; on Android
the launcher resolves Automatic itself as the game starts, because the game cannot ask the system), and the
overlay keeps drawing while a transition eases. The goldens are stills at a clock that never moves, so their contexts
cut motion too; the motion itself is tested at a moving clock in `tests/native/test_nk_ui_core.c`.

### Background waves

Four project-authored ribbons drift behind every launcher screen (`nk_ui_waves_element`, drawn first and outside
the layout), never in game. Their combined alpha is capped so every text colour keeps WCAG AA over the brightest
point. SDL_Renderer and Vulkan reuse the same texture until the wave command changes. Both draw it on the CPU
at a third of the window width (up to 480 pixels) and scale it up with a linear filter. In each column the CPU
blends only the rows each ribbon covers. All four ribbons use one table of opacity values per picture.
`test_wave_picture` compares each RGBA channel with the original formula and allows one step of difference.

## Components

| Component | Call | Spec |
| --- | --- | --- |
| Button | `nk_ui_button(ui, id, label, flags)` | label centred, `LABEL` in sentence case; 44 px (`_LARGE` 52 with `LABEL_L`, `_SMALL` 34 with `LABEL_S`); fits its label (`_GROW` fills); primary = accent fill, ink text; secondary = clear fill, `line_strong` edge, paper text; danger = `error` text; disabled = `dim` text, `line` edge (primary keeps a `surface_high` fill) |
| Game card | `nk_ui_tile(ui, id, &spec)` | `surface_raised`, `line` edge, radius 12; art panel flush with the top (tint per title, badge top-left; the disc's own `ICON0.PNG` once read, a showcase demo's picture, or the "ART FROM YOUR DISC" placeholder); full name in `TILE_TITLE`; meta row: marker + status word in the status colour, disc ID right in `muted` (when another card has the disc ID, the end of the image's path that tells the two apart, such as `retail/Game.iso`, cut to the room the status leaves; Remove from library names it too, #4415). The badge says YOUR DISC, or BETA / UNOFFICIAL for a disc whose own ID is not a retail disc ID (a beta or prototype; its disc ID is the X... key Nakagawa derived from its contents, [Betas and other non-retail discs](YOUR_OWN_GAMES.md#betas-and-other-non-retail-discs)) |
| Add card | `nk_ui_add_tile` | ground fill, `line_strong` edge; 44 px outlined plus in accent, centred name and one-line note |
| Hero | `nk_ui_hero` | the title's art panel at 480:272 with a badge caption and the size note; the disc's `PIC1.PNG` fills it, else its `ICON0.PNG` sits centred, else the placeholder |
| Status pill | `nk_ui_status_pill` | 26 px, `surface_high`, `line_strong`, radius 4, `LABEL_S` in the status colour, marker first |
| Tag | `nk_ui_tag` | as the pill, `muted` text (YOUR DISC, BETA / UNOFFICIAL, SHOWCASE DEMO) |
| Badge | `nk_ui_badge` | 20 px on `art_scrim`, radius 4, `MICRO` |
| Eyebrow | `nk_ui_eyebrow` | `EYEBROW`; names a section or a card |
| Card | `nk_ui_card_begin` | `surface_raised`, `line`, radius 12, 16/20 px padding |
| Top bar | `nk_ui_top_bar` | Roomy has a 28 px mark, wordmark, `LABEL` tabs and an optional input label. Compact has larger tabs and shows battery and time. |
| Prompt bar | `nk_ui_prompt_bar` | `surface_raised`; an optional hint in `CAPTION` `muted` on the left, used only for a screen-specific tip (never a standing disclaimer); glyph (24 px, current prompt style) + `LABEL` per action on the right, 18 px apart |
| Vector art | `nk_ui_shapes` | rects, circles and convex polygons in a view box, fitted and centred; used for the N1 mark, the showcase demos' pictures and icons |

Prompt glyphs come from `nk_ui_prompt_glyph`, and the whole bar shows one set chosen from the active device
(`nk_ui_input_prompt_style`), never a mix. The player draws Kenney's CC0 "Input Prompts" glyphs
(`third_party/kenney/`, embedded by `tools/gen_ui_assets.py`), tinted `paper`; any glyph that is missing or fails to
decode falls back to the project-drawn geometric form, which tests and SDL-free builds also use:

- **Keyboard and mouse** (no pad connected, or a key or click was the last input): ENTER, ESC and the other keys as
  keycaps and the arrow keys for Move. Where the input label is shown it says Keyboard and mouse.
- **Controller** (a pad connected or was the last used): its D-pad for MOVE and its own face buttons, picked from the
  label SDL reports on the south button, never from the pad's name: A south gives the Xbox-style set, B south (A
  east) the Switch-style set, a cross the PlayStation-style set, and anything else the neutral position dots.
  Confirm and back follow position (south confirms), so a pad with A east shows B for confirm. With the confirm
  button on east (`NkUiPrefs.confirm_east`) the two change places, and so do their glyphs (`nk_ui_prompt_face`). The label names the
  pad as Xbox-style controller, Nintendo-style controller, PlayStation-style controller, or Controller for the
  neutral set.
- **Touch** (a tap or a pen press was the last input: SDL's mouse events from `SDL_TOUCH_MOUSEID` or
  `SDL_PEN_MOUSEID`): no glyphs. Every prompt but Confirm and Move is a button with its label, and a tap on it does
  what the action's key does (`nk_ui_prompt_tap`), so the library's prompt bar offers FIND and SETTINGS to tap. A
  tapped BACK is the system's Back, as Android's back button (`SDLK_AC_BACK`) is. The chip says TOUCH. The next
  key, click, wheel notch or pad press, or a pad that connects, ends touch; the system's Back leaves the active
  input as it is. A press the player answers before the launcher sees it, such as Esc leaving Settings or Start in
  the library, ends touch too (`player_ui_nk_note_host_press`, #4629); keys typed into the find box or the nickname
  editor do not. The pause menu follows the same rule, and starts with touch when the game's last press was a finger's
  (`nk_overlay_host_opened_by_touch`), so its bar offers RESUME or BACK to tap (#5924).
- A pad that connects switches the set at once; when it disconnects the set falls back to another connected pad or
  to the keyboard. Pointer motion alone never switches.

Disc art is read on a background thread from the user's own disc image, one disc at a time, and decoded with
stb_image (`third_party/stb/`) inside fixed limits (512 x 512 for `ICON0.PNG`, 1024 x 1024 for `PIC1.PNG`, 1 MiB
encoded). It lives in memory only: nothing is written to disk or kept in the repository, and a disc without art, or
art that fails the checks, keeps the placeholder. A picture is drawn by nk_ui itself (`nk_ui_image_art`): a cover
picture fills the art panel, cropped, and a contain picture (the icon) sits whole over it, both snapped to whole
device pixels. Clay's image elements hold one picture each, cannot crop to fill, and keep an aspect ratio only by
deriving the height from the width, so they would not make this simpler.

The game page plays the disc's silent `ICON1.PMF` in the icon slot. **Moving icons** in Settings > Library
also plays it on the selected card after 0.60 seconds. This switch starts off. Reduce motion, Performance mode
and starting or running a game keep both icons still. The art worker uses the runtime's PSMF reader and H.264
decoder. It keeps one loop in memory, up to 2 MiB of input and 360 frames of 144 × 80 pixels. A missing,
damaged or unsupported clip leaves the still icon in place.

Optional launcher sounds (Kenney's CC0 "Interface Sounds": a tick when focus moves, a chime on confirm, a click on
back) are off by default; **Menu sounds** in Settings (`ui_sounds` in `settings.json`) turns them on. While they are off
no audio device is opened, and they never play while a game runs.

Optional launcher music ([#2207](https://github.com/Jstar269/nakagawa-recomp/issues/2207)) is off by default too:
**Launcher music** in Settings (`launcher_music` in `settings.json`) turns it on, and **Music volume** sets its own
level (`launcher_music_volume`, 0 to 100%, 80% by default; the track is mastered at about -22 LUFS, so 100% is that
level). Like the menu sounds it does not follow **Game volume**, which is the game's. The track is "Chill lofi
inspired" by omfgdude (CC0, from OpenGameArt; [`assets/music/launcher/`](../assets/music/launcher/PROVENANCE.md)). It
ships beside the player and is decoded with the vendored stb_vorbis; nothing is downloaded. It plays only while the
launcher shows (the library, Settings, a game's page, the launcher's cards): it fades in over 1.5 s, and loops from the
recording's first to its last sound, so the loop has no gap and no click. When a game starts it fades out over 0.5 s
and the launcher lets go of the audio device before the game's process starts, so it never mixes into the game's
sound. A game started while the track is still decoding stops the decode, and the launch waits for its worker to
finish first. The decoded track (about 22 MB) is not kept while a game runs: once the launcher is back and the music
would be heard (the window has focus and Music volume is above 0), the track is decoded again on its worker (about
half a second) and fades in from where it stopped. It also fades out and lets go
of the device while the launcher window does not have focus (a launcher that opens without focus waits for it), and
at Music volume 0. Turning the setting off fades it out over 50 ms. If the audio device stops taking data during a
fade, the launcher closes it at the fade's length plus 0.25 s and logs `LAUNCHER_MUSIC_RELEASE_TIMEOUT` with the time
it waited. While the setting is off nothing is read and no audio device is opened. A track that is missing, cannot
be decoded, is a file larger than 64 MB or would decode to more than 64 MB of samples, or an audio device that cannot
be opened, is named on the setting's row (On: file
missing, On: file damaged, On: no sound device) and in the log (`LAUNCHER_MUSIC_MISSING`, `LAUNCHER_MUSIC_DAMAGED`,
`LAUNCHER_MUSIC_NO_DEVICE`); the launcher stays silent and carries on.

A game's page plays that game's own startup clip, the `PSP_GAME/SND0.AT3` a PSP's home menu plays for it. **Game page
music** in Settings (`launcher_game_music` in `settings.json`, on by default) turns it off, and it plays at the **Music
volume**. The library list stays silent. When a game's page opens, the clip is read from that game's own disc image
through the ISO reader (a file larger than 4 MiB is refused unread), decoded in memory on a worker thread with the
runtime's ATRAC3 / ATRAC3+ decoder (`src/rt/atrac3p/`, FFmpeg n4.4; `src/player/ui/player_ui_at3.c` reads the RIFF
format and data chunks), and played: it fades in over 0.3 s and loops from its first to its last sound. Leaving the
page or losing focus fades it out over 0.3 s and lets go of the audio device; starting a game stops a read still
running and fades the clip out before the game's process starts, and nothing of it is kept while the game runs. While
a clip loads or plays the launcher music pauses, and it picks up where it stopped afterwards. The clip is never written
to disk, cached, uploaded or logged. A disc without `SND0.AT3` is silent with no message; a clip that cannot be read or
decoded, decodes to silence or would decode to more than 32 MiB of samples, or no audio device, is silent for that game
and named once in the log (`GAME_MUSIC_DAMAGED`, `GAME_MUSIC_NO_DEVICE`) by its reason, never its path.

Only actions the screen handles appear in its prompt bar.

## Screens

### Top bar

Compact uses a 30 px mark, 20 px name and 17 px tabs with 22 px on each side. From 1200 px wide
these become 34, 24, 20 and 26 px. When space runs short the name goes first, then the clock, then
the battery number. The prompt bar shows the input device.

A running build adds a ring before the input label or battery. It shows the percentage when known
and opens the queue. Only the ring takes focus among the readings. Compact checks battery power
at most every 30 seconds, shows charging and leaves out a missing battery. The clock uses the
system clock format and changes only on the minute.

### Library (C5, built)

Settings > Library > Icon size offers Large (the default), Medium and Small. The first two show names
under the icons. Small fits about 150 games at 1920 × 1080. The bottom bar names the selection.
Square icons stay square. A missing icon shows up to three lines of the title on the tile.

For a two-disc game the library shows disc one. The game page names the current disc and offers the
other one. The two records keep their own paths, saves and settings. Pairing needs both disc numbers
from PARAM.SFO, the same title, version and disc ID prefix, and just one copy of each disc.
Older records without disc numbers stay separate until the discs are added again.

Top bar with LIBRARY, ABOUT and SETTINGS tabs (SETTINGS opens the Settings view, whose page shows that tab active;
Start or F1, the menu prompt, opens it too); `LIBRARY` in `DISPLAY` with the count of the user's games in `CAPTION` beside it ("7 titles"); a pager
(small PREVIOUS and NEXT buttons around "PAGE 1 OF 2") on the right of that row when the grid spans pages; the card
grid of the user's games, ending with the add card ("Add a disc image you own", "Choose a disc image"); prompt bar with MOVE, OPEN and
SETTINGS and no corner text. Past 1600 px of content the side margins grow, so a wide window centres the heading,
the grid and TEST THIS DEVICE in one column, as Settings centres its cards. The first card, never the pager, has the first
focus, and it gets the focus again when PREVIOUS or NEXT turns off on the first or last page. After Remove from
library the focus is on the card that took the removed one's place in the grid as shown; in the find box, on the match
before it when it was the last one, and on DONE when none is left (#5914). Page Down and Page Up, the pad's
right and left triggers and the mouse wheel turn the page too; a focused card hands focus to the card in the same place
on the new page (the last one when that page is shorter). Home and End go to the first game and to the last one, on
its page (`NK_UI_EV_EDGE`). A small SORT button in the heading row names the sort and steps to the next: Recently
played (the default: the last played first, then the games never played in the order they were added), Name A to Z,
and Recently added (the last added first). The sort is saved as `library_sort`, and the grid starts again from its
first page.

FIND, beside it, opens the find box; so do the screen's Options action (the pad's west button, Space) and, from a
hardware keyboard, "/" or Ctrl+F. The box takes TEST THIS DEVICE's room: a field showing what is typed ("Type a name or
disc ID" until then) and, 4 px under it, the player's shared on-screen keyboard (`src/player/ui/ui_keyboard.c`, the
nickname editor's too). Its keys are small controls (34 px at 100% text) in rows 4 px apart, the last 8 px below
the others: digits, three QWERTY rows with `'`, `,`, `.` and `-`, a row of symbols, and SHIFT, SPACE, DELETE, PASTE,
CANCEL and DONE. PASTE, and Ctrl+V (Cmd+V on a Mac) from a hardware keyboard, paste the clipboard's text through the
box's own filter and limit, never cutting a character in half; when some of it was left out, or nothing could be
pasted, a line under the box says so (#4542). The letters are lower case until SHIFT, which also gives the other keys a second character
(`$ % ^ = / \ ; " | ~` on the digits, `:` on `'`, ``< > ` `` on `, . -`, `[ ] { }` on `( ) _ +`), so the two layers
type every printable ASCII character, as a RetroAchievements password may need. The field is a key's height, so a row of cards still fits under
the box at 1280 x 720; with larger text the grid scrolls under it.
The box takes printable characters, up to 63 bytes. The grid shows the games whose name or disc ID holds what is
typed, ignoring case, without the add card or the demos; the count reads "3 of 40 titles", and no match says "No
games match". With a controller the keyboard's shortcuts work while the box is open: X deletes, Y types a space, L
or R is SHIFT and Start is DONE (instead of the next tab and Settings). DONE moves focus to the first match, and the
box stays open. A hardware keyboard types straight in, through the same filter and limit (SDL's text input is on
while the box is open, so an input method works too), Backspace deletes, and letters that are launcher shortcuts
(O, S, D, Q, E) are typed instead. Opened from the keyboard, focus is on DONE, so Enter moves to the first match; from
a controller or the mouse, on q. CANCEL, Esc or B clears and closes the box and focus returns to FIND. The prompt bar
reads MOVE, SELECT, DELETE, DONE and CLEAR while it is open.

The sorts are those three. Find is one
model for every input: a Find action (a button, and a controller button) opens a find box that filters the library
as you type, with an on-screen keyboard for controllers, and Esc or B clears and closes it. Typing a letter to open it
would collide with the letter shortcuts, so "/" and Ctrl+F open it from a hardware keyboard and every letter shortcut stays (#1742). A library holds up to 4096 games; only the page shown reads
its disc icons and checks its packages, so a page of a large library costs what a small library does. Empty library: one centred 640 px card (wider with larger text, up to 960 px) with a disc icon, `TITLE` "Add your first game", a `BODY`
line, the primary START SETUP WIZARD button (the default focus), CHOOSE A DISC IMAGE, and a caption about dropping a
disc image onto the window. Every page calls the machine it runs on "this device", on a desktop as on a phone (#4319);
"a computer" is another one, where a game is built. Android's window
takes no dropped file (`player_ui_host_is_pc`), so there neither the card nor the wizard mentions dropping one.

TEST THIS DEVICE: the demos that come with Nakagawa (the showcase packages beside the player) never join the grid. They
sit in their own row under it, or under the empty-library card while the user has no games, so the setup wizard is
offered on a first start even when the demos are there. The row's first grid column holds the `EYEBROW` "TEST THIS
PC" and one `CAPTION` line ("Play a demo that comes with Nakagawa to check graphics, sound and controls."); each
demo is a compact 72 px card one grid column wide (its project picture on the left, the name in `TILE_TITLE` over
two lines at most, and the status in `LABEL_S`). The cards are focusable, never the default focus, and open the
demo's title page like a game card. The grid gives up rows to fit the row; where the empty-library card and the row
do not both fit (the 960 x 540 minimum), the card leaves out its icon.

Disc check (#1731): each time the user adds a disc, its image is hashed after the add, on a worker, one disc at a
time, and compared with the disc list the user imported ([COMPATIBILITY.md](COMPATIBILITY.md#whole-library)); so is
any other image of its disc ID not hashed yet. None starts while a game starts or runs or a package builds. While
one runs, the heading row carries a `CAPTION` `muted` line, "Checking disc image: 40%" ("Checking disc images: 40%,
2 more" with more waiting), and a small CANCEL that stops it and the ones waiting (it stays while the check stops);
the games stay, unchecked. A check that could not finish leaves a `warning` line ("A disc image could not be
checked", "The disc list could not be read", or "Some disc images were not checked" when too many wait) with HIDE,
and the reason goes to the developer log. The line stays until HIDE; a later check shows its progress meanwhile.
Neither button is ever the default focus. The progress is a number, not an animation, and it is on that line
only: the card's badge, YOUR DISC until then, changes once, to VERIFIED RETAIL, UNLISTED COPY or UNKNOWN DUMP (a
beta's BETA / UNOFFICIAL stays over UNKNOWN DUMP). A disc added again reads YOUR DISC until its new check ends,
since its file may hold other bytes now.

### Title detail (C5, built)

The game page shows time played beside the disc version. Only the focused game counts, outside the pause menu.
The game saves the total locally every 30 seconds and when play stops. In Options, About this copy shows
the build version or older source commit, the size of the game's saves and the path and size of the image
you added. For an Android document it shows the picked name. Calculate SHA-256 reads that image on request.
The same row shows progress and Cancel, then Copy. Reset play time asks once more before it clears the total.

Aside: the hero, then a GAME BUILD card (eyebrow, status pill, the status detail in `BODY_S` `muted`, and any input
note in an inset `info` box). The detail follows the package state (ready, checking, building, check failed,
missing, starting, running), never the primary action: while its game runs, a ready package says "Running now.
Stop the game to rebuild or change settings." Only the card whose disc image was started is starting or running;
the page of another image with the same disc ID, which shares the package and the saves, says "Another version of
this game is running. Stop it to rebuild, remove or change this one." The input note about decrypted files shows
only while the package still needs them. Main column: eyebrow LIBRARY › TITLE, the name in `TITLE_XL`, the disc ID in `DATA`, the status
pill and tag (YOUR DISC, BETA / UNOFFICIAL or the disc check's word, as on the card), then for a checked disc
one `BODY_S` `muted` sentence on what the check found (for UNKNOWN DUMP: not in the disc list, which doesn't
mean bad, only not shown to be retail, and its disc ID isn't one the list names), then a PICTURE card when the last run of this game fell back to a
slower drawing path (#2151): a DRAWN IN SOFTWARE pill in the brand blue, as a fact and not a warning, one `BODY_S`
`paper` paragraph explaining what happened and what may help. If Vulkan selects a CPU device, the card says so,
including when the Vulkan GE renderer starts successfully. A small Hide button, never the default focus, hides
that fallback's notice for the rest of the session; then, when the game starts in Authentic and at least one of the
18 PSP fonts is a stand-in or a replacement font, a FONTS card: one `BODY_S` `paper` sentence ("Text uses stand-in
fonts. For the original look, get the fonts from your PSP.") and two 44 px secondary buttons, never the default focus: GET
FONTS FROM MY PSP opens **Settings > PSP fonts** and looks for a connected PSP there (Back returns to the game's
page), and Hide hides the card for that game for good (`settings.json` `"font_note_hidden"`). It never blocks PLAY,
and Enhanced and Ace pages have no such card.

After a game with a usable Ace package shows a frame and exits normally for the first time, its page offers Ace
in place of the font note. PLAY keeps the default focus. TURN ON ACE selects Ace. On a PC it requests a build
if needed. On Android the offer points to the build from a computer. NOT NOW leaves the mode alone.
The offer is remembered per disc across restarts. A clean play in Ace retires an offer still waiting to be seen, while a
failed play keeps it. The offer counts as shown only once a frame on a window the player can see
draws the whole card inside the page's visible area, with the page at rest and nothing floating over it
(`player_ui_title_offer_seen`), and SDL presents that frame: until then it stays pending, so a page scrolled past
it, a card that passes through the view for one frame, a dialog over the page, a minimised window or a frame SDL
refused to present does not use it up.

The game page shows the last test on this device for this disc image and Nakagawa version (#6312).
It gives the date and says what the player saw the game do. A first picture alone cannot show that
someone reached play. A stop names the message. If an older version ran and the new one stops,
the page names that version and date, says where to get it and offers Report a problem.
The report opens locally. Without a matching result the page says "No test for this copy on this version."

On Android, when a replacement is ready, the notice and two choices come before the title. REPLACE AND
PLAY gets focus. Down reaches PLAY INSTALLED if the installed build can run. The usual PLAY button waits
for the first inbox check and stays off the page while the choice is there. If the app loses access to a
picked disc, the page shows the full reason and CHOOSE A DISC IMAGE in place of build instructions.

One action row on the column's left edge has 52 px buttons (the primary action, PLAY when
the package is ready, STARTING… while the launch starts, STOP GAME while a game runs, PLAY MODE beside it
for a game with Ace, then SAVES (the
[Saves](#saves-built) dialog), CHEATS for a disc the user added (the [Cheats](#cheats-built) dialog) and BACK).
A game with ad hoc play has PLAY ONLINE, 52 px
and never the default focus, on its own line under the row, with a `BODY_S` `muted` line below it: "Plays the original
game with people around the world.", or "Build this game once to play online." when only its Ace package is there
([what it starts](ONLINE_FEATURES.md#online-play), #5842). It goes while a game starts or runs and while this one
builds. The details page shows the same dated result or says there are no test results yet.

A title with an enhancement package then has an ENHANCEMENTS card (eyebrow and a tag,
OPTIONAL for a package the maintainer released and EXPERIMENTAL for any other; [ENHANCEMENT_CONTRACT.md](ENHANCEMENT_CONTRACT.md#910-experimental-or-released)
section 9.10). Only a package found in the source tree's `assets/enhancements/` can read OPTIONAL, never one from
the user's data folder, which is tagged EXPERIMENTAL whatever it declares. The card holds the switch 60 FPS GAME
LOGIC: ON or OFF (the Settings switch, never the default focus, disabled while a game starts or runs or the title's
package builds), then a `BODY_S` line saying it is an optional enhancement made for this game and that off plays the
original game as released ([ENHANCEMENT_CONTRACT.md](ENHANCEMENT_CONTRACT.md#9-declarative-frame-rate-rescale-packages-60-hz-logic)
section 9). When the switch is saved on but the package is gone, the card stays and says why in `error`, and the
primary action reads ENHANCEMENT UNAVAILABLE. A package file for this game that is not used has one `BODY_S` `warning`
line at the end of the card, which says why; it never blocks the game (#4965). Under the cards, one row that wraps at a larger text size: ADD TO
STEAM (the [Add to Steam](#add-to-steam-built) dialog), REPORT A PROBLEM, and REMOVE FROM LIBRARY (a `DANGER`
button). ADD TO STEAM and REMOVE FROM LIBRARY are for a disc the user added and are left off the showcase demos;
ADD TO STEAM is also left off a disc whose ID is not letters, digits, `-` and `_`, which a shortcut cannot name.
REMOVE FROM LIBRARY is also left off while that game starts or runs, a package builds, a disc is being copied or
another game is being removed.
A cancelled build that has not ended yet does not take it away: REMOVE on its card, both resets on the Factory reset
card, DELETE EVERYTHING on its second question and CLEAR SHARED LIBRARY CACHE are off until it has ended, and the card
says what they wait for (#5921).
Prompt bar: MOVE, SELECT, OPTIONS, BACK; on the page's own panels MOVE, SELECT, BACK.

### Stop game (built)

STOP GAME on the title page asks first, as quitting with a game running does. A flow card, 640 px wide, opened over
the title page: the eyebrow STOP GAME with a `warning` triangle, then "Stop *game*?" in `TITLE` (the game that runs),
and one `BODY_S` `muted` line: "The game closes now, and anything since its last save is lost." KEEP PLAYING has the
first focus and Back closes the card as it does; STOP GAME is a `DANGER` button, never the default focus. The card
closes by itself if the game ends meanwhile. Prompt bar: MOVE, SELECT, KEEP PLAYING. The no-new-frames card's own
STOP GAME is already that choice, so it stops the game without a second question.

A game's program that has not ended a few seconds after the stop still counts as running (#5952): its page has the
badge ENDING, the line "The game is still ending." and a disabled ENDING… in place of STOP GAME, until the program is
gone. Meanwhile Nakagawa forces its end again by itself, once a second (`nk_platform_terminate_process` in
`src/core/nk_platform.h` says what a stop reaches on each system). What a running game holds back stays held back,
with the same reasons; closing Nakagawa then asks nothing.
When the program is still there ten seconds later, the card "Couldn't stop the game" (`GAME_STOP_FAILED`) says so
once; from then on the page has STOP GAME again, and it asks the program to end once more. When the program is gone,
that card goes too.

### Quit Nakagawa? (built)

Back (Esc, Backspace, the pad's Back action, the mouse's back button or Android's Back) goes back one page. In the
library there is none, so it asks (#5343), which a controller can answer where the host's box cannot be. The Stop
game card's shape: the title "Quit Nakagawa?" with no body text, then CANCEL (the first focus), LEAVE FULLSCREEN
(only in full screen) and QUIT (danger). A window and Android have CANCEL and QUIT. While a game runs, one `BODY_S`
`warning` line has the close box's words: which game, and that quitting closes it and loses anything since its last save. That
card is the only question; closing the window still asks in the host's box. Back again is CANCEL, and focus returns to
where it was. The find box and the nickname editor take Back first: it closes them and asks nothing. On Android
QUIT ends the launcher as its Back did before. Prompt bar: MOVE, SELECT, CANCEL.

### Add this game build? (built)

On Android the app asks before it adds a game build, once for each import, because the build is a program. Choose
exported file asks once a file is picked, before it is read, and the import that follows asks no second time; for a
build copied over by hand, Import and play and Replace and play ask. The Stop game card's shape again: the title "Add
this game build?", one `BODY_S` line in `paper` ("It is a program. Only add it if you made it yourself."), then
CANCEL (the first focus) and ADD, neither of them a danger or primary button. Back is CANCEL, and so is a press that
begins and ends beside the card, between the two bars. The question goes when its game leaves the library or
another card opens. PLAY of an installed build never asks, and no setting turns the question off. Prompt bar: MOVE, SELECT, CANCEL.

### Tell me when a newer version is out? (built)

Asked once (#5840; when it opens: [`ONLINE_FEATURES.md`](ONLINE_FEATURES.md#update-check)). The setup asks it in its
UPDATES step: YES enables checks at startup and checks now, NO leaves them off, BACK returns to the previous step.
A setup started later in the run that showed the welcome page, or while Go offline is on, leaves it out.
Otherwise it waits for the first game, ignoring bundled demos. It opens with the library, without first showing
the library alone. It has the Stop game card's shape: the title "Tell me when a newer version is out?", one `BODY_S` line in `paper`
("Nakagawa checks GitHub when it starts. You can turn this off in Settings."), then YES (primary, the first focus) and
NO. Back and closing the window are NO. Another view over the library takes the question down unanswered, and it comes
back with the library. A press made before the card was drawn does not answer it. Prompt bar: MOVE, SELECT, NO.

### Nakagawa 0.1.2 is out (built)

Before a game starts with Online play on, when a newer version is out (#5839;
[when it is asked](ONLINE_FEATURES.md#update-check)). The same card shape: the title with the version's number,
one `BODY_S` line in `paper` ("Everyone in an online room needs the same version. Do you want to update first?"),
then **UPDATE**, primary and focused first, and **PLAY ANYWAY**. Back starts nothing, and the bottom bar names it
Cancel. While the check runs, for less than two seconds, the game's page and card show it starting; Back cancels
that too and stays on the page.

### Remove from library (built)

A flow card, 640 px wide, opened over the title page. Cancel has the first focus, and Back closes it, as Cancel
does. The eyebrow is REMOVE FROM LIBRARY with a `warning` triangle, then "Remove *title*?" in `TITLE`. A box lists
what Nakagawa built for the game, each item with its size: the built package, the build cache (packages and
bring-up), and the disc files Nakagawa copied. A `warning` FREES line gives the total, an imported disc copy that
goes with the game included (#5412). The card opens at once: a
worker adds up the sizes, "Measuring…" stands in each one's place until then, and every button works meanwhile
(#5531). The size of a choice below is in the line under it, never on its button. A choice too wide for the card
wraps. An imported disc copy is named by its write record, its identity and its size, without reading it. A `ready` line says the disc
image on the user's PC is not touched. The game's saves are the copied disc's Memory Stick folder and its
per-user save folder. They get their own box, unticked every time the dialog opens; under it, its size and "Your saves stay." in
`muted`, or in `error` once the box is ticked, "Your saves for this game will be deleted too. A backup of them is
kept first: Saves can restore it if you add the game again." REMOVE backs those folders up before it deletes
anything, into the backup folder [Saves](#saves-built) lists, which a removal leaves alone. When that backup can't be
made (not enough free space, saves that are too big or too many, a name that can't be backed up, a backup folder
Nakagawa can't write to, or a backup that couldn't be checked), nothing is removed and the card asks instead (#5807):
the title "The saves couldn't be backed up.", why in `muted`, "Delete them anyway? This can't be undone.", then BACK
(first focus) and DELETE WITHOUT A BACKUP (`DANGER`). Back returns to the card with its boxes as they were. The
question comes every time, and no setting answers it. A save that can't be read, or a Memory Stick in use, is no such
case: nothing is removed and the error card says why. Before anything is deleted, every save is tried (#4947): it moves
aside and straight back. When one can't move, because a program has a file in it open or the drive has no room even for
the rename, nothing is removed and the error card names it. On a drive too full for the small record that a move needs,
the try moves nothing: what Nakagawa made for the game goes first, which can free the room (#5807). The saves themselves
go last, together or not at all. One that can't move then, or was opened since the try, sends them all back: they and
the game stay, and the card says that what Nakagawa made for the game is already deleted. When Nakagawa or the PC stops while a save is on
its way, the next start puts it back. When it stops while they are deleted, the next start deletes the rest, only
those the removal named and only with the backup it made still there and whole, and the library says once that they are
deleted and that the backup is on the Saves page, or that there is none (#6038). With anything unclear, another image
with the same disc ID included, it deletes nothing and names the folder, or the saves folder when it can't tell which. The game stays in the library either way. If a
save can't go back, or can't be deleted once it is aside, the error card names the folder it is in (the first six,
or fewer when their paths are very long, then "and *N* more"; the developer log has them all), and no later removal deletes that folder. A backup that finds the saves gone since the removal looked at them stops it too, and
nothing is removed (#4946). A game with nothing
built and no saves says so. A second box, also unticked every time, reads "Also delete the decrypted files and disc
copy" (#2003): the decrypted files the disc check wrote (`titles/<DISC_ID>/decrypted`, the folder where a
user may also put their own) and the disc image Nakagawa expanded or converted (`<user data>/discs/<DISC_ID>`).
Under it, its size and "They stay, so adding this game again is quicker." in `muted`, or in `error` once ticked, "They go too,
with any decrypted files you added yourself. Your disc image stays." REMOVE (`DANGER`) removes the title, deletes
those folders (the saves and the disc copy only when their boxes are ticked), and returns to the library.
A worker does it, and the card stays up while it runs (#5531): "Removing *title*…", then what it does now ("Files
deleted: *count*", or "Checking the disc copy: *percent*" while an imported copy is read whole before it goes),
"Keep Nakagawa open until this is done." and both buttons off. Presses made meanwhile do nothing, then or on the
library that follows. No game, build, disc check or added disc starts until it is over. An imported copy
that goes waits on "Getting ready…", before anything is deleted, while a declined copy is still being checked. What Nakagawa
built or copied goes first, then the saves, then the emptied disc folder, and the library's own entry last (#5921). So a
removal that fails, or that closing the player stopped at a file, leaves the game in the library, and the saves too
when it stopped before them, and the next Remove takes up the rest. A disc copy that is no longer what Nakagawa wrote, or is in use,
stays, and the library says so. Focus lands on the tile that took the removed title's place, or on the add
card when it was the last, and the page turns to it. The folders are found from the disc ID under the player's own
roots, never from a path stored in the library. The disc image on the user's PC and the shared manifests are
never on the list. Those folders and saves are the disc ID's, so while another image with the same
disc ID stays in the library (a retail disc beside its fan translation), the boxes are left out and the lead says
what Nakagawa built for it and its saves stay, because the other image uses them; only the record goes. Prompt bar:
MOVE, SELECT, CANCEL.

### Saves (built)

SAVES on the title page opens a flow card, 640 px wide, over it (#1883). The eyebrow is SAVES with an
`accent_dark` diamond, then the game's name in `TITLE` and one `BODY_S` `muted` line: "Its saves and game data take
*size*. Backups are copies kept on this device.", or, with nothing saved yet, "No saves yet. Add a save copies one in
from a folder you pick." One row of buttons follows, wrapping at a larger text size: BACK UP SAVES (`PRIMARY`, off
with no saves), ADD A SAVE, OPEN SAVE FOLDER on desktop and BACK. Android keeps saves in app-private
storage, so it omits OPEN SAVE FOLDER and instead offers COPY TO A FOLDER (off with no saves).
Pressing Right from ADD A SAVE goes straight to BACK where copying is unavailable. While a copy runs the card
holds "Copying your saves. Keep Nakagawa open." and one STOP button, which Back presses too. A `BODY_S` line
under them says what the last action did, in `ready` when it worked, or in `warning` when a backup left out a
`PSP/GAME` folder that was too big for it, which the line names (#5625). A `LABEL_S` `muted` line counts the backups
("BACKUPS 1-4 OF 9, NEWEST FIRST", or NO BACKUPS YET), then a box lists four at a time, each row its date and time in
`paper`, what made it (Backed up, Before a restore, Before adding a save, Before a removal, Before play) and its size in `DATA`
`muted`, and a small RESTORE button that is never the default focus. NEWER and OLDER under the box turn the page.

A worker reads what the card says: the saves with their sizes, Kept copies and the backups (#6100). The card waits up to
0.05 seconds for it, which is enough on an ordinary drive. On a slower one the card opens without it: BACK has the focus, the buttons
that change saves are off, and a `warning` line says "Reading the save folder. Choose Back to cancel." Nothing is
said about saves or backups before it is known. After each action the list is read again the same way, with the old one shown
until then. What the action did is said at once, and what the line says of the new backup once the list has it; a player who
leaves before that finds the whole line on the library. A list that is ready while a question is up waits for the answer, so a row never changes under it.

RESTORE asks first, in the same card: "Restore the backup from *date*?" in `BODY` `paper`, "Your current saves
are backed up first and kept, so you can go back to them." in `muted`, then CANCEL (first focus) and RESTORE
(`PRIMARY`). On desktop, ADD A SAVE opens the system's folder picker. Pick one save's own folder
containing `PARAM.SFO`; it can be a backup stored outside `SAVEDATA`. A save that is encrypted, or whose `PARAM.SFO`
can't be read, is refused with the error card before anything is copied or replaced, because no game could load it or
save over it (#2577). The player copies the selected folder into
`PSP/SAVEDATA` for the game. On Experimental Android,
ADD A SAVE asks for a folder picker, but the on-device round trip is not verified. On desktop, leaving Saves
discards a late reply. The game must still own the request when the folder arrives and when the page uses it.
A save of the same name
already there asks "A save named *name* is already here. Replace it?" with CANCEL (first focus) and REPLACE
(`DANGER`). Back answers a question with Cancel; with no question up, Back closes the card.

For [PS3 HD editions](YOUR_OWN_GAMES.md#ps3-hd-editions), Add a save also accepts a folder named for the
selected disc ID without a root `PARAM.SFO`. It copies to `EXDATA/<disc ID>` and refuses to replace anything.
The game checks the disc before it can read the folder.

Restore and Add a save back the saves up first. A restore whose backup finds that the saves have gone since it looked at
them stops, and nothing is restored (#4946). A restore checks the whole backup before it touches anything, writes it into
a new folder beside the save folder, and only then renames the save folder to `<folder>-backup-<date>` and puts the
new one in its place; any failure before that swap leaves the saves as they were, and a failed swap puts the old
folder back. A backup that left out installed data or a homebrew program's own files (#5625) is put back save by save
instead: the rest of the folder stays, and what each save replaces goes to `<folder>-aside-<date>`. Add a save makes its
copy beside the save folder too.

Back up, Restore and Add a save run on a worker (#6086). Meanwhile the card shows "Copying your saves" in `BODY`
`paper`, the backup's date or the save's name in `muted`, how far it is as a number and a bar (the bar only sweeps until
the sizes are known), and CANCEL alone, which has focus. CANCEL or Back stops the work at the next block of a file: the line reads
"Stopping the copy…" and CANCEL is off until it has stopped, and then the card is back with "Canceled. Nothing was
changed." A stop leaves the saves and the backups as they were, and so does closing Nakagawa. Once the finished copy
goes to its place the work can no longer be stopped. Work that is refused, or finds the drive full, with every save
still in its place takes back the backup it made first too; one the player asked for always stays. A record in the saves folder
(`.nakagawa-save-work`) names the unfinished copy while there is one, so the next start removes what a kill or a
power cut left, and only that. A record that is damaged or names anything else removes nothing and is put
aside; one that can't be read at that moment waits for the next start. Without the Memory Stick's lock a backup still works, but has no record. The page stays until the work ends: a dropped disc waits for the
library, and no game starts.

A failure shows the error card ("Your saves were not backed up", "Your saves were not restored" or "The
save was not added") with the reason in plain words, and BACK returns to the card. A restore onto the shared Memory
Stick that stopped after it had restored some of the saves is titled with how many instead ("Saves restored: 1 of
2."). A restore that finished says in the card's status line which saves it left alone and which it restored but
the page does not list, and that line is shown whole. While the game starts or runs, every
button that changes the saves is off and a `warning` line says "Stop the game first: it uses its save folder while it
runs." The save folder is `<saves>/<DISC_ID>`, the game's Memory Stick; backups are store-only ZIP files in
`<user data>/titles/<DISC_ID>/save-backups`, named `<DISC_ID>-saves-<date>-<time>.zip` with a `-before-restore`,
`-before-add`, `-before-remove` or the `-before-launch` ending for a backup taken before Play. Settings > Game controls
the number of Before play backups to keep (five by default, Off disables them). After verifying
a new backup or finding that the save is unchanged, the player prunes older Before play
backups above the limit. When that backup fails, or leaves out a homebrew program's folder that is too big for it, the
library names the game and why, or the folder, until a backup of that game works. Backups stay on this device.
Prompt bar: MOVE, SELECT, BACK.

With a ready shared Memory Stick, a `BODY_S` `muted` line says how much of it is used, for all games together, and
with less than 512 MB left a `warning` line says so and names its three largest folders (#5716). That walks the whole
stick, so the worker that reads the card's list does it last. The lines appear when it is done, and nothing on the
card waits for them.
On Android the stick is in app-private storage, so these messages leave out each step that needs its folders.

Settings > Saves shows the first move's counts and lets you step through kept versions.
Restarting the copy, switching versions and removing old folders each ask first, with Back focused.

With a ready shared Memory Stick (#2744), the title's Saves card offers BRING IN for a
new or changed save found in that title's legacy folder. The question names the whole
save folder, with the date the older Nakagawa saved it, and focuses CANCEL first. If the
shared stick already holds a different save of that name, the stick's save stays active
and the legacy folder's copy goes to Kept copies; the note gives the stick save's date and
says which of the two copies is the later one (#4585). Finding the offer means reading the
whole legacy folder, so a worker does it after the card has opened (#6085): the rest of the card
is there at once, and BRING IN appears when the worker has its answer. It then takes the focus the card
opened with, unless the player moved it. Leaving the page, a game's start and anything that writes
saves stop the worker first. The copy runs on a worker too, with the card that a backup shows. A copy that is stopped, finds the
drive full, or whose old folder goes away or changes in the middle leaves nothing behind, and
BRING IN can be chosen again. When an older Nakagawa saved into a title's legacy folder after the first move, the
library says so once after the player starts, naming the title and the date, and the
title's card shows "Save to bring in" until that save is brought in (#4585), whatever the state of its
build: the title's page shows the build's status and, in a block of its own, the save with its date (#5919).
The folders are read on a worker once the window has shown its first frame. The worker only reads and
takes no lock; the UI thread keeps the finding and writes the layout record. Anything that writes or moves
saves, a game's start, Factory reset and closing stop the worker first, and it starts again later. PLAY
before it is done looks in that title's old folder first, and a save there stops the start with a card
(`OLDER_SAVE_FOUND`) that offers PLAY ANYWAY. BRING IN leaves the older player's folder
in place. This action requires a ready stick. First migration and the switch to shared
storage for ordinary launches are separate.

On a ready shared stick the other actions work on the title's saves there, the units the
ownership reader gives it (its own and the ones it shares with another game). Under the
buttons, `BODY_S` `paper` lines list up to four of them, each its path on the stick, its
size and "shared with another game" when it is, then "and *n* more", and a `muted` line
counts the saves that belong to no game in the library. When nothing records which saves the
title made, as with a game built by v0.0.4, that line says that some of them may be this
game's, and a card without saves says that it can't tell instead of naming none (#5945). An
entry that can be no save (a link, a name such as `notes.`, names that differ only in
capitals) is left out: the `muted` line names it, or, when it is or holds one of the title's own saves,
a `warning` line does, and BACK UP SAVES, RESTORE and Remove with saves refuse for that title
alone. A save that was already on the stick when BRING IN found the same one in the title's
folder counts as the title's too, but its removal leaves it. BACK UP SAVES archives only the
title's units, named as on the stick. RESTORE writes the backup's saves that only the
title uses, belong to no game or are not on the stick. Each one is the title's from then
on, by its whole name, unless its name makes it another library game's: that one stays the
other game's, and the result names it. The ones it replaces go whole to
`Kept copies/<DISC_ID>-restore-<date>`, and the result names the saves it left because
another game uses them or they are shared. What a homebrew program wrote in its `PSP/GAME`
folder goes back file by file, and not at all when the program there is not the one the backup
was made with, which the result says by the folder's name. A homebrew program in the library whose import
can't be read still counts as a user of its `PSP/GAME` folder, so Remove and RESTORE leave that
folder; when nothing says which folder is its own, Remove leaves every one. ADD A SAVE puts
the save in the stick's `PSP/SAVEDATA`; a name that does not start with the game's ID asks "*name* does not
start with this game's ID, so it may be another game's save. Add it to the shared Memory
Stick anyway?" with CANCEL (first focus) and ADD ANYWAY (`PRIMARY`), another game's save
or a shared one of that name is refused by name, and a save of the game's that it
replaces goes to Kept copies. On desktop, OPEN SAVE FOLDER opens the stick's `PSP/SAVEDATA`. Remove
with saves deletes only the title's own units and says how many shared and unclaimed
saves stayed. Each of these writes holds the stick lock and stops at once with
`STICK_IN_USE` while a game or another Nakagawa holds it. While the saves are being moved
(`MOVING`), BACK UP SAVES and the desktop OPEN SAVE FOLDER use the old folder and the rest stop with
`SAVES_NOT_MOVED`, saying whether the move runs now or stopped and needs a start of the game; a
layout record Nakagawa cannot read stops every action by its code. The page and the cards say each
of these as a sentence. The code is in the card's details and in the log. The page reads the saves
again when the game that ran while it was open has ended.

A save the game's last run could not use (#4584, #4850) has its own row above the list of saves, on the shared
stick and in a game's own folder: a `BODY_S` `warning` line says why, then each save's folder name in `BODY_S`
`paper` with a small SET THIS SAVE ASIDE at the right, up to four, then "and *n* more". The button asks "Set *name*
aside?" with CANCEL (first focus) and SET ASIDE (`PRIMARY`), and says that nothing is deleted. The save's folder moves
whole to `Kept copies/<DISC_ID>-aside-<date>`, or to `<DISC_ID>-aside-<date>` beside a game's own folder, and is
listed under KEPT COPIES with the ones from the first move. It is offered only for a save the last run of this game
named as refused, until the launcher closes; a restore, **Add a save** over it, a folder that is gone, or a run that
no longer refuses it ends the offer, and with the last of them the library's notice goes. A save another game uses
too is not offered. A failure shows the error card "The save was not set aside".

### Add to Steam (built)

ADD TO STEAM on the title page opens a flow card, 640 px wide, over it (#2152). The title page shows it only on
Windows and Linux, the hosts that find Steam by themselves (`nk_steam_host_supported`); on Android and macOS it is
not offered (#4002). It finds Steam and its accounts on
this device when it opens and writes nothing until ADD TO STEAM is chosen. The eyebrow is ADD TO STEAM with an
`accent_dark` diamond, then the game's name in `TITLE` and one `BODY_S` `muted` line: "Adds a shortcut to your
Steam library that starts this game directly, for Steam Input and Big Picture. Nakagawa changes only Steam's list
of non-Steam games and shortcut artwork on this device, after saving a copy of it, and downloads nothing." A box follows: STARTS in
`LABEL_S` `muted` over the command in `DATA` (the program's file name and its launch options, such as
`nakagawa_player.exe --launch-title=ULUS10041`), and, for a single account, STEAM ACCOUNT over its name. With
several accounts, WHICH STEAM ACCOUNT? in `LABEL_S` `muted` heads a row of small buttons, one per account, named
with the account's Steam name (or "Account *ID*" when Steam has no name for it); the chosen one is `PRIMARY` and
reads "CHOSEN: *name*", so colour is not the only sign. One `BODY_S` `muted` line says "Exit Steam first: it
rewrites this list when it exits."; a portable copy adds that moving its folder needs Add to Steam again here. Then
ADD TO STEAM (`PRIMARY`, the first focus: it only adds, after a backup), FIND ARTWORK and BACK.

A `BODY_S` line under the buttons says what the last add did and what to do, in `ready` for an added or updated
shortcut and `warning` for a refusal: added (start Steam to find it; no restart is needed; where the copy of the
list from before is), updated (the game's shortcut from another Nakagawa folder now starts this one; its play time
and collections stay), already there (nothing changed), Steam running (nothing changed; exit Steam, then choose
Add to Steam again; no restart follows), the list unreadable (left as it was), or no verified backup (nothing
changed). With no Steam, no signed-in account, or a system where Nakagawa cannot find Steam itself, the card shows
only that sentence in `warning` and BACK. Back closes the card. Prompt bar: MOVE, SELECT, BACK.

### Find artwork (built)

FIND ARTWORK on Add to Steam opens a flow card, 640 px wide, for one picture from SteamGridDB (#2810). The eyebrow is
STEAM ARTWORK, then the game's name. The card has one stage at a time, and BACK goes back one:

1. SEARCH FOR over the exact text SEARCH sends, with CHANGE, USE THE TITLE and USE THE DISC ID, then the kind of
   picture (the chosen one is `PRIMARY` and reads "CHOSEN: *kind*"). SEARCH has the focus.
2. The games found, one small button a row, with the year when SteamGridDB gives one.
3. That game's pictures, one a row, by number, size and author. No picture is loaded for this list.
4. The picked picture, whole, with its size and author, and USE THIS PICTURE. When Steam already has a picture there,
   a question takes its place, with KEEP IT focused first and REPLACE.

While a request is on its way, the card shows only what it is doing and CANCEL. What is missing or went wrong is one
`BODY_S` sentence in `warning` above the buttons, and a saved picture one in `ready`.

### Build for Android (built)

On a computer, a disc the user added has **Options > Build for other devices > Android** (#6311).
Android is the only target. Continue on the setup note opens the 640 px build card (#3956).
With **Don't show this again** on, Android opens the card directly. **Show setup note** brings the note back.
The Android app has no device list. The build is
[`nk_cli.py build-package --target android`](ANDROID_DEVELOPMENT.md#build-the-package-on-the-pc-experimental), written to
`<user data>/exports/android/<package name>`. The title names the build selected by Play mode,
Standard by default, or Ace with 60 FPS, wider view or both. The eyebrow is BUILD FOR ANDROID
(EXPERIMENTAL) with an `accent_dark` diamond, then the game's name in `TITLE` and one `BODY_S` `muted` line that explains
how to copy the build and get the tools. The build tools download is BUILD GAME's,
behind its consent card, per build. A box follows: NAKAGAWA APK
in `LABEL_S` `muted` over the chosen APK's file name in `DATA`, or "None chosen." and what to choose. The APK chosen is
kept for every game until the player closes. One row of buttons: CHOOSE APK (the system's file picker for `.apk`
files; `PRIMARY` and the first focus until an APK is chosen), BUILD (`PRIMARY`, off with no APK, the first focus
once an APK is chosen; once built, a plain BUILD AGAIN) and BACK. While another build runs, a `warning` line says so and BUILD
is off; CHOOSE APK still works. The dialog shows its own image's export: the export folder is per disc ID and
build version, so when another image with the same disc ID has been built since the player started, this image's dialog
shows nothing built and a `warning` line says that building it replaces the other's. The export is not remembered
across a restart.

While it builds, BUILD is STOP BUILD (`DANGER`, never the default focus), CHOOSE APK is off, and two lines say what the
build is doing ("Building for Android: *step* (*n* of *m* parts)") and that Back leaves the build running, which the
card shows again when it is opened. **Back to build** on the "Build already running" card opens this dialog too, or
the library when the game has left it. The build never shows the PC build's card, changes the game's status or package,
or joins the build queue; a build tools download it needs comes first, and the requested version builds when it ends.
When it is written, a card leads the dialog, right under the game's name and in place of the line about what the
build makes, so its steps are on screen at 150 % text in the minimum window: ANDROID BUILD READY in `LABEL_S`
`ready`, OPEN FOLDER (`PRIMARY`, which then has the focus) and SHOW MORE, then three numbered `BODY_S` steps (copy
the `.nkandroid` file to the device, match the game, play mode and Ace parts there, use Choose exported file
and then Import and play). SHOW MORE adds the export's folder in `DATA` and becomes SHOW LESS (#5359).
The APK box follows. The buttons stay in the card's foot. A refusal is one `warning` line with what the build said, then
where its log is (`logs/build_<DISC_ID>_android.log`), with BUILD focused to try again.

Without the Android NDK (`ANDROID_NDK_MISSING`, or `ANDROID_NDK_UNUSABLE` for one that doesn't run) the card is one
screen: ANDROID NDK NEEDED in `TITLE`, a `BODY_S` line naming the version Nakagawa looks for where Android Studio
installs it (the one the Gradle build pins) and that Nakagawa doesn't download it, a box with the Android Studio steps that install it, then
CHECK AGAIN (`PRIMARY`, the first focus: it builds again) and BACK, which closes the card. While another build runs,
CHECK AGAIN is off with the same `warning` line, and BACK has the focus. However the card was left, it opens on the
dialog again. Prompt bar: MOVE, SELECT, BACK.

### Session recording (built, Experimental)

A card on the title page, above REPORT A PROBLEM, on a PC and for a game with a disc ID
([#4969](https://github.com/Jstar269/nakagawa-recomp/issues/4969)). The eyebrow is SESSION RECORDING with an
EXPERIMENTAL tag, then one switch, RECORD THE NEXT SESSION: ON or OFF, and a `BODY_S` line saying what it does. While
it is on, that line says what the recorded session costs: cheats, Online play and Local play stay off, and the game can
stutter or run at a different speed. The switch is off by default and never the default focus. It is dimmed while a
game starts or runs, holds for one game at a time, and is not saved: the start it records turns it off, and so does
closing Nakagawa. A start that fails leaves it on.

While the switch is on, one more line gives the free space where recordings are saved, unless it cannot be measured.

After a recorded session one more line says how the last recording ended: complete, cut short (the game stopped early
or the disk filled, for example) or not made. It stays after later sessions that are not recorded. The first two give
its size, its path in `DATA` `muted`, and what the file holds and that it stays on this device. While the session runs the
line says to play until the problem happens and then choose Quit to library in the pause menu, because STOP GAME cuts
the recording short. The report link of that game carries the result too: the size and, for a complete recording, the
last frame.

### Cheats (built)

CHEATS on the title page, between SAVES and BACK, opens a flow card, 720 px wide, over it (#2639). The button is
there for a disc the user added, not for the showcase demos, and reads "CHEATS (2 ON)" while the Cheats setting is on
and a start would apply cheats. The eyebrow is CHEATS (EXPERIMENTAL) with an `accent_dark` diamond, then the game's name in `TITLE`
and a Search field above the list. Search opens the shared keyboard. Done filters names and Clear shows the
whole list. A line names the file or database and says when changes apply. For a missing file Android points to
the database in Settings. A computer also shows where to put the file. Warnings stay visible for a bad file or
a failed save. The count covers all choices, even those outside the search.

The Settings switch has first focus. Turn all off clears this game's choices in the current source. Back
leaves the panel. The list scrolls with a wheel, a drag, Page Up and Page Down or the pad's triggers. Moving
focus brings the next row into view. Each row has the cheat's name, a switch and (i). A refused cheat says
Cannot run or On, cannot run. It can be turned off. Its details give the line and reason. Details also show
the full name, the file's note when present and the write limit for a supported cheat. Back returns to (i).
On narrow screens the controls sit under the name. Only the rows in view and their neighbours need layout
(`test_cheats_panel` in `tests/native/test_player_screens.c`).

### About (built)

Reached from the top bar's ABOUT tab (L / R or Q / E switch tabs; Back returns to the screen it was opened from). A centred
880 px column:

- the N1 mark at 72 px beside `NAKAGAWA RECOMP` in `DISPLAY_XL`, with the version line under it in `LABEL_L`
  accent: `v`, then `NK_PLAYER_VERSION`, then the build date as `(MM-DD-YYYY)`, for example `v0.0.2 (11-07-2026)`;
- a `BODY_L` `muted` line saying what it is, one short sentence ("A new, recompiled life for your PSP games.");
- a LICENSE card (GNU GPL version 3, and a THIRD-PARTY NOTICES button that opens the existing licences screen) beside
  a CREDITS card (the upstream lineage in three lines, pointing at `CREDITS.md` and `NOTICE.md`);
- the non-affiliation notice ending "No game data is included.", the project link in `DATA`, and the short source
  commit as a `FOOTNOTE`;
- a **News** card when **Show news** is on. It lists up to three items with their dates, titles and wrapped text.
  **Read more** appears only on linked items. **Refresh** requests the feed again. The About body scrolls when
  its contents exceed the viewport.

The version is written once, `NK_PLAYER_VERSION` in `src/player/ui/player_ui_nk.h`. The date is the build's
`SOURCE_DATE_EPOCH` when set, else the source commit's time (Makefile and CMake both), formatted in UTC as
MM-DD-YYYY; without either the line reads `(dev build)`. No tag or release is implied by it.

### Game found (built)

The card a disc gets when it is added from the Library ([#1302](https://github.com/Jstar269/nakagawa-recomp/issues/1302)),
in the dialog card the wizard and error screens use, 820 px wide. A status pill (GAME FOUND `ready`, NOT TESTED YET
`muted`, CAN'T PLAY YET or NOT ON THE LIST YET `error`) with the disc ID and YOUR DISC (or BETA / UNOFFICIAL) tags; the game's name in
`TITLE` ("PSP game" when the disc has none); one `BODY` lead saying what Nakagawa can do with it; then the checks in an
inset box, one row each: the status word in its colour (132 px), what was checked (124 px), and the sentence in
`muted`. Here and on Check the disc, each row grows to fit its whole sentence.
On both screens, NOT BUILT YET, CHECKED LATER and missing or stand-in fonts use `muted`. Fonts shows the game
page's short note. Settings > PSP fonts keeps the full list. A check the player can act on, such as an unreadable
font import, uses `warning`. Only a check that keeps the disc out of the library uses `error`.
A disc this version cannot use is not offered to the library: its reason replaces the
lead's second line and the card offers CHOOSE ANOTHER DISC and BACK. While the disc is read, the card shows its file name on Android,
an indeterminate bar and CANCEL. The card scrolls in a short window.

A disc whose program files are encrypted, and that only needs decrypted copies the user makes from their own disc,
is not a dead end. Its pill reads NEEDS YOUR FILES
(`warning` triangle), the lead says the game needs files from the user's own disc, and a FILES TO ADD box takes the
place of the check rows: one sentence that Nakagawa couldn't decrypt some files and can use decrypted copies, one row per
file (NEEDED in `warning` or REPLACE in `error`, the file name to put in the folder in `DATA`, and "copy of" the disc
file in `muted`), a count line, a REPLACE sentence when a copy there is not a working program file, and the folder
in `DATA`. Below a 680 px tall window the box is compact: two rows, two lines of the sentence, one of the folder. The
buttons are CHECK AGAIN (primary, the first focus), OPEN FOLDER (it makes the folder first) and BACK. Check again
reads the same disc image again, with no file picker and no new import, and the card becomes NOT TESTED YET with ADD
TO LIBRARY once every file is in place. It never asks for a key and never says how to decrypt. The wizard's Verify
step shows the same box, with CHECK AGAIN, OPEN FOLDER, CHOOSE A DIFFERENT ONE and CANCEL, and the title page shows
it under the action row while BUILD GAME waits for the files, with CHECK AGAIN and OPEN FOLDER.

### Settings (C6)

The launcher and the overlay draw binary settings with `nk_ui_toggle_content`. The word in `LABEL_S`
sits immediately before a 46 x 26 pill at the right of the control area. Its round knob is 20 px across.

- ON uses a `paper` word, an `accent_dark` track and an `ink` knob on the right.
- OFF uses a `muted` word and knob, a `line_strong` track and a `selected_neutral_edge` hairline.
  The knob sits on the left.
- A disabled switch keeps the word and knob position. The word and knob use `dim`, the track uses
  `line_strong` and its edge uses `selected_neutral_edge_dimmed`.

Both the word and the knob position identify the state without colour. When a switch on screen changes
state, its knob slides to the other end over `NK_UI_MOTION_FAST` with the same ease-out as the other
transitions, and the track and knob colours follow it (#5338). The state, the word, focus and input change at
once: only the drawing eases. A switch that first appears, a list row that now shows another item
(`nk_ui_toggle_subject`), a disabled one, and every switch under Reduce motion, is
drawn at its end at once. Interface size scales the track and knob. Text size scales only the label.
The full control area is a single target. It is as tall as the button the switch took the place of
(`nk_ui_button_configuration` with the same flags: a control-height button on Controls, the wizard, the online
and update settings, the game page, Cheats and the developer log, and a small button on Settings
rows), so no row grows when a switch replaces a button. A switch in a column or a row that fills its cell takes
the cell's width; one sized by its own contents is as wide as its word and track, which is not the button's
width. On the game page's ENHANCEMENTS row, which wraps, the 60 FPS switch can therefore start the next line at
a window a few pixels from where the button did; Right from Enhanced options reaches it and Left comes back on
one line or wrapped. Inside a row that owns its focus (Settings > Enhanced, the in-game overlay) the switch is
drawn in the row, which keeps its height. The focus ring encloses that area, including the
word. Held down, the control shows the `pressed` ground and its track answers as a held primary button does:
an ON track turns `accent_pressed` and an OFF track's edge turns `muted`; the release changes the state once. High contrast (also Automatic with a Windows contrast theme) keeps the same
switch colours and draws the 4 px white focus ring between 2 px black keylines. Touch hides the focus ring.
Choices with more states, including Automatic, keep their buttons.

The SETTINGS tab (#1302) has two cards. GAME contains Resolution, VSync, Game fullscreen, Scaling, Play mode,
Auto save backups (Off or 1–20 backups per game), Performance mode and Pause in background (#5865,
`pause_in_background` in `settings.json`, off by default, not shown on Android). The last opens the pause menu when the
player goes to another window, including one on a second screen. In Online or Local play, it waits until two
seconds after the session ends or the lobby is lost. A new session cancels that pause (#6066).
LAUNCHER AND SOUND contains Game volume, Launcher fullscreen,
Accessibility, Menu sounds, Controls, Check for updates, Launcher music, Music volume and Game page music, then
the controller and saves folder captions. A build without update checks says so and offers no retry or
check at start. Otherwise CHECK FOR UPDATES opens the Updates card and asks GitHub
(see [network use](SETUP.md#network-use)). Left and Right go to the row beside in the other card, which each
row names (`nk_ui_focus_beside`): a name that wraps at a larger text size sets the two cards' rows unevenly, and
the page may have scrolled that row out of view, yet the move never lands on the row above or on the top bar.
A switch leaves most of its cell empty, so its name takes that room before it wraps.

On Android, Settings omits Game fullscreen and the private saves path. Only a Roomy landscape window
offers Launcher fullscreen. Accessibility shows the display scale even when Compact fits the page at another scale.

A line between the page and the prompt bar says in one sentence what the row the player is at does (#4546), in
`BODY_S` `muted` on `surface_raised`, as wide as the cards. The page's heading sentence already says that game settings
apply the next time a game starts, so a row's sentence says when only where that is not plain (Game volume, in the
launcher's card). The sentence is that of the row with focus; a pointer that moves over a row, its name included,
shows that row's until it leaves or a key or pad press ends its say (`nk_ui_pointer_at`). It changes at once, with no
animation. The page's own buttons and the tabs say nothing. Under touch, which shows no focus, the line is empty until
a row is touched and then keeps that row's sentence until the player leaves the page. The line is always as tall as
its tallest sentence at the current width and text size, so the page never moves when the sentence changes. Each row
passes its sentence to `settings_row` or `settings_level_row`; `test_settings_main_help` in
`tests/native/test_player_screens.c` finds the rows on the laid-out page and fails for one with no sentence or with
one that is not its control's in the catalog, and for a row the line pushes out of view.

Below the cards are DONE (saves and returns to the Library), ONLINE AND DEVELOPER,
THIRD-PARTY NOTICES and BUILD TOOLS AND CACHE (#1306: the share libraries switch, CLEAR SHARED LIBRARY CACHE and
REMOVE BUILD TOOLS; #4009: the build games when added switch, on by default); the online options, the notices, build
tools and cache and the removal check are dialog cards. The bar says BACK TO SETTINGS only for a direct
return. BACK on a licence document returns to Third-party notices, whether opened from Settings or About.
REMOVE IMPORTED FONTS (#5592) on PSP fonts opens a question that says which fonts it removes and how to
import them again. CANCEL has focus beside REMOVE FONTS. Back cancels. Both answers return to PSP fonts.
The button is disabled while there is no import to remove.
A warning about the settings file or the launcher window (#4796) shows on every Settings page while its cause stands
(#4797). The online options name Online play ONLINE PLAY (EXPERIMENTAL) on every platform (#5043, #5833); a server
host too wide for the button beside that name goes into the row's sentence.
ACCESSIBILITY (#1739) has four settings plus Theme where available. Each has a button that steps through its values beside a
sentence saying what it does and what Windows asks for now: INTERFACE SIZE (Automatic,
100, 125, 150 or 200%, limited by the room for the chosen layout), TEXT SIZE
(Standard, Large, Larger or Largest at 100, 125, 150 or 200% type, with controls and the layout's spacing kept, in any window), HIGH
CONTRAST and REDUCE MOTION (Automatic, On or Off; Automatic follows Windows' contrast themes and Animation effects,
and Android's Remove animations,
read every frame, so a change there applies at once). The buttons share one column. At a larger text size it is
as wide as the widest label, and the sentences go under the buttons when beside it a sentence would be cut.
PLAY MODE opens Settings > Enhanced (the play modes, docs/ENHANCEMENT_CONTRACT.md section 10). The library's global
GRAPHICS PRESET and PLAY MODE remain pinned above six category tabs: PICTURE, MOTION, SOUND, CONTROLS, ON-SCREEN and
ADVANCED. L and R on a controller, or Q and E on a keyboard, switch tabs; clicking a tab selects it. The explicit
part-group table covers every PlayerEnhancedPart once, with the existing part IDs, values and settings keys intact.
PICTURE contains TEXTURE FILTERING; WIDESCREEN; SHARPER ENLARGING; TEXTURE PACK; FULL 32-BIT COLOUR; SUPERSAMPLING;
SMOOTH FAR TEXTURES; TEXTURE SCALING; SMART 2D FILTER; 32-BIT DEPTH; CRISP SYSTEM TEXT; HDR OUTPUT.
MOTION contains SMOOTH MOTION, LOW LATENCY and the existing global FRAME PACING control.
SOUND contains CLEAN PITCHED SOUND and UNCLIPPED SOUND. CONTROLS contains
STICK DEAD ZONE. ON-SCREEN contains SPEED READOUT, GAME BADGE and MOVIE CAPTIONS. ADVANCED contains FINER PATCHES, WIDER CULLING,
LOADING SPEED, LATE PAD SAMPLING, SOFT SHADOWS, FAST FORWARD SPEED (2X, 3X, 4X, 5X, 6X and 8X; 3X in a new file, so
it has no Off) and SMOOTH LINES. Loading speed offers Automatic, Short waits (Ace) and Off.
Automatic works in Enhanced or Ace without an Ace package. Older game packages need rebuilding to use Automatic.
Short waits requires Ace and a package with declared loading waits. On the page of a game in Ace, WIDER CULLING and
SOFT SHADOWS stay listed when that game's own package has none, and the row's sentence says so (#4964).
On a game's page TEXTURE PACK FOLDER (EXPERIMENTAL), ADD A TEXTURE PACK (.ZIP) and, with a pack chosen,
REMOVE TEXTURE PACK are the last rows of Picture. The pack's name and count are on the row it came through; the other
one reads None. Only one folder picker opens at a time. The folder goes to the game that asked, even after
a page change, unless the game left the library. Leaving the page discards a late .zip choice.
While a .zip is added its row shows the progress, and its button is CANCEL, on every game's page.
Each option has one focus stop and its name on the left, with an ACE ONLY tag where it applies. An Experimental
option (LOADING SPEED and TEXTURE PACK, #5067; SHARP GAME TEXT, SHARPER MOVIES, MOVIE CAPTIONS, LOW LATENCY and HDR OUTPUT) carries an
EXPERIMENTAL tag the same way, and the panel repeats it. A library row with just On and Off uses the shared switch. A game
also offers Library, so it keeps the value boxes.
Other choices, including FSR 1 and Off, keep their 34 px boxes. The current choice uses the accent with
`ink` text when on or chosen (16X, ON, FSR 1).
A current OFF is never filled with the accent: it is marked by the raised box (`surface_high`) with a
`selected_neutral_edge` edge and `paper` text, so a tab whose options are off is not a column of accent boxes. That
edge stands 4.2:1 from the list's ground and 3.5:1 from the box, so the mark is told from an unselected value's
hairline (`line`, 1.2:1) without the accent. A dimmed row's mark has the weaker `selected_neutral_edge_dimmed`
(3.1:1 on the ground), so that an inert row among live ones still reads as dimmed. Against its own box fill
(`surface_high`) that edge is 2.6:1, under 3:1: accepted because a dimmed row is inert, so its mark shows a value
and offers nothing to act on. Up and Down move row by row: Down from PLAY MODE lands on the active tab, Down from
a tab on its first row, Down from the last row on BACK, and Up goes back the same way. The rows name those
neighbours (`nk_ui_register_button_between`), because a full-width row and a small tab are not each other's nearest
by position, and every tab names the active tab's first row as its Down neighbour (`NkUiSection.down`): at Larger
text (150%) in a 1280 x 720 or 960 x 540 window the list keeps two rows, BACK under the strip was nearer to a tab
than the middle of the first row, and Down went from the tabs to BACK past every option. The d-pad walk is tested
at 100, 125 and 150% text (`test_enhanced_walk_at_every_text_size` in `tests/native/test_player_screens.c`, and
`test_next_ui_enhanced_dpad_walk_reaches_every_row_without_changing_values` in `tests/native/test_player_ui.py`).
Left and Right step the focused row's value, Confirm takes the next one, and a click toggles the switch or picks a value. A
value box is a pointer target only (`NK_UI_BUTTON_POINTER_ONLY`), never a focus stop. GRAPHICS PRESET, PLAY MODE
and FRAME PACING show their value as `< value >` in one box, as does a row whose values no longer fit beside its
name at a larger text size. Category tabs are focusable. The panel on the right shows the focused row's name, its
value, its whole description and, for a dimmed row, the reason; with a tab or BACK focused it shows the tab's first
option. The panel is as tall as the list box beside it, whatever it says, so its text never pushes BACK down: text
taller than that scrolls inside the panel, with a thin thumb at its right edge as the list has, by the wheel, a drag,
Page Up and Page Down or the pad's triggers (a panel less one line a press, as on the developer log), while focus
stays on the row; another option's text starts at the panel's top. Every line wraps at its words, and a word wider
than the panel (a texture pack folder's name, a long compound) is broken across lines inside it, after a `/`, `\`,
`_`, `-` or `.` where one keeps at least half the line, else at the last letter that fits (`nk_ui_text_break`):
nothing is cut, ellipsized or drawn past the panel (`test_enhanced_panel_fits_its_content` in
`tests/native/test_player_screens.c`, at four window sizes, two UI scales and every text size). On a game's page, a row's first value is the library's, LIBRARY (value), in a raised box with muted text,
and a value of the game's own is marked as above. An option that cannot apply as the page stands stays in the walk, dimmed
and inert, with the reason in the panel. Under SMOOTH MOTION, the library WIDESCREEN switch keeps its saved
position while the panel explains why Widescreen is inactive. The per-game value boxes show the effective choice. The list shows as many whole rows as the window leaves (four at
1280 x 720, a whole tab at 1920 x 1080), the same number on every tab so that changing tabs moves nothing. A longer
tab scrolls inside the list, with a thin thumb at the list's right edge, and the panel and BACK stay on screen. At a
larger text size the panel narrows so that the six tabs stay whole, and a page taller than the window scrolls as a
whole, as every page does. On the title page, PLAY MODE cycles through LIBRARY DEFAULT, AUTHENTIC, ENHANCED
and, for games with a usable package, ACE. It sits beside PLAY when Ace is available and in the ENHANCEMENTS
card otherwise. Its button always names the mode. Where the longest label has no room beside PLAY, the button has a row of its own in
every mode, so it stays under the pointer as its mode changes; a label wider than the row leaves out "(library
default)", then "Play mode".
It uses `PRIMARY` while Enhanced or Ace is in effect and never takes the default focus.
The card also holds ENHANCED OPTIONS, which opens the same tabs for that game alone, and, while Ace is in effect,
Ace's 60 FPS switch in the same row (it wraps to the next line when the row is too narrow, and Left and Right still
pair it with Enhanced options). Under the buttons come what is
on and, as its own `BODY_S` `muted` paragraph, the last session. Both sentences wrap whole, however many parts are
on: the page body scrolls, so the card grows instead of ending either one in an ellipsis. A library card where
Enhanced or Ace is in effect carries an `ENHANCED` or `ACE` badge at the art's top right. A card too narrow for all
its badges drops that one first, because the player chose the mode and the game's page names it, and keeps
`GRAPHICS NOTE`, which is news; then it drops the disc's own badge. In game, the pause menu's
caption names the mode and its parts and its Settings page has a live SPEED READOUT row; the launch notice (ENHANCED
or ACE, top right, 3 s, a cut with Reduce motion) and the readout (top left) are chips on the 16 px safe area. When
60 FPS logic falls behind with the HUD off, its red `60 FPS logic: <n>/60 - SLOWED` warning is a chip under the readout,
never in the readout's corner. A second the host could not keep up with ends the readout in GPU LIMITED or DEVICE LIMITED,
in `warning` (the rule is docs/ENHANCEMENT_CONTRACT.md section 10.3). The notice and the caption list the parts that
are on, joined by middle dots. A list too long for one line wraps between its parts, never inside one, and never ends
in an ellipsis: the notice takes up to twelve lines, eleven in a low window, each at most half the window wide (one
line while the on-screen keyboard is open), and the caption takes the lines its card has room for above RESUME. Where a list is longer than
that, its last line counts the parts it leaves out ("and 9 more"). With every part on, the notice shows them all in
every window, and the caption shows them all in the default 960 x 544 game window and any taller one
(`ace-ui-selftest`, `nk-ui-overlay-screens-selftest`).
GRAPHICS PRESET is the first row on Settings > Enhanced and each game's ENHANCED OPTIONS page (#2150). It steps
through LOW, MEDIUM, HIGH, ULTRA and HANDHELD. While the row has focus, the panel beside the list carries the
preset's note, which says where the preset is used and which Enhanced parts it turns on.
A preset is used only by Enhanced and Ace sessions, where its values take the place of the RESOLUTION, SCALING,
VSYNC and GAME FULLSCREEN rows and of up to three Enhanced parts' library values: CRISP SYSTEM TEXT, SHARPER
ENLARGING (the FSR 1 upscaler) and, under ULTRA, FULL 32-BIT COLOUR. Choosing one changes none of those rows or
parts, and an Authentic session always runs with SCALING, VSYNC and GAME FULLSCREEN as the user set them, whatever the
preset, and always at 1x (#6091): while the library plays in Authentic, the RESOLUTION row says `2x in Enhanced`. The
reason is that a render scale above 1x is not host-only: every present commits the frame to guest VRAM, so a game that copies its
screen (a save picture) keeps the larger picture (`docs/ENHANCEMENT_CONTRACT.md` section 10.3, Pixels), and Authentic
launch output must not change with a preset. Editing one of the rows a preset sets makes it CUSTOM, which means the rows
apply in every session and the parts the preset set keep its values as the library's (below); GAME FULLSCREEN does so
only under HANDHELD, the one preset that sets it. While a preset is chosen, the page's notice line says that it is used
in Enhanced and Ace, names the parts it turns on and off, and says that Authentic is always 1x, in short words (`Ultra
is used in Enhanced and Ace, with crisp text, FSR 1 and full 32-bit colour on. Authentic always draws at 1x.`, the
longest, on one line at 960 x 540 and 853 x 480). The settings file keeps the preset's name beside the rows, and a file
without it, or with a name this build doesn't know, loads as CUSTOM. The values are the project's choice, and FSR 1's
cost is measured only on an RTX 3080 (`docs/SETUP.md`); FULL 32-BIT COLOUR's is not measured on any GPU. They live in
one table, `k_graphics_presets` in `src/player/player_state.c`:

| Preset | Resolution | Scaling | VSync | Game fullscreen | Crisp system text | Sharper enlarging | Full 32-bit colour |
| --- | --- | --- | --- | --- | --- | --- | --- |
| LOW | 1x (480x272) | Sharp | On | the row's | On | Off | the library's |
| MEDIUM | 2x | Sharp | On | the row's | On | On | the library's |
| HIGH | 4x | Sharp | On | the row's | On | Off | the library's |
| ULTRA | 4x | Sharp | On | the row's | On | On | On |
| HANDHELD | 2x | Sharp | On | On | On | On | the library's |

A preset sets only presentation parts, which never reach the guest. CRISP SYSTEM TEXT draws the on-screen keyboard at
the window's size and costs nothing while the keyboard is down, so every preset turns it on. SHARPER ENLARGING runs
only where the window enlarges the frame on both axes. AMD's published FSR 1 quality modes span 1.3x (Ultra Quality)
to 2x (Performance) per axis ([GPUOpen: FidelityFX Super Resolution
1](https://gpuopen.com/fidelityfx-superresolution/)). MEDIUM's and HANDHELD's 2x frame on a 1080p or handheld screen
and ULTRA's 4x frame on a 1440p or 4K screen are in that range; on a 1440p or 4K screen MEDIUM's and HANDHELD's frame
is enlarged 2.7x to 4x, past it, where HIGH or ULTRA is the better choice. LOW turns it off: its 1x frame is enlarged
about 4x or more on any screen of 1080p or more, past that range everywhere, and LOW is for the weakest GPUs, where
every pass counts. HIGH turns it off as ULTRA without it, the plain 4x picture. ULTRA also turns FULL 32-BIT COLOUR
on (#2280), which changes only the picture the window shows; the other presets leave it to the library, so its
second draw of each render op and its GPU memory stay off unless asked for. Where the GPU renderer cannot run FSR
1, the normal scaling filter stays, as for the part. `fsr1-selftest` reports the pass's cost at each of these sizes
(`docs/SETUP.md`). No preset sets frame pacing, the play mode, SMOOTH MOTION, WIDESCREEN, TEXTURE FILTERING, CLEAN
PITCHED SOUND, FINER PATCHES, STICK DEAD ZONE, LOADING SPEED, WIDER CULLING, LATE PAD SAMPLING, SOFT SHADOWS, UNCLIPPED
SOUND, TEXTURE SCALING, the SMART 2D FILTER, 32-BIT DEPTH, SMOOTH LINES, SHARP GAME TEXT,
SHARPER MOVIES, the SPEED READOUT or
the GAME BADGE: they change timing, framing, input, sound, guest-visible output or the HUD, or have no measured cost on
low-end GPUs, so they stay the library's and each game's. FULL 32-BIT COLOUR stays out of every preset but ULTRA for
the same reason: its cost (a second draw of each render op and the twin's GPU memory) is not measured on any GPU, so
only ULTRA, the preset for GPUs with headroom, turns it on, and under the others it stays the library's and each
game's.

The parts a preset sets are resolved with the rest (`player_play_resolve`): a game's own value, else the preset's,
else the library's, so the launch line, `SR_PRESENT_UPSCALE` and both Enhanced pages agree. Settings > Enhanced shows
a part the preset sets with the preset's value and name (`ON (ULTRA)`), and a game's page following the library shows
that value (`LIBRARY (ON)`). With an Authentic library the rows are dimmed but keep those values, for when a game
plays in Enhanced. Editing such a part on Settings > Enhanced steps from the value shown and sets the preset to
CUSTOM. Going CUSTOM by any edit keeps what the pages showed: the parts the preset set become the library's values
(`graphics_preset_row_edited`), so editing RESOLUTION under ULTRA leaves SHARPER ENLARGING on. Editing a part for one
game keeps the preset, since the game's own value wins over it. A settings file from v0.0.2 with a preset chosen keeps
its library parts as written, and an Enhanced session takes the preset's parts over them (HIGH with SHARPER ENLARGING
on in the library launches with FSR 1 off; the page says `OFF (HIGH)`).
LOW LATENCY (#2299) and HDR OUTPUT (#2298) are presentation parts too, and no preset sets them: they need a driver
extension or an HDR display. When a session finds that the display or driver cannot do one, its row says so
(`player_display_part_sentence`). HDR OUTPUT stays dimmed on both pages until a session reports success.
Before the first report, the launcher checks its SDL window or Android's HDR10 display modes.
A dimmed row keeps its value and takes focus for the explanation. Its controls cannot change the choice.
The focused preset's detail panel also names device refusals from the latest launch. FSR 1 startup
failures name the missing compute queue or failed startup; later image-limit or allocation failures
say affected frames used normal scaling, since another size can still work. Full 32-bit colour
failures name the missing colour/depth copy capability, failed startup or failed extra-buffer
allocation (by the GPU or the software renderer, including a GPU refusal followed by a software
fallback) and say native colour is used; a reason this launcher does not know still says Full
32-bit colour could not be used. When the GPU renderer does not start, the software renderer draws
at 1x, and the panel names the scale the preset asked for; without Vulkan FSR 1 did not run either.
When several fail, every complete message appears as
paragraphs in the existing wrapping and scrolling detail panel. These are session notes, never
edits to the saved preset, and a fresh launch clears them. A title's explicit off switch and
Authentic mode suppress a refusal note for an unrequested part.

PERFORMANCE MODE (#5339) opens a page of its own with one switch and the list of what it turns off, by what that saves:
graphics work, graphics memory, processor work and launcher work. The Enhanced options in the list come from
`player_performance_part_saving`, which also decides what is held, so the page and the launch cannot disagree. The mode
is an overlay: it stores only `performance_mode` in the settings file and never writes a choice it holds, so turning it
off brings every choice back. While it is on:

- every session, Authentic included, starts at 1x, and each listed Enhanced option is off, a game's own choice and the
  preset's included. A render scale picked in the pause menu holds until the game closes and is not kept, and the row
  there does not say it is;
- the launcher runs as with MOTION on, without background pictures, launcher music, menu sounds or game page music, and
  downloads no covers (covers already on the device stay);
- the held rows still show and change the player's choice. On the Settings page they read, for example, `ON (HELD)`, or
  `2X IN ENHANCED (HELD)` for RESOLUTION while the library plays in Authentic, and the page's line says why; on the
  other pages the option's sentence says so. A game's own Render scale reads `3x (held)`, and the panel says that games
  stay at 1x.

CRISP SYSTEM TEXT, the SPEED READOUT, the GAME BADGE and LOADING SPEED stay as set, because they cost a running game
next to nothing. Ace's own options and its 60 FPS game logic stay too, and the page says that they can slow a game down.
VSync, frame pacing, scaling and the window are not extras and do not change.

Left and Right change a focused value, while Q and E or the controller shoulders switch Enhanced tabs. Every change is saved as it is made. Below a 680 px tall window the `SETTINGS` heading is left out (the tab names the
page). At 960 x 540 with 100% text both cards open whole and the page buttons under them come into view as the
page scrolls (moving focus to them scrolls it); a larger text size also scrolls the cards' last rows. The proposed whole-Settings tabbed layout below remains a design that is not built:

- Top bar with SETTINGS active; `SETTINGS` in `DISPLAY`; a tab row (`LABEL`, 10/12 px padding, 3 px accent rule
  under the active tab, `line` underneath): DISPLAY, AUDIO, CONTROLS, PATHS AND STORAGE, ACCESSIBILITY, ABOUT.
  L and R (Q and E) switch tabs.
- Body: a column of rows and, from 1100 px wide, a 340 px help panel (`card`, a 20 px Geist SemiBold heading,
  `BODY_S` `muted` text) that explains the focused row and names its `settings.json` key.
- Row: at least 56 px, 8/16 px padding, radius 8; label in Geist Medium 15 with a 12 px `muted` description; the
  control on the right. A focused row fills with `surface_high` and the ring surrounds the row.
- Segmented control: 3 px padding in a ground-filled, `line_strong`, radius 9 track; options 30 px, 13 px `muted`;
  the selected one `surface_high` with paper text, and a 2 px inset accent edge while its row has focus.
  Left and right change it.
- Toggle: 46 x 26 track (off `line_strong`, on accent) with a 20 px knob (off `muted`, on ink) and ON / OFF in
  `LABEL_S` before it.
- Slider: 280 px track 6 px high (accent fill, `line_strong` rest), 18 px paper thumb, the value in mono 13 right.
- Paths rows: name, the path in `DATA` (middle-truncated), status line, small actions (OPEN, REMOVE). No key-file
  row.
- Controls tab: a 30 px mapping header in `EYEBROW` and 38 px mapping rows; a row waiting for a press fills with
  `capture` and the prompt bar shows only CANCEL.

### Cheat database page (built)

Settings > Online and developer options > CHEAT DATABASE (#2639, #4755) is a settings sub-page in the order the
Online play page uses: a SETTINGS eyebrow, the `TITLE`, a box with the status, the `BODY_S` `muted` consent text, then
one row of buttons. The box's first line is the state before anything is pressed ("Not installed yet." or "Installed
on 2026-12-16.", the day `cheat.db` was written) in `BODY`. Under it is the result of the last try as one line of its
own in `BODY_S`: `ready` for "Cheats added for 1,234 games. All start off.", `error` for a refusal ("That file isn't a
cheat database. Nothing was changed."), `muted` while a download or a check runs. A refusal's code and reason are a
`CAPTION` `muted` line under it ("Detail: CHEAT_DB_NOT_A_DATABASE: ..."), never part of the explanation. The consent
text sits right above the buttons it is about. The row is DOWNLOAD (the primary action, the default focus), USE MY OWN
FILE and BACK, left to right; where the build cannot download, USE MY OWN FILE is the primary one. A result is not
repeated on the next visit to the page; one that arrives while another view covers the page, and the question about
a source found or a file chosen meanwhile, wait until the page shows. The confirmation page (source, maintainer and licence, then DOWNLOAD or IMPORT
and CANCEL) keeps CANCEL as the default focus.

### Controller settings (built)

From Settings, choose CONTROLLER AND KEYBOARD on the Controls row. It opens one page under the top bar with
SETTINGS active. Under the `CONTROLS` heading (left out
below 680 px tall), CONTROLLER and KEYBOARD (the one shown filled; Up from the first binding) choose whose bindings the
page shows, beside one status line: what the last binding changed, a load or save problem in `error`, the prompt
while a button is awaited, or which controller is connected. Two cards side by side:

- BUTTONS: the eyebrow names the mapping being edited (`BUTTONS · GLOBAL MAPPING`, or the game's own in `ready`),
  then the 14 PSP controls in two columns of name and binding. The binding is a small button with the host button's
  name; the control the status line names is in `accent` (`error` when it was left with nothing); the control waiting
  for a press shows `Press a button…` as the primary button. Choosing it again, or Esc, cancels the wait. Between the name and the button a 20 px prompt glyph
  (`nk_ui_prompt_glyph_in`, #1299) shows the binding as the device shown prints it, whatever device drives the page:
  the controller in the set of the pad last used or connected (the neutral position dots with none), its face
  buttons by position, the shoulders, Start and the D-pad as the prompt bar draws them, and any other input as a pill
  named the way that pad names it (VIEW, ZL, L3); the keyboard as a keycap with the key's printed legend (SHIFT, ENTER,
  X) or the arrow keys. A control with nothing bound has no glyph.
- STICK AND TRIGGERS: PSP STICK with LEFT STICK or RIGHT STICK (which controller stick drives it), dead zone and
  trigger threshold with - and +, CALIBRATE STICK, and LIVE INPUT in `DATA`: the raw stick, the PSP value it maps to,
  the triggers and the buttons held, named as the binding words name them (#5091).

An input another control already uses moves to the control chosen, and that control takes the chosen one's input in
its place, so one input never drives two controls and every mapping can be saved. The status line names what changed
("PSP Cross now uses B (Circle), not A (Cross)."), calling the PSP's control PSP because a PlayStation pad has a
Cross of its own; a control left with nothing (the chosen one had no input to give) is named in `error` so
it can be bound next. Nothing a player does here can take the launcher's own keys and
buttons, which no mapping changes: the arrows, Enter and Esc, and the pad's D-pad, south and east buttons.

With KEYBOARD (#1299) the rows show each control's keys by their names on a US keyboard (`KEYS · GLOBAL MAPPING`),
the waiting control shows `Press a key…`, and the next key pressed is its key; Esc or a controller press stops the
wait. A key another control uses moves as a controller input does; a key that cannot be bound (Esc and the function
keys, which the runtime keeps) is refused and the status line says why in `error`. The stick card is ANALOG STICK:
the stick's four keys (UP, DOWN, LEFT, RIGHT; I, K, J and L by default) as rows like the buttons', where a held key
pushes that axis to its edge in game, then the keys Nakagawa keeps. Under the card, beside BACK, MOUSE AIM: OFF or
MOUSE AIM: ON says whether the mouse moves that stick too; the card has no room for it at the largest text size.

On Android, LAYOUT beside TOUCH PAD opens a preview of the current mapping (#6169). NEXT BUTTON
has focus. Drag a button or use the direction and size buttons. The two views keep separate
positions and sizes. Reset clears the view shown. Done and Back return to LAYOUT.

With CONTROLLER shown, the same row has MENU SELECT: BOTTOM or MENU SELECT: RIGHT (#2576). It
chooses which of the pad's two buttons selects in the launcher and in the in-game menu; the other one goes back, here
when held too. It is a setting of the launcher (`confirm_button` in `settings.json`, `south` or `east`, handed to a game
as `SR_CONFIRM_BUTTON`) and no part of a mapping, so RESET TO DEFAULTS and a game's own mapping leave it, and the status
line says that games keep their own buttons: the PSP's dialogs and on-screen keyboard follow the PSP's own setting. The
prompts name the new buttons at once, the press that made the change counts once, and a remote and the keyboard never
change.

A controller SDL has no layout for is a joystick to SDL and does nothing (#2576). While one with at least four buttons
is connected, the status line says "A connected controller isn't recognized. Set it up to use it." and SET UP THIS
CONTROLLER stands before it. With none, and the controller in use set up here earlier, the button is SET UP AGAIN. It
opens a 720 px dialog card, as a calibration step does: `SET UP A CONTROLLER, 3 OF 21` in the eyebrow, what to press in
`TITLE`, a lead, a bar of the steps done, one line kept for the note ("Now let go." in `ready`; "That one is already
used. Try a different one." or "That wasn't a stick. Push the stick itself." in `error`), a `CAPTION` that says what can
skip and cancel, then CANCEL, the first focus, and SKIP. The bottom and the right button have no SKIP: without them the
menus could be neither used nor left. The controller being set up moves nothing on the page; the keyboard, the mouse,
touch and another controller do. Once those two are answered, the bottom one held for a second skips and the right one
held cancels, whichever of them MENU SELECT names: the note says so ("Keep holding to skip.") and the caption is
"Hold the bottom button to skip, or the right one to cancel." Before that the caption names the other inputs and the
minute's wait, and says "This controller doesn't work here yet." only for one SDL has no layout for. The launcher lets
go of what it holds as the setup begins and ends, so the first press after it counts. Esc, another page, unplugging it and a minute without a press end it and write
nothing. An input counts once it is let go and the axes are still, so a trigger that also presses a button is its axis,
and a button that also moves an axis is the button (`InputPadSetup` in `src/player/input_settings.h`). The layout goes to
SDL at once and into `<config>/gamecontrollerdb.txt` as one line, in place of an older line of the same controller; the
launcher and a game read that file at start, and only when there is one.

MOUSE AIM (#1791) opens the mouse aiming settings, which replace the cards with a 720 px dialog card as a calibration
step does: the mapping they belong to in the eyebrow (`MOUSE AIMING · GLOBAL MAPPING`), a lead that says the mouse
pushes the PSP stick in a game, that the game keeps the pointer until it is paused, and that a change applies when
a game next starts, then five rows in a box, each with its control on the left as a Settings row has it: MOUSE AIM (the shared switch), SPEED and
SMOOTHING with - and + (the speed in steps of 10% up to 200% and of 50% from there to 1000%, the smoothing in steps of
5% up to 95%; a value a hand-edited profile holds between two steps moves to the next step), INVERT LEFT AND RIGHT and
INVERT UP AND DOWN. Each change is written to the input profile as it is made. DONE, Esc or East returns to the keys,
on MOUSE AIM. The settings are the keyboard and mouse's: RESET TO DEFAULTS with KEYBOARD shown turns aiming off at
100%, and with CONTROLLER shown leaves it as set. Every row shows whole in every launcher window at every text size
(`test_controller_mouse_aim`).

A controller's buttons can be tried on this page without leaving it: LB, RB, Start and a short B only show under Live
input. B held for a second goes back to Settings, and the prompt bar says `Hold to go back` beside the pad's own B
glyph. The hold ends when the window loses the focus. Esc and the mouse act at once. While a control waits for its
button, B is that button and the prompt bar says `Change`; where a key is waited for, any press on the controller ends
the wait and the bar says `Cancel`. The control that waits keeps the focus: a direction held or a stick let go
meanwhile moves nothing. In the calibration B cancels, and in the mouse aiming settings it goes back to the keys.

A host input is named by the label the pad shown prints on it, the pause menu's word for that button (#4987):
`Cross`, `L1` and `L2` on a PlayStation-type pad, `A`, `LB` and `LT` on an Xbox-type one, `B`, `L` and `ZL` on a
Switch-type one. A pad of no known family gets the label with its other common name in brackets (`A (Cross)`,
`LB (L1)`, `RT (R2)`). The D-pad's directions, the paddles and a stick press on a Switch-type pad keep this page's own
words. The pad shown is the one the launcher plays with, also while the keyboard is used. The game picks its pad by the
same rule (`nk_pad_should_select`), and the pause menu's Controls table names that one (#5091). A key pair of one modifier
reads as the modifier alone (`Shift` for Left and Right Shift), so every default binding, two inputs included, and any
one input fit their button whole: at most 20 characters (`INPUT_SETTINGS_BINDING_TEXT_MAX`), the width
`test_binding_labels_fit` checks at every launcher size. The margin leaves room for the prompt glyph beside the binding
(#1299).

Under the cards RESET TO DEFAULTS (the device shown only) and, with a game selected, USE THIS GAME'S OWN MAPPING or
USE THE GLOBAL MAPPING; BACK sits at the right end, under the stick card. For a game with its own mapping,
EDIT GLOBAL MAPPING shows the global one and EDIT THIS GAME'S MAPPING goes back; neither changes which one the game
uses (#5648). There is no save step: every change is written to the input profile as it is made, and a write that
fails says so in the status line. Every way out (BACK, Esc, B held, a tab, a dropped file, closing the window) tries
a failed write again first; if that fails too, the page stays once and says `Not saved. Back again leaves without saving.`
The page opens on the first binding, with the selected game's own mapping if it has one and the global one otherwise (#5587).

Every row shows its whole name, and its whole binding when that has at most 20 characters, in every launcher window at
every text size (`test_controller_rows_read_whole`, #5354). Each default binding and each single input is within that;
two inputs a player binds to one control may be longer, and the button then ends them with "…" where they do not fit.
(On the keyboard page the stick's four keys share the width: bindings that long on them as well can cut a button's
sooner.) The names have 104 px, or what the bindings leave them where the text is larger; a name wider than that takes
two lines of 16 px, scaled with the text. The button keeps its 34 px, and the row beside it takes the same height, so
the two columns stay level and an arrow key goes to the row it goes to at 100%. A page with a wrapped name takes the
compact layout of a short window (no heading, narrower gaps and top margin) unless the window has the height for both.
Above 100% text the PSP stick's line of LIVE INPUT and the line of held buttons may each take a second row. Room for
both is kept free while it is not needed, so that moving the stick or pressing a button does not move the page. More
held buttons than two rows hold end in "…". At 720 px tall that page has the narrower top margin, so the buttons at
the bottom keep theirs.

Calibration replaces the cards with a 720 px dialog card per step: rest (a progress bar, CANCEL only), range
(FINISH) and result (ACCEPT), each with its live numbers. The numbers, here and under LIVE INPUT, are those of the
stick chosen as the PSP's. While rest and range read the sticks these move no focus; the D-pad and the keyboard do.
Esc or East cancels a step and returns to CALIBRATE STICK.
Every page, the mouse aiming settings and the second stick's buttons included, fits 960 x 540.

With CONTROLLER shown, SECOND STICK (#1791) sits in the same place, `SECOND STICK: OFF` until a direction has a button.
It opens the same kind of dialog card: for each of Up, Down, Left and Right a PSP button chosen with < and > (none, the
D-pad, then the others; Home and Hold are not offered), and one row with the dead zone (from 10%) and the point a
direction presses at (to 70%, which a stick pushed to a corner still reaches both ways), in steps of 5%. The second
stick is the one that does not move the PSP stick, and the lead names it. In the mouse aiming settings the button beside
DONE says what the mouse does, `MOUSE MOVES THE STICK` or `MOUSE PRESSES BUTTONS`; with buttons, CHOOSE BUTTONS opens
this page over those settings, and so does the switch while no button is chosen. The game takes the pointer only once a
direction has a button; until then the lead says that the mouse does nothing. DONE, Esc and East return to where the
page was opened from.

### Developer log (built)

F12 in developer mode opens one card under a top bar without tabs: a `warning` `▲ DEVELOPER MODE` eyebrow, the
privacy line (on this device only, paths as `%USERPROFILE%`), then the whole log in `DATA` on the ground colour, each line
cut to the card's width, in a box that scrolls: it opens on the newest lines and follows new ones while it shows the
end, and the wheel, a drag, Page Up and Page Down (the pad's triggers; a page is the box less one line) scroll it.
Under it, COPY, SAVE, LAYOUT INSPECTOR: OFF (or ON) and CLOSE (primary, focused first), with the last notice beside
them. Esc or F12 closes it. While the log covers Bring In, Replace or Other Name, keys go to the log.
The question stays open. The layout inspector is Clay's own (`nk_ui_set_layout_debug`): a panel down the right of
every launcher screen that lists the layout and outlines the element under the pointer, until it is turned off or
developer mode ends. The screens keep their width, so the panel covers their right side.

### First run (C7)

On Android the launcher draws the start mark after reading settings, before loading the library,
recovering files, finding demos and reading controller pictures.
The first frame starts a one-second clock while the library checks its packages. The mark stays
until those checks finish. A press skips it and goes no further. Direct launches, returns from a game,
named views, captures, scripts and runs without a window skip it. Reduce motion cuts to the next
page as soon as the library is ready.

Only a profile without games, settings or a nickname sees Welcome. ADD A GAME opens the disc
page of the setup. TRY A DEMO opens the first playable demo's game page in the library row's order.
Back returns to the library. Without a playable demo the button is absent. LOOK AROUND opens the library. Each saves
`welcome_done` in settings version 2. Nickname stays in Settings. The mark moves from 26% of the
page height to 21% on Welcome or to the top bar's actual box in 0.65 seconds. Pages fade over
0.45 seconds. Setup slides out 30% and in 40% over 0.6 seconds, reversing on Back.

The first start and Welcome triple the wave peaks and allow luminance 0.11. Setup lowers the
target evenly with each chip, from GAME to PLAY, where the waves are the library's. Other pages use the library limit. Each wave frame
closes 7% of the gap. Reduce motion sets the level at once. The secondary buttons sit on
`scrim` because their edges alone fall below 3:1 over the brightest wave.

The chips show GAME, LOOK, CONTROLS, NAME, UPDATES and PLAY. Completed steps have a check.
GAME chooses and checks the disc. BUILD GAME and SKIP save the game and copy files when needed. Only BUILD GAME queues a build.
The game's tools question comes before LOOK. BACK never queues the same request again.
A tools download that fails, or a build that can't start, shows its card over the setup, and the card's Back goes on
with the setup.
After a copy, Back to the picker shows the finished copy and the file name Android supplied.
BACK on GAME leaves the setup and ends the copy of a picked file, and GAME says "Import canceled." when the setup
opens again.
LOOK sets the library default, the game's Ace switch where available and text size.
CONTROLS appears with a controller and offers setup for an unknown one. NAME groups the nickname
and game language. A nickname or update question answered before this setup is left out, chip included. BACK passes
by an update question answered in this setup. On the PLAY step Android can ask to show build notifications. PLAY shows
progress, the ready game or how to build later.
PLAY fades to the library over 0.45 seconds. The mark glides between the two top bars. Reduce motion
keeps the cut. The build keeps running. Developer mode and PSP fonts live in Settings.

### Error dialogs (C8)

- Over the scrim, centred, 16 px from the edges; at most 700 px wide, or 880 px with a details box (a path list or
  a boundary), whose line budget grows by one per 16 px of window height past 540 so its fix is never cut off;
  `surface_raised`,
  `line_strong` edge, radius 16, 26/28/22 px padding, 14 px gap.
- The card (`nk_ui_dialog_begin`, also every flow card and the in-game overlay's) is a Clay floating element,
  centred on the area it opens in: it moves nothing on the page, draws over it, and takes the pointer, so nothing
  under it is hovered or clicked (`test_modal_card_floats`). Held to less than 260 px of height, it takes 14 px
  above and 12 px below its content and an 8 px gap instead (`nk_ui_dialog_space`), so the room goes to the words and
  the buttons.
- Order: a status eyebrow in its colour with marker ("▲ CONTROLLER DISCONNECTED · GAME PAUSED"), a `TITLE` that says
  what happened in plain words, a `BODY` `muted` paragraph that says what to do, an optional detail box (ground
  fill, `line`, radius 10, `DATA` lines for paths or codes), then the button row: the recommended action first as
  primary, the way out last ("NOT NOW", "CANCEL"); a destructive action is a danger button and is never the
  default focus.
- Focus is trapped in the dialog and starts on the first button; BACK closes it with the safe choice.
- Cases to cover: unreadable or unsupported disc image (a store package is not a disc image, except the PSN release of a UMD game, which is imported as its disc), a different release of
  a known game (add as Experimental), build failure (stage named, log path shown), controller disconnected, quit to
  library. A disc whose program can't be decrypted gets the plain reason and its folder, never a request for a
  key file.

### Launcher questions

The SDL launcher retains the last full page in a render target. A question draws a translucent scrim and its own
controls over that still. Only the question receives input. A first page without a previous frame, or a renderer
without target textures, uses the solid page colour. A device reset drops the retained page.
When several library notices are waiting, Next shows one at a time. The local calendar determines Today and
Yesterday, and the computer's clock format determines how the time appears. Backup names retain seconds.

### In-game overlay (C9c, built)

Drawn by the runtime over the frozen game frame under the `scrim` while the game is paused
(`src/rt/overlay/`, hosted by the pause presenter in `src/rt/gui.c`). No top bar and no waves: one card centred
16 px from the edges, and the prompt bar along the bottom. The card is the error dialog's (`nk_ui_dialog_begin`).

A game's window opens at 960 x 544 pixels, which is 480 x 272 logical px at a 200 % display scale, so every page must
work there with a keyboard or a pad's D-pad alone (#6056). A page taller than its card scrolls, never shrinks its text. On a page
that is read (Controls, Profile and the two dialogs) the buttons stay in view under what scrolls, and an up or down
move that finds no button scrolls it; the prompt bar then says SCROLL on the first two. Another page opens at its
top, already scrolled to its focus in its first picture. `test_a_small_window_reaches_everything` in
`tests/native/test_overlay_screens.c` walks every page at 100, 150 and 200 % and requires each text whole at some step
and the control in focus whole at every step.

- Menu (480 px card): `GAME PAUSED` eyebrow in `muted`, the game's name in `TITLE` (two lines at most, else
  "Paused"), the disc ID in `DATA` `muted`, then a full-width column of buttons: RESUME (primary, 52 px, the
  default focus), SETTINGS, CONTROLS, MARK A PROBLEM HERE, QUIT TO LIBRARY. The mark entry is there only where a
  problem report can list the mark: not in a one-game Lite build or on Android. In developer mode (the library's
  setting, passed to the runtime as `SR_DEVELOPER_MODE`) VRAM VIEWER and PROFILE come before QUIT TO LIBRARY. Prompts: MOVE,
  SELECT, RESUME.
- Cheats (640 px) follows CONTROLS when the paused game has a cheat list. One entry per page
  leaves room for the file line and reason. Changes last for this run. The library saves choices.
- Settings (640 px, or 880 px with shorter rows when the window is under 720 px high): Settings rows as in C6, in
  this order. Fullscreen is a toggle, shown only when the game window can change mode. Game scaling is a segmented
  control (SHARP, INTEGER, SMOOTH; left and right step it, Confirm cycles it). Render scale is a segmented control
  (1X to 4X, or 8X), shown only in an Enhanced or Ace run on the Vulkan renderer; its description says that the launcher saves
  it for the game where it does, or what to do after a refused change
  ([contract 10.25](ENHANCEMENT_CONTRACT.md#1025-changing-the-render-scale-while-a-game-runs)). Frame pacing is a segmented control
  with the library's two choices (PSP TIMING, NO EXTRA CAP), shown only when one of them is in force, so a
  developer's numeric `SR_FPS_CAP` gets no row. The performance HUD is a toggle, and Ace Mode's speed readout one
  more in an Ace run that can draw it. Dump textures, last, is a toggle shown only in an Enhanced or Ace run on the
  Vulkan renderer; its description says what it saves, or why the last start was refused, and while it is on how
  many files it has saved, why it stopped when it did, and how many textures that change every frame it no longer
  saves. A `FOOTNOTE` says the changes apply now and last until the game closes; the player's Settings keep the
  saved values. A description takes as many lines as it needs; in a card narrower than 580 px inside, it goes under
  the label and the control, across the row. BACK. With all seven rows in a 960 x 600 window BACK starts below the card's edge; focusing it scrolls
  to it, and Esc goes back from any row.
- Controls (640 px, or 880 px in two side-by-side tables when the window is under 720 px high, there are more
  than six rows and each binding's cell keeps 120 px): a PSP / KEYBOARD / CONTROLLER header in `EYEBROW` and 38 px rows
  (34 px in a window under 720 px high, 26 px in a card under 260 px, which leaves out the title the eyebrow already
  gives) with `line` dividers; a binding longer than its cell goes on in the next line, and an unbound control shows an em dash. The rows describe the mapping in force: the window's own key
  table and the input profile, with the pad's buttons named for its family (A, B, X, Y and LB for an Xbox-style
  pad, Cross and L1 for a PlayStation-style one, the position for an unknown pad), the prompt bar's rule. A
  `FOOTNOTE` points at the player's Settings for remapping. BACK.
- VRAM viewer (developer mode, 920 px): `GAME PAUSED · DEVELOPER` eyebrow, "VRAM viewer", rows for Source, Address,
  Stride and Format (and Capture when the run recorded VRAM captures), the decoded window, and a `FOOTNOTE` that the
  view is read-only. Long values wrap inside their rows. BACK.
- Profile (developer mode, 760 px): the same eyebrow, "Profile", the host's formatted performance counters as label
  and value rows ("No data yet." before the first), and one bar per second for cpu, ge wait, present
  and idle. BACK.
- Mark a problem (560 px, #3404): `GAME PAUSED · MARK A PROBLEM` eyebrow, "What went wrong?", that nothing is sent,
  then SOUND, PICTURE, CONTROLS and SOMETHING ELSE two to a row, and BACK. A choice writes one mark to the run log;
  the page then says `● MARKED · GAME PAUSED` in `ready` and where the report is, or `▲ NOT MARKED · GAME PAUSED` in
  `warning` when the log could not be written, with RESUME (primary) and BACK.
- Quit to library (560 px): `▲ QUIT TO LIBRARY` in `warning`, "Quit" and the game's name, "Anything the game has not saved is
  lost.", then KEEP PLAYING (primary, the default) and QUIT TO LIBRARY (danger, never the default).
  Below 272 logical px high, the dialog omits the eyebrow and asks "Quit the game?" if the name needs a
  second line. While a save is
  in progress the dialog says so ("The game is saving") and offers RESUME and BACK only.
- Controller disconnected (560 px): `▲ CONTROLLER DISCONNECTED · GAME PAUSED` in `warning` and what to do; once a
  pad is back, `● CONTROLLER CONNECTED · GAME PAUSED` in `ready`. RESUME (primary) and PAUSE MENU.
- In a room of Online play or Local play the game goes on behind these pages (#5853). They lie over its moving
  picture, under the same `scrim`, and say `GAME STILL RUNNING` instead of `GAME PAUSED`. RESUME is BACK TO GAME,
  PAUSE MENU is MENU, and the menu's prompt bar says "The game keeps running while you're in a room." (at the end of
  the card, where the bar has no room for it). An entry that
  needs a paused game is disabled and says so in its label: `VRAM VIEWER · NOT IN A ROOM`.
  The open menu waits through the same two seconds as Pause in background before pausing.
- Input: Esc and the pad's Back action go back a page or resume from the menu. F1 and the pad's Start
  resume from any page. Guide resumes from anywhere. The back action on the controller dialog goes to the menu,
  never into the game. Back uses east by default and south when Menu select is Right. Back/View is separate.
- Without SDL3_ttf or the bundled fonts, the runtime shows the frozen frame under the scrim (C9b's overlay) and
  displays a fallback notice if it fits. It logs why the menu is unavailable. Esc, F1, Guide and the pad's Back
  action resume.

## States

- **Focused**: the ring (see [Focus](#focus)), plus the fill a component names: `surface_high` for a secondary
  button, a row or a tab, `line_strong` for a card's edge.
- **Hover and press**: pointer looks only (see [Hover and press](#hover-and-press)).
- **Disabled** (`NK_UI_BUTTON_DISABLED`): `dim` label, `line` edge, no fill (a primary button keeps `surface_high`).
  A disabled control takes no activation, and focus moves pass over it (`nk_ui_focus_enabled`). WCAG's contrast
  rule exempts inactive controls; this page still lists their pairs under [Known shortfalls](#known-shortfalls).
- **Dimmed row** (a Settings option that cannot apply as the page stands): the name in `muted`, a stepper's value
  and the current chip in `muted`, the other chips and the arrows in `dim`, the arrows inert, and the current value's
  edge in `selected_neutral_edge_dimmed`. The row stays in the focus walk, and the detail panel gives the reason.
- **Selected**: a value that is on or chosen fills with the accent and takes `ink` text; a selected Off, or the
  library's own value, is a `surface_high` box with a `selected_neutral_edge` edge and `paper` text, so a list of
  options that are off is not a column of accent boxes (`settings_enhanced_chip` in `scr_settings.c`). The active
  tab has `paper` text and the 3 px accent rule.
- **Status**: a marker shape and a word, then the status colour (see [Principles](#principles)).
- **Error**: a cross marker and a badge word in `error`, a plain title, and what to do (see [Messages](#messages)).
  A row that has a problem names it on the row in words (the launcher music row's "On: file missing", the
  controller page's status line in `error`).
- **Busy**: a progress bar (`nk_ui_progress_bar`: an accent fill on a 6 px `line_strong` track for a known
  fraction, a sweeping segment when the fraction is unknown) and a sentence that says what is happening.

## Messages

**Error cards** (`scr_error.c`, the [Error dialogs](#error-dialogs-c8) layout):

1. Eyebrow: `✕` and a short badge in `error`. The badge comes from the failure code (`player_error_badge` in
   `src/player/player_state.c`: `RUNTIME_PREMATURE_EXIT` reads "Game didn't start"); a code with no badge falls back
   to "Problem", and `ErrorCodeSourceTests` fails when the player raises a code that has none. The codes are stable
   and listed in [`FAILURE_CODES.md`](FAILURE_CODES.md).
2. Title (`TITLE`, `paper`): what happened, in plain words; "Something went wrong" only when the caller gave none.
3. The failed stage, when there is one, as a `warning` status pill ("Failed stage: …").
4. Message (`BODY`, `muted`): what to do next. A path in it that is wider than the card is broken across lines
   (`nk_ui_text_break`), as in Details.
5. Details (`DATA`, `muted`, wrapped in a ground-filled box): paths, the boundary, the log file.
6. Buttons: the recovery action first and primary (default "Back to library"), then a retry when the failure can
   be retried, then COPY DETAILS. The prompt bar says SELECT and BACK.
7. A reportable game-stop error with a disc ID adds REPORT THIS GAME and SEE EXISTING REPORTS. When the stop maps
   to a known issue, the row also says "This is a known issue (#N)." and offers VIEW ISSUE #N ON GITHUB.
   COPY DETAILS writes text to the clipboard; review it before sharing because it can still show local paths
   outside the profile. REPORT THIS GAME opens a GitHub discussion draft, with game,
   version, platform and problem facts in the browser URL. Opening it does not submit the draft or upload logs.

**The problem report** (Settings > Problem report, `settings_problem_report` in `scr_settings.c`) says before it
starts what the ZIP holds and what it leaves out. The ZIP uses a limited list of inputs and redacts known names
and common path shapes, not every private detail. The card previews a limited list with a count of the remaining
entries and reminds the user that GitHub issues are public. Creating the ZIP does not upload it. Its result line is `ready` when the report is written and `warning` when it
could not be written or Python is missing, and the warning names what to run instead. On Android the page has neither
the list nor the ZIP: a sentence, the log's last eight lines in a box, and COPY DETAILS (primary) and BACK.
If the drive fills before the PC can unpack the report tool, the same page explains why there is no file
and offers COPY DETAILS. The previous problem stays in the copied text.

**Wording rules** written down today: say what happened in plain words, then what to do; name the recovery action
on its button; say what is sent and what is not; describe what the build does, never what it may do later
([Principles](#principles)); never ask for or name a key file. A setting's sentence says what changes on screen
or in the sound and what it costs, in the words a player would use, not how it works inside. An Enhanced part
that changes the frame the game itself keeps
([guest-visible](ENHANCEMENT_CONTRACT.md#111-what-makes-an-item-guest-visible)) says so with the effect a player
can see ("Save pictures show it too."). SHARP GAME TEXT is the exception: its approved text leaves that to
[`YOUR_OWN_GAMES.md`](YOUR_OWN_GAMES.md) and [`SETUP.md`](SETUP.md). One thing has one name on every screen: build tools, never prerequisites;
copying a game's files, never staging or extracting assets. A rule against blaming the user, and a check on
wording, do not exist yet.

## Accessibility

- Aim for 4.5:1 for small text. Over the brightest wave, `muted` reaches 4.6:1 in Standard and 4.5:1 in the
  Wave theme. Love All uses `paper` for its credits note to meet the target in both. See [Contrast](#contrast)
  for the Standard theme's measured pairs and known shortfalls.
- Focus ring 14.4:1 against its dark edge on any ground, and that edge 18.7:1 on a white picture (see
  [Focus](#focus)); a stronger high-contrast ring from Settings > Accessibility or a Windows contrast theme.
- Targets are at least 44 px high. Small controls (`NK_UI_BUTTON_SMALL`) are 34 px at 100% text for a mouse or a
  controller, and 44 px while the player uses touch. A control
  is small by one rule: it acts on one row or item of a list, pages a list, or is a secondary button beside a
  card's main actions or on a notice. A screen's or card's main actions are at least 44 px high, as are the value buttons of
  Settings > Accessibility. Under that rule, the small controls are the value, switch and - / + buttons on the rows
  of the main Settings page and the Controls page (with the Controls page's stick, controller and calibrate
  buttons), the storage rows' buttons in Settings, the build queue's row buttons, a save's RESTORE and the Saves
  card's NEWER and OLDER, the account buttons of Add to
  Steam, Build for Android's OPEN FOLDER, the game page's HIDE on its picture notice, the buttons on the
  library's update, disc check and rebuild notices, and the error card's SEE EXISTING
  REPORTS (with REPORT THIS GAME too when the card offers a known issue). Two more are small to save room: the
  library's heading-row buttons (FIND, SORT and the page buttons) and the on-screen keyboard's keys, so that a row
  of cards still fits under the find box at 1280 x 720. The in-game menu's entries under RESUME turn small only
  when the full-size menu does not fit the game window (`overlay_pause.c`). RESUME is 52 px in the full menu and
  44 px in the compact menu. The
  interface size (100 to 200%) scales the whole layout through the density, and the text size (100, 125, 150 or 200%)
  scales type alone, with the layout reflowing around it.
- Reduce motion holds the waves and makes transitions cuts; Automatic follows Windows' Animation effects and Android's
  Remove animations.
- **Menu sounds** (`ui_sounds`) and **Launcher music** are off by default. **Game page music**, a game's own
  startup clip on its page, is on by default ([Components](#components) describes all three). No sound replaces a
  visual cue.
- Colour never carries meaning alone: a status is a marker shape and a word, a selected value has an edge or a fill
  as well as its text colour, and a key the on-screen keyboard cannot type loses its outline as well as dimming.
- On Windows the launcher gives a screen reader each control's name, role and state, the text around them, and the
  focus as it moves ([#2748](https://github.com/Jstar269/nakagawa-recomp/issues/2748)). `src/ui` lists them from the
  calls that draw the page (`nk_ui_access_item`), and `src/player/ui/player_ui_access.c` answers UI Automation with
  that list. No screen reader has been tried with it.
- Not there yet: no screen-reader support in the in-game menu, on Linux or on Android; English is the only shipped language;
  no light theme and no colour-blind palette;
  a Windows contrast theme changes the focus ring only. The full list, with workarounds, is in
  [`ACCESSIBILITY.md`](../ACCESSIBILITY.md#known-limitations).

## Contrast

Each text colour is measured against each background the UI draws it on, with the WCAG 2.x formula: relative
luminance from the sRGB channels, and (lighter + 0.05) / (darker + 0.05). The targets are WCAG's, used as a guide
for the launcher (see [`ACCESSIBILITY.md`](../ACCESSIBILITY.md#what-we-aim-for)):

| Kind | Target | What it covers |
| --- | --- | --- |
| Normal text | 4.5:1 | every role under 24 px, or under 18.66 px (14 pt) in a bold face |
| Large text | 3:1 | 24 px and up, or 18.66 px and up in a bold face; the test counts Geist SemiBold and Chakra Petch Bold as bold |
| Focus indicator | 4.5:1 | the ring against what it touches; WCAG asks 3:1 |
| Selection edge | 3:1 | the edge that marks a current value without the accent, against what is around it |

Sizes are logical px at the 100% text size; a larger text size only makes text larger. A pair's kind comes from the
smallest role the record lists for it, so a pair used for both headings and captions is held to 4.5:1.

How the backgrounds are measured:

- A colour with alpha is composited over what it is drawn on before measuring, channel by channel in sRGB bytes
  as `nk_ui_composite_luminance` does. The worst case is used: `art_scrim` under a badge over a white picture.
- The animated background uses `NK_UI_WAVES_LUMINANCE_MAX`. The library still has a separate ceiling
  for each channel. The core test checks every pixel in both orientations against the ceiling and
  the token test checks lettering against that brightest possible pixel.
- Text inside a box that is filled with the ground (a details box, a Settings stepper) counts as text on the ground.

The default theme's enabled switches meet the 3:1 non-text target. The token record below measures each
pair once. A pair also used for lettering keeps the stricter text check.

| Switch part | `surface` | `surface_raised` | `surface_high` |
| --- | ---: | ---: | ---: |
| OFF edge (`selected_neutral_edge`) | 6.73:1 | 5.60:1 | 4.48:1 |
| ON track (`accent_dark`) | 14.39:1 | 11.98:1 | 9.58:1 |

The OFF knob on its track measures 3.31:1. The ON knob measures 13.69:1.

### Known shortfalls

The default palette has no exceptions in the measured pairs. The disabled label and the weaker
selection edge meet the same targets as enabled controls. Copy labels, titles in place of icons and
overlay footnotes must each reach 4.5:1 on all their backgrounds.

## Building and checking a screen

Before review, check each point:

- [ ] Every colour, size, radius and duration comes from the theme (`nk_ui_theme(ui)`, `NK_UI_*`, `nk_ui_type`); a
  new one is added to `src/ui/nk_ui_theme.h` and `.c`, to the tables above and to the [Token record](#token-record)
  in the same change.
- [ ] Each new text colour on a new background is a pair in the record's `pairs`, with where it is drawn, and meets
  its [contrast](#contrast) target.
- [ ] Every action works with a D-pad and two buttons, and with the keyboard; the prompt bar names each one.
- [ ] The default focus is a safe action, never a danger button.
- [ ] Long text either wraps whole on a page that scrolls or has another place to be read in full
  ([Text](#text-wrapping-and-length)).
- [ ] A failure says what happened and what to do, and has a named way out ([Messages](#messages)).
- [ ] `python -m unittest discover -s tests/native -p test_player_ui.py -k PlayerUiDesignTokenTests` passes, and
  the gates below do.

The gates:

1. Compose the screen from the components above; give every element a stable id (sub-parts use
   `nk_ui_child_id`). Ids follow one scheme (`src/ui/nk_ui.h`): a screen makes its ids with its own macro over
   `NK_UI_ID(screen, offset)`, the screen's byte coming from the table there, so two screens never collide; a run of
   ids made by adding to a base declares `<BASE>_SPAN`, and nothing else may fall inside it; ids that several screens
   name are `PLAYER_UI_ID_*` in screen 0x00. `PlayerUiIdSourceTests` in `tests/native/test_player_ui.py` checks the
   table, the ranges and the spans, and the screen tests fail on any id Clay reports twice in one frame.
2. `mingw32-make nk-ui-player-screens-selftest` compares the draw-list dumps in `tests/fixtures/nk_ui/*.golden` and runs
   the layout checks (ring outside the focused card, centred labels, grid gaps). After an intended change, run
   `build/test_player_screens --write-goldens` and say in the pull request why each golden changed.
3. `mingw32-make nk-ui-player-screens-capture NK_UI_CAPTURE_DIR=<dir>` saves offscreen captures of each state at
   1280 x 800, 1920 x 1200 at 150% and 960 x 600, from synthetic fixture titles only. Compare them with the
   design boards before review.
4. The in-game overlay's pages have their own gates: `mingw32-make nk-ui-overlay-screens-selftest` (flow, focus,
   fit at those three sizes and at 960 x 544 at 100, 150 and 200%, and `tests/fixtures/nk_ui/overlay.golden`; rewrite it with
   `build/test_overlay_screens --write-goldens`) and `mingw32-make nk-ui-overlay-host-selftest` (the runtime host on
   SDL3_ttf, the bundled fonts and real key events). `mingw32-make nk-ui-overlay-screens-capture
   NK_UI_CAPTURE_DIR=<dir>` saves every overlay page, the developer pages included, at all six, drawn as
   the overlay host draws them, for review by eye.
   - The Controls page lays its rows out in two tables side by side on a window under 720 px tall, so all ten
     show at once. A window too narrow for both shows one, which up and down scroll: the rows are read, not chosen, so
     none takes the focus.

## Loose ends in the code

Found while writing the [Token record](#token-record). None is changed here: each is a question for the owner, and
until one is settled the record lists the code as it is.

- `capture` is in the theme and in the Colour table, but no screen draws it.
- `focus` and `accent_dark` are two fields with one value (`#80F6DA`): the ring reads `focus`, while focused
  steppers and overlay rows draw their edge in `accent_dark`.
- Copies of theme colours outside the theme, which a theme change would not reach: `NK_UI_ACCENT_RGBA` and
  `NK_UI_PAPER_RGBA` (the N1 mark and the showcase art, `nk_ui_widgets.c`), and the empty library's disc icon
  (`library_empty` in `scr_library.c`: the accent and `surface_high` as literals). The waves read the
  ground from the theme (`nk_ui_theme_n1()->surface`), not from a copy.
- The build and developer log boxes fill with `#080B0F`, darker than the ground, written as a literal in
  `scr_build.c` and again in `scr_devlog.c`; there is no token for it.
- The art tints (`nk_ui_art_tint`), the showcase fills (`nk_ui_art_fill`) and the showcase pictures' colours
  (`#3DD6C6`, `#8B7CFF`, `#FF5A5F`, near but not equal to `ready`, `info` and `error`) are literals in
  `nk_ui_widgets.c`.
- The high-contrast ring's white and black are literals in `nk_ui_focus_ring` (`nk_ui.c`), not theme fields.
- Component metrics off the scales: the detail and log boxes' radius 10 (`scr_flow_box_style`), the art
  placeholder's radius 6, a stepper arrow's radius 7 (`NK_UI_RADIUS_CONTROL - 1`), the progress track's radius 3;
  the dialog's 26/28/22 px padding and 14 px gap, the button's 18/22/34 px side padding, and the overlay row edge of
  2 px. Component-internal metrics have no rule yet.
- The in-game overlay's quick settings (`overlay_quick.c`) build text styles by hand (Geist Medium at 15/22, 12 and
  13/18 px) instead of taking a role from `nk_ui_type`; Geist Medium has no role in the type scale.
- `NK_UI_FONT_DISPLAY` (Chakra Petch SemiBold) is registered, but no role or screen uses it: the display roles use
  `NK_UI_FONT_DISPLAY_BOLD`.
- `PLAYER_UI_READY`, `PLAYER_UI_WARNING` and `PLAYER_UI_INFO` (`player_ui_nk.c`) read `nk_ui_theme_n1()` directly
  rather than the theme the frame draws with (`nk_ui_theme(ui)`). There is one theme, so the two agree today.
- This page's [Error dialogs](#error-dialogs-c8) and elevation levels put a dialog "over the scrim", but the
  launcher's dialogs and flow cards draw no scrim; only the in-game overlay does (`src/rt/gui.c`).
- `NK_UI_MOTION_BASE`'s comment names a toast, and the UI has no toast.

## Token record

Each screen chooses its text colours. The native tests inspect the colours in the text draw commands.
`test_player_screens.c` checks the locked achievement description, the overflow note and the Love All credits
note in both launcher themes. `test_overlay_screens.c` checks the empty VRAM picture's caption.

`PlayerUiDesignTokenTests` in `tests/native/test_player_ui.py` reads source text and the token record below.
It calculates contrast for the listed pairs and checks that:

- every `NkUiTheme` field is under `colours` with its value in `g_n1_theme` (`src/ui/nk_ui_theme.c`), and the
  Colour table above agrees;
- every opaque colour literal in `src/ui/*.[ch]`, `src/player/ui/*.[ch]` and `src/rt/overlay/*.[ch]` is a theme
  value or is under `outside_theme` with its file, and every `outside_theme` entry is still in its file;
- every `#define NK_UI_*` in `src/ui/nk_ui_theme.h` and `src/ui/nk_ui_waves.h` is under `metrics` with its value;
- `type` matches `g_type_scale` and the wrap rule in `nk_ui_type`, and the Type table above agrees; `fonts` matches
  the `NK_UI_FONT_*` slots and `g_font_paths`;
- every pair in `pairs` meets its [contrast](#contrast) target, or is a [known shortfall](#known-shortfalls) with
  the ratio recorded there and in the test.

Colours are `#RRGGBB`, or `#RRGGBBAA` when not opaque. In `backgrounds`, `colour` names a colour above, `over`
composites it over another colour, and `luminance` names the metric that gives a background by its luminance alone.
In `pairs`, `kind` `text` lists the type `roles` drawn there; `focus` is held to 4.5:1 and `edge` to 3:1.

<!-- player-ui-tokens -->
```json
{
  "colours": [
    {"name": "ink", "value": "#071927", "role": "text on an accent fill"},
    {"name": "paper", "value": "#F5F8FF", "role": "primary text; prompt glyph tint"},
    {"name": "surface", "value": "#081222", "role": "page background"},
    {"name": "surface_raised", "value": "#14243B", "role": "cards, panels, dialogs, flow cards, prompt bar"},
    {"name": "surface_high", "value": "#21354D", "role": "chips, pills, tags; focused or hovered secondary button, row and tab; disabled primary button"},
    {"name": "accent_dark", "value": "#80F6DA", "role": "primary actions, current selection and progress"},
    {"name": "accent_light", "value": "#2F6FD0", "role": "accent on a light surface; reserved, the UI has none"},
    {"name": "accent_pressed", "value": "#59CBB5", "role": "pressed primary button"},
    {"name": "ready", "value": "#2DD4BF", "role": "ready status"},
    {"name": "warning", "value": "#FFDA87", "role": "needs setup, failed stage, developer mode"},
    {"name": "info", "value": "#C29AF4", "role": "experimental features and notes"},
    {"name": "error", "value": "#FF9D97", "role": "unsupported, failed, remove; danger button text"},
    {"name": "muted", "value": "#B5C5DA", "role": "secondary text and copy labels"},
    {"name": "focus", "value": "#80F6DA", "role": "keyboard and controller focus ring"},
    {"name": "line", "value": "#34455D", "role": "hairlines, card edges, disabled button edge"},
    {"name": "welcome_intro", "value": "#E3EAF2", "role": "welcome tagline"},
    {"name": "welcome_edge", "value": "#8A95A5", "role": "welcome button edge"},
    {"name": "line_strong", "value": "#536780", "role": "control and chip edges, focused card edge, progress track"},
    {"name": "dim", "value": "#98A7BC", "role": "disabled controls and footnotes"},
    {"name": "pressed", "value": "#21354D", "role": "pressed secondary button, row, tab or card"},
    {"name": "pressed_danger", "value": "#2A1A1C", "role": "pressed danger button"},
    {"name": "scrim", "value": "#081222C7", "role": "the ground at 78% over the frozen game frame under the in-game overlay"},
    {"name": "art_scrim", "value": "#081222B8", "role": "the ground at 72% under a badge on title art"},
    {"name": "art_label", "value": "#C9D6E3", "role": "the size note on the hero art"},
    {"name": "placeholder", "value": "#3A4552", "role": "art placeholder outline, inactive prompt glyph dots"},
    {"name": "capture", "value": "#223046", "role": "control waiting for input"},
    {"name": "accent_hover", "value": "#ACFFEB", "role": "primary button under the pointer"},
    {"name": "selected_neutral_edge", "value": "#889DB5", "role": "neutral selected value and scroll thumb"},
    {"name": "selected_neutral_edge_dimmed", "value": "#778AA3", "role": "edge of an inert selected value"}
  ],
  "outside_theme": [
    {"name": "mark_paper", "source": "src/ui/nk_ui_theme.h", "symbol": "NK_UI_MARK_PAPER", "value": "#F5F8FF", "role": "white strokes of the mark"},
    {"name": "mark_ink", "source": "src/ui/nk_ui_theme.h", "symbol": "NK_UI_MARK_INK", "value": "#0D223E", "role": "the mark on pale artwork"},
    {"name": "mark_mint", "source": "src/ui/nk_ui_theme.h", "symbol": "NK_UI_MARK_MINT", "value": "#80F6DA", "role": "mint strokes of the mark"},
    {"name": "shelf_limit", "source": "src/ui/nk_ui_theme.h", "symbol": "NK_UI_SHELF_LIMIT", "value": "#244C9B", "role": "brightest permitted library pixel"},
    {"name": "action_edge", "source": "src/ui/nk_ui_theme.h", "symbol": "NK_UI_ACTION_EDGE", "value": "#8193A9", "role": "secondary action outline"},
    {"name": "action_fill", "source": "src/ui/nk_ui_theme.h", "symbol": "NK_UI_ACTION_FILL", "value": "#101E33", "role": "secondary action fill"},
    {"name": "dock_color", "source": "src/ui/nk_ui_theme.h", "symbol": "NK_UI_DOCK_COLOR", "value": "#081427", "role": "launch bar"},
    {"name": "device_backdrop", "source": "src/ui/nk_ui_theme.h", "symbol": "NK_UI_DEVICE_BACKDROP", "value": "#0A1B1A", "role": "device panel surround"},
    {"name": "setup_rail", "source": "src/ui/nk_ui_theme.h", "symbol": "NK_UI_SETUP_RAIL", "value": "#557087", "role": "remaining setup progress"},
    {"name": "hc_ring_white", "source": "src/ui/nk_ui.c", "symbol": "nk_ui_focus_ring", "value": "#FFFFFF", "role": "high-contrast focus ring"},
    {"name": "hc_keyline_black", "source": "src/ui/nk_ui.c", "symbol": "nk_ui_focus_ring", "value": "#000000", "role": "the keylines either side of the high-contrast ring"},
    {"name": "log_box_build", "source": "src/player/ui/scr_build.c", "symbol": "scr_flow_box_style fill", "value": "#080B0F", "role": "the build log box"},
    {"name": "log_box_devlog", "source": "src/player/ui/scr_devlog.c", "symbol": "scr_flow_box_style fill", "value": "#080B0F", "role": "the developer log box"},
    {"name": "art_tint_0", "source": "src/ui/nk_ui_widgets.c", "symbol": "nk_ui_art_tint", "value": "#161C24", "role": "a title's art panel fill, chosen by its key"},
    {"name": "art_tint_1", "source": "src/ui/nk_ui_widgets.c", "symbol": "nk_ui_art_tint", "value": "#16324A", "role": "a title's art panel fill"},
    {"name": "art_tint_2", "source": "src/ui/nk_ui_widgets.c", "symbol": "nk_ui_art_tint", "value": "#1A1F2E", "role": "a title's art panel fill"},
    {"name": "art_tint_3", "source": "src/ui/nk_ui_widgets.c", "symbol": "nk_ui_art_tint", "value": "#12202A", "role": "a title's art panel fill"},
    {"name": "art_showcase_scene", "source": "src/ui/nk_ui_widgets.c", "symbol": "nk_ui_art_fill", "value": "#0E1A2B", "role": "the scene demo's art panel fill"},
    {"name": "art_showcase_breakout", "source": "src/ui/nk_ui_widgets.c", "symbol": "nk_ui_art_fill", "value": "#14101F", "role": "the breakout demo's art panel fill"},
    {"name": "art_accent", "source": "src/ui/nk_ui_widgets.c", "symbol": "NK_UI_ACCENT_RGBA", "value": "#6B9FF0", "role": "the N1 mark and showcase pictures; a copy of accent_dark"},
    {"name": "art_paper", "source": "src/ui/nk_ui_widgets.c", "symbol": "NK_UI_PAPER_RGBA", "value": "#F5F7FA", "role": "the N1 mark and showcase pictures; a copy of paper"},
    {"name": "showcase_teal", "source": "src/ui/nk_ui_widgets.c", "symbol": "g_showcase_scene, g_showcase_breakout", "value": "#3DD6C6", "role": "showcase pictures"},
    {"name": "showcase_violet", "source": "src/ui/nk_ui_widgets.c", "symbol": "g_showcase_scene", "value": "#8B7CFF", "role": "showcase picture"},
    {"name": "showcase_red", "source": "src/ui/nk_ui_widgets.c", "symbol": "g_showcase_breakout", "value": "#FF5A5F", "role": "showcase picture"},
    {"name": "empty_disc_accent", "source": "src/player/ui/scr_library.c", "symbol": "library_empty", "value": "#6B9FF0", "role": "the empty library's disc icon; a copy of accent_dark"},
    {"name": "empty_disc_hole", "source": "src/player/ui/scr_library.c", "symbol": "library_empty", "value": "#18202B", "role": "the empty library's disc icon; a copy of surface_high"},
    {"name": "wave_base_0", "source": "src/ui/nk_ui_waves.c", "symbol": "g_base_colors", "value": "#5E9CC2", "role": "ribbon colour"},
    {"name": "wave_base_1", "source": "src/ui/nk_ui_waves.c", "symbol": "g_base_colors", "value": "#2F6FD0", "role": "ribbon colour"},
    {"name": "wave_base_2", "source": "src/ui/nk_ui_waves.c", "symbol": "g_base_colors", "value": "#6B9FF0", "role": "ribbon colour"},
    {"name": "wave_base_3", "source": "src/ui/nk_ui_waves.c", "symbol": "g_base_colors", "value": "#A9C8F7", "role": "ribbon colour"},
    {"name": "wave_month_01", "source": "src/ui/nk_ui_waves.c", "symbol": "g_month_tints", "value": "#5E8CB8", "role": "January's tint, mixed half into each ribbon"},
    {"name": "wave_month_02", "source": "src/ui/nk_ui_waves.c", "symbol": "g_month_tints", "value": "#5894C4", "role": "month tint"},
    {"name": "wave_month_03", "source": "src/ui/nk_ui_waves.c", "symbol": "g_month_tints", "value": "#4F9CCB", "role": "month tint"},
    {"name": "wave_month_04", "source": "src/ui/nk_ui_waves.c", "symbol": "g_month_tints", "value": "#4BA3C9", "role": "month tint"},
    {"name": "wave_month_05", "source": "src/ui/nk_ui_waves.c", "symbol": "g_month_tints", "value": "#59A9DD", "role": "month tint"},
    {"name": "wave_month_06", "source": "src/ui/nk_ui_waves.c", "symbol": "g_month_tints", "value": "#6AA9EC", "role": "month tint"},
    {"name": "wave_month_07", "source": "src/ui/nk_ui_waves.c", "symbol": "g_month_tints", "value": "#6B9FF0", "role": "month tint"},
    {"name": "wave_month_08", "source": "src/ui/nk_ui_waves.c", "symbol": "g_month_tints", "value": "#84AEF2", "role": "month tint"},
    {"name": "wave_month_09", "source": "src/ui/nk_ui_waves.c", "symbol": "g_month_tints", "value": "#7C96DE", "role": "month tint"},
    {"name": "wave_month_10", "source": "src/ui/nk_ui_waves.c", "symbol": "g_month_tints", "value": "#6F86C8", "role": "month tint"},
    {"name": "wave_month_11", "source": "src/ui/nk_ui_waves.c", "symbol": "g_month_tints", "value": "#6479AE", "role": "month tint"},
    {"name": "wave_month_12", "source": "src/ui/nk_ui_waves.c", "symbol": "g_month_tints", "value": "#5F7F9F", "role": "month tint"},
    {"name": "theme_wave_accent", "source": "src/player/ui/launcher_themes.c", "symbol": "LAUNCHER_THEME_WAVE_ACCENT", "value": "#4CC4E8", "role": "the unlocked launcher theme's seed accent (sea spray)"},
    {"name": "theme_wave_ground", "source": "src/player/ui/launcher_themes.c", "symbol": "LAUNCHER_THEME_WAVE_GROUND", "value": "#061A22", "role": "the unlocked launcher theme's seed page colour (deep sea)"},
    {"name": "theme_derive_tone", "source": "src/player/ui/launcher_themes.c", "symbol": "launcher_theme_derive", "value": "#C8D2DC", "role": "the blue-grey a derived theme's surfaces step toward, mixed with its accent"},
    {"name": "theme_derive_paper", "source": "src/player/ui/launcher_themes.c", "symbol": "launcher_theme_derive", "value": "#F5F7FA", "role": "a derived theme's starting text colour, moved until it keeps 7:1"},
    {"name": "theme_contrast_white", "source": "src/player/ui/launcher_themes.c", "symbol": "RGBA_WHITE", "value": "#FFFFFF", "role": "the lightest end a derived colour is moved toward for contrast"},
    {"name": "theme_contrast_black", "source": "src/player/ui/launcher_themes.c", "symbol": "RGBA_BLACK", "value": "#000000", "role": "the darkest end a derived colour is moved toward for contrast"}
  ],
  "metrics": [
    {"name": "NK_UI_MARK_PAPER", "source": "src/ui/nk_ui_theme.h", "value": "0xF5F8FFFFu", "role": "white strokes of the mark"},
    {"name": "NK_UI_MARK_INK", "source": "src/ui/nk_ui_theme.h", "value": "0x0D223EFFu", "role": "the mark on pale artwork"},
    {"name": "NK_UI_MARK_MINT", "source": "src/ui/nk_ui_theme.h", "value": "0x80F6DAFFu", "role": "mint strokes of the mark"},
    {"name": "NK_UI_SHELF_LIMIT", "source": "src/ui/nk_ui_theme.h", "value": "0x244C9BFFu", "role": "brightest permitted library pixel"},
    {"name": "NK_UI_ACTION_EDGE", "source": "src/ui/nk_ui_theme.h", "value": "0x8193A9FFu", "role": "secondary action outline"},
    {"name": "NK_UI_ACTION_FILL", "source": "src/ui/nk_ui_theme.h", "value": "0x101E33FFu", "role": "secondary action fill"},
    {"name": "NK_UI_DOCK_COLOR", "source": "src/ui/nk_ui_theme.h", "value": "0x081427FFu", "role": "launch bar"},
    {"name": "NK_UI_DEVICE_BACKDROP", "source": "src/ui/nk_ui_theme.h", "value": "0x0A1B1AFFu", "role": "device panel surround"},
    {"name": "NK_UI_SETUP_RAIL", "source": "src/ui/nk_ui_theme.h", "value": "0x557087FFu", "role": "remaining setup progress"},
    {"name": "NK_UI_PAGE_RADIUS", "source": "src/ui/nk_ui_theme.h", "value": 12, "role": "action corners"},
    {"name": "NK_UI_COMMAND_HEIGHT_EM", "source": "src/ui/nk_ui_theme.h", "value": 3.05, "role": "action height in body text units"},
    {"name": "NK_UI_ICON_RADIUS", "source": "src/ui/nk_ui_theme.h", "value": 9, "role": "disc icon corners"},
    {"name": "NK_UI_SPACE_1", "source": "src/ui/nk_ui_theme.h", "value": 4, "role": "spacing step, px"},
    {"name": "NK_UI_SPACE_2", "source": "src/ui/nk_ui_theme.h", "value": 8, "role": "spacing step, px"},
    {"name": "NK_UI_SPACE_3", "source": "src/ui/nk_ui_theme.h", "value": 12, "role": "spacing step, px"},
    {"name": "NK_UI_SPACE_4", "source": "src/ui/nk_ui_theme.h", "value": 16, "role": "spacing step, px"},
    {"name": "NK_UI_SPACE_5", "source": "src/ui/nk_ui_theme.h", "value": 20, "role": "spacing step, px"},
    {"name": "NK_UI_SPACE_6", "source": "src/ui/nk_ui_theme.h", "value": 24, "role": "spacing step, px"},
    {"name": "NK_UI_SPACE_7", "source": "src/ui/nk_ui_theme.h", "value": 32, "role": "spacing step, px"},
    {"name": "NK_UI_SPACE_8", "source": "src/ui/nk_ui_theme.h", "value": 48, "role": "spacing step, px"},
    {"name": "NK_UI_SPACE_9", "source": "src/ui/nk_ui_theme.h", "value": 64, "role": "spacing step, px"},
    {"name": "NK_UI_RADIUS_CHIP", "source": "src/ui/nk_ui_theme.h", "value": 4, "role": "radius: pills, badges, keycap glyphs"},
    {"name": "NK_UI_RADIUS_CONTROL", "source": "src/ui/nk_ui_theme.h", "value": 8, "role": "radius: buttons, rows, segmented controls"},
    {"name": "NK_UI_RADIUS_TILE", "source": "src/ui/nk_ui_theme.h", "value": 12, "role": "radius: game cards, panels, the hero"},
    {"name": "NK_UI_RADIUS_DIALOG", "source": "src/ui/nk_ui_theme.h", "value": 16, "role": "radius: dialogs and sheets"},
    {"name": "NK_UI_RADIUS_PILL", "source": "src/ui/nk_ui_theme.h", "value": 999, "role": "radius: fully round ends, clamped to half the height"},
    {"name": "NK_UI_BORDER_HAIRLINE", "source": "src/ui/nk_ui_theme.h", "value": 1, "role": "edge width, px"},
    {"name": "NK_UI_FOCUS_RING_WIDTH", "source": "src/ui/nk_ui_theme.h", "value": 3, "role": "focus ring width, px"},
    {"name": "NK_UI_FOCUS_RING_GAP", "source": "src/ui/nk_ui_theme.h", "value": 3, "role": "gap between an element and its ring, in the ring's edge colour, px"},
    {"name": "NK_UI_FOCUS_RING_EDGE", "source": "src/ui/nk_ui_theme.h", "value": 1, "role": "the ring's dark edge outside the accent, px"},
    {"name": "NK_UI_FOCUS_HC_RING_WIDTH", "source": "src/ui/nk_ui_theme.h", "value": 4, "role": "high-contrast white ring width, px"},
    {"name": "NK_UI_FOCUS_HC_KEYLINE", "source": "src/ui/nk_ui_theme.h", "value": 2, "role": "high-contrast black keyline width, px"},
    {"name": "NK_UI_FOCUS_RING_OUTSET", "source": "src/ui/nk_ui_theme.h", "value": 8, "role": "how far the wider ring reaches outside its control; a scroll into view shows this much around it, px"},
    {"name": "NK_UI_CONTROL_HEIGHT", "source": "src/ui/nk_ui_theme.h", "value": 44, "role": "button and row height; the minimum target"},
    {"name": "NK_UI_CONTROL_HEIGHT_LARGE", "source": "src/ui/nk_ui_theme.h", "value": 52, "role": "large button height"},
    {"name": "NK_UI_CONTROL_HEIGHT_SMALL", "source": "src/ui/nk_ui_theme.h", "value": 34, "role": "small button height"},
    {"name": "NK_UI_CHIP_HEIGHT", "source": "src/ui/nk_ui_theme.h", "value": 26, "role": "pill and tag height"},
    {"name": "NK_UI_BADGE_HEIGHT", "source": "src/ui/nk_ui_theme.h", "value": 20, "role": "badge height"},
    {"name": "NK_UI_GLYPH_SIZE", "source": "src/ui/nk_ui_theme.h", "value": 24, "role": "prompt glyph size"},
    {"name": "NK_UI_TOP_BAR_HEIGHT", "source": "src/ui/nk_ui_theme.h", "value": 64, "role": "top bar height"},
    {"name": "NK_UI_PROMPT_BAR_HEIGHT", "source": "src/ui/nk_ui_theme.h", "value": 56, "role": "prompt bar height"},
    {"name": "NK_UI_GUTTER", "source": "src/ui/nk_ui_theme.h", "value": 32, "role": "page side margin"},
    {"name": "NK_UI_GUTTER_NARROW", "source": "src/ui/nk_ui_theme.h", "value": 16, "role": "page side margin below NK_UI_NARROW_WIDTH"},
    {"name": "NK_UI_NARROW_WIDTH", "source": "src/ui/nk_ui_theme.h", "value": 900, "role": "logical width below which the gutter narrows"},
    {"name": "NK_UI_BODY_PAD_TOP", "source": "src/ui/nk_ui_theme.h", "value": 24, "role": "body padding above"},
    {"name": "NK_UI_BODY_PAD_BOTTOM", "source": "src/ui/nk_ui_theme.h", "value": 16, "role": "body padding below"},
    {"name": "NK_UI_TILE_MIN_PITCH", "source": "src/ui/nk_ui_theme.h", "value": 124, "role": "minimum pitch to save a third shelf row"},
    {"name": "NK_UI_TILE_GAP", "source": "src/ui/nk_ui_theme.h", "value": 20, "role": "gap between game cards"},
    {"name": "NK_UI_TILE_ROW_GAP", "source": "src/ui/nk_ui_theme.h", "value": 16, "role": "gap between rows"},
    {"name": "NK_UI_TILE_ASPECT", "source": "src/ui/nk_ui_theme.h", "value": 1.8, "role": "disc icon width over height"},
    {"name": "NK_UI_TILE_MAX_ART", "source": "src/ui/nk_ui_theme.h", "value": 216, "role": "maximum icon width on the main grid of a 1280 x 800 window"},
    {"name": "NK_UI_TILE_DOUBLE_HEIGHT", "source": "src/ui/nk_ui_theme.h", "value": 160, "role": "icon height limit when the whole library shows, in a 1280 x 800 window"},
    {"name": "NK_UI_TILE_TITLE_LINES", "source": "src/ui/nk_ui_theme.h", "value": 3, "role": "nominal caption lines for paging"},
    {"name": "NK_UI_DETAIL_ASIDE_WIDTH", "source": "src/ui/nk_ui_theme.h", "value": 520, "role": "title page hero column"},
    {"name": "NK_UI_DETAIL_GAP", "source": "src/ui/nk_ui_theme.h", "value": 32, "role": "title page column gap"},
    {"name": "NK_UI_HERO_ASPECT", "source": "src/ui/nk_ui_theme.h", "value": "NK_PSP_DISPLAY_HEIGHT_F / NK_PSP_DISPLAY_WIDTH_F", "role": "hero art height / width, the PSP screen's 272:480"},
    {"name": "NK_UI_SAFE_AREA_MIN", "source": "src/ui/nk_ui_theme.h", "value": 16, "role": "nothing closer to a window edge"},
    {"name": "NK_UI_MOTION_INSTANT", "source": "src/ui/nk_ui_theme.h", "value": 0, "role": "a cut, s"},
    {"name": "NK_UI_MOTION_FAST", "source": "src/ui/nk_ui_theme.h", "value": 0.12, "role": "focus ring move, hover and press fills, s"},
    {"name": "NK_UI_MOTION_BASE", "source": "src/ui/nk_ui_theme.h", "value": 0.2, "role": "tab rule slide, s"},
    {"name": "NK_UI_MOTION_SLOW", "source": "src/ui/nk_ui_theme.h", "value": 0.5, "role": "art fade, s"},
    {"name": "NK_UI_MOTION_ART_REST", "source": "src/ui/nk_ui_theme.h", "value": 0.6, "role": "rest on a card before its backdrop art shows, s"},
    {"name": "NK_UI_MOTION_MUSIC_REST", "source": "src/ui/nk_ui_theme.h", "value": 1.1, "role": "reserved: preview music, which the player does not have, s"},
    {"name": "NK_UI_MOTION_MUSIC_FADE_IN", "source": "src/ui/nk_ui_theme.h", "value": 1.0, "role": "reserved: preview music fade in, s"},
    {"name": "NK_UI_MOTION_MUSIC_FADE_OUT", "source": "src/ui/nk_ui_theme.h", "value": 0.45, "role": "reserved: preview music fade out, s"},
    {"name": "NK_UI_MOTION_WAVE_FRAME", "source": "src/ui/nk_ui_theme.h", "value": "1.0 / 30.0", "role": "the waves step at most at 30 Hz, s"},
    {"name": "NK_UI_MOTION_FRAME", "source": "src/ui/nk_ui_theme.h", "value": "1.0 / 60.0", "role": "one 60 Hz frame given to a transition that starts after an idle frame, and a motion's frame where the display's rate is not known, s"},
    {"name": "NK_UI_WAVES_RIBBON_COUNT", "source": "src/ui/nk_ui_waves.h", "value": 4, "role": "ribbons behind the launcher"},
    {"name": "NK_UI_WAVES_TINT_COUNT", "source": "src/ui/nk_ui_waves.h", "value": 12, "role": "month tints"},
    {"name": "NK_UI_WAVES_ALPHA_CAP_MAX", "source": "src/ui/nk_ui_waves.h", "value": 0.24, "role": "most alpha a ribbon may have"},
    {"name": "NK_UI_WAVES_WELCOME_MAX", "source": "src/ui/nk_ui_waves.h", "value": 0.11, "role": "welcome wave limit"},
    {"name": "NK_UI_WAVES_LUMINANCE_MAX", "source": "src/ui/nk_ui_waves.h", "value": 0.0399, "role": "brightest luminance the waves and the backdrop may reach behind text"}
  ],
  "fonts": [
    {"name": "NK_UI_FONT_BODY", "slot": 0, "file": "assets/fonts/ui/geist/Geist-Regular.ttf"},
    {"name": "NK_UI_FONT_DISPLAY", "slot": 1, "file": "assets/fonts/ui/chakra-petch/ChakraPetch-SemiBold.ttf"},
    {"name": "NK_UI_FONT_MONO", "slot": 2, "file": "assets/fonts/ui/geist-mono/GeistMono-Regular.ttf"},
    {"name": "NK_UI_FONT_CJK", "slot": 3, "file": "assets/fonts/ui/noto-sans-jp/NotoSansJP-Regular.ttf"},
    {"name": "NK_UI_FONT_BODY_SEMIBOLD", "slot": 4, "file": "assets/fonts/ui/geist/Geist-SemiBold.ttf"},
    {"name": "NK_UI_FONT_BODY_MEDIUM", "slot": 5, "file": "assets/fonts/ui/geist/Geist-Medium.ttf"},
    {"name": "NK_UI_FONT_MONO_MEDIUM", "slot": 6, "file": "assets/fonts/ui/geist-mono/GeistMono-Medium.ttf"},
    {"name": "NK_UI_FONT_DISPLAY_BOLD", "slot": 7, "file": "assets/fonts/ui/chakra-petch/ChakraPetch-Bold.ttf"},
    {"name": "NK_UI_FONT_KOREAN", "slot": 8, "file": "assets/fonts/ui/noto-sans-kr/NotoSansKR-Regular.otf"}
  ],
  "type": [
    {"name": "DISPLAY_XL", "font": "NK_UI_FONT_DISPLAY_BOLD", "size_px": 40, "line_px": 44, "tracking_em": 0.04, "wraps": false, "role": "first-run headline, About's name"},
    {"name": "DISPLAY", "font": "NK_UI_FONT_DISPLAY_BOLD", "size_px": 30, "line_px": 32, "tracking_em": 0.04, "wraps": false, "role": "screen names"},
    {"name": "WORDMARK", "font": "NK_UI_FONT_DISPLAY_BOLD", "size_px": 18, "line_px": 20, "tracking_em": 0.06, "wraps": false, "role": "the top bar's wordmark"},
    {"name": "TITLE_XL", "font": "NK_UI_FONT_BODY_SEMIBOLD", "size_px": 30, "line_px": 34, "tracking_em": 0, "wraps": true, "role": "a game's name on its page, a wizard step's title"},
    {"name": "TITLE", "font": "NK_UI_FONT_DISPLAY_BOLD", "size_px": 22, "line_px": 28, "tracking_em": 0, "wraps": true, "role": "dialog and panel titles"},
    {"name": "HEADING", "font": "NK_UI_FONT_BODY_SEMIBOLD", "size_px": 17, "line_px": 24, "tracking_em": 0, "wraps": true, "role": "card headings"},
    {"name": "TILE_TITLE", "font": "NK_UI_FONT_BODY_SEMIBOLD", "size_px": 15, "line_px": 18, "tracking_em": 0, "wraps": true, "role": "game card names"},
    {"name": "BODY_L", "font": "NK_UI_FONT_BODY", "size_px": 17, "line_px": 26, "tracking_em": 0, "wraps": true, "role": "lead paragraphs"},
    {"name": "BODY", "font": "NK_UI_FONT_BODY", "size_px": 15, "line_px": 22, "tracking_em": 0, "wraps": true, "role": "running text"},
    {"name": "BODY_S", "font": "NK_UI_FONT_BODY", "size_px": 14, "line_px": 21, "tracking_em": 0, "wraps": true, "role": "card paragraphs"},
    {"name": "CAPTION", "font": "NK_UI_FONT_BODY", "size_px": 13, "line_px": 19, "tracking_em": 0, "wraps": true, "role": "hints, counts, notes"},
    {"name": "FOOTNOTE", "font": "NK_UI_FONT_BODY", "size_px": 12, "line_px": 16, "tracking_em": 0, "wraps": true, "role": "sources and fine print"},
    {"name": "LABEL", "font": "NK_UI_FONT_BODY_SEMIBOLD", "size_px": 12, "line_px": 16, "tracking_em": 0, "wraps": false, "role": "buttons, prompts, tabs"},
    {"name": "LABEL_L", "font": "NK_UI_FONT_BODY_SEMIBOLD", "size_px": 14, "line_px": 18, "tracking_em": 0, "wraps": false, "role": "the large button"},
    {"name": "LABEL_S", "font": "NK_UI_FONT_BODY_SEMIBOLD", "size_px": 11, "line_px": 14, "tracking_em": 0, "wraps": false, "role": "chips, card meta rows, small buttons"},
    {"name": "EYEBROW", "font": "NK_UI_FONT_BODY_SEMIBOLD", "size_px": 11, "line_px": 14, "tracking_em": 0, "wraps": false, "role": "section headers"},
    {"name": "MICRO", "font": "NK_UI_FONT_MONO_MEDIUM", "size_px": 10, "line_px": 12, "tracking_em": 0.08, "wraps": false, "role": "badges and notes over art"},
    {"name": "DATA", "font": "NK_UI_FONT_MONO", "size_px": 12, "line_px": 16, "tracking_em": 0, "wraps": false, "role": "disc IDs, figures, paths, log lines"},
    {"name": "TAB", "font": "NK_UI_FONT_BODY_SEMIBOLD", "size_px": 17, "line_px": 22, "tracking_em": 0, "wraps": false, "role": "compact top bar tab"},
    {"name": "TAB_WIDE", "font": "NK_UI_FONT_BODY_SEMIBOLD", "size_px": 20, "line_px": 24, "tracking_em": 0, "wraps": false, "role": "compact top bar tab"},
    {"name": "BRAND", "font": "NK_UI_FONT_DISPLAY_BOLD", "size_px": 20, "line_px": 24, "tracking_em": 0.06, "wraps": false, "role": "compact top bar wordmark"},
    {"name": "BRAND_WIDE", "font": "NK_UI_FONT_DISPLAY_BOLD", "size_px": 24, "line_px": 28, "tracking_em": 0.06, "wraps": false, "role": "compact top bar wordmark"}
  ],
  "backgrounds": [
    {"name": "shelf", "colour": "shelf_limit", "role": "brightest allowed pixel under the library"},
    {"name": "ground", "colour": "surface", "role": "the page, and ground-filled boxes inside cards"},
    {"name": "welcome_buttons", "colour": "scrim", "over": "#FFFFFF", "role": "welcome button backing even over white"},
    {"name": "welcome", "luminance": "NK_UI_WAVES_WELCOME_MAX", "role": "brightest welcome wave"},
    {"name": "wave_limit", "luminance": "NK_UI_WAVES_LUMINANCE_MAX", "role": "the ground under the brightest waves or library backdrop allowed"},
    {"name": "panel", "colour": "surface_raised", "role": "cards, dialogs, flow cards, bars, the in-game overlay's card"},
    {"name": "control", "colour": "surface_high", "role": "pills, tags, focused or hovered controls and rows"},
    {"name": "pressed", "colour": "pressed", "role": "a control or card while pressed"},
    {"name": "pressed_danger", "colour": "pressed_danger", "role": "a danger button while pressed"},
    {"name": "off_track", "colour": "line_strong", "role": "OFF switch track"},
    {"name": "accent_fill", "colour": "accent_dark", "role": "primary button, lit option, current step"},
    {"name": "accent_hover_fill", "colour": "accent_hover", "role": "primary button under the pointer"},
    {"name": "accent_pressed_fill", "colour": "accent_pressed", "role": "pressed primary button"},
    {"name": "log_box", "colour": "log_box_build", "role": "the build and developer log boxes"},
    {"name": "badge_over_white_art", "colour": "art_scrim", "over": "#FFFFFF", "role": "a badge over the brightest possible title art"},
    {"name": "white_picture", "colour": "hc_ring_white", "role": "the brightest possible picture beside a focus ring"},
    {"name": "art_tint_0", "colour": "art_tint_0", "role": "a title's art panel"},
    {"name": "art_tint_1", "colour": "art_tint_1", "role": "a title's art panel"},
    {"name": "art_tint_2", "colour": "art_tint_2", "role": "a title's art panel"},
    {"name": "art_tint_3", "colour": "art_tint_3", "role": "a title's art panel"},
    {"name": "art_showcase_scene", "colour": "art_showcase_scene", "role": "the scene demo's art panel"},
    {"name": "art_showcase_breakout", "colour": "art_showcase_breakout", "role": "the breakout demo's art panel"},
    {"name": "hc_keyline", "colour": "hc_keyline_black", "role": "the high-contrast ring's keylines"}
  ],
  "pairs": [
    {"text": "paper", "on": "shelf", "kind": "text", "roles": ["TILE_TITLE", "CAPTION"], "where": "titles and copy labels under icons"},
    {"text": "muted", "on": "shelf", "kind": "text", "roles": ["TILE_TITLE", "CAPTION"], "where": "titles and copy labels under icons"},
    {"text": "paper", "on": "welcome", "kind": "text", "roles": ["DISPLAY", "WORDMARK"], "where": "welcome heading and start name"},
    {"text": "welcome_intro", "on": "welcome", "kind": "text", "roles": ["BODY_L"], "where": "welcome tagline"},
    {"text": "welcome_edge", "on": "welcome_buttons", "kind": "edge", "where": "welcome secondary buttons"},
    {"text": "paper", "on": "ground", "kind": "text", "roles": ["DISPLAY", "TITLE_XL", "BODY", "DATA", "LABEL", "LABEL_S", "FOOTNOTE"], "where": "screen names and text on the page; Love All's credits note (scr_love_all.c); secondary button labels (nk_ui_button_text_rgba); text in ground boxes (scr_error.c details, scr_form.c wizard boxes)"},
    {"text": "paper", "on": "wave_limit", "kind": "text", "roles": ["DISPLAY", "TITLE_XL", "BODY", "DATA", "LABEL", "FOOTNOTE"], "where": "the same text on the page over the waves or backdrop"},
    {"text": "muted", "on": "ground", "kind": "text", "roles": ["BODY_S", "CAPTION", "EYEBROW", "DATA", "LABEL", "LABEL_S", "FOOTNOTE"], "where": "captions and eyebrows on the page; About's source commit and data folder (scr_about.c); tab labels (nk_ui_section_tabs); option chips and stepper values (scr_settings.c); details and file lists in ground boxes"},
    {"text": "muted", "on": "wave_limit", "kind": "text", "roles": ["CAPTION", "EYEBROW", "LABEL", "FOOTNOTE"], "where": "captions, eyebrows, tab labels and About's source commit and data folder on the page over the waves or backdrop"},
    {"text": "dim", "on": "ground", "kind": "text", "roles": ["CAPTION", "DATA", "LABEL"], "where": "the update link and the copied file in ground boxes (scr_settings.c, scr_wizard.c); disabled button labels (nk_ui_button_text_rgba); a dimmed row's chips and arrows (scr_settings.c)"},
    {"text": "error", "on": "ground", "kind": "text", "roles": ["LABEL"], "where": "danger button labels on the page (nk_ui_button_text_rgba)"},
    {"text": "error", "on": "wave_limit", "kind": "text", "roles": ["LABEL"], "where": "danger button labels over the waves"},
    {"text": "info", "on": "ground", "kind": "text", "roles": ["CAPTION"], "where": "the title page's tier note in its ground box (scr_title.c)"},
    {"text": "paper", "on": "panel", "kind": "text", "roles": ["TITLE", "HEADING", "TILE_TITLE", "BODY", "BODY_S", "DATA", "LABEL", "LABEL_S"], "where": "cards, dialogs, flow cards, the prompt bar's labels and glyphs, the in-game overlay's card"},
    {"text": "muted", "on": "panel", "kind": "text", "roles": ["BODY", "BODY_S", "CAPTION", "EYEBROW", "DATA", "LABEL_S", "FOOTNOTE"], "where": "dialog messages (scr_error.c), card captions, the prompt bar's hint, the input chip, eyebrows in cards, untested tile status; the empty library's note (scr_library.c); About's credits note (scr_about.c); a game card's disc ID (nk_ui_tile); overlay footnotes (overlay_pause.c, overlay_quick.c, overlay_dev.c)"},
    {"text": "dim", "on": "panel", "kind": "text", "roles": ["FOOTNOTE", "DATA", "LABEL_S"], "where": "the developer line in a card (scr_title.c); the download's per-item line (scr_prereq.c); disabled buttons on a card"},
    {"text": "accent_dark", "on": "panel", "kind": "text", "roles": ["EYEBROW", "LABEL_L", "BODY_S"], "where": "ON switch track and flow-card eyebrows (scr_flow_eyebrow callers); About's version line (scr_about.c); the building row (scr_build.c); the noted control (scr_controller.c)"},
    {"text": "ready", "on": "panel", "kind": "text", "roles": ["EYEBROW", "BODY_S", "LABEL_S"], "where": "a game card's Ready word (nk_ui_tile); a written problem report (scr_settings.c); the overlay's controller-connected eyebrow"},
    {"text": "warning", "on": "panel", "kind": "text", "roles": ["EYEBROW", "BODY_S", "CAPTION", "LABEL_S"], "where": "developer mode (scr_devlog.c); a report that failed (scr_settings.c); the overlay's quit and controller eyebrows; a card's needs-setup word"},
    {"text": "info", "on": "panel", "kind": "text", "roles": ["EYEBROW", "LABEL_S"], "where": "flow eyebrows (scr_prereq.c, scr_rebuild.c, scr_form.c); a card's experimental word"},
    {"text": "error", "on": "panel", "kind": "text", "roles": ["EYEBROW", "BODY_S", "LABEL"], "where": "the error card's eyebrow (scr_error.c); a conflicting control (scr_controller.c); danger buttons in cards"},
    {"text": "paper", "on": "control", "kind": "text", "roles": ["BODY", "LABEL", "LABEL_S"], "where": "focused or hovered secondary buttons (nk_ui_button_between), rows, tabs and selected chips"},
    {"text": "muted", "on": "control", "kind": "text", "roles": ["BODY", "LABEL", "LABEL_S"], "where": "untested pills; tags (nk_ui_tag); a dimmed row's name and selected chip; steps not reached (scr_wizard.c, scr_build.c); a hovered game card's disc ID"},
    {"text": "dim", "on": "control", "kind": "text", "roles": ["LABEL", "LABEL_S"], "where": "a disabled primary button (nk_ui_button_configuration)"},
    {"text": "ready", "on": "control", "kind": "text", "roles": ["LABEL_S"], "where": "Ready pills (nk_ui_status_pill); done steps (scr_wizard.c, scr_build.c)"},
    {"text": "warning", "on": "control", "kind": "text", "roles": ["LABEL_S"], "where": "needs-setup pills; the error card's failed-stage pill (scr_error.c)"},
    {"text": "info", "on": "control", "kind": "text", "roles": ["LABEL_S"], "where": "experimental pills"},
    {"text": "error", "on": "control", "kind": "text", "roles": ["LABEL", "LABEL_S"], "where": "unsupported pills; a hovered or focused danger button"},
    {"text": "accent_dark", "on": "control", "kind": "text", "roles": ["LABEL"], "where": "ON switch track and a focused item on the overlay's developer pages (overlay_dev.c)"},
    {"text": "paper", "on": "pressed", "kind": "text", "roles": ["LABEL", "TILE_TITLE"], "where": "a pressed secondary button, tab, row or game card"},
    {"text": "muted", "on": "pressed", "kind": "text", "roles": ["TILE_TITLE", "LABEL_S"], "where": "a pressed game card's muted name, meta word or disc ID; a held OFF switch's track edge (the stricter text target covers it)"},
    {"text": "ready", "on": "pressed", "kind": "text", "roles": ["LABEL_S"], "where": "a pressed game card's status word"},
    {"text": "warning", "on": "pressed", "kind": "text", "roles": ["LABEL_S"], "where": "a pressed game card's status word"},
    {"text": "info", "on": "pressed", "kind": "text", "roles": ["LABEL_S"], "where": "a pressed game card's status word"},
    {"text": "error", "on": "pressed", "kind": "text", "roles": ["LABEL_S"], "where": "a pressed game card's status word"},
    {"text": "error", "on": "pressed_danger", "kind": "text", "roles": ["LABEL"], "where": "a pressed danger button"},
    {"text": "ink", "on": "accent_fill", "kind": "text", "roles": ["LABEL", "LABEL_L", "LABEL_S"], "where": "ON switch knob and primary buttons (nk_ui_button_text_rgba), lit options (scr_settings.c), the current step (scr_wizard.c, scr_build.c)"},
    {"text": "ink", "on": "accent_hover_fill", "kind": "text", "roles": ["LABEL", "LABEL_L"], "where": "a primary button or lit option under the pointer"},
    {"text": "ink", "on": "accent_pressed_fill", "kind": "text", "roles": ["LABEL", "LABEL_L"], "where": "a pressed primary button or lit option"},
    {"text": "muted", "on": "log_box", "kind": "text", "roles": ["DATA"], "where": "build and developer log lines (scr_build.c, scr_devlog.c)"},
    {"text": "paper", "on": "badge_over_white_art", "kind": "text", "roles": ["MICRO"], "where": "a badge over title art (nk_ui_badge)"},
    {"text": "art_label", "on": "art_tint_0", "kind": "text", "roles": ["MICRO"], "where": "the hero's size note (nk_ui_hero)"},
    {"text": "art_label", "on": "art_tint_1", "kind": "text", "roles": ["MICRO"], "where": "the hero's size note"},
    {"text": "art_label", "on": "art_tint_2", "kind": "text", "roles": ["MICRO"], "where": "the hero's size note"},
    {"text": "art_label", "on": "art_tint_3", "kind": "text", "roles": ["MICRO"], "where": "the hero's size note"},
    {"text": "art_label", "on": "art_showcase_scene", "kind": "text", "roles": ["MICRO"], "where": "the hero's size note on a showcase demo"},
    {"text": "art_label", "on": "art_showcase_breakout", "kind": "text", "roles": ["MICRO"], "where": "the hero's size note on a showcase demo"},
    {"text": "muted", "on": "art_tint_0", "kind": "text", "roles": ["MICRO"], "where": "the art placeholder's caption (nk_ui_art_content)"},
    {"text": "muted", "on": "art_tint_1", "kind": "text", "roles": ["MICRO"], "where": "the art placeholder's caption"},
    {"text": "muted", "on": "art_tint_2", "kind": "text", "roles": ["MICRO"], "where": "the art placeholder's caption"},
    {"text": "muted", "on": "art_tint_3", "kind": "text", "roles": ["MICRO"], "where": "the art placeholder's caption"},
    {"text": "focus", "on": "ground", "kind": "focus", "where": "the ring against its dark edge, on any ground (nk_ui_focus_ring)"},
    {"text": "surface", "on": "white_picture", "kind": "focus", "where": "the ring's dark edge against the brightest picture"},
    {"text": "focus", "on": "panel", "kind": "focus", "where": "the ring where its edge disappears into a card or bar; the chosen button or row of the game's dialogs (ace_ui.c)"},
    {"text": "focus", "on": "control", "kind": "focus", "where": "the ring where its edge disappears into a control; the chosen key beside its neighbours (ace_ui.c)"},
    {"text": "hc_ring_white", "on": "hc_keyline", "kind": "focus", "where": "the high-contrast ring between its keylines (nk_ui_focus_ring)"},
    {"text": "muted", "on": "off_track", "kind": "edge", "where": "OFF switch knob"},
    {"text": "accent_pressed", "on": "pressed", "kind": "edge", "where": "a held ON switch's track"},
    {"text": "accent_dark", "on": "ground", "kind": "edge", "where": "ON switch track"},
    {"text": "selected_neutral_edge", "on": "panel", "kind": "edge", "where": "OFF switch edge"},
    {"text": "selected_neutral_edge", "on": "ground", "kind": "edge", "where": "OFF switch edge and a selected Off or the library's value, against the list (settings_enhanced_chip); a page's scroll bar thumb (nk_ui_paint_scrollbar)"},
    {"text": "selected_neutral_edge", "on": "control", "kind": "edge", "where": "OFF switch edge and the selected value edge against its own box"},
    {"text": "selected_neutral_edge_dimmed", "on": "ground", "kind": "edge", "where": "a dimmed row's current value, against the list"},
    {"text": "selected_neutral_edge_dimmed", "on": "control", "kind": "edge", "where": "OFF switch edge and the selected value edge against its own box"}
  ]
}
```
