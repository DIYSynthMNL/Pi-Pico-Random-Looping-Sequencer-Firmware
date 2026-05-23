# Pi-Pico-Random-Looping-Sequencer-Firmware

C++ firmware for the [Pi Pico Random Looping Sequencer](https://github.com/DIYSynthMNL/Pi-Pico-Random-Looping-Sequencer)
Eurorack module. Host-agnostic engine + a macOS playground for development;
a Pico-SDK host is planned (see "What's intentionally not here" below).

This is a rewrite of the MicroPython firmware that lives in the parent repo
under `Software/`. The MicroPython version is still the running firmware on
hardware today; this C++ tree is the path forward.

## Quick build (macOS playground)

A native macOS playground that runs the same `rls::SequencerEngine` class that
will (later) be linked into a Pico-SDK firmware host. No hardware required.

Built mirroring the pattern documented in the vault note `Quick Tips/Simulating
module UI on macOS` and the reference implementation in
`DIYSynthMNL/vcdo-daisy`. Differences from that reference:

- **No PortAudio.** The sequencer is logic-only; the note's adaptation table
  says to replace audio with a `std::chrono` tick thread. That's what
  `ClockThreadMain` does — sleeps to the next half-period at the configured
  BPM and pulses the engine's `OnClockEdge`.
- **6×8 bitmap font in `FakeOled.h`.** vcdo-daisy didn't need text on its
  fake OLED (just a scope); a sequencer needs "STEP 05/16 BPM 60" so the
  font is inlined here.

## Build

One-time:

```sh
brew install glfw pkg-config
```

Then:

```sh
cd Firmware
make            # first run clones Dear ImGui v1.91.0 into ./imgui/
./playground
# or
make run
```

## What you see

| Window | Contents |
|---|---|
| Sequencer Controls | Transport, BPM, scale combo, starting note, octaves, probabilities, modes |
| Simulated OLED (128×64) | Header bar, status line, 16-step grid (two rows of 8 cells). Current step is filled; trigger-on cells are outlined; out-of-range cells are a single centre pixel. Status text below shows step / DAC / TRIG state |

## Keymap

| Key | Action |
|---|---|
| `S` | Toggle internal clock |
| `G` | Manual clock pulse (works whether internal clock is running or not) |
| `R` | Reset engine (clears CV/trig sequences to defaults, current step to 0) |
| `Esc` / `Q` | Quit |

All other params are driven via ImGui widgets in the Controls window.

## Hardware

The firmware targets a **Raspberry Pi Pico 2** (RP2350) driving:

- an **SSD1306 OLED** (128×64, I²C, address `0x3C`) — the menu/UI display
- **7 momentary switches** — menu navigation + fast actions

### Pinout

| Signal       | Pico 2 pin | GPIO    | Notes |
|--------------|-----------:|---------|-------|
| OLED VCC     | 36         | —       | 3V3 OUT (most SSD1306 modules also accept 5 V on VSYS) |
| OLED GND     | 38         | —       | any GND pin |
| OLED SDA     | 6          | **GP4** | I²C0 SDA |
| OLED SCL     | 7          | **GP5** | I²C0 SCL |
| Up button    | 9          | **GP6** | rotate −1 (each button: one leg to GPIO, other leg to GND) |
| Down button  | 10         | **GP7** | rotate +1 |
| Click button | 11         | **GP8** | encoder press |
| Back button  | 12         | **GP9** | long-press / cancel |
| Play button  | 14         | **GP10**| transport toggle |
| Tap button   | 15         | **GP11**| tap tempo |
| Voice button | 16         | **GP12**| cycle active voice (V1 → V2 → V3 → V4) |
| Random button| 17         | **GP13**| scramble the active voice's pattern (CV + triggers; respects step locks) |
| USB-C        | —          | —       | Power + USB-CDC serial for boot/debug prints |
| LED          | onboard    | GP25    | heartbeat |

No external resistors needed for the buttons — the Pico's internal pull-ups
(~50 kΩ) are enabled in software. For the OLED, the Pico's internal pull-ups
on SDA/SCL are usually fine at 400 kHz over short jumper wires; if you see
bus errors over longer runs, add external 4.7 kΩ pull-ups from SDA/SCL to
3V3.

External Eurorack jacks (clock in, digital in, CV out, gate out) are **not**
wired by this firmware yet — see the roadmap in `firmware/main.cpp`.

## Dev environment setup (macOS)

One-time setup for building + flashing the Pico 2 firmware.

```sh
# 1. VS Code (skip if already installed)
brew install --cask visual-studio-code

# 2. Optional but handy: install the `code` CLI shim so `code .` works
#    from the terminal. From inside VS Code:
#      Cmd+Shift+P  ->  "Shell Command: Install 'code' command in PATH"

# 3. Install the official Raspberry Pi Pico extension
code --install-extension raspberry-pi.raspberry-pi-pico

# 4. Optional: a CLI serial reader for the USB-CDC logs
brew install picocom         # nicer than the built-in `screen`
```

The Pico extension **bundles the Pico SDK, the ARM toolchain (`arm-none-eabi-gcc`),
OpenOCD, CMake, Ninja, and `picotool`** — so you don't need to brew-install
any of those separately. On first project import it downloads everything
into `~/.pico-sdk/` (takes a few minutes — watch the progress in VS Code's
bottom-right corner).

If you'd rather build from the command line without VS Code, see the
header comment in `firmware/CMakeLists.txt` for the bare `brew install`
+ `cmake` / `make` recipe.

## Firmware build (Pico 2)

Open the repo and let the Pico extension take it from there:

```sh
code .
```

Then in VS Code:

1. **Cmd+Shift+P** → *"Raspberry Pi Pico: Import Project"* → pick the
   `firmware/` subfolder; board type **`pico2`**; SDK **2.x**.
2. Click **Compile Project** in the Pico sidebar (raspberry icon on
   the left).
3. Hold the BOOTSEL button on the Pico while plugging in USB → the
   board mounts as a USB drive called `RPI-RP2` → drag
   `firmware/build/seq_firmware.uf2` onto it. The Pico reboots
   automatically and starts running the firmware.

USB-CDC serial prints boot status + button events to the host:

```sh
screen /dev/cu.usbmodem* 115200            # macOS built-in (Ctrl-A K to quit)
# or
brew install picocom
picocom -b 115200 --imap lfcrlf /dev/cu.usbmodem*
```

Direct (no VS Code): see header comment in `firmware/CMakeLists.txt` for
the `cmake` / `make` commands.

## Files

| File | Purpose |
|---|---|
| `SequencerEngine.h`/`.cpp` | Host-agnostic engine. No `<machine>`, no GPIO, no `pico/stdlib.h`. Port of `Software/main.py` |
| `Scales.h` | C++ port of `Software/lib/mcp4725_musical_scales.py` — 46 scale intervals + `BuildScale()` helper |
| `FakeOled.h` | 128×64 monochrome buffer with line/rect/text primitives. 6×8 inline bitmap font |
| `playground.cpp` | macOS host: GLFW + Dear ImGui window, clock thread, key handling, OLED render |
| `Makefile` | macOS-only build recipe (clones ImGui on first run) |

## What's intentionally *not* here

- **CV / gate outputs.** The firmware drives the menu UI and engine; the
  DAC + gate-output GPIO layer is the next phase. The engine already
  exposes `voice(i).last_dac()` / `trig_active()` — the firmware host
  just needs to write those to hardware each tick.
- **External clock / digital-in jacks.** Same story — `Sequencer` already
  has `OnClockEdge` / `OnDigitalEdge`; the firmware host hooks them to
  GPIO IRQs once the front panel is wired.
- **Flash-backed persistence.** Firmware `SaveStateLocked` /
  `LoadStateLocked` are currently no-ops, so every cold boot starts from
  defaults. The sim writes to a text file; the firmware version will use
  the Pico's onboard flash sector.

## Tested on

macOS 25.3 (Darwin), Apple clang 17, glfw 3.4, Dear ImGui v1.91.0.
