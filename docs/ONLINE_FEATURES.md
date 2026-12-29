# Online features and developer mode (design)

The developer log is built. [Update check](#update-check), [Discord status](#discord-status),
[RetroAchievements](#retroachievements) and [News](#news) each have their own opt-in. The launcher can open a
report in your browser. Sending a report from inside the player is planned. See [Network use](SETUP.md#network-use)
for the hosts and data each feature uses.

## Principles

- **Separate switches.** Developer mode and each network feature have their own control in Settings and start off.
  There is no master Online mode switch: it gated nothing and was removed (#4834).
- **Documented hosts.** Each opt-in feature uses its own hosts. Network use in `docs/SETUP.md` lists every host
  and connection.
- **Nothing is sent on its own.** No telemetry, analytics, crash upload or identifier. The automatic traffic, each
  part only once the user turned its feature on, is: the one update check at start; the update check when a game
  starts with Online play on, at most once an hour; the cover-art download when
  **Download cover art** is on (Settings > Online and developer, off by default), once per verified Redump disc
  not yet cached; the news request on the first visit to About after enabling **Show news** or starting with it on;
  RetroAchievements' requests while **Achievements** is on (the sign-in at start and its retries,
  a running game's requests, Rich Presence every two minutes and the badge pictures); while Online play is on,
  its server list when the picker opens, the [player count](#player-count) while the library or a game's page
  is open, and the relay connections of a game that uses ad hoc play; and, while
  Local play is on, the connections of a game that uses ad hoc play to the room at the home-network address the
  Local play card names, where a hosting game also listens. Requests carry no cookie and no ID beyond what a
  feature's consent card names; the update check's user agent is the fixed string `NakagawaRecomp/UpdateCheck`,
  with no version or system details.
- **Game data never leaves the PC.** No game code, game data, decrypted module, package, save, guest memory or
  capture is ever uploaded (`AGENTS.md`, section 5). A report sends only the fields the user sees in its preview.
  The same holds for your PSP's Fuse ID, if you add it for console-bound content: it stays in its private file and
  no log, report or request carries it ([Console-bound content](SETUP.md#console-bound-content-your-psps-fuse-id)).
- **Offline stays complete.** The library, local problem reports and games work with the opt-in features off.
  Network failures never block the library or a game.
- **Games stay offline.** The PSP network services a game calls stay fail-closed. Only two separate opt-ins,
  both Experimental, connect a game's ad hoc networking: [Online play](#online-play), only to the server its card
  names, and [Local play](#local-play), only to the home-network address its card names.

## Settings > Online and developer

The rows include **Developer mode**, **Discord status** in a build that can show it, **Nickname**, **Online play**, **Play with PSP and PPSSPP players**,
**Local play**, **Download cover art** where covers can be downloaded, **Get Steam artwork from SteamGridDB** on
Windows and Linux, **Show news** in a build that can load the news, **Cheats**, **Achievements** where it can run,
and **Cheat database**, and [**Check online features**](#check-online-features). Where covers can't be downloaded (a build with no HTTPS client, or Linux without a libcurl
the player can use), a **Download cover art** or **Show news** stored as On stays on the page, so it can be turned off, and says so.
The page says "Turn on each online feature in its row below."
Where RetroAchievements can run, it instead says "RetroAchievements stays off until you turn it on and agree to
what is sent." When **Achievements** is on, the page shows the account row and skips the hint.

| Switch or setting | Default | What it does |
| --- | --- | --- |
| Developer mode (`developer_mode`) | Off | Shows a local developer log, and on Android the import folder's path on the page of a game with no package. |
| Get Steam artwork from SteamGridDB (`steam_artwork`) | Off | Lets **Find artwork** on a game's Add to Steam page ask SteamGridDB, with your own API key. Its page names both hosts and what is sent ([Network use](SETUP.md#network-use)). |
| Play with PSP and PPSSPP players (`multiplayer_cross_play`) | On | Lets players without a room tag into Online play and Local play ([the rule](#same-game-in-a-room)). Turns nothing on and sends nothing. |
| Show news (`online_news`) | Off | "Get the latest information on Nakagawa Recomp!", with the details line "Reads the news from raw.githubusercontent.com." |
| `online_reports` | Off | Reserved for in-player reports. |
| `news_area_version` | Written as `1` | Records the version of the news consent in this file. |

A stored `online_news: true` from a build before the News card is not consent. Show news loads as off unless
`news_area_version` is a positive unsigned 32-bit integer. The next settings save writes the setting's
current value and `"news_area_version": 1`. Turn on Show news in Settings to opt in.

A stored `online_reports: true` is not consent either. No build sends reports, and when in-player reports
ship, only the choice made then turns them on.

The `online_mode` setting that earlier versions stored is gone (#4834): it gated nothing, a settings file that
still has the key loads without error, the key is ignored, and the next save leaves it out. **Go offline** turns nothing
on either: it is the one switch that stops everything.

### Go offline

The page's first row ([#4959](https://github.com/Jstar269/nakagawa-recomp/issues/4959)), off by default. While it is on,
nothing in the launcher or in a game connects, listens or sends, on the internet, on the home network or to Discord.

- **Choices stay.** It changes no setting. The other rows say "Offline" while it is on, and turning it off brings
  back exactly what was chosen before.
- **A file, not a setting.** The switch is the file `go-offline` beside `settings.json`: it is on while the file is
  there. Every launcher and every game looks for it, at most every 250 ms. So a second launcher that saves its older
  settings can't turn it off, a game that another launcher started finds it, and a damaged `settings.json` does not
  lose it. Each data folder has its own switch: a portable copy beside an installed one has another, and a launcher
  older than the switch knows none. A name that can't be looked up counts as there. When the file can't be written
  or deleted, the switch stays as it was and the row says so.
- **One check.** Every place that opens a connection calls `nk_offline()` (`src/core/nk_shared_helpers.h`) itself, in the
  same function. `tools/test_prereq_fetcher.py` (`TestGoOffline`) fails for a new one that does not.
- **Under way.** A request that is open is ended, and a build tools download stops. An unpack or an install that needs
  no connection goes on.
- **A running game** gets the file's name in `SR_OFFLINE_FILE`. Once it has seen the file it leaves ad hoc play, closes a
  room it hosts and connects to nothing until it ends, also when the switch goes off meanwhile. What still waits to
  be sent is dropped, in the game and in the system: a login, a player's data, a room's last words. The pause looks
  for the file too, so a paused game leaves as well.
- **On Android** a game that is not on the screen stands still, its pause included. It leaves when you go back to it,
  and the row says so.
- **A game started while it is on** gets no ad hoc server.
- **Links** open in your browser, which is not Nakagawa's connection. They still work.
- **Not `network_mode`.** Every settings file already holds `"offline"` in that reserved key, so using it would have
  taken all players offline.

## Update check

Built for v0.0.2: a way for users to check for updates and, when they choose, download and unpack the newer
version. Check and Download work on Windows, through the system's libcurl on Linux, and through the system's own
HTTPS client on Android; Install works on Windows, through the system's tar on Linux x86-64, and through the system
installer on Android (Experimental on Linux until run on a real Linux desktop, and on Android until run on a
device). Elsewhere the player says so and points to the release page. It
replaces the signed `updates.json` design this section held before: the update check is its own opt-in feature, and it uses GitHub, where the releases
already are.

- **Settings > Updates.** CHECK FOR UPDATES anonymously asks GitHub's public Releases API once for the
  full release GitHub has selected as **Latest** (`releases/latest`, `src/player/update_check.c`).
  Nightlies are published as pre-releases and stay out of that selection. The page shows this version,
  that release (the player itself also skips a pre-release
  and a version named with a date, such as `0.1.1-20261225`), its date, the release page link and the first
  lines of its notes.
- **Check at start** is a switch on that page, off by default (`check_updates_at_start` in `settings.json`).
  When on, the player asks once at start. A newer version shows one quiet "Version x is out" button on the
  library; a failure is not shown, only logged in the developer log.
- **The question** "Tell me when a newer version is out?" (#5840) is asked once. The setup asks it in its UPDATES
  step. A player whom the setup has not asked gets it on the library, after the nickname prompt, but never in the run
  that showed the welcome page. Under it stands "Nakagawa checks GitHub when it starts. You can turn this off in
  Settings." Yes turns Check at start on and checks right away. No, Back and closing the window leave it off. Nothing
  connects before the answer.
  `update_question_asked` in `settings.json` records that it was answered, or that Check at start was used. It does
  not open while Check at start is on, while a game or a build runs, or where the player cannot check for updates
  (Android).
- **When a game starts with Online play on** (#5839) the player makes the same request, unless any check ran in
  the last hour while Nakagawa was open. Everyone in an online room needs the same version, so a newer one is
  offered before the game starts: **Update** opens Settings > Updates, or the release page where this copy can't
  update itself, and the game doesn't start; **Play anyway** starts it, and that version is not offered again
  until Nakagawa is started the next time; Back starts nothing. The check runs on a worker thread and holds the
  game for less than two seconds, and Back cancels the launch meanwhile. No newer version, no answer in time, a
  failure or a release whose files were refused: the game starts as always. An answer that comes later is used
  at the next start. Online play's card names this check, and only its **TURN ON** allows it
  (`online_play_update_check` in `settings.json`). A yes to an older card (2 or 3) meets the
  newest card once, at the next game start or on the Online play page, whichever comes first.
  After that one time it asks nothing at a game's start. A yes to the newest card from a build
  without a secure web client meets it at a game's start until answered. **TURN ON** agrees to
  the newest card, allowing the build ID, version check and player counts. **NOT NOW** keeps the
  existing Online play yes and server consent, grants no GitHub permission, remembers the answer
  and starts the game, including after **Play online**. Back cancels the launch without changing
  the answer. A build with no secure web connection neither names nor makes the check. Local play
  never asks GitHub, and while [**Go offline**](#go-offline) is on a game's start asks nothing
  and opens no card.
- **DOWNLOAD** and **INSTALL** are separate clicks. DOWNLOAD first checks the release's `.sha256` file
  against its two minisign signatures, `.sha256.minisig` (Ed25519) and the post-quantum `.sha256.minisig2`
  (SLH-DSA-SHA2-128s), made offline by the owner with the two update-signing keys
  ([`RELEASE_SIGNING.md`](RELEASE_SIGNING.md)); both must hold. The release file for this system (the
  Windows ZIP, or the Linux archive) is
  fetched only after that, and kept only if its SHA-256 matches the signed checksum file and GitHub's own
  digest of the asset; Install unpacks it into a new folder and tells the user how to start it. Nothing is
  replaced and nothing runs on its own. Install hashes the file again first; on Windows it holds the ZIP open
  so that nothing can change it until it is unpacked.
- **INSTALL on Linux** (x86-64, Experimental until it has run on a real Linux desktop,
  [#5102](https://github.com/Jstar269/Nakagawa-Recomp/issues/5102)) unpacks the checked `linux-x64.tar.gz`
  with the system's tar, `/usr/bin/tar` or else `/bin/tar`. Install takes a sealed snapshot of the
  download and checks its SHA-256 against the checksum authenticated at Download before tar can read
  it. A download that changed is deleted and refused, and the player says not to download it by hand; one
  that cannot be read asks for a fresh download. tar reads only the snapshot and runs
  with `PATH=/usr/bin:/bin` as its entire environment, into the marked staging folder
  (`<new folder>.partial`). Its `--no-same-owner` and `--no-same-permissions` flags avoid keeping the
  archive's owner or a setuid, setgid or sticky bit, even when Nakagawa runs as root. GNU tar skips a member whose name holds `..` and stops with an error, strips a
  leading `/` so an absolute name lands inside staging, and makes a symbolic link with an absolute or `..`
  target only after every other member, so nothing is written through it. The player then walks the unpacked
  tree without following links and removes it all when it holds a link, a second name of one file (a hard
  link), a device or other special file, or anything beside the archive's one top folder. It checks every
  file `SHA256SUMS.txt` lists and that `bin/nakagawa_player` is a program, and only then renames the top
  folder to the new version's folder. The tests unpack hostile archives (a `..` member, an absolute name,
  links, a file written through a link, a tree nested 32 folders deep, a setuid player owned by another
  user, installed as a user namespace's root where the host allows one) with the system's own tar:
  `test_linux_install` in `tests/native/test_update_check.c`.
- **Android (Experimental, #5102 parts 4 and 5).** The same check and download run over `HttpsURLConnection`
  (`HttpsGet.java`, reached from `package_builder.c` through JNI): one anonymous request per hop, no redirects
  followed by Java, the same host rule as Windows. A canceled request ends within about a tenth of a second, also
  while the network holds it (#5211). The verified asset is the release's
  `nakagawa-recomp-<version>-android-arm64.apk`. On a connection Android calls metered, or can't tell about,
  DOWNLOAD first asks "This connection may charge for data. Download the update anyway?" and CANCEL fetches nothing
  (#5103). INSTALL hands it to the system installer through a
  `PackageInstaller` session (`AppUpdate.java`), after checking it is signed with this app's certificate;
  Android shows its own prompt and the player confirms there. The first time, Android asks the player to allow
  Nakagawa to install apps; refusing leaves the app as it is. A file that fails a check is refused and removed.
  Android 11 closes an app that gets this permission, so the card says what to do then. Android ends the whole app to
  install, a running game with it: INSTALL waits while a game runs, and no game starts while Android installs.
  At startup the app removes complete and partial APK downloads for its own version and older ones. Newer files stay.
  Downloading the same update again starts from the beginning and overwrites its partial file.
- **The keys.** The player embeds the two public keys from `assets/update_signing_key.pub` and
  `assets/update_signing_key_pq.pub` when those files are present at build time (`mk/pipeline.mk`). A build
  without them can't verify, and so can't install, an update. Committing them is an owner step, tracked in
  [#2743](https://github.com/Jstar269/nakagawa-recomp/issues/2743).
- A build without the keys, a release without a signature, and a signature that does not verify all fail
  closed: no download and a plain card. The card links to the release page, except when the signature is
  wrong or made with an unknown key, the file does not match its SHA-256, or the signed checksum and GitHub's
  own disagree. After one of these four the player offers no release page for that release until a download of
  it passes the check or the player is restarted; Download and Check again stay. The signed checksum names the ZIP, whose name
  carries the version, so an older signed checksum served for a newer release is refused. The ZIP itself carries no
  build-provenance attestation; the files in it do.

Hosts, the exact request and the failure cards are in [`SETUP.md`](SETUP.md#network-use).

## Discord status

Built for v0.0.3 (#2259): Discord Rich Presence, as PPSSPP offers it,
opt-in and off by default. The project's Discord application ID has been set since #4896, so a
Windows build shows the switch.

- **Settings > Online and developer** has a **Discord status** switch in a build that can show Discord status
  (see **Which builds show it** below), off by default (`discord_presence` in `settings.json`; anything but
  `true` reads as off).
- **No network connection.** The player writes to the Discord app on the same PC through its local
  named pipe (`discord-ipc-0` to `discord-ipc-9`; `src/player/discord_presence.c`, over
  `nk_platform_local_pipe_*`). The protocol is written from Discord's public RPC documentation: a
  framed JSON handshake with the application ID, then `SET_ACTIVITY`. No Discord SDK is used or
  vendored.
- **What Discord receives:** the game's title as the library shows it (for a disc that names no
  title, the catalog name of a known game or `PSP Title (<ID>)`), the play mode (Authentic, Enhanced
  or Ace; left out for an Authentic game with cheats on) and the start time, plus the player's process ID, which the protocol requires. Never a
  path, save, user name or anything from the game's memory. Discord shows these on the user's
  profile; that is the disclosure the switch asks about.
- **Quiet failure.** If Discord isn't running, the player tries each pipe once, at most once a
  minute, and logs nothing. A write gives up after 250 ms and no read waits, so the launcher never
  stalls. The status clears when the game exits and when the player closes.
- **What you see.** With the switch on and Discord running, your Discord profile shows
  "Playing" under the project's Discord application name, the game's title on the first line, the
  play mode (Authentic, Enhanced or Ace) on the second and the time since the game started. Turning
  the switch off, ending the game or closing the player clears it. A game started from its Steam
  shortcut or with `--launch-title` sets no status yet (#5660).
- **Application ID.** The project's Discord application ID is one constant,
  `NK_DISCORD_APPLICATION_ID` in `src/player/discord_presence.h`. It is public, not a secret. An
  empty or malformed value fails closed: the build cannot show Discord status, and the player never
  opens the pipe.
- **Which builds show it.** Builds that carry a valid application ID and run on a host with local
  pipes, which today is Windows. Linux and macOS builds have no Discord status row; one whose stored
  setting is On still shows the row, saying the build can't show it, so it can be turned off.
- **Tests** (`tests/native/test_discord_presence.c`) drive the client against a fake transport and,
  on Windows, a fake pipe server with a test-only name; they never reach Discord. They check that the
  project's application ID is a valid Discord ID and is what the handshake carries, that an empty or
  malformed one never connects, and (with `tests/native/test_player_state.c`) that the switch is off
  by default and nothing connects while it is off.

## RetroAchievements

Nakagawa's opt-in integration shipped in v0.0.4 (#1316). It uses the MIT-licensed rcheevos client
to load the original PSP game's existing achievement set as supplied by RetroAchievements. All unlocks
use Casual Mode (formerly Softcore), and every request identifies Nakagawa in its User-Agent.

RetroAchievements permits recompilations and decompilations to use existing sets in Casual Mode
without prior approval. Its policy for Hardcore support is still under development and has no announced
release date. [RetroAchievements announcement, December 6, 2026](https://retroachievements.org/forums/topic/38675?comment=453458).

- **Not from Steam yet.** A game has achievements only when you start it with **Play** in the player. One started
  from its Steam shortcut, or with `--launch-title` from another launcher, loads no set and unlocks nothing. On
  Windows, the only system with achievements so far, the **Add to Steam** page says so, and so does the log of each such start with **Achievements** on,
  except for a game that can't have any with **Play** either
  ([#5660](https://github.com/Jstar269/nakagawa-recomp/issues/5660)).
- **Settings > Online and developer** has an **Achievements** switch, off by default. Turning it on shows a consent
  screen that names `retroachievements.org` and `media.retroachievements.org` and lists what is sent:
  the user name and its token, the password once at sign-in, the game hash, the unlocks, the Rich Presence text
  and the user agent (**What is sent** below gives every field of each request). The player's requests go to `https://retroachievements.org/dorequest.php` over the existing
  player HTTPS transport; the achievement badge pictures come from `media.retroachievements.org`, and
  no other host is used. Turning the switch off stops the requests: one waiting its turn is answered
  as refused and never sent, nothing new is sent, and only the request already on its way finishes
  (a badge picture's answer is then thrown away).
- **Badge pictures.** Once the switch is on and you are signed in, the player asks for the badge of
  each achievement in the loaded set, one at a time, from the address rcheevos itself builds for it:
  `https://media.retroachievements.org/Badge/<badge>.png`, or `<badge>_lock.png` for the grey picture
  of a locked one. The request is a plain HTTPS GET with certificate validation, through the same
  transport, carrying only the user agent below: no user name, token, cookie or console ID. The
  badge name comes from the set the server sent and is used only when it is one to seven letters and
  digits; an address the server suggests for a picture is not used. Each badge is asked for at most
  once while its game's page lists it; a game opened later in the same session asks again only for
  pictures the folder below does not hold. A picture larger than 64 KB, wider or taller than 128
  pixels, or not a PNG is
  refused by name, and an answer that does not come is not an error: the row (or the in-game notice)
  shows the player's own drawn icon, a trophy for an unlocked achievement and a padlock for a locked
  one, and the log says once per run that a badge could not be shown. Pictures are decoded with the
  vendored stb_image, its size checked before any pixel memory is taken.
- **Badge cache.** Fetched pictures are kept in `achievements-badges` under the player data folder,
  at most 2,048 files, each named from the badge name only: `b`, the name with each capital letter
  written as `_` and its lower-case letter, `-lock` for the grey picture, then `.png` (`A2b` locked is
  `b_a2b-lock.png`; so no file takes a Windows device name such as `CON` or `COM1`, and names that differ
  only in case keep separate files). A picture is kept
  only once it decodes, written to a temporary `.part` file, put on the disk and then renamed; a kept
  picture is read from there instead of asked for again, and one that no longer decodes is deleted and
  asked for again. A `.part` file a crash left is deleted when the player next starts RetroAchievements.
  **Sign out** (the **RetroAchievements** row's button in Settings > Online and developer; the account name is
  beside it) deletes the folder (the pictures say which games were played). Turning the switch off
  fetches nothing more and leaves the folder as it is: the next sign-out deletes it, a factory
  reset moves it aside with the rest of the data folder, and it can be deleted by hand at any time.
  The folder is not tied to an account: when the token in Windows Credential Manager is replaced or
  removed outside the player, without signing out, the pictures stay until the next sign-out.
  They are RetroAchievements' public artwork, the same for every account, and hold no user data. The
  in-game notice reads the unlocked picture from that folder before the frame is drawn; the runtime
  itself opens no connection.
- **User agent.** Each request names the player in the form RetroAchievements documents for clients:
  `NakagawaRecomp/<numeric version> (<operating system and version>) rcheevos/<version>`, for example
  `NakagawaRecomp/0.1.0 (Windows 10.0.26100) rcheevos/12.5`. A version that is not numeric, or a
  system part that would break the form, means no request is sent.
- **Sign-in.** The launcher's own sign-in page takes the RetroAchievements user name and password (the
  password shown as stars), since RetroAchievements has no browser or OAuth sign-in for other clients and
  rcheevos' `rc_client` signs in only with a password or a token it issued. **Sign in** takes the password
  out of the form, wiping the form's copy, and the player sends the user name and password once to exchange
  them for a token, clears the password from its temporary buffers and from rcheevos' request buffer once the
  request is handed over, and stores only the token in Windows Credential
  Manager. Sign-out removes that credential. Other platforms without the Windows credential store refuse
  sign-in rather than saving a token in a plain file.
- **What is sent**, as form fields of RetroAchievements' `dorequest.php` API:
  - sign-in (`r=login2`): the user name with the password once, or with the stored token;
  - the game's achievement set (`r=achievementsets`): user name, token and the game hash;
  - session start (`r=startsession`): user name, token, the game's RetroAchievements ID, the game hash,
    `h=0` (Casual Mode) and the rcheevos version;
  - an unlock (`r=awardachievement`): user name, token, the achievement ID, `h=0`, the game hash, the
    seconds since a queued unlock happened and rcheevos' request signature;
  - Rich Presence (`r=ping`), every two minutes while a game runs: user name, token, the game ID, the
    game's Rich Presence text (what its achievement set says you are doing), `h=0` and the game hash;
    none is sent once the game has exited or its frames have stopped.

  Leaderboard entries are not sent: rcheevos submits them only in Hardcore, or in Casual Mode when an
  emulator allows it, which the bridge never does, and the bridge also refuses that request. The hash
  follows RetroAchievements' PSP method: raw bytes from `PSP_GAME/PARAM.SFO`, then
  `PSP_GAME/SYSDIR/EBOOT.BIN`, with no new decryption. No game file, save, package, guest memory,
  telemetry or capture is sent.
- **Offline unlocks** are stored as owner-only, token-free records in the player's data folder. After the
  next sign-in, the player submits each pending unlock through rcheevos' award request builder and the
  same transport. That includes an unlock the switch stopped from being sent (one being sent or
  waiting for another try when it went off, or earned in the frame it went off, since frames stop
  with it), which goes once after the next sign-in in the same run (rcheevos itself gives such a
  request up), and one left from an earlier run. The queue holds at most 4,096 records. With no
  definite answer (no connection, a busy server) a record waits 30 seconds; a record the server refuses
  by its own error leaves the queue and is reported; a refused account keeps every record until the next
  sign-in. **Sign out** discards the records, so while any wait it first asks, with their number, and
  **Stay signed in** keeps them (#5595). Each unlock is sent once in a session: one the game earns again while its saved record is
  on its way, or after the server awarded that record, gets the server's answer to the record instead
  of a second request, and a saved record waits while the game's own request for it is on its way.
  The game's title page shows its core achievements under **RetroAchievements · Casual**:
  how many are unlocked and the points earned of the total, with a bar, then one row each, the
  unlocked first, each with its badge (or the drawn icon), title, description and its points as a
  number (up to 256; with more, the page says how many it shows and that all of them are on the
  game's page at retroachievements.org). When the game's set has loaded, a notice **Achievements
  active** shows the game's title and how many of its achievements are unlocked ("3 of 20 unlocked"),
  since RetroAchievements asks clients to say when achievements become active. Unlock notices appear
  in-game, one after another:
  **Achievement unlocked** over the achievement's title, its points ("25 points") and its badge. Two
  unlocks close together are two notices. When the last achievement of the set unlocks, a notice
  **Set completed** follows with the game's title and "Every achievement unlocked"; it is drawn on the
  PC and sends nothing. The mode, Casual, is said once, in that page heading and in Settings, not on
  every notice or row.
- **One request at a time.** The player carries one RetroAchievements request at a time. A request made
  while another is on its way (a game started while a saved unlock is being sent) waits its turn, in
  order, instead of failing. When the player closes, the request on its way is ended at once instead
  of waiting out the connection's timeouts; an unlock it carried stays in the queue for the next run.
- **After a factory reset** the player writes no unlock queue before it closes, so the data folder it
  moved aside or deleted is not made again. The reset also deletes the token from Windows Credential Manager; when that
  fails, the player says so.
- **The queue belongs to one account.** It names that account by a tag, the MD5 of a fixed label and the
  account name in lower case: the name itself and the token are not in the file. Only that account's
  session sends the records. Signing out discards what is still waiting, also when it comes while a
  sign-in is on its way or the switch is turned off before that sign-in answers; when the token cannot be
  removed from Credential Manager, the account is still the stored one and its records stay. Records
  another account left (a different account signs in, or the credential was changed outside the player)
  are discarded and reported, never awarded to the account now signed in.
- **The queue file** is `achievements/unlock-queue.bin` under the player's data folder, written through a
  private temporary file and a rename. Integers are little-endian: the 8 bytes `NKRAQ001`, a 32-bit
  format version (2), a 32-bit record count, the owner's 32-character tag (thirty-two `0` when the queue is
  empty), then 44-byte records: 32 characters of game hash, a 32-bit achievement ID and a 64-bit unlock
  time in seconds since 1970 UTC. A file the player cannot read (damaged, cut short, from another
  version) is renamed beside itself with the ending `.unreadable`, never loaded and never written over;
  when it cannot even be renamed, nothing is saved over it in that run, which the **RetroAchievements**
  account line says.
- **RetroAchievements' data.** The achievement set the server sends is RetroAchievements' data. Its
  titles, descriptions and badges are shown; its trigger logic (the memory addresses and conditions
  that decide each unlock) belongs to the RetroAchievements community, whose terms forbid reusing or
  redistributing it. The player keeps the set only in rcheevos' memory while the game runs, and wipes
  the server's answer once rcheevos has read it. The set is never written to a file, a log, the
  developer log, a problem report, a save backup, a package or anything the player exports. An
  achievement turned off because its memory cannot be read is reported in the player's own words,
  never with the address from the set. The only RetroAchievements files on the disk are the badge
  pictures and the queue file above (game hash, achievement ID and time), both in the player's data
  folder. Save backups and folder copies take a game's saves only, a report link carries no file or log,
  and packages are built from a game's own files, so none of them includes these.
- **Sign-in at start** uses the stored token. When the server gives no answer (no connection, a 5xx, 408 or
  429), the token was not refused: the player tries it again after 30 seconds, then after twice as long
  each time, up to ten minutes, with no password asked. A refusal by the server ends that, as do the
  switch turned off (also while a sign-in is on its way: the status stays "RetroAchievements is off.")
  and signing out. A password is never kept, so a password sign-in is not retried.
- **Frames.** For a game started with achievements on, the runtime and the player share the guest memory
  through a local channel, and at each VBLANK the runtime waits while the achievements are evaluated once
  on that frame's memory. A thread of the player's own serves this, so a modal box or a window being
  dragged, which stop the player's event loop, do not stop the game. A runtime that is told to use a
  channel it cannot open ends at once with `GUEST_MEMORY_CHANNEL_UNAVAILABLE` and exit status 2. A
  game whose window is up without having opened the channel (a package built before it, or without it)
  never sends a frame: the player stops the channel and says the package must be rebuilt to track
  achievements. When the game's achievement set cannot be loaded, the player stops serving frames, so
  the runtime's next VBLANK stops waiting for it; the shared memory stays mapped until the game exits.
- **UI regression runs** open the consent card and the sign-in page, which connect nothing, but refuse
  **Agree and turn on**, the sign-in page's **Sign in** (whose password is wiped all the same), the switch's
  Off and signing out, and say so: they stay offline and read no credential.
- **Hardcore is unavailable.** The bridge turns rcheevos' hardcore mode off before every sign-in, game
  load and frame, and refuses to send any request that claims it (`h=` other than `0`, or a leaderboard
  entry); neither the player nor the runtime has a setting, option or variable that turns it on.
- **Off with cheats, mods or a changed speed.** A game started with cheats on (saved, or `--cheats` for the
  session), with [mods](SETUP.md#mods-your-own-files-in-place-of-the-discs) on (`SR_MODS`) or with a package that
  changes its game logic's speed (60 FPS game logic) loads no achievement set and evaluates no frame. The game's page
  says why before it starts, and Settings says so while cheats or mods are on.
- **Frames read the game's own memory.** The achievements are evaluated once per guest VBLANK, on the
  game's clock, over rcheevos' PSP memory map: RetroAchievements addresses `0x00000000`-`0x03FFFFFF` are
  guest `0x08000000`-`0x0BFFFFFF` (kernel, user and extended RAM). That is right for a game whose image is
  where a PSP loads it, which is nearly every game.
- **Not yet in Hot Shots Tennis.** Its title file loads the game at address 0 (`"base": 0`), so its memory is
  not where the achievements look ([where an address is](SETUP.md#cheats-cwcheat-files)). Starting such a game
  does not identify its disc for RetroAchievements, asks for no achievement set, evaluates no frame and sends
  nothing, and its page says "Achievements don't work in this game yet."
  ([#5659](https://github.com/Jstar269/nakagawa-recomp/issues/5659)). An unlock that v0.0.4 saved for it while
  offline was not earned: the player drops it before the queue is sent, and its log says how many it dropped.
  That needs the game in the library with a readable disc image, because the hash of the disc is what names the
  game in the queue; until then they may still be sent. The player looks right before each send. Only after a disc image
  took more than a second to fail does it wait before it looks again: 30 seconds, then longer, up to 10 minutes.
- **No telemetry.** Nothing else about the player, the PC or play is sent.
- **Tests** use rcheevos' server callback with canned responses and never touch the internet. The
  egress allowlist permits the player's existing transport as the caller, while the bridge and vendored
  rcheevos library hold no network implementation of their own.

## News

Built for v0.1.0 (#4897). **Show news** is off by default and has its own switch in Settings > Online and developer.
Only a build with an HTTPS transport for it, Windows and Linux today, offers the switch (#5061). Elsewhere the row
shows only while Show news is stored On, says that news isn't available in this version, and turns it off; About
shows no News card and the player makes no request.

- The first visit to **About** after turning Show news on or starting with it on starts one request.
  **Refresh** asks again. Turning the switch off clears the card and cancels any active fetch.
  The player keeps the feed in memory for the session.
- The player's HTTPS transport (WinHTTP on Windows, the system's libcurl on Linux) sends one GET to
  `https://raw.githubusercontent.com/Jstar269/nakagawa-recomp/main/assets/news.json` with the fixed user agent
  `NakagawaRecomp/News`. The request has no body, cookie or identifier. GitHub sees your IP address as any
  web host does. The player refuses redirects.
- The file uses format `nakagawa-news` and schema version 1. The player reads up to 16 KiB, skips items of
  unknown kinds, and retains the first five news items in file order. About shows up to three, with a date,
  title and plain text. **Read more** opens an optional link to this repository in your browser.
- An unreachable host or invalid feed shows one line in the card, without the items of an earlier fetch. The
  developer log records the status name. A `schema_version` too large for a 64-bit integer is an invalid feed, and
  so is a string with a bidirectional or invisible format character (U+200B, U+202A to U+202E, U+2066 to U+2069,
  U+FEFF).

## Reports

Built for v0.0.2: browser links, with no network call from the player.

- **Report this game** is on the card of a game that stopped early, closed unexpectedly or did not start; each
  game's title page has a smaller **Report a problem**. Either opens the user's browser at a new discussion in
  the [Compatibility reports](https://github.com/Jstar269/nakagawa-recomp/discussions/categories/compatibility-reports)
  category, with the title ("game title (disc ID): boundary or crash code") and the body filled in: the disc ID
  and version, the Nakagawa version and commit, the system, the named boundary or crash code, and empty "What I
  did" and "What I saw" sections. The link carries no path, user name, log or setting, is percent-encoded and
  stays under 2000 characters (Windows' shell takes links up to 2083). Nothing is posted until the user posts it
  on GitHub.
- **See existing reports** opens the same category searched for the disc ID.
- **Known causes.** When the named boundary is in the player's table of known causes (`k_known_causes` in
  `src/player/player_state.c`), the card says "This is a known issue", links that issue, and shows Report as a
  smaller button. Only open issues are listed. When an older package reports a recognized network stop
  under issue #308, the reason and the known-issue link both use the issue number that stop maps to. The original
  event in the log can still show the old number.
- **Copy details** puts a longer report on the clipboard: the boundary, the last boot events, the renderer and
  the package check. The profile folder is shown as `~` and the user name as `<user>`; the folders below `~` stay
  readable, and any other drive, network or `/mnt/<letter>` path is `<path>`.
- If a `.github/DISCUSSION_TEMPLATE/compatibility-reports.yml` form is added later, its fields are filled by
  their ids instead of `body`.

The plan below is the later in-player report.

- A **Report** action on a game's title page and on every error card composes a report inside the player: player
  version and build date, operating system, disc ID and title, the furthest stage reached and the named boundary
  (for example `unsupported-import-sceUmdReplaceProhibit`), and the user's own comment.
- The user sees the exact text before sending, can edit the comment and remove any field, and chooses **Send** or
  **Cancel**. With developer mode on, the user may also attach the developer log, shown in the same preview.
- Until the report endpoint exists, **Send** opens the browser on a pre-filled form (forum or issue tracker) instead
  of posting from the player. The endpoint, when built, rate-limits and stores reports without IP logging.
- Never included: game files, saves, memory, screenshots, file paths outside the redaction below.

## Developer mode

- Adds a **Developer log** panel (toggle with F12 or the controller's Select + R), with copy and save buttons. It
  holds the player's own lines, a stopped run's error code and named boundary (for a missing import,
  `unsupported-import-<name>`) and, when a game exits on its own, the exit code and the first 48 lines of the
  game's output, where the runtime's log lines and boot events are; the output stays in the logs folder as
  `game-<disc ID>-last.txt`. A long run keeps its first and latest parts there, within 16 MiB
  ([the bound](RUNTIME_PACKAGING_ARCHITECTURE.md#a-games-output-and-its-bound)).
- Local only: developer mode sends nothing. Saving or attaching the log replaces the user's profile path and user
  name with placeholders (`%USERPROFILE%`, `<user>`) before display.
- Release builds keep the panel; it adds no performance cost while hidden.

## Online play

Status: Experimental on every platform, opt-in ([#1139](https://github.com/Jstar269/nakagawa-recomp/issues/1139)),
off by default (`online_play: false` in `settings.json`, `SR_ADHOC_ENABLED=0` in runtime). It is on only while
`online_play_consent` names the server in `online_play_server`, which only the card's **TURN ON** writes; a file
that says on without it is read as off. A consent card older than version 2 reads as off; version
2 or 3 keeps its existing yes, with the newer permissions withheld until **TURN ON** on card 4.
`online_play_ask_again` keeps that question in the file until the card was shown once. With Online play and
[Local play](#local-play) both off, games open no host sockets. Lone-console `sceNetAdhocctl` follows PSP measurements and
strictly online ad hoc imports stay named refusals (`0x80010086`). With Online play off and Local play on, those
imports run, but only to the home-network room Local play's card names.

A separate switch, on its own page (**Settings > Online and developer > Online play (Experimental)**), lets
games use the PSP's ad hoc multiplayer over the internet. It lets games reach other
players through a community relay server, says on its consent card that the connection is not encrypted, and is off by
default. The page also shows the random console ID with **New console ID** (refused while a game runs, since the
game keeps the ID it started with), and the advanced **Port offset** (`online_play_port_offset`, 0 to 65535,
default 10000).

- **Android.** Choose a server from the list included with the app or enter its address.
  Android builds cannot download the live list. Check the server on the card before you choose **TURN ON**.
  The next time you start a game, it can connect to that server when it uses ad hoc play. The connection is
  unencrypted. With Online play off, neither the picker nor the game opens a socket for Online play.
  For a server on your home network, Android 17 and later ask you to allow Nearby
  devices when you choose **TURN ON**; if you refuse, Online play stays on and Settings says what is missing
  ([Permissions](ANDROID_DEVELOPMENT.md#permissions-5103)). Online play on an Android device remains unverified.
  See the [manual check](ANDROID_DEVELOPMENT.md#online-play-experimental).
- **Ad hoc multiplayer through a relay.** Nakagawa uses the
  [aemu_postoffice](https://github.com/Kethen/aemu_postoffice) protocol at `02abf18f`, the revision pinned by
  PPSSPP at `3bc60270`. PPSSPP 2.0 pins `5605688f` and offers an optional UDP relay mode via ENet.
  Nakagawa uses only plain TCP. Live cross-play with PPSSPP 2.0 or a PSP running the aemu plugin
  remains unverified.
- **Servers.** The player ships five servers: `socom.cc` (PPSSPP's default, selected at first) and the four
  ArenaAnywhere relays `relay.arenaanywhere.site` (Europe), `relay-usa.arenaanywhere.site` (US),
  `relay-sa.arenaanywhere.site` (South Africa) and `relay-asia.arenaanywhere.site` (Singapore), the hosts the
  maintainer chose in issue #1139. The server picker also offers the relay servers on PPSSPP's public list, which it
  downloads over HTTPS only while Online play is on (`docs/SETUP.md` "Network use" has the rules); that list may
  name any host, and no entry ever connects by itself: each is reached only
  after the user selects **TURN ON** on the card that names it. The picker also lets the user
  type their own address (`host[:lobby_port[,data_port]]`) with the on-screen keyboard. A user-entered server stays
  only in the local `settings.json`. Another shipped server needs its own maintainer decision first (`docs/SETUP.md`
  "Adding an opt-in host or feature").
- **Consent per server.** The Online play card is the only way to turn Online play on. It names the exact server
  and what is sent, and offers **TURN ON**, **NOT NOW** and **CHANGE SERVER**. Picking a different server opens the
  card again for that server; until the user selects **TURN ON** for it, nothing connects. Turning Online play off
  ends every connection of a running game within a moment, the lobby and each data stream, even after the lobby
  was lost. The launcher leaves a marker file. The runtime looks for it at most every quarter of a second while it
  pumps the lobby and the game's sockets, and always just before it makes a connection of its own: when the game
  starts an ad hoc session, when it logs in again after a lost lobby, and when the game opens a socket. So no new
  connection goes out once the file is there, and the game opens none again in that run. Turning it on takes effect
  at the next launch.
- **Only the original game goes online** ([#5841](https://github.com/Jstar269/nakagawa-recomp/issues/5841)).
  With 60 FPS game logic on, or with cheats that have been applied in this run, a game does not connect, in Online
  play or [Local play](#local-play), and a device that hosts opens no room. The game is told as if nobody had
  answered: a search ends with no room, and a room it wants to open or join ends with an error a second later. A
  message over it says why: "Can't play online. Turn off 60 FPS and cheats for this game, then start it again.
  Online, everyone plays the original game." It shows once per try. Cheats cannot be switched on during an online
  session, and 60 FPS game logic is chosen only when a game starts. A game built with a
  [port's own code](PORTING.md#a-ports-own-code) never connects either, and its message says "This version of the game
  has its own changes. Online, everyone plays the original game." In a room, fast forward's keys and Ace's
  shorter loads do nothing. Playing alone is as before, with Online play turned on too, and picture settings
  (resolution, widescreen, textures, smooth motion, VSync) are not affected. The check runs on the player's own
  device, so a person who changes the program can still cheat, and players on other programs are not checked.
- **The menu in a room** ([#5853](https://github.com/Jstar269/nakagawa-recomp/issues/5853)). In a room, in
  Online play and in [Local play](#local-play), Esc, F1 and Guide open the pause menu over the running game: the
  others don't wait, and the picture, the sound and the network go on behind it.
  - The game gets no button and no stick while the menu is open. What the player holds is let go for the game when
    the menu opens, and nothing pressed in the menu reaches it.
  - A controller that switches off doesn't stop the game either. The menu opens and says so.
  - What needs a paused game is off in the menu, with the reason. Today that is only the VRAM viewer of developer
    mode.
  - When the online session ends or the connection to the server is lost while the menu is open, the game pauses and
    the menu becomes the usual pause menu: the player is alone then, and the menu covers the game. Between two rooms
    the menu stays over the running game, because the others wait for it in the next one.
  - If the menu can't be shown, the game goes on and a message in the window says so.
  - A game is in a room from the moment it asks to open or join one until it leaves or the connection to the server
    is lost. While it only looks for rooms, and when playing alone, the menu pauses the game as always.
  - Some things still stop a game in a room: on Android, the app in the background; on Windows, holding the window
    by its title bar.
- **A connection lost in a match** ([#5954](https://github.com/Jstar269/nakagawa-recomp/issues/5954)).
  When the server closes the lobby connection while a game is in a group, the game gets the DISCONNECT event and every
  ad hoc socket it holds ends: its calls answer "disconnected", as after a lost data stream, and the log says so once.
  A connection made later does not bring those sockets back: the game closes them and makes new ones. Outside a group
  the sockets stay as they are. This is the one rule for a game's sockets after a lost lobby; the code
  (`adhoc_end_sockets_with_lobby` in `src/rt/hle_network.c`) and both tests of it
  (`test_adhoc_lobby_lost_in_a_match`, `test_adhoc_pause_and_reconnect`) follow it. No PSP reference decides it:
  PSPSDK's headers say nothing of a lost network, and the project has no two-console measurement. So it is the
  project's modelled error, chosen because a game that ignores the event would otherwise wait for ever on sockets of
  a room the server no longer counts it in. An earlier promise of
  [#5661](https://github.com/Jstar269/nakagawa-recomp/issues/5661), that a PDP socket made before the loss receives
  again after the new login, was withdrawn for it.
- **Play online on a game's page** ([#5842](https://github.com/Jstar269/nakagawa-recomp/issues/5842)). A game with
  ad hoc play has the button under PLAY. The first press opens the card, and **TURN ON** then starts the game; **NOT
  NOW** goes back to the game's page and starts nothing. Later presses start the game at once.
  - It starts the original game: the game's own package with no Ace package, no 60 FPS game logic and no cheats. A game
    set to Ace starts as Enhanced, so the presentation options stay and the options made for that game in Ace (Wider
    culling, Stick dead zone, Late pad sampling, Soft shadows) are off. That holds for this start only; the game's Play
    mode and the Cheats setting do not change. PLAY is unchanged.
  - The launcher knows a game has ad hoc play from the build report of its installed package, which counts the imports
    that open an ad hoc socket or a peer search (`coverage.ad_hoc_play_import_count`). The original
    game's package and the Ace package answer for each other, as both come from the same disc. A package built before
    that count says nothing; when no installed package has the count, there is no button.
  - With only the Ace package installed, the button builds the original game's package first, on the build page.
  - While [**Go offline**](#go-offline) is on, the button is off and the line under it says so.
- **Two connections, both unencrypted.** The protocol is plain TCP. It has no encryption and no sign-in.
  - **Lobby** (port 27312): log in, find groups, join one, and learn who is in it.
  - **Data relay** (port 27313): one connection per ad hoc socket, carrying the game's own packets.

  Anyone on the network path can read this traffic. The consent card and `docs/SETUP.md` say so plainly.
- **Pauses and lost connections** ([#5661](https://github.com/Jstar269/nakagawa-recomp/issues/5661),
  [#5954](https://github.com/Jstar269/nakagawa-recomp/issues/5954)).
  - A paused game keeps its place in the room: the pause keeps the connections going, and the lobby is told every
    five seconds that the player is still there (a relay drops a player it has not heard from for about 30 seconds).
    The place can still be lost when the system stops the whole program for that long: on Android, when the app is in
    the background, and on Windows, while the window is held by its title bar.
  - After the lobby connection was lost, the game is told it left the room; what its sockets answer from then on is
    under **A connection lost in a match**, above. Its next scan, create or join connects again, at the earliest
    two seconds after the last login. A request made before that, or one whose connection fails, ends with an error
    after about a second. Nothing puts the game back in its room by itself.
  - While the lobby is up, a PDP socket or a listening PTP socket whose stream ended is opened again, at most every two
    seconds. The game sees nothing of the first time; while the server refuses, the socket answers "disconnected".
    What was on its way is lost. A PTP connection to another player that ended stays closed, and so does a stream that
    carried an invalid frame.
- **What is sent, and nothing else:**
  - to the lobby: the disc ID (for example `ULUS10000`), the console nickname (the registry's
    `/CONFIG/SYSTEM/owner_name`: the user's **Nickname** setting, or a value a game saved there in its place) with
    [Nakagawa's mark](#nakagawas-mark-on-the-name), the
    console profile's MAC address, the group name and the [room tag](#same-game-in-a-room), which is the game's build ID.
    The profile's MAC is a random address Nakagawa
    made for that profile, never the PC's.
  - to the data relay: the game's own ad hoc packets, addressed by that MAC and the game's ports.

  No game data, saves, packages, guest memory, telemetry or identifier of the PC is sent. The chat message the
  protocol allows is never sent.
- **Who can join a room.** The disc ID and the group name are all that identify a room to a server, so anyone on it
  with the same game and room name can ask for it. Nakagawa's players then keep [one rule](#same-game-in-a-room)
  among themselves.
- **Out of a room.** A relay passes a game's packets to any address, whatever room their sender is in, so the
  player's own device keeps the edge of the room. From the moment a game leaves its room until it is in one again,
  nothing from other players reaches it and nothing it sends goes out. A player who has left is out for those who
  stayed too: nothing more is taken from it and nothing is sent to it. This holds for datagrams and for new streams.
  A datagram that had arrived before the leave is still delivered, and a stream that is open stays open until a
  game closes it. The lobby's notices say who is in the room. On PPSSPP's server two players at one address share
  one peer id, and a leave names the id alone, so both count as in the room until both have left.
  [Local play](#local-play)'s host keeps the same edge itself, for every program that joins it.
- **A matching packet that can't be sent.** Each matching call of a game sends one datagram, and a datagram carries
  at most 10,240 bytes. Optional data that would make the packet longer is refused where the game hands it over,
  with the library's own `INVALID_OPTLEN`: for a join, for its acceptance with the member list, for a cancel and for
  the HELLO. When the socket under a matching room does not take a join or an acceptance, the call answers that
  socket's error and nothing changes; the game is told a peer is established only once the acceptance went out. Data
  the socket does not take ends with the library's data timeout and is never acknowledged. The log names each case.
  The bound is this transport's and the answers are the project's model: PPSSPP reports success whatever the send
  answered, and what a PSP does is not measured.
- **A host that is gone.** A console that said HELLO in a game's matching room is an offer until the game asks it. An
  offer ends with its sender: when the lobby says that player left the room, when the game's own group is over, or
  when the sender has said no HELLO for 30 seconds. The game then gets what it gets for a host's BYE, and asking a
  host that is gone answers the library's "unknown target". Before, an offer ended only with a BYE, so fifteen
  players who had left without one kept every later host out of the list. The rule and its 30 seconds are the
  project's choice: PPSSPP keeps an offer until its BYE, and what a PSP does is not measured.
- **A stream with the right player.** A relay acknowledges a new stream with the MAC and port of its other end. The
  client takes the stream only when that names the player and port it asked for, or accepted. Otherwise a connect
  ends with "connection refused", an accept is dropped before the game hears of it, and the log says so. The
  project's own host and its test servers fill the acknowledgement this way. Whether every public relay does has
  not been checked against one: no outside server was contacted for this.
- **Where it lives.**
  - **PSP services:** `sceNetAdhoc`, `sceNetAdhocctl` and `sceNetAdhocMatching` are firmware modules, so they are
    HLE (`AGENTS.md`, section 6) in `src/rt/hle_network.c`. Lone-console `sceNetAdhocctl` and the recorded
    answers of `sceWlan` and `sceNetInit`/`sceNetTerm` follow PSP measurements; what no recording covers there
    (among them `sceNetInit`'s argument checks and pool, `sceWlanGetEtherAddr`'s answer to a bad address) is labelled
    PPSSPP-derived or unmeasured in that file. The online tier (`Join`, `GetAddrByName`, `GetNameByAddr`,
    `sceNetAdhoc` PDP/PTP/`PollSocket`/`SocketAlert`, `sceNetAdhocMatching`) is labelled **PPSSPP-derived, not
    PSP-measured** (classified `derived-translated` from PPSSPP rev `3bc60270`) and logs once when first activated.
    The network dialog's ad hoc actions (`sceUtilityNetconf` connect, create and join, in `src/rt/hle_utility.c`)
    run that library on the online tier as PPSSPP's dialog does (`Core/Dialog/PSPNetconfDialog.cpp`, PPSSPP-derived,
    not PSP-measured) and finish with result 0 once the console is in the group; with Online play and Local play
    both off, or for an access point action, the dialog is refused by name and finishes cancelled.
    Neither switch turns on Game Sharing. Nakagawa never sends a program from your disc to another PSP.
    The dialog ends with a communication error (`0x80110703`).
    A call to `sceNetAdhocctlInit` with the Game Sharing ID (type 2) stops the game
    ([#3365](https://github.com/Jstar269/nakagawa-recomp/issues/3365)).
    The ad hoc game-mode and discovery calls (`sceNetAdhocGameMode*`, `sceNetAdhocDiscover*`) are registered
    refusals: they return `0x80010086` to the game and log one line naming the call. `sceNetApctl` runs with no
    access point: a game can start it, read its state, add handlers and end it, as often as it likes, but its
    scans stop the run by name. `sceNetResolver` gives out resolvers, and every lookup fails at once. `sceHttp` keeps a
    game's templates, connections and requests as on a PSP; a send fails at the host lookup and nothing is sent.
    `sceSslInit`, `sceHttpsInit` and the calls around them succeed and do nothing, since no connection is ever
    made ([#5679](https://github.com/Jstar269/nakagawa-recomp/issues/5679)). A network import with no
    handler (the `sceNetInet` sockets among them) stops the run by name (`unsupported-import-<name>`),
    and so does a call with a handler that reaches a state no recording covers.
  - **Transport:** the services talk to peers through `src/core/nk_adhoc_net.h` (`NkAdhocTransportOps`: lobby,
    PDP sockets, PTP listeners/streams). `src/core/nk_adhoc_net.c` provides the in-process medium (`NkAdhocLoopNet`)
    for deterministic two-console selftests, and `src/core/nk_adhoc_relay_client.c/.h` implements the non-blocking
    plain-TCP `aemu_postoffice` / PPSSPP relay client (`relay-client-selftest`).
  - **Config seam & tests:** the launcher always exports `SR_ADHOC_ENABLED`, `SR_ADHOC_SERVER`,
    `SR_ADHOC_PORT_OFFSET`, `SR_ADHOC_OFF_FILE`, `SR_ADHOC_NAME_MARK`,
    `SR_ADHOC_BUILD`, `SR_ADHOC_ROOM_TAG`, `SR_ADHOC_CROSS_PLAY` and `SR_LOCAL_PLAY_HOST`
    (`src/core/nk_launch.c`), so an inherited value never turns Online play or Local play on: with **Online
    play** on, `1`, the server, the user's **Port offset**, the turn-off marker file and `1` for the name's
    mark; with **Local play** on, `1`, the room's address as the server, the default port offset `10000` and the
    same marker file, and on the hosting device `SR_LOCAL_PLAY_HOST` with that address and its subnet (`a.b.c.d/nn`); otherwise `0` and empty values.
    The hosted Linux jobs for native tools and C coverage run `make CC=gcc -j4 hle-thread-selftest`.
    The full suite calls `test_adhoc_online_real_tcp_loopback_e2e` and `test_adhoc_online_all_39_handlers_real_tcp`.
    Both use TCP on `127.0.0.1`, as does the separate `relay-client-selftest`. None contacts a public relay.
    To run only the suite's ad hoc cases, use the built `hle_thread_selftest.exe --adhocctl`.
- **Where the code comes from** (`src/core/PROVENANCE.md` and `src/rt/PROVENANCE.md` have the details).
  - The relay codec (`src/core/nk_adhoc_relay.c/.h`) encodes and decodes the protocol's packets; no
    aemu_postoffice code is copied. The packet layouts and limits come from aemu_postoffice's headers. Its login
    checks (PPSSPP's `login_user_data`), port offset and the shipped server's name (PPSSPP's default) come from
    PPSSPP, so `nk_adhoc_relay.c` is labelled derived-translated.
  - The TCP relay client header (`src/core/nk_adhoc_relay_client.h`) is project-authored. The client
    implementation (`src/core/nk_adhoc_relay_client.c`) is C99 over `nk_adhoc_relay.h` and `nk_adhoc_net.h`. Its
    file header and `src/core/PROVENANCE.md` label it `derived-translated` from PPSSPP's
    `Core/HLE/AdhocTransportRelay.cpp` at rev `3bc60270` for its eager PTP listener backlog (`RelayBacklog`,
    `fillRelayBacklog`, `closeRelayBacklog`) and three-way connect polling / refused-connect state
    (`RelayTransport::PtpConnect`, `RelayTransport::PtpConnectPoll`), without importing any `aemu_postoffice`
    source code. The provenance ledger still classifies it `project_authored_attested` (record
    `adhoc_relay_client_1139_20261116`); the maintainer's re-attestation to `upstream_derived` is pending.
  - The in-process medium's lobby (`src/core/nk_adhoc_net.c`) is translated from PPSSPP's ad hoc server
    (`Core/HLE/proAdhocServer.cpp`, GPL-2.0-or-later) and labelled derived-translated. Its PDP half and PTP stream
    simulation are this project's own.
  - The online ad hoc HLE state machines (`src/rt/hle_network.c`) are adapted (`derived-translated`, PPSSPP rev
    `3bc60270`, `Core/HLE/{proAdhoc,sceNetAdhoc,sceNetAdhocMatching,AdhocTransportRelay,ErrorCodes}`) and marked
    PPSSPP-derived, not PSP-measured until confirmed by two-console PSP hardware probes.
- **Infrastructure revivals, per title, later.** A game whose official servers are gone can be revived only by
  rebuilding that game's own server protocol, one title at a time, from interoperability study of the game itself.
- **Never:** anything that needs the console vendor's online-account sign-in or DNAS authentication. Those depend on
  the vendor's server keys and certificates, which stay out of the project.
- **Still fail-closed where unbuilt.** A network call a title makes that Nakagawa does not implement either returns
  a registered refusal to the game, logged by name, or, with no handler, stops the run by name, whatever this
  switch says. No setting makes a refusal permissive.
- **Done before the first connection shipped:**
  - `docs/SETUP.md` "Network use" names the shipped servers and both ports in its table row, and what is sent in
    its Online play paragraph;
  - the egress allowlist test in `tools/test_prereq_fetcher.py` holds the relay module and the shipped servers;
  - the relay's tests use a local `127.0.0.1` server only (`relay-client-selftest`).
- **Hardware evidence:** ad hoc behaviour is measured on PSP hardware (two consoles where the test needs a peer)
  before it is claimed, as for every other runtime behaviour.

### Player count

The library page says how many people are playing on the selected server, and a game's page how many of them play that
game ([#5842](https://github.com/Jstar269/nakagawa-recomp/issues/5842)). [Network use](SETUP.md#network-use) has the
hosts, limits and what is sent. The code is in `src/player/adhoc_servers.c` (the reader, the title table and when a
server may be asked) and `src/player/main.c` (the worker).

- **Two forms.** XML, as PPSSPP's own ad hoc server writes it (`update_status` in `Core/HLE/proAdhocServer.cpp`):
  `<prometheus usercount>`, `<game name usercount>`, `<group>`, `<user>`. JSON, as `aemu_postoffice` servers
  publish it: `games[]` with `name`, `usercount` (a number or a string), `game_ids[]` and `groups[]`. PPSSPP reads both
  (`UI/AdhocServerScreen.cpp`); the reader here is project-authored.
- **Which game.** By disc ID. The XML form gives a title, or the disc ID where the server has no title. A small
  table (`s_title_groups`) holds the discs and titles of a game where they are certain, and joins its regions. Any
  other game counts for the total only.
- **Nakagawa's players.** While it passes over the players' names, the reader counts those that carry
  [Nakagawa's mark](#nakagawas-mark-on-the-name). The library page adds that count from 10 on ("160 playing online now ·
  12 on Nakagawa"). It is a lower bound: a status file names only players in a room, and a server can change a name.
- **What is said.** Only a count above zero. When nobody plays, the game is not in the table or the server gives no
  answer, the page has no line about it.
- **Consent.** The current card names the status HTTPS host when it differs from the game server. Counts are
  fetched only after **TURN ON** on that card (version 4 of `online_play_consent_card`).

### Nakagawa's mark on the name

Online play ends the name it sends to the server with two spaces
([#5842](https://github.com/Jstar269/nakagawa-recomp/issues/5842), maintainer decision of 2026-12-23), so that
Nakagawa's players can be counted in the servers' public status lists. The mark is the same for every player: it
holds no ID and says only that the program is Nakagawa.

- **Where it is.** The relay client adds it as it makes the login packet, and takes it off the names of the players
  the server reports. The game, the settings and the saves keep the plain name. Local play never sends it.
- **Limits.** A name with its mark has at most 32 bytes, the longest nickname the player takes, so a longer name goes
  without. Such a name of 31 or 32 bytes that itself ends in two spaces reads as marked, so another Nakagawa shows it
  without them. `nk_relay_name_has_mark` says whether a name from a status list carries it; the name has to come
  decoded and untrimmed. Another program's name that ends in two spaces counts too, and a status list names only
  players who are in a group.
- **What the servers do with a name**, read in their public source. PPSSPP's server (`Core/HLE/proAdhocServer.cpp` at
  `3bc60270`, GPL-2.0-or-later) and aemu's (`pspnet_adhocctl_server` at `b658b84a`, GPL-3.0-or-later) keep the whole
  field, send it on in CONNECT, and write the text up to its first zero byte to `status.xml`, escaping only XML
  characters. aemu_postoffice (`adhocctl/server_cpp` and `server_cpp` at `02abf18f` and `d7450eea`, GPL-3.0-only)
  keeps the text up to the first zero byte for CONNECT and `data.json`, and refuses a name of 128 bytes. None trims a
  name. The newer aemu_postoffice can replace a name that its operator's word list matches with `****`, which drops
  the mark.
- **What other players see.** PPSSPP and the aemu plugin hand a game the name as the server sent it, so the two
  spaces are in it. Both find a player by the exact name (`sceNetAdhocctlGetAddrByName`), so a game that sends its own
  nickname in its messages and looks that up would not find a marked player from there. Nakagawa takes the mark off
  only in a game started by a player and built with a runtime that have it (`SR_ADHOC_NAME_MARK=1`). A package built
  before that keeps the spaces, as PPSSPP does.
- **Not verified:** a login to a real server, the status list it then shows, and a match with PPSSPP or a PSP. What a
  host really runs can differ from its public source.

### Invite links (Experimental)

Select your game. In **Settings > Online and developer**, choose **Copy invite link** beside Local play
when you host, or open **Online play** and choose **Copy invite link**. You can also copy from the
menu while in a room. Before you copy, you can see the nickname the link will share. The default
name stays out of the link. A home link shares the host's address. Send it only to someone on that network.

Open the link or choose **Paste invite link** on the Online play page. Check the game from your library,
the exact server or home address and the name the link gives. Anyone can write that name. A warning marks
servers outside the built-in list. **Not now** has focus. **Play once** on the consent card starts the
original game with that address for one start. Your settings stay as they were. Pick the room in the game's
own menu. If the game has given a room name, the card shows it. A link cannot join a room for you.

A version 1 link carries the disc ID, the same build ID described below, one server or home address,
room text and the sender's nickname. It carries no game files or console ID. A missing game, different
build, running game or **Go offline** blocks the start. Opening a link never gets a game or turns on a service.
[Save sync](SETUP.md#save-sync-experimental) runs after **Play once**, and the build and the network choice are checked
once more after it, right before the game starts.
Only one question can be open. Other links are dropped. If the link opened Nakagawa, normal startup
resumes after either answer, including any update check you turned on.

The Windows installer registers `nakagawa://` and removes the entry on uninstall. With the Windows ZIP,
use **Open invite links with this copy** or **Stop opening invite links** on the Online play page.
Linux uses the installed application entry and Android uses the launcher. The command is
`nakagawa_player --invite "<link>"`. A second start hands one link to the same user's launcher through
shared memory. It opens no listening port.

### Same game in a room

Online play and Local play share one rule ([#4952](https://github.com/Jstar269/nakagawa-recomp/issues/4952)):
**Nakagawa players see each other in a room only when their games have the same build. A player without a room tag (a
PSP, PPSSPP, another recompilation project that speaks the protocol, an older Nakagawa, or one who has not agreed to
send it) sees and is seen by everybody.** 60 FPS game logic and cheats are no part of the rule: a game with either
never goes online ([only the original game does](#online-play)), so no login has anything to say about them.

The switch **Play with PSP and PPSSPP players** (Settings > Online and developer, `multiplayer_cross_play` in
`settings.json`, on by default and on for a file without the key) is for the second sentence. Off, a game sees only
players with its own build. It is a choice of whom to play with: it is compared on the device, never sent, and contacts
nothing. It counts from the next game started (`SR_ADHOC_CROSS_PLAY`), and the page says so while a game runs. A game
built before the switch existed would ignore it, so with the switch off and Online play or Local play on, such a game
does not start and says why (`src/core/nk_launch.c`).

It is a courtesy between honest players and no protection: a changed program can send any tag, and one that sends none
is taken for a PSP. An older Nakagawa sends none either. v0.1.0 never goes online with 60 FPS game logic or cheats, but
v0.0.4 and before do, and nobody can tell: with the switch on, such a player is let in.

- **The room tag** is 12 bytes at the end of LOGIN's 128-byte nickname field, after the name's zero byte
  (`src/core/nk_adhoc_relay.h`): the mark `NKRT` and 8 bytes of a SHA-256 of the package's recorded build identity
  (`SR_ADHOC_BUILD`: which Nakagawa source built the game, not which device). It is the same for everyone whose game was
  built by one version; somebody who builds Nakagawa from changed source has a value of their own. The packet keeps its
  size, and a program that does not know the tag reads the name as before. A nickname over 115 bytes is cut to make
  room; one with [Nakagawa's mark](#nakagawas-mark-on-the-name) has at most 32. The server gets the tag at the login,
  before any room, and hands it to everybody in the room.
  - It is sent only once the player has chosen **TURN ON** on a card that names it (`SR_ADHOC_ROOM_TAG=1`), and only
    from a game whose build is known, which a game run outside a package's is not.
  - A tag comes from a stranger. Its place and mark are checked, it is only compared, and nothing of it is shown,
    logged, or used as a path or a format.
- **No match means invisible.** The relay client compares its own tag with every player the lobby names. One that does
  not match never reaches the game: it is in no peer list, its coming and going are not told, nothing is sent to it, and
  nothing it sends arrives. Data from a player the lobby has not named yet is dropped too. A stream that a game opens to
  a player the lobby has not named yet can go out; a hidden Nakagawa player refuses it.
  - The member list of a game's own matching room keeps to it too. A host's answer to a join, and its notice of a
    new member, are taken only for players the lobby lists for this game, and never for more members than the game
    made the room for or for an address that is no console's. A join whose answer names too many ends for the game
    as one nobody answered, and the log names it. This is the project's own rule; PPSSPP takes such a list as it is,
    and what a PSP does with one is not measured.
  - The room goes on whoever comes, and two groups that don't match can use the same room name side by side. Nobody
    leaves a room over a mismatch.
  - The later player reads why. The lobby names every member to a joiner before it sends the room's BSSID, so a
    player named before it was there first. The message "Some players are hidden" gives the reason, once for each
    reason in an ad hoc session. The players already in the room see no message.
  - A PSP, PPSSPP or older Nakagawa cannot hide anybody. On a server, a Nakagawa player who has the switch off stays in
    its list and never answers.
  - The switch is each player's own. With a PSP in the room, a player with it off sees one player fewer than a
    matching player with it on.
- **Changes and reconnects.** The switch is fixed when a game starts, and the tag is sent with each login. A player who
  drops out and comes back joins again, and is then the later one.
- **Which servers pass the tag on.** Read from their public source on 2026-12-24; no server was contacted.
  - PPSSPP's server (`Core/HLE/proAdhocServer.cpp` at `3bc60270` and v1.20.3, GPL-2.0-or-later) and the original aemu
    server (`pspnet_adhocctl_server/user.c` of [Kethen/aemu](https://github.com/Kethen/aemu) at `f6bc457e`, PRO ONLINE,
    GPL-3.0-or-later) copy the whole field.
  - **aemu_postoffice's own lobby cuts it at the zero byte** (`adhocctl/server_cpp/client.cpp` of
    [Kethen/aemu_postoffice](https://github.com/Kethen/aemu_postoffice) at `02abf18f`, `5605688f` and `d7450eea`,
    GPL-3.0-only). Behind it every Nakagawa player looks like a PSP: all play together whatever their build, and a game
    with the switch off sees nobody, not even a game like itself.
  - Which of these programs `socom.cc`, the ArenaAnywhere relays or any other listed server runs is not known. No
    public source of an ArenaAnywhere lobby was found.
- **An answer to an older card.** The Online play card names the build ID since its version 3 (`online_play_consent_card`
  in `settings.json`), the Local play card since its version 2 (`local_play_consent_card`; v0.1.0 and before wrote none).
  A player who turned either on with v0.1.0 keeps it on: the login stays v0.1.0's, without the tag, and the player meets
  whom a player of v0.1.0 meets. The [Update check](#update-check) section explains when the
  Online play card opens and what its answers do. For Local play the next visit to Online and
  developer opens the new card once. An answer
  to an Online play card from before version 2 does not count, as in v0.1.0: Online play reads as off.

### Local play

Status: Experimental, opt-in ([#4085](https://github.com/Jstar269/nakagawa-recomp/issues/4085)), off by default
(`local_play: false` in `settings.json`). Devices on one home network play ad hoc games together with no internet
server: one device hosts the room and the others join it by its address. The host speaks the protocol the relay
client already speaks, so the same client serves Local play and Online play.

- **Consent.** Its own switch (Settings > Online and developer, under Online play) opens its own card, the only
  way to turn it on. The card names the exact role and address (`local_play_address`: `a.b.c.d/nn` to host on this
  device's address and subnet, `a.b.c.d` to join); Local play is on only while `local_play_consent` names that
  address. **Host here** offers this device's private
  or link-local IPv4 addresses one at a time; **Join another device** opens the address editor. Turning Local play on turns Online play off, and the other way round:
  both cards say so, Online play's while Local play is on. When this device no longer has
  the address it hosts at (another network, or a new address from the router), the switch's row and each game's page
  say so before a game starts; turning Local play off and on again offers the new one.
- **Finding rooms.** On the Local play card, **Find rooms** sends `NKQ1` once a second for ten seconds
  to the IPv4 broadcast address of the network shown by **Host here** (the first home network if joining).
  While hosting, open **Room details** under Local play and choose **Show room** to answer. Leave the card
  to stop. Neither button grants permission for a later visit. Android 17 asks for Nearby devices here too.
  Anyone on that network can read or fake these messages. Check the address before choosing **TURN ON**.
  Picking a result uses the same checks as typing. If the network blocks broadcast, type the address.
  The launcher uses UDP from port 27315 to 27314 and replies in reverse, with no gateway and a TTL of one.
  A reply is 76 bytes. It carries `NKR1`, the sender's address, port 27312, the launch nickname and game
  title (up to 32 UTF-8 bytes each). The card reads at most 16 packets a second and lists up to eight hosts.
- **The host** (`src/core/nk_adhoc_lan_host.c`; its lobby adapted from PPSSPP's `proAdhocServer.cpp` at
  `3bc60270`, `derived-translated`; its data relay written from the wire format the project's own client
  implements) runs inside the hosting game, from the game's ad hoc start (`sceNetAdhocctlInit`) to its end
  (`sceNetAdhocctlTerm`, the end of the run, or Local play turned off), on the address the card named and the ports
  `27312` and `27313`. `sceNetAdhocTerm` alone closes only the game's own sockets: the console is still in its group,
  so the room stays. Turning Local play off reaches a running game through a file the launcher writes; if that file
  can't be written, the launcher says that the running game keeps its room until it closes.
  When the room opens and when it closes, the runtime writes `BOOT_EVENT phase=local_play_room state=open` or
  `state=closed`, and the game's title page says "this device hosts the room" only between the two
  ([#4747](https://github.com/Jstar269/Nakagawa-Recomp/issues/4747)).
  It binds that address only and accepts only loopback and private or link-local peers in that address's subnet.
  Every byte from a socket is hostile: a state machine per connection, bounded packet sizes, peers (16 players),
  connections, queued bytes and rates, handshake, idle and slow-reader timeouts, and no path from a packet to a
  file, a host call, guest memory or an outbound connection.
- **The menu.** In the room the game goes on behind the pause menu, as in [Online play](#online-play), the hosting
  game too. The next paragraph is about what still pauses a game.
- **The same game for everyone.** [The rule of a room](#same-game-in-a-room) and its switch hold here too. The host
  passes the room tag on with the nickname, as a server does, and also keeps players who don't match apart itself:
  the members hear nothing of such a joiner, not even on a PSP, and no data passes between them. It does not know who
  turned the switch off; that player's own client does the hiding.
- **One room at a time.** The host passes datagrams and new streams only between players who are in the same room at
  that moment. A player who has left a room, or is in another, neither reaches its members nor is reached by them,
  whatever program it runs. What it sent before the host read its leave still goes out, a stream that is open stays
  open, and two players who are in no room pass data as before.
- **Pauses.** The host is pumped with the game's own ad hoc threads, and its clock advances at most 250 ms a pump,
  so while the hosting game is paused the room waits and nobody in it is timed out for it. What the others send
  meanwhile is read when it resumes, at most so much each second, and is not counted as a flood. A joining player
  whose game is paused keeps its place, as in [Online play](#online-play).
  The host keeps its two ports open during a pause, and on Android while the game is in the background, but it
  answers nothing until the hosting game goes on. A device that connects meanwhile is not turned away. Its game's
  request for the room gets no answer and ends after five seconds of that game's time with the error of a request
  nobody answered (`ADHOCCTL_EVENT_ERROR`, timeout), as with any silent server, and the game can ask again. A
  request that still waits when the hosting game goes on is answered then. One that was given up is withdrawn in
  order, so its late answer changes nothing and the next request finds the room. The host says nothing of its pause:
  the lobby protocol has no packet for it. If Android ends the game in the background, the room ends with it.
- **Unencrypted.** The traffic is plain TCP: devices on the network can read it, and any program that speaks this
  protocol can join the room. The card says so.
- **Rates.** What is over a connection's per-second limits, such as the data that piled up during a pause, waits for
  the next second. Only a connection over them for a minute is closed. A player who logs out, or closes a socket and
  opens it again, leaves within that second, so what is still over the limit then is lost.
- **Many sockets at once.** A player may hold 40 data connections, one for each ad hoc socket of its game. A
  connection is its player's as soon as the host has read its opening packet, so a game that opens all its sockets
  in one frame, or while the hosting game stood still, gets every one of them. Connections that are nobody's (no
  opening packet yet, or one for a MAC nobody at that address is logged in with) stay limited to eight for an address.
- **Ends** ([#5894](https://github.com/Jstar269/nakagawa-recomp/issues/5894)). What a game sent just before it closed
  a socket, left the room or ended still goes out: a connection is sent what waits for it, its sending side is shut
  down, and what still comes is read and dropped until the other end closes, for two seconds at most. A player whose
  game ends stays in the room until its data connections have ended, half a second at most; a login that brings the
  same player back waits for that. When hosting stops, all connections share one limit of a quarter of a second: PTP
  streams that still move are relayed for the first 200 ms of it, and the rest is for the ends. An open PTP stream
  that brings nothing for 50 ms counts as finished, so a block that takes longer than that to reach the host is lost;
  without an open stream the host relays for 5 ms. Both times are choices, not measured on a Wi-Fi network. The hosting
  game's own sockets have a quarter of a second of their own before that.
- **A connect before the listener** ([#5895](https://github.com/Jstar269/nakagawa-recomp/issues/5895)). A PTP connect
  waits up to 300 ms on the host for the other game to listen, at most eight for each player, and is refused after
  that. The 300 ms are a choice: how long a PSP tries has not been measured.
- **Two players with one console ID** ([#5896](https://github.com/Jstar269/nakagawa-recomp/issues/5896)). A copied
  portable folder has the same made-up MAC address. The host refuses the second player, and a message over that
  player's game names the way to **New console ID**. The lobby has no packet for a refusal, so the host sends its reason
  as a chat message before it closes the connection. PPSSPP shows the text; an older Nakagawa reads past it.
- **Launch.** The launcher exports `SR_LOCAL_PLAY_HOST` (`a.b.c.d/nn`) beside `SR_ADHOC_ENABLED=1` and
  `SR_ADHOC_SERVER` (that address), empty unless this launch hosts; the runtime hosts only when the two name the
  same address. `SR_ADHOC_BUILD` is the package's build as 16 hex digits, or `unknown`, as for Online play. `network_mode` stays `"offline"`.
- **Android 17.** For an app that targets Android 17, as the Android app does, Android blocks connections to the
  home network until the player allows Nearby devices. **TURN ON** asks for it, with one sentence why; refused,
  Local play stays on and its row says it can't connect until Nearby devices is allowed
  ([Permissions](ANDROID_DEVELOPMENT.md#permissions-5103), [#5103](https://github.com/Jstar269/nakagawa-recomp/issues/5103)).

## Check online features

Built, Experimental ([#4759](https://github.com/Jstar269/nakagawa-recomp/issues/4759)): the last row of Settings >
Online and developer opens a page with one line per feature. Nothing is sent until **CHECK NOW**. It then checks
only the features that are on, each with the host it already uses, and drops every answer: it writes no file,
changes no setting and does not touch what the feature's own page shows. A feature that is off says **Off** and is
not contacted. The code is in `src/player/main.c` (`player_online_check_start`).

| Line | On when | What is sent |
| --- | --- | --- |
| Online play | Online play is on for the chosen server | One TCP connection to the server's lobby port, then one to its data port, each closed again. No login and no other byte (`nk_relay_probe`); the server sees this network's address, as the Online play card says. |
| Cover art | **Download cover art** is on | The start of one cover that is the same for everyone (Patapon), so the request names no game of yours. |
| Cheat database | **Cheats** is on and the installed database came with **DOWNLOAD** (`cheat_db_downloaded` in the settings); without one, or with a file of your own, it says **Off (download the database first)** and nothing is sent | The list of sources, then the start of the file it names first. The rest is not downloaded. |
| Achievements | **Achievements** is on and a sign-in is stored; without one it says **Not signed in** and nothing is sent | RetroAchievements' look-up of a game by its hash, with a hash of 32 zeros. No name and no token, so it does not check the sign-in itself. |
| News | **Show news** is on | The news request of About. |
| Update check | **Check at start** is on, or Online play is on and its card's **TURN ON** allowed the [check at a game's start](#update-check) (`online_play_update_check`) | The request of **CHECK FOR UPDATES**. |

Each feature has 20 seconds. **CANCEL**, leaving the page and closing Nakagawa end the check without waiting for a
request. A failure is one sentence that says what to do, with its code small under it. While
[**Go offline**](#go-offline) is on, the page says so, **CHECK NOW** is off and each feature that is on reads
**Offline**. Discord status and Local play are not on the page: neither uses a server on the internet.

### Offline timing test

Run `hle_thread_selftest.exe --adhoc-timing` for [#3681](https://github.com/Jstar269/nakagawa-recomp/issues/3681).
Two players share one guest clock on loopnet. A four-player run checks every pair without faults.
After a clean join and ping, each sends an 8-byte state per peer per tick (30 Hz) and echoes received
states for 42 seconds. Each cell is the first tested setting that triggered the column on either side.
A dash means none. Loss and jitter use fixed seeds and can give different results at higher settings.

| Setting | Matching | Gone | Buffer | >1 | >3 | >10 | >30 |
| --- | --- | --- | --- | --- | --- | --- | --- |
| Delay (ticks) | 616 | 300 | - | 2 | 4 | 11 | 31 |
| Jitter (ticks) | 1200 | - | 7 | 2 | 4 | 15 | 120 |
| Loss (%) | 30 | 99 | - | 1 | 20 | 75 | 90 |
| Slowdown | 4 | 301 | 8 | 3 | 5 | 10 | 20 |

Delay is one way. Jitter adds zero to the listed ticks per packet. At slowdown N one player sends and
reads every N ticks and spaces its pings N times farther apart. At 4 the fast player alone dropped the
slow one. With normal pings at the same slowdown neither did. The lobby still listed the peer in every run.

**Library rules.** In `src/rt/hle_network.c`, `h_NetAdhocMatchingCreate` and `matching_thread_body`
give a 30.5 s guest timeout (10 s keepalive times three plus 0.5 s, with a 5 s discovery hello).
Expiry precedes reading queued pings. The timeout less one keepalive is 20.5 s, or 615 ticks. Where a ping
falls within a tick can move the crossing by one tick, so the test takes 613 and 616.
Buffer counts drops by `adhoc_pdp_queue_datagram` beyond the requested 64 bytes. Loopnet lost none.

**Test rules.** Gone means 300 ticks without receiving state. The last four columns use the greatest
age in ticks of the newest state seen, starting with a shared state at tick zero. These are synthetic
results. They do not measure a game, hardware, a TCP relay or the LAN host's separate lobby idle timer.

## Testing online features

- The scripted player tests in `tests/native/test_player_ui.py` serve synthetic answers on
  `127.0.0.1` for covers, the server picker, cheats and achievements. Only the test build accepts
  `NK_UI_TEST_HTTP_PORT`. The tests use plain HTTP on loopback and the player's host checks.
  With `NK_UI_TEST_NATIVE_HTTP` set too, WinHTTP sends the sign-in and badge requests.
  On Linux, libcurl sends the badge request. The test client still sends the sign-in because
  the Linux transport only supports GET. Plain HTTP leaves TLS certificate checks untested.
  A failed refresh keeps the previous list, cover or database.
- When present, Content-Type must match the download. Server lists and achievements replies use
  JSON, covers and badges use PNG, and raw GitHub cheat files use plain text or binary. The source
  list also accepts JSON. The readers still check the body when the header is missing.
- **The default test suite and hosted CI stay offline.** The update check's tests answer from an in-process fake
  transport, with a recorded GitHub release list and synthetic ones signed by TEST-ONLY keys
  (`tests/native/test_update_check.c`); the cover-art, Steam artwork, server-list and RetroAchievements tests also use fake
  transports or a fake server in the test's own process. The news tests use a loopback HTTP server
  (`tests/native/test_news.c`) and a file-backed UI transport (`tests/native/test_player_ui.py`).
  Settings migration and card layout are covered by `tests/native/test_player_state.c` and
  `tests/native/test_player_screens.c`. Ad hoc play is tested on the in-process medium
  (`adhoc-net-selftest`) and against a relay server on `127.0.0.1` (`relay-client-selftest` and the real-TCP cases
  of `hle-thread-selftest`), never the internet. Local play's host is tested on `127.0.0.1` with the real relay
  client and hostile peers (`lan-host-selftest`), including discovery on two loopback sockets.
  In `hle_thread_selftest.exe --local-play-two-process`, one runtime creates the group and serves it on
  loopback. The other scans and joins the result. They check matching, PDP in both directions, a PTP stream
  and teardown through guest calls. This covers the proposed PSPSDK sequence without compiling a PSPSDK
  program. Peer behaviour is PPSSPP-derived. The test measures neither a PSP nor a real game on two devices.
- **The real services are checked by hand.** Before a release the maintainer runs
  `python tools/check_online_services.py`. It prints `PASS` or `FAIL` with the reason for each feature, asks the hosts
  the features use, and also checks what [the page](#check-online-features) can't: that the player's reader accepts
  the whole cheat database on offer, that a known disc ID leads to a cover, and that the server list parses. It
  needs a C compiler, because it reads the answers with the player's own code, and it removes what it downloads.
  Without a connection every line is a `FAIL`; a repository with no full release yet is not one. It is not a test: no
  workflow, Makefile or test runs it against the services, it has no schedule, and it refuses to start in a CI job.
  It does not check a release's signatures, a RetroAchievements sign-in or a game played online.

On 2026-12-28 two manual runs, one on Linux and one on Windows, passed between them online play (`socom.cc` on both
ports), the server list (24 servers), the cheat database (2,677 games and 86,487 cheats), achievements, news (one item) and
the update check (v0.1.0). Cover art did not pass: `thumbnails.libretro.com` answered 404 for every folder and its start page
was empty, so nothing could be found there that day. A cover that isn't found is looked for again at the next refresh. Check
cover art again before release.

## Policy and code changes this needs

1. The player is offline by default. Each documented feature has its own opt-in under section 5 of
   `AGENTS.md`. In-player reports will need their own consent and data boundaries before they ship.
2. `network_mode` in `settings.json` only accepts `"offline"`. The opt-ins use separate keys, such as
   `online_news` for Show news and `check_updates_at_start` for the startup update check.
3. Network use in `docs/SETUP.md` and the egress allowlist test (`tools/test_prereq_fetcher.py`) record each
   opt-in feature's hosts and connection rules.
4. Tests use fake transports and servers in the test's own process, with recorded and synthetic answers.

## Maintainer tasks

- If in-player reports are built, DNS and hosting for the proposed `nakagawa.jaycast.net` endpoint and a privacy page.
- Generating and keeping the two update-signing keys offline and signing each release's checksum file with
  both; committing their public keys as `assets/update_signing_key.pub` and `assets/update_signing_key_pq.pub`
  ([`RELEASE_SIGNING.md`](RELEASE_SIGNING.md)).

## Implementation order

1. Settings fields and the developer log panel (no network). **Built.**
   - Developer mode can be set in Settings > Online and developer (#4259).
   - The developer log (F12, or Select + R on a controller, with developer mode on) holds the player's errors,
     launches, setting changes, a stopped run's named boundary and, when a game exits on its own, its exit code and
     the first 48 lines of its output (the runtime's log lines and boot events), redacted as they are added. COPY puts it on the clipboard; SAVE writes `developer-log.txt` in
     the logs folder. Tests: `tests/native/test_player_state.c` (redaction, the ring, the panel) and
     `tests/native/test_player_ui.py`.
2. A small HTTPS client behind a host allowlist. **Built** on Windows: the WinHTTP transport the build-tool download
   uses (`src/player/package_builder.c`) takes each caller's own allowed hosts and serves the update check, cover
   art, Steam artwork, RetroAchievements, the Online play server list, the cheat database and news. Their tests use fake transports or a fake server.
   **Built** on Linux (Experimental, #5102): the same file reaches the system's libcurl, loaded at run time, through
   the same redirect rule and host lists; it sends GET only, so it serves the update check and download, cover art,
   the Online play server list, the cheat database and news, and RetroAchievements stays on Windows. Its tests give
   it a libcurl of their own and send nothing. **Built** on Android (Experimental, #5102): `HttpsURLConnection`
   behind JNI (`HttpsGet.java`), plugged into the same rule (`package_http_open_following`), GET only as on Linux.
   Not built: macOS, where the player has no HTTPS transport.
3. Update check. **Built** as its own opt-in feature on GitHub's Releases API, with a SHA-256 check of the
   download ([Update check](#update-check)); tests: `tests/native/test_update_check.c` and
   `tests/native/test_player_ui.py`, on recorded and synthetic answers, never the internet.
   - **Built:** signature verification before any SHA-256 is trusted. Each release's checksum file is signed
     offline with stock `minisign` ([`RELEASE_SIGNING.md`](RELEASE_SIGNING.md)); the player checks the
     `.minisig` with `nk_minisign_verify` (`src/core/nk_sig.h`: minisign's prehashed `ED` and legacy `Ed`
     forms, the key ID and the trusted comment's global signature), on `nk_ed25519_verify` and the vendored
     Monocypher 4.0.3 Ed25519 and BLAKE2b code (`third_party/monocypher/`). The public key is read at build
     time from `assets/update_signing_key.pub`, in the repository since v0.1.0; a build without it carries no key
     and offers only the release page. Tests: `ed25519-verify-selftest` (the RFC 8032 vectors and real minisign
     output, TEST-ONLY key) and the update tests above (TEST-ONLY keys derived at run time).
   - **Built (#3949):** a second, post-quantum signature that must also hold. The checksum file is signed a
     second time with an SLH-DSA-SHA2-128s key (FIPS 205) by minisign 2.0.0; the player checks the
     `.minisig2` with `nk_minisign2_verify` (`src/core/nk_sig.h`), a verify-only SLH-DSA implementation on the
     project's SHA-256, against `assets/update_signing_key_pq.pub`. The build needs both public key files or
     neither. Tests: `ed25519-verify-selftest` also runs NIST's ACVP SLH-DSA-SHA2-128s known answers and
     minisign 2 format files made with a TEST-ONLY key.
4. News card in About. **Built** as its own opt-in ([News](#news)).
5. Reports, browser hand-off first (**built**: [Reports](#reports), the links in `src/player/player_state.c`), then
   the endpoint.
6. Online play: ad-hoc relay first (**built**: [Online play](#online-play), `src/core/nk_adhoc_relay_client.c`),
   then per-title infrastructure revivals.
