# A graphics driver the player adds (Android, Experimental)

Status: first working piece ([#6474](https://github.com/Jstar269/nakagawa-recomp/issues/6474)). The file checks, the
choice and the way back run in tests on a PC. Loading ran against the linkers and `libvulkan.so` of Android 11 and 17
under processor emulation, with stand-in drivers. **No real driver and no real device has been tried**; the
[device test](#test-on-an-adreno-device) is still to do.

On a device with an Adreno graphics chip, a player can add a graphics driver, such as Mesa Turnip, and games use it
instead of the one built into the device. The app ships no driver and downloads none.

## Design

**Adding.** Only the player's own action adds a driver: **Add a driver file** on the **Graphics driver** page, then
Android's file picker. Hold the app icon and choose **Graphics driver**, or open the page from Android's settings for
the app. It is a page of its own (`GpuDriverActivity`), so the player's pages can link to it later with one intent. The
page says plainly that a driver is program code that runs inside the app and can read, change or delete games and saves. It
ignores a press while another app covers it.

**The file.** The usual package: a ZIP with `meta.json` and one or more `.so` files beside it. `GpuDrivers` copies it
into the app's private folder and refuses it whole, before anything in it can be used, unless all of this holds:

| Check | Limit |
| --- | --- |
| Size | ZIP up to 64 MiB, 64 files, 256 MiB unpacked, counted as it is written |
| Kind | a sound ZIP; the check sums of `meta.json` and of each library it unpacks are right; no name twice; no name with `..`, `\`, `:`, a control character or a leading `/` |
| `meta.json` | up to 64 KiB of strict JSON, `schemaVersion` 1, a `name` that is not empty, `minApi`, and a `libraryName` that is in the ZIP |
| Android | `minApi` is not above the device's |
| Processor | every library is 64-bit ARM ELF |
| Library | its parts lie inside the file, none is both writable and code, and its alignment covers the device's page size (16 KB on some) |
| Driver | the main library gives `HMI`, the one name Android's Vulkan library asks a driver for |

These checks find wrong and broken files. They cannot tell a good driver from a harmful one.

**Where it is kept.** `gpu-driver/` in the app's private files, outside the `Nakagawa` data folder: `driver/` with the
libraries (read-only) and a record, and three marks: `use`, `trying` and `failed`. One added driver at a time; a new one
replaces it. A missing file always means the built-in driver. While a file is added, `incoming/` holds it and `previous/`
the driver from before. If that is interrupted, one whole driver is left, the old or the new. The page clears the rest the
next time it opens, and **Remove the added driver** clears it too.

**Off by default.** Adding a driver does not turn it on. The choice, **Built-in** or the added one, is for all games. A
game in Authentic always uses the built-in driver, whatever the choice. With the built-in driver the app loads none of
the new libraries.

**Loading.** An app cannot open Android's Vulkan library with another driver: the linker keeps the app's libraries and the
system's in separate namespaces, and a driver needs system libraries that an app may not open. So:

1. `GpuDriverStart` runs in the game's process before SDL or the game's library is loaded.
2. `libnk_gpu_driver.so` opens a second, private copy of Android's `libvulkan.so` in a namespace of its own, where a hook
   answers its request for a driver with the added one ([the loader](../third_party/adrenotools/PROVENANCE.md)). It then
   creates a Vulkan instance and requires a graphics device with Vulkan 1.1.
3. Only then `libnk_gpu_vulkan.so` is loaded. Its library name inside the file (`DT_SONAME`) is `libvulkan.so`. Android's
   linker first looks for a needed library among those the app has loaded, by that name, so SDL and the game's library get
   this one. It sends each call on to the private copy. Packages built before this existed need no new build.

The code is for 64-bit ARM only. It relies on two things Android does not promise: how `dlopen` reaches the linker, and the
order in which the linker looks. Both were read in the Android 10, 11 and 14 to 17 sources. If the first changes, the driver
does not load and the game uses the built-in one.

**The way back.** `trying` is written to storage before the driver is loaded, and deleted once the game has shown 60
pictures.

| What happens | Result |
| --- | --- |
| The driver does not load or lists no device | this same start goes on with the built-in driver and says so |
| `trying` can't be written, as with full storage | the driver is not loaded: this start uses the built-in driver and says so, and so does the page; the choice stays |
| The process or the device crashes, or the player ends a black screen, before 60 pictures | the next start uses the built-in driver and says so |
| The game crashes or draws wrong later | no automatic way back: the player chooses **Built-in** |

After a driver that did not load, and after a crash, the choice is **Built-in** until the player turns the added driver on
again. Ending a game in its first second counts as a failed start too.

## Test on an Adreno device

**You need:** the device, its charger, a debug build of this app, your own *Hot Shots Tennis: Get a Grip* (UCUS98701)
already playing on it, and a driver ZIP that you choose. For the Adreno 722 of a Retroid Pocket Duo, Mesa knows the chip
from 26.3.0. Two later fixes for it, one against stale picture tiles, were only in Mesa's development branch on
2 January 2027, so use a build made after 22 December 2026.

Record the device, Android version, app commit, and the driver file's name, version and SHA-256. Keep the display rate,
brightness, fan and power mode the same throughout. In the game's **Play mode** choose **Enhanced** for both drivers,
because Authentic never uses the added one.

```bash
adb logcat -c
adb shell am start -n io.github.jstar269.nakagawa/.GpuDriverActivity
adb shell run-as io.github.jstar269.nakagawa touch files/Nakagawa/perf-counters
adb logcat -v time -s nakagawa nakagawa-title SDL
```

**1. It loads.** Note `sdl3vk: using <name>` with the built-in driver. Add the ZIP: the choice must still be
**Built-in**. Choose the added driver and start the game. Pass: `GPU_DRIVER_LOADED`, a different `sdl3vk: using` name, then
`GPU_DRIVER_STARTED pictures=60`. `adb logcat -d | grep "avc: denied"` must show nothing new for the app.

**2. The way back.** Each must say so on screen, and the start after it must be quiet.

- Add a ZIP whose driver does not know the chip, such as Turnip from Mesa 26.2 on an Adreno 722. Choose it and start a game.
  Pass: the game runs on the built-in driver in that same start.
- Choose the good driver, start the game, and end it with `adb shell am force-stop io.github.jstar269.nakagawa` before
  `GPU_DRIVER_STARTED`. Pass: the next start uses the built-in driver.
- Choose it again and set **Play mode** to **Authentic**. Pass: the built-in driver, with no message.

**3. Picture.** Take the same scenes with both drivers, at Render scale 1x and 4x, and compare each pair side by side
(`adb exec-out screencap -p > scene.png`; these files stay private):

- the opening movie,
- the title screen and the main menu,
- an exhibition match: the first serve, a rally up to the third point, and a replay.

List every difference: missing or flickering parts, wrong colors, stale tiles, seams, text edges. Repeat the rally once
after Home and a return, after the screen was off, and after a rotation.

**4. Speed.** Play the same rally three times for each driver and scale, in the order built-in, added, added, built-in
where time allows, and drop the first run of each: it builds the shaders. From the `PERF_PACING` lines take the medians of
`presents`, `present_ms`, `acquire_ms`, `fence_ms` and `queue_ms`, and the longest single call (`max_`). Keep the first runs'
longest picture as well, as the cost of building shaders.

**5. Heat, power and memory.** Ten minutes of rallies for each driver at the higher scale, unplugged, from the same battery
level and after the same rest. At the start and the end record `adb shell dumpsys battery` (level, temperature),
`adb shell dumpsys thermalservice` and the `Graphics` and `TOTAL PSS` lines of
`adb shell dumpsys meminfo io.github.jstar269.nakagawa:title`.

**What decides.** The added driver is worth offering on this chip if it fixes a picture fault or is at least 5% faster in
the medians, with no new picture fault and no crash in the ten minutes. Report a result that is neither as it is.

**Undo.** Choose **Built-in**, or **Remove the added driver** to delete the file too. If the page does not open, delete the
folder; then remove the counter file:

```bash
adb shell run-as io.github.jstar269.nakagawa rm -rf files/gpu-driver
adb shell run-as io.github.jstar269.nakagawa rm files/Nakagawa/perf-counters
```

Nothing outside the app's private files is changed. Saves and settings are the same with either driver.

## Not built yet

- a link from the player's own pages, and the choice for one game alone
- more than one added driver at a time
- a real driver on a real device (the test above)
