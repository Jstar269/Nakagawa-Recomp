# Accessibility

Nakagawa Recomp turns a PSP game into a native Windows program you play with the project's own player. We want
people with disabilities, and people who use assistive technology, to be able to set the player up, use it and
contribute to it. This page says what is true today, including what is missing, and how to tell us about a barrier.

It describes the `main` branch. The current release, v0.0.4, is older, so a change made since may not be in it.
The next release, v0.1.0, is not out yet; its [draft notes](docs/RELEASE_NOTES_v0.1.0.md) say what it is planned to
include.
The code and tests are the authority: where this page and the code disagree, the code is current, and a report that
says so is welcome.

The games you play are made by other people. This page covers the player, its setup wizard, its settings and its
documentation, not what a game itself shows or plays.

## What we aim for

The launcher (the library, the setup wizard, Settings and its Controls page, the error screens and About) follows a
written design system, [`docs/PLAYER_UI_DESIGN.md`](docs/PLAYER_UI_DESIGN.md). Its accessibility rules are:

- **Controller first, keyboard and mouse equal.** Every launcher action is reachable with a D-pad (or arrow keys) and
  two buttons, focus is always visible, and nothing needs a pointer or hover.
- **Colour never carries meaning alone.** A game's status is a word and a shape (`●` ready, `▲` needs setup,
  `◆` experimental, `?` untested), then a colour.
- **Contrast.** Text aims for at least 4.5:1 against its background. Some falls short today: the labels of disabled
  controls, which WCAG, our guide, exempts, and text that is neither disabled nor exempt. In the Standard theme,
  About's source commit and data folder lines are 4.16:1 (2.53:1 where they sit over the brightest waves) and the
  hint on an empty library is 3.86:1; in the unlockable Nami theme (below) the same lines are 3.69:1 on its ground
  and the hint 3.36:1. Locked achievements' descriptions, the overflow footnote of a long achievement list, the
  Love All screen's credits-file note and, in a game, the VRAM viewer's "Nothing to show" fall short as well
  ([#4563](https://github.com/Jstar269/nakagawa-recomp/issues/4563)). The design record's
  [Known shortfalls](docs/PLAYER_UI_DESIGN.md#known-shortfalls) table lists the pairs below their target in the
  Standard theme, with each ratio and where it is drawn.
- **Targets.** These sizes are layout pixels. At Standard text, buttons are at least 44 pixels high and small
  controls 34. Most buttons keep that height at every *Text size*; a few controls grow to hold larger text, such as
  the character keys of the launcher's on-screen keyboard, which are 34 pixels at Standard, 42 at Large and 50 at
  Larger. The small controls include the library's FIND, SORT and page buttons and the buttons on its update, disc
  check and rebuild notices; the on-screen keyboard's keys; the value and `-` / `+` buttons on the rows of the main
  Settings page and the Controls page; and secondary buttons on other screens, such as the setup wizard's font
  buttons. The value buttons of *Settings > Accessibility* are full-size, 44 pixels. What reaches the screen depends
  on the window:
  - The launcher keeps its 1280 x 720 layout. In a window that holds it, a layout pixel is at least one screen
    pixel, and Interface size (or, on Automatic, Windows' *Scale*) makes it larger, and so makes the targets
    larger, only as far as the window allows. A smaller window draws the layout smaller: in a window of 960 x 540
    screen pixels a 44-pixel button is 33 pixels on screen and a 34-pixel control about 26.
  - The in-game menu follows Windows' *Scale* setting, not Interface size, and a layout pixel there is never smaller
    than a screen pixel. Its RESUME button is always at least 44 pixels high; its other entries are 34 when the
    full-size menu does not fit the game window.
- **Nothing needs motion to be understood.**
- **Plain words.** Messages say what happened and what to do, and the player names what it cannot do instead of
  pretending.

These numbers come from the design record and the layout checks in `tests/fixtures/nk_ui/`, and the Nami theme's
from its colours in `src/player/ui/launcher_themes.c`. We have not run an independent audit, and we do not claim
conformance with WCAG or any other standard. WCAG is written for web content, so we use its contrast and target-size
values as a guide for the launcher only.

## What works today

### Input

- **Keyboard and mouse** in the launcher: arrow keys move, Enter selects, Esc or Backspace goes back, Space opens a
  screen's extra options, `Q` and `E` switch tabs, Tab and Shift+Tab move focus in order, Home and End go to the
  first and last game in the library, `/` or Ctrl+F finds a game, `O` adds a disc image, `S` opens Settings, `F11` or
  Alt+Enter toggles full screen. The mouse works everywhere but is never required, and its back button goes back too.
- **Finding a game.** The library's FIND button, Space or the pad's west button opens a find box that narrows the
  library to the games whose name or disc ID holds what you type. A controller types with an on-screen keyboard; a
  hardware keyboard, and the system's input methods, type directly. Esc or the pad's right face button clears it.
  The SORT button orders the library by recently played, name or recently added.
- **Choosing a nickname.** The first-launch nickname prompt and *Settings > Online and developer > Nickname* have an
  on-screen keyboard for controllers and the mouse: the D-pad or stick moves, the bottom face button types the focused
  key, and its count shows how many of the 32 bytes are used. A key that cannot type now (the 32 bytes are full, or
  the character is not allowed) is dimmed and loses its outline, so the cue is not colour alone. A hardware keyboard
  types directly. Esc or the pad's right face button closes it without changing the nickname.
- **Controllers** the operating system exposes through SDL3 (Xbox, PlayStation and Switch-style pads): D-pad to move,
  the bottom face button to select, the right face button to go back, shoulder buttons to switch tabs.
- **Prompts match what you are using.** The prompt bar at the bottom of each screen shows keyboard keycaps, or the
  button glyphs of your controller as it reports them (letters or shapes), and the top bar names the active set. It
  switches to keycaps when you click with the left mouse button, press the mouse's back button, scroll, or press one
  of the launcher's keys: the arrow keys, Enter, Esc, Backspace, Space, Tab, Page Up, Page Down, Home, End, `Q`, `E`,
  `D` or `F1`, with no Ctrl, Alt or Windows key held. Other keys switch nothing, the player's own shortcuts among them
  (`S`, `O`, `/`, Ctrl+F, `F11` and Alt+Enter). It switches to your controller's glyphs when the controller connects
  or you press its D-pad, a face button, a shoulder button, a trigger or Start, or move its left stick, and falls back
  when that controller disconnects.
- **Presses the player takes first.** The player handles some of those presses itself before the launcher's input
  reads them, so they switch nothing until a later one reaches it. While the find box and the nickname box are
  closed, these are:
  - Esc, Backspace and the mouse's back button on the library page itself, where they ask whether to quit;
  - Esc, Backspace, the mouse's back button and the controller's right face button on every screen that is not the
    library or a page the library opens over itself (Settings and its pages, the setup wizard, the card a disc gets
    when you add it and the error screen, for example), where the player goes back itself;
  - the controller's Start anywhere in the library, which opens Settings;
  - while *Settings > Controls* waits for an input to bind, every controller press and stick or trigger movement,
    and every key when it waits for a key;
  - the last two presses of the launcher's hidden code.

  On a page the library opens over itself, such as a game's page, Esc, Backspace, the mouse's back button and the
  right face button reach the launcher's input. In developer mode, the right shoulder button pressed while the
  controller's Select is held opens the developer log and switches nothing, whether a box is open or not. While a
  box is open, Esc, the mouse's back button, the right face button and Start reach the launcher's input, and what
  you type into the box (letters, digits, punctuation, Space and Backspace) switches nothing.
- **Touch.** After you tap a touch screen, the prompt bar shows its actions as buttons to tap instead, leaving out
  Confirm and Move (tapping a control confirms it), the top bar says TOUCH, and the focus ring is hidden. Only an
  input that switches the prompts, as above, brings the ring back with the matching prompts; a press the player takes
  first does not. After you tap Settings, for example, Esc goes back to the library with the ring still hidden, and
  the next arrow key brings it back. Moving the mouse and typing in a box keep it hidden. Android's back button is
  Back, and it keeps the ring hidden too.
- **Controller remapping for games.** *Settings > Controls* lets you rebind each PSP button to a gamepad input or a
  key, choose which stick is the PSP's analog stick, change the dead zones and trigger threshold, and calibrate the
  stick. A PSP button can have a main input and a second one. The input you press becomes the main input of the
  button you chose; a second input that button has stays with it. If another PSP button already used that input,
  that button gets your chosen button's previous main input in exchange, if there was one, and the page says which
  button now has what. A button can be left with only its second input (for example, when another button that had
  no main input took its main one), and rebinding it then gives nothing in exchange. If that leaves the other button
  with no input, the page says so in its error colour, shows that button's name in the same colour, and asks you to
  choose an input for it.
- The setup wizard's own screens work with keyboard, mouse or controller alone, and their default focus is the safe
  action (Enter on the first screen never flips a switch). Choosing a disc image or font files opens your operating
  system's file picker, which the player does not draw.
- Game text-entry prompts (the PSP on-screen keyboard) open a keyboard the player draws in the game window: the
  D-pad or arrow keys move, Cross or Enter types the highlighted key, Start or Tab is OK and Circle or Esc is CANCEL,
  and a hardware keyboard types directly. Like the launcher, it exposes nothing to a screen reader. Only where the
  window cannot draw it does Windows show its own input box instead.

### Seeing the launcher

- **Two dark themes.** Standard, the default, has a near-black ground and light text: its secondary text is 7.6:1
  against the ground. Its focus ring, in the brand blue, is drawn just outside the focused control, so the contrast
  depends on what lies under it: 7.2:1 on the ground and at least 6.1:1 on the launcher's panels, but 4.4:1 where it
  crosses the brightest part of the moving background waves. The design record also measures 3.7:1 for the in-game
  menu's ring over a white game picture. A second theme, Nami, deep blue-green, is unlocked by a hidden code in the
  launcher; once it is, *Settings > Accessibility > Theme* chooses between them. Nami's text measures lower: its
  secondary text is 6.4:1 against its ground, and its fainter text is lower than Standard's (see Contrast, above).
- **Fonts** are the project's own open fonts (Geist, Geist Mono, Chakra Petch, with Noto Sans JP as a fallback,
  all SIL Open Font License). Body text is 15 pixels at 100% scale. The Latin and Japanese scripts are covered;
  other scripts may show as missing glyphs.
- **The window resizes,** down to a minimum size. The launcher lays its screens out for at least 1280 x 720 layout
  pixels: a smaller window draws that layout smaller (see Targets, above), and a wider one gives the layout more
  room. The library, for example, shows four game cards in a row in a 1280-pixel layout at Standard text, up to six
  in a wider window, and fewer at a larger *Text size*.
- **Interface size.** *Settings > Accessibility > Interface* follows Windows' "Scale" setting by default
  (Automatic), or makes text and targets 100, 125, 150 or 200% as large. The launcher keeps its 1280 x 720 layout,
  so a larger size needs a larger window: 150% needs 1920 x 1080, as launcher fullscreen (F11) on a 1080p screen.
  It is saved as `interface_size` in the player's `settings.json` (0 is Automatic).
- **Text size.** *Settings > Accessibility > Text size* makes the launcher's text Standard (100%), Large (125%) or
  Larger (150%) without growing the rest of the layout, in any window size. Most controls keep their size, a few
  grow to hold their text (see Targets, above), and the screens make room for the text: columns widen, rows of
  buttons wrap, the Library shows fewer, wider cards, and a page or card that no longer fits between the bars
  scrolls. It is saved as `text_size` in `settings.json` (100, 125 or 150). The in-game overlay keeps its own text
  at 100%.
- **High-contrast focus.** *Settings > Accessibility > Contrast* draws the focus ring in white between black
  lines, so it shows on any background. Automatic, the default, turns it on while Windows uses a contrast theme. It
  is saved as `high_contrast_focus` (`auto`, `on` or `off`). It applies to the launcher only: the in-game menu keeps
  its ordinary ring.
- **Reduce motion.** *Settings > Accessibility > Motion* holds the animated background waves still and turns pulses
  and sweeps into cuts. It also applies to the player's in-game menu, where the focus ring then cuts from entry to
  entry instead of easing, but not to the game itself. Automatic, the default, follows Windows' *Animation effects*
  setting and, on Android, *Remove animations* (#4027). It is saved as `reduce_motion_choice` (`auto`, `on` or
  `off`); `reduce_motion` is still written, true only for On, for older players. A file from an older player keeps
  its On, and its Off, which was the default, becomes Automatic.
- **The system's settings apply at once.** The launcher reads Windows' contrast theme and *Animation effects*, and
  Android's *Remove animations*, every frame, so a change there takes effect without a restart.
- **Volume** has its own setting (*Settings > Game volume*), separate from any volume setting inside a game.
- **Launcher music is off by default.** *Settings > Launcher music* turns on a quiet looping track in the launcher
  only, and *Settings > Music volume* sets its level apart from Game volume. Both rows are reached with the keyboard
  or a controller like every other setting. The music fades out before a game starts and while the launcher window
  is in the background, and never plays during a game. Menu sounds are off by default as well. Neither carries
  information: everything they accompany is shown on screen.
- **Game page music is on by default.** While a game's page is open, the launcher plays that game's own startup
  clip, the short track a PSP's home menu plays for it, on a loop at the *Music volume*. A game without a clip adds
  no game-page music, but if *Launcher music* is on, it keeps playing on that page. *Settings > Game page music*
  turns the clip off, and a *Music volume* of 0 silences it too. The launcher music pauses while a clip loads or
  plays. The clip fades out over 0.3 seconds when you leave the page, when the launcher window loses focus and
  before the game starts, so it is still heard for that moment after you go back to the library. Browsing the
  library starts no clip, and the library makes no other sound unless *Launcher music* or menu sounds are on. Like
  the launcher music, the clip carries no information.
- **Status and errors are words first.** Every error screen has a plain-language title, a "what to do" sentence and
  a named recovery button. A disc the player cannot use is explained, not just refused.

### Documentation

- The documentation is Markdown, read on GitHub or in any editor. Headings are in order, links have descriptive
  text, and images in the README have alternative text. The Markdown is linted in CI (`markdownlint`).
- Steps are written as numbered lists, with exact commands in code blocks.

## Known limitations

We know about each of these. They are open work, not a promise of dates. Each is checked against the source of
`main`.

| Limitation | What it means for you | Workaround |
| --- | --- | --- |
| **No screen-reader support.** The launcher draws its own interface with SDL3 and does not expose an accessibility tree to NVDA, JAWS or Narrator. | A screen reader cannot read the library, wizard, settings or error screens. | None inside the player. The documentation is plain Markdown. From a source checkout, `python tools/nk_cli.py --help` lists text commands for parts of setup, such as importing fonts and building a game's package ([`docs/SETUP.md`](docs/SETUP.md)). No complete route from setup to play has been tested with a screen reader, and `nk_cli.py launch` prints how a game would be started without starting it. |
| **Interface size needs room.** Interface size scales text and controls together, and the launcher keeps its 1280 x 720 layout, so it cannot grow beyond what the window holds. | In a 1280 x 720 window every interface size looks the same. | Use *Text size*, which works in any window, or maximise the window. |
| **Text size stops at 150% and leaves the game alone.** *Text size* covers the launcher's screens; the in-game overlay and the game's own text stay as they are. Some dense rows, such as the Controls page's names and bindings, are cut short with an ellipsis at the larger sizes. | Very low vision may need more than 150%. | Combine it with a larger Interface size in a larger window, or with Windows' Magnifier. |
| **Windows' contrast themes change only the focus ring.** A contrast theme turns on the high-contrast focus ring, but the launcher keeps its own colours. | The rest of the launcher does not take a contrast theme's colours. | None. |
| **No light theme and no colour-blind palette.** | Both launcher themes are dark. Status is already word-and-shape, so meaning is kept, but you cannot choose colours beyond the two themes. | None. |
| **Launcher shortcuts are fixed.** The in-game keys mirror a PSP by default (`X`, `Z`, `A`, `S`, `Q`, `W`, Enter, Shift, arrow keys; see [`docs/SETUP.md`](docs/SETUP.md)), and you can change them on the Controls page in Settings (choose **KEYBOARD**, [#1467](https://github.com/Jstar269/nakagawa-recomp/pull/1467)). The launcher's own keys, and Esc, F1 and F3 in a game, can't be changed. | Moving around the launcher with other keys needs a controller or an external remapping tool. | Use a controller (any SDL3 pad), or a system-level key remapper. |
| **No captions, subtitles or transcripts.** The player shows whatever a game shows. Spoken or musical content in a game is not captioned. | If a game relies on sound for information, the player adds nothing to replace it. | None. |
| **No photosensitivity protection.** The player does not limit flashing or motion in a running game. Reduce motion affects the launcher and the player's in-game menu, not the game. | A game that flashes will flash. | Check the game's own content warnings before playing. |
| **Launcher text is English only.** | English is the only shipped catalog. | Contributors can [add launcher strings or test a translation](CONTRIBUTING.md#launcher-strings). |
| **No full accessibility audit in CI.** The layout checks catch focus, spacing and alignment regressions, and the player UI tests check the design record's contrast figures and step the Accessibility settings with the keyboard, but nothing checks for every barrier. | A new barrier can land unnoticed. | Report it (below). |
| **No testing with assistive technology and no user research.** We have not tested with screen readers, magnifiers, switch devices or voice control, and we have not worked with disabled users. | Unknown barriers exist. | Report what you find. |

## Supported environments

| Environment | Status |
| --- | --- |
| Windows 11 x64 with a Vulkan-capable GPU, SDL3 | Supported: this is where the player is built and used today. |
| Linux x64 (Ubuntu 24.04) | A development player and runtime you build from source ([`docs/LINUX_DEVELOPMENT.md`](docs/LINUX_DEVELOPMENT.md)). Hosted CI builds them and checks them without a display: the player's UI flows, staging a source-owned demo disc, and the two showcase demos with dummy video and audio. The same headless run includes the player UI tests that step the Accessibility settings (Interface size, Text size, high-contrast focus, Reduce motion) with the keyboard and check that the choices are saved and that Back returns focus to the Accessibility row in Settings. Interactive use on a Linux desktop, Steam Deck, and use with assistive technology on Linux have not been verified. There is no Linux player release yet. A Linux x64 archive is planned as Experimental and needs its own [release checks](docs/PREVIEW_RELEASE.md#linux-archive); the [v0.1.0 draft notes](docs/RELEASE_NOTES_v0.1.0.md) cover it only if it is published. |
| Android | In progress. The launcher builds for arm64 devices, and for the x86_64 emulator as a development route. The showcase demos are packaged for arm64 only and have run in the emulator under ARM translation ([`docs/ANDROID_DEVELOPMENT.md`](docs/ANDROID_DEVELOPMENT.md)). There is no Android player release yet; the [v0.1.0 draft notes](docs/RELEASE_NOTES_v0.1.0.md) describe an Experimental launcher-only APK. Playing a game exported unchanged from a PC has not yet been verified on a physical Android device. |
| macOS and consoles | No player to download. Some are planned or in progress ([`docs/PLATFORMS.md`](docs/PLATFORMS.md)); none has been checked for accessibility. |
| Input | Keyboard and mouse; SDL3 gamepads; touch screens, such as an Android phone's, where the prompt bar becomes buttons to tap (see Input, above). Touch, eye tracking, switch and voice devices have not been tested for accessibility. |
| Assistive technology | None tested. A tool that works at the operating-system level (a magnifier, a key remapper, an on-screen keyboard) may help, but we have not verified any. |

## Contributing accessibly

If you change the launcher, please:

1. Compose screens from the existing components in `src/ui/` and the design tokens in
   [`docs/PLAYER_UI_DESIGN.md`](docs/PLAYER_UI_DESIGN.md); do not pick raw colours or sizes.
2. Keep every action reachable with the D-pad and two buttons, keep focus visible, and register new controls with the
   focus system.
3. Never use colour as the only signal: add a word or a shape.
4. Keep targets at least 44 pixels high, or 34 for a small control (`NK_UI_BUTTON_SMALL`), and text at least 4.5:1,
   except text the design marks disabled.
5. Make motion optional: honour Reduce motion and never require an animation to be understood.
6. Run `mingw32-make nk-ui-player-screens-selftest`, and say in the pull request why any golden file changed.
7. Look at the screen with the keyboard alone, then with a controller alone, before you ask for review.

If you change documentation: keep heading levels in order, give links descriptive text, give images alternative
text, put text in text rather than in an image, and do not rely on colour. If you add a chart or diagram, put the
same information in a table or sentence next to it.

If your change adds, changes or removes a barrier, update the tables above in the same pull request.

## Report an accessibility barrier

Open an issue with the
[**Accessibility barrier** form](https://github.com/Jstar269/nakagawa-recomp/issues/new?template=accessibility.yml).
Start the title with the area, for example `Player: settings cannot be reached by keyboard`.
Please keep accessibility reports separate from general bugs so they can be triaged for what they block.

It helps if you tell us:

- what you were trying to do, and where it failed;
- the screen or step (library, setup wizard, settings, in-game window, documentation);
- how you were using the player: keyboard, mouse, controller (which), screen magnifier, other tools;
- your Windows version, display size and scale, and the player's revision;
- how bad it is (below), and any workaround you found.

You do not need to diagnose the cause, or to know any technical term. If a form is itself a barrier, post in the
[Help](https://github.com/Jstar269/nakagawa-recomp/discussions/categories/help) category of Discussions or comment on
any open issue, or use [GitHub private reporting](https://github.com/Jstar269/nakagawa-recomp/security/advisories/new)
if the report contains something private, and say it is an accessibility report. Do not attach game files, private
paths or personal data.

Severity, as the form asks for it:

- **Critical:** you cannot set up or start the player at all.
- **Serious:** you can finish the task only with great difficulty or outside help.
- **Moderate:** you can finish the task, but it is hard or slow.
- **Minor:** a nuisance or an inconsistency.

### What happens next

This is a small project run by one maintainer, so we promise honesty rather than deadlines. We will read every
report, label it, say whether we can reproduce it, say what the next step is, and name a workaround if we know one.
Barriers that block setup or use come first. We do not set fixed response times. If we cannot fix something, we
say so on the issue and add it to the table above.

## Ownership

The maintainer ([@Jstar269](https://github.com/Jstar269)) owns this statement, triages reports, and keeps it current
with the code. Other questions go through [`SUPPORT.md`](.github/SUPPORT.md).

## Feedback on this page

If this statement is wrong, unclear or missing something you need, open an issue or a pull request. Corrections to
what the code actually does are especially welcome.
