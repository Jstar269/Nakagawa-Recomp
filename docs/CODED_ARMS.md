# Coded Arms development build

This Nakagawa Recomp branch adds native mouse look, WASD, Q/E menu controls, wheel and
number-key weapon selection, and per-game FOV, recoil and Lock On settings.
Use your own clean **Coded Arms (USA)** disc (ULUS10019, 1.01, [Redump 8468][disc]).
Other revisions have different code and memory layouts.

Press **[** or **]** to change pages in the in-game Plugin selection screen,
**I** or **J** for Info (Square), and **P** or **Enter** for the game's pause
menu (Start). **T** is Triangle. **Esc** opens the Nakagawa overlay.

## Windows setup

1. Set up the [Windows build tools](SETUP.md) and build the Nakagawa player with
   `mingw32-make player`.
2. Use an empty data folder for the development build. Copy
   `assets/titles/coded-arms-ulus10019.json` to `manifests/ULUS10019.json` in
   that folder. Copy `assets/input_profiles/coded-arms-keyboard-mouse.json` to
   `config/input_profile.json` there. For a folder with an existing input
   profile, add the preset's ULUS10019 entry to its `per_title` list to keep the
   existing mappings.
3. Start the built player with `--user-data-root=<folder>`. Import the verified
   disc and run **Build package** once. The manifest declares
   `coded-arms-controls` and records the exact executable build, so the package
   builder passes the selected executable's SHA-256 to codegen automatically.
   No shell environment variable is required.
4. Choose **Enhanced** for Coded Arms on its game page, then open
   **Settings → Coded Arms controls**. Turn on the features you want.

Native mouse look, wider FOV, recoil reduction, weapon wheel and number keys,
and the Lock On override each start off. Recoil reduction starts at 100% when
enabled. Authentic launches, recordings, replays, and pad scripts leave those
features off. Changing the switches edits the per-title input profile and does
not rebuild the package; if an older package was built before this manifest
feature existed, rebuild it once.

## Field of view

The FOV setting changes only the perspective matrix the GE draws with. The
game's own lens value is not modified. This distinction matters: the game also
uses that value for culling, level of detail, billboards and animated-model
placement. Widening the shared value made moving objects stretch while the
world looked correct. Scaling only the projection keeps those decisions on
the original value.

The horizontal FOV range is 85 to 120 degrees, in 5-degree steps. 85 degrees
is the stock 4:3 view and is the default in a new profile. A saved profile
from an earlier development build may still say 120; change it in the game's
settings if that view is too wide.

## Upstream package status

This development build scopes codegen hooks to the pinned executable. The
longer-term plan is to move the enhancements into a
[per-game Ace package][ace], tracked alongside [native aiming][aim].

[disc]: https://redump.org/disc/8468/
[ace]: https://github.com/Jstar269/Nakagawa-Recomp/issues/3522
[aim]: https://github.com/Jstar269/Nakagawa-Recomp/issues/1791
