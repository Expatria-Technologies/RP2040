# Firmware CI (in-repo)

Builds grblHAL firmware images for this driver in GitHub Actions, from the commit being pushed.

Each YAML file in `ci/configs/` describes one firmware image: board, CMake options and compiler symbols. Every push to `flexihal2350-dev`/`master`/`main` and every pull request compiles all of them and uploads the `.uf2`/`.elf`/`.bin` with a provenance manifest. Publishing a GitHub release attaches the `.uf2` files, with the FlexGPIO bootloader, to that release.

It reproduces the public Web Builder's behaviour for this driver (it applies the `driver.json` symbols and skips `my_machine.h`), but builds this repository's own code.

---

## Contents

1. [Setup and layout](#1-setup-and-layout)
2. [Config file reference](#2-config-file-reference)
3. [How symbols are assembled](#3-how-symbols-are-assembled)
4. [Workflow](#4-workflow)
5. [Build outputs and provenance](#5-build-outputs-and-provenance)
6. [Building locally](#6-building-locally)
7. [Differences from the public Web Builder](#7-differences-from-the-public-web-builder)
8. [Troubleshooting](#8-troubleshooting)
9. [Keeping in sync with grblHAL/RP2040](#9-keeping-in-sync-with-grblhalrp2040)
10. [Shipped variants](#10-shipped-variants)

---

## 1. Setup and layout

| Path | Purpose |
|---|---|
| `.github/workflows/firmware.yml` | Validate → toolchain cache → build matrix → release |
| `ci/build_config.py` | `check`, `matrix` and `build` subcommands |
| `ci/toolchain.yml` | Pico SDK and picotool refs (2.1.1, matching the driver's VS Code metadata), and the FlexGPIO bootloader version to build |
| `ci/defaults.yml` | Shared base settings. Every config starts from this |
| `ci/configs/*.yml` | One file per firmware image, listing only what differs from the defaults. The file name must equal `name:` |
| `ci/.gitignore` | Ignores local `ci/build/` and `ci/dist/` |

Setup is: commit these files to the default branch and push. There are no secrets, tokens or repository settings to configure; the workflow token is enough to read this repo and its public submodules.

The shipped `defaults.yml` and the configs reproduce this fork's current FlexiHAL2350 settings plus the Expatria STM32 FlexiHAL variants. See §10 for the list and for what could not be carried over.

## 2. Config file reference

### 2.0 defaults.yml and the variant files

Every config is built as **`defaults.yml` + the config file**:

| In the config file | Effect |
|---|---|
| `symbols:` / `cmake:` entries | Added to the defaults; a key already in the defaults is replaced |
| `unset: [SYMBOL, ...]` | Removes symbols set in `defaults.yml` (fails if a name isn't there, which catches typos) |
| Any other key (`pico_board`, `build_type`, ...) | Replaces the default value |
| `name`, `description` | Always per config; not allowed in `defaults.yml` |

A complete variant can be this small:

```yaml
name: flexihal2350-ygang-4axis
description: 4 axes, dual Y with auto-squaring
symbols:
  N_AXIS: 4
  Y_GANGED: 1
  Y_AUTO_SQUARE: 1
```

Change a line in `defaults.yml` and every firmware picks it up on the next push. `check` fails if two configs end up identical after merging.

### 2.0.1 Full key list

All keys below can be in `defaults.yml` (except `name`, `description` and `unset`) or in a config file.

```yaml
name: flexihal2350-eth          # required; [a-z0-9][a-z0-9._-]*; must equal the file stem
description: FlexiHAL2350 with W5500 Ethernet and SD card

pico_board: pimoroni_pga2350    # required (here or in defaults.yml); -DPICO_BOARD
pico_platform: rp2350-arm-s     # optional; rp2040 | rp2350 | rp2350-arm-s | rp2350-riscv
build_type: Release             # Release (default) | Debug | RelWithDebInfo | MinSizeRel

cmake:                          # -D<KEY>=<VALUE>; booleans -> ON/OFF
  ADD_ETHERNET: true

symbols:                        # compiler symbols, see table below
  BOARD_FLEXIHAL2350: true
  N_AXIS: 4
  USB_SERIAL_CDC: 1
  _WIZCHIP_: 5500
  SDCARD_ENABLE: 1

inherit_driver_json: true       # default; apply driver.json global + board symbols
use_my_machine_h: false         # default; keep OVERRIDE_MY_MACHINE
```

### 2.1 Symbol values

| YAML | Generated line |
|---|---|
| `SYMBOL: true` (or empty) | `#define SYMBOL` |
| `SYMBOL: 4` | `#define SYMBOL 4` |
| `SYMBOL: foo` | `#define SYMBOL foo` (verbatim) |
| `SYMBOL: '"foo"'` | `#define SYMBOL "foo"` (C string literal) |
| `SYMBOL: false` | **rejected**: delete the line instead |

`false` is rejected on purpose. In grblHAL, `#if X` and `#ifdef X` both appear, so "defined as 0" and "not defined" are not interchangeable. Say which one you mean.

### 2.2 CMake options in the RP2040 driver

As of the current upstream `CMakeLists.txt`: `ADD_ETHERNET`, `ADD_WIFI` (not both at once), `ADD_BLUETOOTH`, `ADD_mDNS`, `ADD_MQTT`, `ADD_HPGL`, `AddMyPlugin`. Any option your fork adds works the same way.

These names are reserved because the builder sets them itself: `PICO_SDK_PATH`, `PICO_BOARD`, `PICO_PLATFORM`, `CMAKE_BUILD_TYPE`, `CMAKE_PROJECT_INCLUDE`, `picotool_DIR`.

### 2.3 Validation rules

`ci/build_config.py check` (run first in every CI build) rejects:

- unknown or missing top-level keys, and `name`/`description`/`unset` in `defaults.yml`
- an `unset` entry that isn't in `defaults.yml`, or a symbol both unset and set
- two configs that produce identical builds
- a file name that doesn't match `name`
- more than one `BOARD_*` symbol
- invalid symbol or option names, `false` symbol values, and multi-line values
- reserved CMake keys

---


## 3. How symbols are assembled

The generated `ci_config.h` is built in this order. Later entries override earlier ones:

1. **driver.json global `symbols`**. Upstream this is `OVERRIDE_MY_MACHINE: 1`, which makes `driver.h` skip `#include "my_machine.h"`.
2. **driver.json board `symbols`** for the `BOARD_*` named in the config. For FlexiHAL2350 upstream: `RP_MCU 2350`, `N_AUX_DIN 40`, `N_AUX_DOUT 40`.
3. **`defaults.yml` symbols**, then the config's own `symbols` (minus anything in `unset`).
4. If `OVERRIDE_MY_MACHINE` is still absent and `use_my_machine_h` is false, the builder adds it.

Every line in the header is labelled with its source, and the manifest records the same, so you can always see where a value came from.

```c
#define OVERRIDE_MY_MACHINE 1  /* driver.json */
#define RP_MCU 2350            /* driver.json board FlexiHAL2350 */
#define N_AUX_DIN 40           /* driver.json board FlexiHAL2350 */
#define N_AUX_DOUT 40          /* driver.json board FlexiHAL2350 */
#define BOARD_FLEXIHAL2350     /* defaults.yml */
#define USB_SERIAL_CDC 1       /* defaults.yml */
...
#define N_AXIS 4               /* config */
#define Y_GANGED 1             /* config */
```

### 3.1 Consequences of skipping my_machine.h

This is how the Web Builder behaves, and it makes the config the only source of truth. It also means defaults from upstream `my_machine.h` don't apply unless you list them. Two catch people out:

- `USB_SERIAL_CDC 1`: without it, the console is on the UART rather than native USB.
- `_WIZCHIP_`: `driver.h` defaults to `5105` (W5100S) when `ETHERNET_ENABLE` is set. FlexiHAL2350's W5500 needs `_WIZCHIP_: 5500`.

### 3.2 use_my_machine_h: true

This drops `OVERRIDE_MY_MACHINE`, so the fork's `my_machine.h` is included as in a local VS Code build. Because `ci_config.h` is force-included *first*, a `#define` in `my_machine.h` would silently replace the config's value. The builder therefore parses `my_machine.h` and:

- **fails** if the config sets a symbol that `my_machine.h` defines at file scope, or if `my_machine.h` defines a different `BOARD_*`;
- **allows** `#ifndef X` / `#define X` / `#endif` (the config wins);
- **warns** for symbols defined inside other conditional blocks. Check the compiler log for `"X" redefined`.

### 3.3 How the header reaches the compiler

The builder writes `ci_config.h` plus a two-line `ci_inject.cmake` into the build directory and passes `-DCMAKE_PROJECT_INCLUDE=…/ci_inject.cmake`. CMake runs that file right after the driver's `project()` call, and it adds `-include ci_config.h` to every C and C++ compile (assembler files are left alone).

The builder deliberately does **not** pass the header through `CMAKE_C_FLAGS`. Setting `CMAKE_C_FLAGS` on the command line stops CMake from seeding it with the Pico SDK toolchain's `CMAKE_C_FLAGS_INIT`, which silently drops `-mcpu=cortex-m33 -mthumb`. Every file then fails with `#error "Unknown Arm architecture profile"`, which is what the first CI run did.

### 3.4 Interaction with CMake definitions

Some symbols also come from `target_compile_definitions` in `CMakeLists.txt`, e.g. `RP_MCU=2350` for RP2350 boards and `ETHERNET_ENABLE=1` from `ADD_ETHERNET`. `ci_config.h` writes `#undef X` before each `#define X`, so the config's value always wins over a `-D` from CMake, without a `redefined` warning for every source file. Prefer the CMake option (e.g. `ADD_ETHERNET`) over setting the symbol it controls by hand.

---


## 4. Workflow

| Trigger | What runs |
|---|---|
| Push to `flexihal2350-dev`, `master` or `main` | All configs; artifacts kept 30 days (sign-in needed to download) |
| Pull request | All configs; artifacts kept 30 days |
| **Publishing a release** in GitHub (any tag name; pre-releases too) | Builds the tagged commit and attaches the `.uf2` files (13 firmware builds + the FlexGPIO bootloader) to that release; the `.elf`, `.bin`, maps and manifests stay in the run's artifacts. Your title and notes are left as written |
| Manual **Run workflow** | Optionally one `config`. With `release_tag` set (e.g. `1.0.0.0`), builds that tag and attaches the files to the existing release of that name; re-running replaces the files |

**To make a release:** Releases → *Draft a new release* → choose or create a tag → write the notes → *Publish release* (tick *Set as a pre-release* for release candidates). The files appear on the release a few minutes later, when the run finishes. A draft does not start a build until it is published.

Jobs:

1. **plan**: sparse checkout of `ci/`, validates every config, emits one matrix entry per config.
2. **toolchain**: restores the Pico SDK and picotool from the Actions cache, or clones the SDK and builds picotool on a miss. The key combines runner image, SDK ref and picotool ref, so this happens once per SDK version.
3. **build** (one per config, `fail-fast: false`): full checkout with recursive submodules, apt ARM toolchain, `ci/build_config.py build`, job summary table, artifact upload.
4. **bootloader**: builds the FlexGPIO bootloader (the RP2040 firmware flashed once onto the FlexGPIO expander) from the repo and version in `ci/toolchain.yml`, with the same cached Pico SDK. Uploaded as `firmware-flexgpio-bootloader`: `flexgpio-bootloader-<ref>.uf2`, `.elf`, `.bin`, and a manifest with the exact commit. Remove the `flexgpio_bootloader:` block from `toolchain.yml` to skip it.
5. **release**: only for a published release or a `release_tag` run; runs once the firmware and bootloader builds have succeeded, attaches only the `.uf2` files (firmware and bootloader) to the release.

To ship a newer bootloader, tag it in `FlexGPIO_Bootloader` (or use a commit SHA) and change `flexgpio_bootloader.ref` in `ci/toolchain.yml`.

Pushes to any other branch don't trigger a build unless they're in a PR; use **Run workflow** on the branch for a one-off build.

## 5. Build outputs and provenance

Each config produces the artifact `firmware-<name>` containing:

| File | Content |
|---|---|
| `<name>-<sha10>.uf2` | Drag-and-drop image (always present; the build fails without it) |
| `<name>-<sha10>.elf` | For SWD flashing/debugging |
| `<name>-<sha10>.bin`, `.elf.map` | Raw binary and linker map, when the SDK emits them |
| `<name>-<sha10>.ci_config.h` | Exact symbol set compiled in |
| `<name>-<sha10>.config.yml` | Copy of the config used |
| `<name>-<sha10>.manifest.json` | Repo, ref, commit SHA, dirty flag, `git submodule status --recursive` (pins core, plugins, networking), SDK ref/SHA, every symbol with its source, the configure command, size and SHA-256 per file |

`<sha10>` is the first 10 hex digits of the commit built.

## 6. Building locally

Needs the Pico SDK at the pinned ref (with submodules), `arm-none-eabi-gcc`, CMake ≥ 3.13, Ninja, Python 3.9+ with PyYAML, and optionally an installed picotool.

```sh
python3 ci/build_config.py check
python3 ci/build_config.py build --config flexihal2350-4axis \
    --sdk-dir ~/pico/pico-sdk \
    --picotool-dir ~/pico/picotool-install/picotool
```

The driver directory defaults to the repo containing `ci/`; output goes to `ci/build/` and `ci/dist/` (git-ignored). `--dry-run` validates the config and prints the CMake commands and generated header without building. Keep the build path free of spaces: the forced-include path is absolute.

## 7. Differences from the public Web Builder

| | Web Builder | This builder |
|---|---|---|
| Source | Upstream grblHAL repos at whatever the server has checked out | This repo, at the exact commit (and submodule commits) being built |
| Build file | `CMakeLists.tpl` filled in by the server (`%compile_options%`, `%include_libraries%`, …) | The driver's own `CMakeLists.txt`, unchanged |
| Symbols | Generated from UI selections + `driver.json` | `driver.json` + YAML, same merge |
| Plugins | Selected in the UI; the template only `include()`s chosen libraries | Whatever `CMakeLists.txt` includes. Plugins are compiled in, and their `*_ENABLE` symbols decide whether they activate. Images can be larger than Web Builder images for the same options |
| Toolchain | Server's | `gcc-arm-none-eabi` from Ubuntu 24.04 apt (GCC 13.2). The driver's VS Code metadata names Arm GNU 14.2.Rel1; for exact parity, replace the apt step with the Arm tarball |

---


## 8. Troubleshooting

| Symptom | Cause / fix |
|---|---|
| Submodule clone fails | A private submodule (the workflow token can only read this repo and public repos), or an SSH URL in `.gitmodules` |
| `my_machine.h ... unconditionally defines X` | Only with `use_my_machine_h: true`; comment out X in the fork, or remove it from the config |
| Board `#error "Board has a RP2350 processor!"` | `pico_board`/`pico_platform` selects RP2040; use an RP2350 board/platform |
| `build finished but no .uf2 was produced` | picotool not found by the SDK (check `--picotool-dir`), or the target name changed |
| Ethernet never comes up on W5500 | `_WIZCHIP_` defaulted to 5105; set `_WIZCHIP_: 5500` |
| Console on UART instead of USB | Add `USB_SERIAL_CDC: 1` (§3.1) |
| Toolchain step rebuilds every run | Cache evicted (10 GB repo limit) or key changed; bump `TOOLCHAIN_CACHE_VERSION` only on purpose |

---


## 9. Keeping in sync with grblHAL/RP2040

Upstream has no `.github/` or `ci/` directory, so syncing (GitHub's **Sync fork**, or `git merge upstream/master`) doesn't conflict with these files, and every sync is built by the workflow.

Branches you intend to open as pull requests against `grblHAL/RP2040` should not carry `ci/` or `.github/`. Branch them from a commit before CI was added, or drop those paths in the PR branch.

When upstream changes `driver.json` board symbols or the CMake option names, the next build picks that up automatically; check the manifest diff if a binary changes unexpectedly.

## 10. Shipped variants

### 10.1 Baseline (`defaults.yml`)

FlexiHAL2350 (`pimoroni_pga2350`, RP2350B), 3 axes, W5500 Ethernet (static 192.168.5.1, hostname `FlexiHAL`, Telnet/WebSocket/FTP), SD card with YMODEM upload (`SDCARD_ENABLE=2`), VFD spindle 0 + PWM spindle 1, probe + toolsetter with probe protection (`grblhal_probe_plugin`), FlexiHAL ATC (`flexihal_atc`, `ATC_ENABLE=2`), G64 path blending (`grblhal_g64`, `ENABLE_PATH_BLENDING`), cutter compensation (`grblHALCutterComp`, `CUTTER_COMP_ENABLE=2`), Modbus RGB status light, I2C keypad and I2C stream pendant at 0x4A (whichever answers at boot takes the strobe input), e-stop, plus the generic core options every STM32 FlexiHAL build enables (expressions, backlash compensation, acceleration profiles, 128-block planner, 8 macros, persistent tool, homing pull-off, jog limits, 1–999 % feed override), and G68/G69 coordinate rotation (`ROTATION_ENABLE`).

`ROTATION_ENABLE` adds a rotation angle to every stored work offset, which changes the NVS layout (and, on 5- and 6-axis builds, where the offsets are stored). A board upgraded from firmware built without it keeps its `$` settings but loses its stored work offsets (G54–G59.3, G28/G30, G92); re-enter them, or clear them with `$RST=#`.

Sources: the hand-set block in `CMakeLists.txt`, this fork's `my_machine.h`, and the `[common]` + per-env flags shared by every env in Expatria's STM32F4xx `platformio.ini`.

### 10.2 Variants

Ethernet and the SD card are built into the FlexiHAL2350, so every build has both; there are no USB-only builds.

| Config | Axes | Ganged (auto-square) | Door | Motors used | STM32 equivalent |
|---|---|---|---|---|---|
| `flexihal2350-3axis` | 3 | – | – | 3 | `3axis_eth_sd_prb` |
| `flexihal2350-4axis` | 4 | – | – | 4 | `4axis_eth_sd_prb` |
| `flexihal2350-5axis` | 5 | – | – | 5 | `5axis_eth_sd_prb` |
| `flexihal2350-6axis` | 6 | – | – | 6 | – |
| `flexihal2350-ygang` | 3 | Y | – | 4 | `ygang_eth_sd_prb` |
| `flexihal2350-ygang-4axis` | 4 | Y | – | 5 | `ygang_eth_sd_prb_4x` |
| `flexihal2350-xgang` | 3 | X | – | 4 | `xgang_eth_sd_prb` |
| `flexihal2350-xygang` | 3 | X + Y | – | 5 | `xgang_ygang_eth_sd_prb` |
| `flexihal2350-printnc` | 3 | Y | ✓ | 4 | `printnc_eth_sd` |
| `flexihal2350-printnc-4axis` | 4 | Y | ✓ | 5 | `printnc_eth_sd_4x` |
| `flexihal2350-3axis-billmill` | 3 | – | – | 3 | `3axis_billmill` |
| `flexihal2350-3axis-billmill-nojerk` | 3 | – | – | 3 | – |

The STM32 USB-only envs (`3axis_prb`, `4axis_prb`, `5axis_prb`, `printnc`) have no FlexiHAL2350 equivalent.

The BillMill build adds ATCi keepout (`ATCI_ENABLE`), the SD-card tool table (`TOOLTABLE_ENABLE=2`), jerk-limited acceleration and 200 acceleration ticks/s. Unlike the STM32 BillMill builds (`SDCARD_ENABLE=1`), it uses the same SD card setting as every other build, including YMODEM upload. `CMakeLists.txt` hard-codes `ACCELERATION_TICKS_PER_SECOND=500`; the config's 200 overrides it (§3.4). The `-nojerk` build is the same without jerk-limited acceleration. The two use the same settings layout, so a board can be switched between them; the jerk settings are kept but not shown without it.

The FlexiHAL2350 map allows up to 3 extra motors (6 total; `N_ABC_MOTORS > 3` is a compile error), so every variant fits.

### 10.3 Not carried over from the STM32 builds

| STM32 option | Status on FlexiHAL2350 |
|---|---|
| `BILLMILL` | Not needed: on the STM32 it only swaps the Z-limit and aux-input-0 pins, and BillMill wiring on the FlexiHAL2350 needs no swap |
| `5axis_billmill_jerk` env | Dropped; the 3- and 5-axis BillMill builds cover it |
| `DEFAULT_ENABLE_SIGNALS_INVERT_MASK=7`, `DEFAULT_CONTROL_SIGNALS_INVERT_MASK=79` | Electrical polarity of the STM32 board's inputs; left at core defaults |
| `N_SPINDLE=12` | Kept at this fork's `N_SPINDLE=8` |
| `NVS_SIZE`, `TX_BUFFER_SIZE`, lwIP pool sizes, `HSE_VALUE` | STM32-specific memory and clock settings |

### 10.4 Plugin wiring the defaults depend on

`PROBE_PROTECT_ENABLE`, `ATC_ENABLE`, `ATCI_ENABLE` and `STATUS_LIGHT_ENABLE` make core call each plugin's init function at startup. Each plugin must therefore be `include()`d and linked in `CMakeLists.txt` (`grblhal_probe_plugin`, `plugin_atc`, `sienci_atci`, `modbus_rgb`; also `cutter_comp` for `CUTTER_COMP_ENABLE`), or the build fails at link time with an undefined `*_init` reference.
