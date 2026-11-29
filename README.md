# deki-tactility-integration

Runs a Deki game as an external [Tactility](https://tactilityproject.org/) app,
instead of as firmware that owns the whole device.

Tactility is an operating system for ESP32 boards. It loads apps as relocatable
ELF files at runtime, so a game built this way installs onto a device that is
already running - over Wi-Fi, from an SD card, or through the on-device App
Hub - rather than replacing its firmware.

## What this package provides

| Deki provider | Backed by |
|---|---|
| `IDisplay` | `display_draw_bitmap()` on the raw panel driver |
| `IDekiInput` | `pointer_*` for touch, `keyboard_read_key()` for keys |
| `IFileSystem` | `F:/` → the app's assets directory, `S:/` → its user data |
| deki-audio's `IDekiAudio` | the device's audio stream |
| deki-lora's `ILoRaRadio` | the kernel's LoRa radio (`radio_acquire()`, `radio_transmit()`, RX events) |

Boot SetupComponents bring them up: `TactilityDisplaySetup`,
`TactilityInputSetup`, `TactilityAudioSetup` and `TactilityLoRaSetup`. The
last two do nothing in a project without deki-audio or deki-lora.

## LoRa and the mesh

Tactility runs the LoRa radio, and its mesh (Meshtastic or MeshCore) holds it
for as long as it is on. `TactilityLoRaSetup` asks for the radio through the
kernel's claim (`radio_acquire()`), as the mesh does, and never drives the
chip or turns the mesh off:

- the mesh off: the game gets the radio with the step's settings, and gives
  it back (off) when it closes;
- the mesh on: the game has none, deki-lora's `DekiLoRa::GetStatus()` is
  `Busy` with the holder "mesh", and the radio is asked for again each
  second, so it becomes the game's once the user turns the mesh off.

Packets are deki-lora's own (explicit header, CRC, 8-symbol preamble), so a
Tactility device hears a board running Deki's firmware on the same settings.
Tactility refuses settings outside the radio region chosen in its settings.

## Straight to the panel

Tactility ships LVGL and most apps draw with it. This one drives the panel
directly, the way Tactility's own `GraphicsDemo` does: the display setup stops
the LVGL module and blits the finished framebuffer itself.

Deki already renders a complete frame, so an LVGL canvas would just be a
surface to blit into. Going direct also keeps the app off the curated subset of
LVGL functions the `lvgl-module` exports, where a missing symbol fails when the
app is *loaded* rather than when it is built.

Input comes from the pointer and keyboard drivers, which are the *source* of
key events; LVGL only translates them into `LV_KEY_*`. Physical keyboards on
the T-Deck and Cardputer work.

## Band staging, and why

`display_draw_bitmap()` may DMA straight out of the pointer it is given:
Tactility defines `DISPLAY_CAPABILITY_PREFER_EXTERNAL_RAM` as a panel's promise
that it does *not*. Without that capability the source must be DMA-capable
memory, which on ESP32 means internal RAM - and a 320×240 RGB565 frame is 150 KB,
far too much to pin there.

So the framebuffer stays where the engine put it and rows are copied out through
a small internal staging band (8 rows, ~5 KB), which is also where a byte-swapped
panel format is converted. Panels that do advertise the capability skip the copy
entirely.

`Deki::Rect` is `{left, top, right, bottom}` and half-open, which is exactly what
`display_draw_bitmap()` expects - its end coordinates are exclusive too - so
dirty rectangles pass through with no conversion.

## Supported hardware

**ESP32-S3 and ESP32-P4 only.**

An external app's code is relocated into RAM at load time, and only those two
chips can map PSRAM onto the instruction bus. The classic ESP32 and the C6 would
have to place app code in internal RAM, which is far too small for an engine.
This is a property of the chips, not of Tactility - Tactility itself supports
those boards, and small apps run on them fine.

## Installing over Wi-Fi: tt.py

`tools/tt.py` installs a game on a device over Wi-Fi or USB. It is plain Python
3 with nothing to `pip install`. Over Wi-Fi it talks to the device's development
server on port 6667 (TLS), the same server Tactility's own `tt` uses, and shares
its files in `~/.tactility`: the certificate that names this computer and the
devices it has met. The certificate is made on first use, with the
`cryptography` package when it is installed, else with the `openssl` command
(Git for Windows, macOS and Linux have it). The first time, the device asks on
its screen whether to accept the computer.

```
python tt.py find                        Tactility devices on this network
python tt.py install Game.app --run      install on the first one found, then start it
python tt.py install Game.app --host 192.168.1.50
python tt.py run com.example.mygame --host 192.168.1.50
python tt.py uninstall com.example.mygame
```

Tactility does not advertise itself on the network, so `find` probes port 6667
across the /24 of each of the computer's addresses (a few seconds), and asks
each device that answers for its name, which needs no certificate. On the
device, connect to Wi-Fi and switch on **Settings > Development** first.

A device build writes `build/<platform>/export/`: the `.app`, `tt.py`,
`install.bat`, `install.sh` and a README. That folder is everything a player
needs, without the editor. The `.app` also installs by copying it to the SD card
and opening it in the device's Files app.

The editor's **Install** button uses `tt.py` for a device too. The target is the
platform's `frameworkOptions.deviceHost` if set, otherwise the first device
`find` sees; `--deploy --deploy-target <address>` picks one from the command line.

## Status

**Experimental.** The editor builds a device app (`.app`) and the simulator, and
installs either from the Build panel. A device app has been installed on a
T-Deck Plus but not yet seen running, and its sound has not been heard: on
Tactility nothing comes out of the USB serial port, and the editor's device
tools talk only to Deki's own firmware. Deki's own firmware for the T-Deck
(deki-lilygo-boards) is the tested way to run a game on one.

A Tactility build must define `DEKI_TACTILITY_TARGET`, and must define
`DEKI_FAST_ATTR` as **empty**: the app is a relocated ELF, so there is no IRAM
placement to request (ESP-IDF firmware sets it to `IRAM_ATTR`).

## Licence

Apache-2.0. Tactility's SDK is Apache-2.0 and its licence explicitly allows
closed-source external apps; the GPL parts of Tactility are the firmware, which
an app does not link against.

## Community

Questions, ideas and what you made with Deki: [the Deki Discord](https://dekiengine.com/discord/).
