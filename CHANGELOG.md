# Changelog

## Unreleased

### Fixed
- **`std::format` in a Tactility app.** An app that formatted a number with a
  decimal point, or used `std::to_chars` on one, did not build: "functions
  the app calls are not exported by Tactility". Tactility's firmware exports
  only the whole-number half of it to apps, so the package now brings the
  rest. The text is the same as on every other device. The Deki Demo uses it
  and builds for the T-Deck Plus again.

## 0.60.0

### Added
- **`GetAtMost` on Tactility** (deki-http's size limit for `Get`): the
  download is stopped once its file is past the limit, and the file is
  measured again before it is read into memory, since a FAT card shows a
  file's size only once it is closed. Before, `Get` wrote any size to the
  card and then read all of it into RAM.

### Changed
- **Tactility pinned to 9b90538e5ba4** (main on 2026-12-05, still
  0.8.0-dev). Firmware for a device must be from this commit or later.
  - **https is checked, and TLS 1.3 works.** A download with no certificates
    of its own (the store's) is checked against Tactility's trusted root
    certificates; before, Tactility needed the app to give it one, so an
    https address such as `https://store.dekiengine.com` could not be
    reached. Tactility now offers TLS 1.3 beside 1.2, so a server that takes
    only TLS 1.3 is reachable.
  - **Every panel is sent rows through the staging band.** Tactility dropped
    `DISPLAY_CAPABILITY_PREFER_EXTERNAL_RAM`, which let a panel take the
    engine's rows straight from external RAM; that is now a setting of the
    device's firmware, which an app cannot read. The T-Deck never had it, so
    nothing changes there; a panel that had it (some AMOLED and e-paper
    boards) pays the small copy it skipped before.
- Code moved off C idioms, with no change in behaviour: `[[maybe_unused]]` in
  place of `(void)x`, `()` in place of `(void)` in parameter lists, named
  casts in place of C casts.

## 0.50.0

### Added
- **LoRa through Tactility's radio.** A new boot step, Tactility LoRa
  (`TactilityLoRaSetup`), gives deki-lora Tactility's LoRa radio, with the
  same settings as SX1262 LoRa: game code is the same as on Deki's own
  firmware. It shares the radio the way Tactility's mesh (Meshtastic or
  MeshCore) does, through the kernel's claim: while the mesh is on the game
  has none (`DekiLoRa::GetStatus()` is `Busy`, held by "mesh") and asks again
  each second; it never turns the mesh off. The radio goes back to Tactility
  when the game closes. Both platform boot scenes have the step; a project
  whose own `platforms/` boot scene came from an earlier version adds it
  there. It does nothing without deki-lora.
- **The app says what it is, for the Deki store.** Every build writes
  `deki-app.json` into the app's assets: its id, name, version, the system
  and chip it is built for, the smallest screen it is laid out for, and what
  a device must have for it, from the `deviceNeeds` of the packages it
  compiles. The store's upload page reads it, so a developer types none of
  it. A package need that is not lowercase letters, digits and `-` stops
  the build rather than being left out.

### Changed
- `minEngine` 0.50.0: uses what is new in engine 0.50.0, so an older editor keeps
  this package's previous version.
- **Sound goes through deki-audio's mixer.** The speaker is a mixer output:
  a thread of the game's own mixes and writes to Tactility's audio stream,
  as the SDK asks (never the main or LVGL thread), so many audios play at
  once, with streaming and per-target conversion. It plays at 22050 Hz.
- **The game's volume is Tactility's.** It starts at Tactility's level, and
  `DekiAudio::SetMasterVolume` (a volume slider in the game) moves Tactility's
  own volume, which Tactility keeps after the game closes. 0 mutes, since
  Tactility's 0% is quiet but not silent; turning it up unmutes.
  `initialVolume` is gone.
- **Tactility pinned to 6e4b989f76cf** (main on 2026-11-15, still
  0.8.0-dev). Firmware for a device must be from this commit or later: the
  development server and app install changed.
  - The SDK is laid out the way Tactility's `tt` lays it out
    (`sdk/<version>/platform-<platform>/TactilitySDK`) and apps build with the
    SDK's own `app.py`. TactilityTool is archived and no longer checked out;
    the app configuration comes from the SDK. Installed SDKs from the old pin
    are not used; install the TactilitySDK component again.
  - The simulator platform is `linux-x86_64` (was `posix-x86_64`), Tactility's
    new name for it. It is no longer patched: its screen comes from one of its
    device profiles, picked by the platform's size (320x240 is the T-Deck).
- **tt.py speaks the new development server**: TLS on port 6667 instead of
  HTTP on 6666. It makes this computer's certificate on first use (the
  `cryptography` package if installed, else the `openssl` command) and shares
  `~/.tactility` with Tactility's `tt`. The first install asks on the device's
  screen. The simulator installs through tt.py too.

### Fixed
- **Touch works with this Tactility.** Its touch screens are touch devices
  now (pointer is deprecated); the game looked only for a pointer and got
  none. Every keyboard is read too, so the T-Deck's trackball arrows work.
- **Deploy to the simulator works again.** The check that the simulator is
  ready sent a hello without a client name, which this Tactility's
  development server refuses, so every deploy stopped at "did not start
  answering on port 6667".

## 0.40.0

### Changed
- `minEngine` 0.40.0: built against engine 0.40.0. A build of this package
  from before does not load and is rebuilt.

### Fixed
- Erasing from a `std::map` or `std::set` links in a Tactility app. Tactility
  exports the tree's insert but not its erase, so an app that erased from one
  was refused at build; the package defines it (`TactilityTreeErase.h`).

## 0.30.1

### Fixed
- The simulator build of a project leaving out more than ten components
  configures: the sources it leaves out were joined into one regular
  expression, past CMake's limit of ten groups ("Too many parentheses").

## 0.30.0

### Changed
- `minEngine` 0.30.0: built against engine 0.30.0. A build of this package
  from before does not load and is rebuilt.

### Added
- **Sound**: `TactilityAudioSetup` plays deki-audio's output through
  Tactility's audio stream (the device's speaker, shared with the OS, which
  resamples and applies the system volume), with a sample rate and a starting
  volume. Both device boot scenes have it. The output goes back to the OS when
  the game ends. A project without deki-audio, or a device without a speaker,
  runs silently. Not yet heard on a device.
- **Install on a device**: the Build panel's Install puts a device app on a
  Tactility SD card over USB (Settings > USB, mass storage) or on a device
  over Wi-Fi (Settings > Development on), through `tools/tt.py`, plain
  Python 3 with nothing to install. A device build also writes
  `build/<platform>/export/`: the `.app`, `tt.py`, install scripts and a
  README, for installing without the editor.
- `std::thread`, `join`, `detach` and `std::this_thread::sleep_for` in an app,
  over the pthreads Tactility exports (8 KB stacks).

### Fixed
- A device build runs ESP-IDF on a machine whose PATH holds an entry with a
  stray quote (a Windows Kits installer leaves one). The build script's
  `set "PATH=...%PATH%"` ended at that quote, and export.bat stopped, saying
  git was missing. The script now sets PATH without the quotes and names the
  entry, as deki-esp32-integration does.

## 0.22.0

### Changed
- `minEngine` 0.22.0: built against engine 0.22.0. A build of this package
  from before does not load and is rebuilt.

## 0.21.0

### Changed
- `F:/` works as on a board: files the game writes under `F:/` go to
  `internal/` in the app's user data, read from there when the app's assets
  have no file of that name, and the assets are never written. Before, a game
  could not write under `F:/` at all on Tactility.
- **Scenes open from the SD card again.** The app gave every allocation to
  plain `malloc`, which puts anything under 16 KB in internal RAM, so a scene's
  objects and strings took the internal RAM Tactility needs for itself: the SD
  card driver could not get a DMA buffer, every file read failed, and a scene
  switch found no scene. `TactilityMemoryProvider` uses Tactility's own
  allocator: ordinary allocations prefer PSRAM, and only what the engine asks
  to keep internal (with DMA when asked) is internal.
- The temporary frame-timing log (`PROBE`, every 2 s) is gone.

### Fixed
- Apps that use the Tiled package load again: `strnlen`, unsigned 64-bit
  division (`__udivdi3`) and `std::list`'s node functions are defined for
  device apps (`TactilityLibc.c`, `TactilityLibcxx.cpp`); Tactility does not
  export them.

## 0.20.3

### Fixed
- The device SDK and app builds enter ESP-IDF from its own directory, so they
  work where `sh` is dash (Ubuntu, Debian). There, `export.sh` could not find
  ESP-IDF and the TactilitySDK build stopped at once.
- `nextafterf` is defined for device apps (`TactilityLibc.c`): Tactility does
  not export it, and deki-2d 0.20.1's cropped text calls it, so the device
  refused the app.

## 0.19.0

### Changed
- `minEngine` 0.19.0: built against engine 0.19.0, whose component metadata records the package each class is in. A build of this package from before does not load and is rebuilt.

### Added
- Japanese, Simplified Chinese and Korean: `editor/lang/ja.json`, `zh.json`
  and `ko.json` translate the names, tooltips and enum values this
  package's components show in the Inspector.
- The package's editor text goes through the editor's translation (`Tr`), so
  it shows in the editor's language. Needs the editor release that adds
  `Localization.h`; raise `minEngine` to it when releasing.

## 0.18.0

### Changed
- `minEngine` 0.18.0. Reflection ABI 21: the package must be rebuilt.
- The boot scenes are saved in the current scene format, as the editor writes
  them, so an adopted board matches its package copy.
- The Tactility board template uses `externalMemorySize` and keeps `mcuChip`
  in `frameworkOptions`, as the editor saves them.
- **Names follow the code style** (deki-engine/docs/codestyle): types, functions and enum values are PascalCase, constants kPascalCase, members m_PascalCase, locals and parameters camelCase. The code is formatted with clang-format 22.
- The functions the editor finds by name are PascalCase: DekiTactilityRegisterComponents, DekiTactilityGetAutoComponentCount, DekiTactilityEnsureRegistered and the rest. Built against engine ABI 21; a build of this package from before does not load and is rebuilt.

### Fixed
- A build picks up package source files added after it was first configured.

## 0.17.1

### Changed
- The app carries its assets in `assets/assets/` (`F:/assets/`), exported by
  the build itself; `--export` is no longer needed first. The engine loads
  them.
- The panel display reports the format the OS gives it; window mode reports
  RGB565. The build no longer defines a colour format.

### Fixed
- Presenting clamps to the panel, and a partial update from a buffer the panel
  reads directly goes row by row. The first could overflow the staging band;
  the second wrote into a band that did not exist.

## 0.17.0

Initial package. Runs a Deki game as an external Tactility app rather than as
firmware.

- `TactilityDisplay` — `IDisplay` over the raw panel driver, no LVGL. Band-staged
  `display_draw_bitmap()` because a panel may DMA from the caller's buffer
  unless it advertises `DISPLAY_CAPABILITY_PREFER_EXTERNAL_RAM`; the staging copy
  is skipped on panels that do. Handles byte-swapped RGB565 and RGB888.
- `TactilityInput` — `IDekiInput` over `pointer_*` and `keyboard_read_key()`.
  Touch transitions are synthesised, since Tactility reports current points
  rather than events. Keyboard codepoints map onto Deki's key ids; enter, escape
  and backspace already coincide because both sides use the C0 control codes.
- `TactilityFileSystem` — `IFileSystem` mapping `F:/` to the app's assets
  directory and `S:/` to its user data directory.
- `TactilityDisplaySetup`, `TactilityInputSetup` — boot components.
- Build backend (`editor/TactilityBuilder.cpp`, framework `tactility`),
  registered when a project has this package installed. It validates the
  platform (esp32s3/esp32p4, an `appId`) and generates the app project.
  Building fails with a reason: the generated project does not yet contain
  the game.
- Its toolchain installs through the Build panel or `--install-toolchain`:
  ESP-IDF 6.1 (the same pinned component and install path as
  deki-esp32-integration, so the two share one copy), and the TactilitySDK,
  which Tactility 0.8 does not publish yet. The SDK is BUILT: Tactility's
  sources at a pinned commit (`65ee2238764d`, CI-green, ESP-IDF 6.1) are
  checked out, compiled for the chip's generic board and packaged with
  Tactility's own release script. The same component checks out TactilityTool
  at a pinned commit (`ad2d8a79e21e`, the ESP-IDF 6.1 update) for
  `tactility.py` and its `CDN/sdkconfig.app.<chip>` files, so an app build
  never needs Tactility's CDN.
- `platforms/tactility_esp32s3/`: the platform template and its boot scene.
- `TactilityApp.cpp`: the app's `main()`, which Tactility calls on the app's
  own task. It installs the memory, filesystem and time providers
  (`TactilityTimeProvider`, over FreeRTOS ticks), loads the asset export from
  `F:/storage/`, runs `Deki::Main()`, and stops the engine's loop when the OS
  sends `APP_EVENT_CLOSE`. The app id comes from the platform's `appId`.
- **The simulator builds and runs end to end.** `platforms/tactility_simulator/`
  (`tactilityPlatform: posix-x86_64`, 640x480 RGB565) needs no ESP-IDF: its
  TactilitySDK is the simulator itself, built from the pinned sources and
  packaged with `release-sdk-posix.py`. The build compiles the engine,
  packages and game into the shared object the simulator loads, through the
  pinned `tactility.py`; the deploy step installs and runs it over the
  simulator's development service. Linux only (WSL works); the editor on
  Windows refuses the platform with that reason.
- An app is compiled with `-fno-gnu-unique`. GCC's unique symbols make glibc
  keep a library loaded forever, so a relaunch in the simulator ran on the
  previous launch's state and crashed.
- The backend checks `appId`, `appName` and `appVersion` against Tactility's
  own manifest rules, which otherwise refuse the app only at install. The
  app's name is the platform's `appName`, else the project's name.
- A deploy fails when `tactility.py` prints its failure mark: its exit code is
  0 for a refused install, and the device then answers `run` for an app it
  does not have.
- `TactilityDisplay` reports a draw the panel refuses (once, then a count);
  it ignored the result.
- **Window mode**: `TactilityDisplaySetup.mode` is `Panel` (take the whole
  display over and stop LVGL, as before; the default) or `Window`
  (`TactilityWindowDisplay`): the game runs in an app window from Tactility's
  window manager, with LVGL and the OS - status bar, launcher - still running,
  shown 1:1 at the platform's screen size in a canvas LVGL draws. Input then
  comes from LVGL events on that canvas, since LVGL owns the pointer and
  keyboard; LVGL reports a key only as it goes down, so it arrives as a press
  and an immediate release. Uses only functions Tactility exports to apps.
- The simulator platform runs in window mode at 320x240.
- In a window the game is placed where it would be on the bare panel,
  centred on the screen, with the OS's chrome drawn over it: a game the size
  of the screen fills it and the status bar hides its top rows.
- **The simulator is 320x240** (or whatever the platform says). Tactility
  fixes it at 640x480, so the SDK component applies one patch to the pinned
  sources: the size comes from `TACTILITY_SIMULATOR_RESOLUTION`. The patch is
  an exact match that refuses unrecognised sources, and the SDK records it,
  so one built before the patch shows as not installed.
- **Deploy installs, and only installs** ("Install"): the game appears in the
  OS's Apps menu under the project's name and is opened from there, instead
  of being started over whatever was on screen.
- Deploying to `localhost` starts the simulator at the platform's screen size,
  with its development service on, when none is running (log:
  `<toolchains>/tactility/<commit>/simulator.log`). One it started at another
  size is restarted at the platform's (it records what it started in
  `simulator.started`); one started any other way is used as it is.
- The key ids live in one header (`TactilityKeys.h`) for both input paths.

Verified in the simulator: deki-demo builds, installs, runs, relaunches and
closes. In window mode it renders and animates on the stock simulator with
the OS UI around it. In panel mode it runs but nothing shows there: the
stock simulator presents through an OpenGL SDL renderer bound to LVGL's
thread, so a raw-display app's draws from its own task go nowhere (a minimal
app with no Deki code shows the same; with the simulator's renderer switched
to software, panel mode renders too). Window-mode input is not exercised yet:
deki-demo takes none. Not yet run on hardware. A device app needs ESP32-S3 or ESP32-P4
(other chips cannot execute relocated app code from PSRAM), and building one
is not written yet: the game still has to be compiled as an ESP-IDF
component.
