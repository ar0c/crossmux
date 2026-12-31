# Build System & Build Flags

> Current scope (2026-10-08): only Waveshare ePaper 3.97 development/Nightly reader firmware is maintained, built, checked and packaged. X4 Pro instructions below describe retired history, not an active build/release target. Previous releases/backups are retained. Embedded hyphenation patterns are English-only; Chinese uses existing CJK breaking without a dictionary. UI translations and font glyph coverage are unchanged. No Stable firmware target is configured.


> Deep reference for [AGENTS.md](../../AGENTS.md). Covers PlatformIO usage, the
> build environments, the critical build flags that change firmware behavior, and
> personal local overrides.

## Build System: PlatformIO

**PlatformIO is BOTH a VS Code extension AND a CLI tool**:

1. **VS Code Extension** (Recommended):
   * Extension ID: `platformio.platformio-ide` (see `.vscode/extensions.json`)
   * Provides: Toolbar buttons, IntelliSense, integrated build/upload/monitor
   * Configuration: `.vscode/c_cpp_properties.json`, `.vscode/tasks.json`
   * Usage: Click Build (✓), Upload (→), or Monitor (🔌) buttons

2. **CLI Tool** (`pio` command):
   * **Installation**: Python package (typically `pip install platformio`)
   * **Windows Location**: `C:\Users\<user>\AppData\Local\Programs\Python\Python3xx\Scripts\pio.exe`
   * **Verify**: `which pio` (Git Bash) or `where.exe pio` (cmd)
   * **Usage**: `pio run`, `pio run -t upload`, etc.

**Configuration Files**:
* `platformio.ini`: Main build configuration (committed to git)
* `platformio.local.ini`: Local overrides (gitignored, create if needed)
* `partitions.csv`: ESP32 flash partition layout

Current version families and isolation boundaries are recorded in
[DEPENDENCIES.md](../../DEPENDENCIES.md). Reader and remote share only the
pioarduino 6.2.0 download cache at `~/.cache/pioarduino-6.2.0`; installed SDKs,
project libraries and derived build caches remain separate. Explicit
`PLATFORMIO_CACHE_DIR` overrides still take precedence. Existing caches are
retained; this does not publish or upgrade firmware.

The default PlatformIO core directory is project-local (`.platformio`, ignored).
This isolates both pinned framework packages and platform build-script patches:
another project's upgrade must not replace Arduino headers during this build.
Install packages through PlatformIO; do not copy a mutable/customized framework
from another checkout. An explicit `PLATFORMIO_CORE_DIR` still overrides this
default for the isolated cache-switch tests below.

## Companion remote build

The StickS3 BLE HID remote lives in [`remotes/sticks3/`](../../remotes/sticks3/README.md).
From the repository root, run `pio run -d remotes/sticks3 -e sticks3_remote -j 4`.
It uses its own PlatformIO configuration and local tool directory, pinned to
platform 55.03.37 / Arduino 3.3.7. It does not inherit reader libraries, source
filters or build hooks. The default root build and canonical Nightly/OTA matrix
remain Waveshare-only. The independent `sticks3-remote.yml` workflow runs the
remote's host tests and exports an application binary and SHA-256 without publishing.
Remote-only changes run the dedicated CI without selecting reader builds; mixed
changes still select the affected reader checks. Generic remote upload/erase
targets are rejected; use the identity/backup-gated
application-only flasher described in its README.

## Tool initialization

Use pioarduino 6.2.0 with pinned platform 55.03.311. In a new project-local
tool directory, install the Core and prepare its installer before building:

```bash
python -m pip install pioarduino==6.2.0
python scripts/patch_pioarduino_cache.py --prepare-platform
```

Preparation removes the platform installer's SCons replacement; the Core still
supplies SCons. Keep each build job's tool directory isolated and include
`.platformio` in its path for the framework-restoration check. On Ubuntu,
the bundled cppcheck executable requires `libpcre3`; CI pins Ubuntu 24.04 and
falls back to a SHA-256-verified archive deb if apt lacks it. Waveshare 3.97
and Paper Mono use application LTO (`-flto=auto`) with the prebuilt `dio_opi`
TinyUSB core to fit the existing 6.25 MiB OTA partitions.

## Build Environment

### ar0c fork identity

The `waveshare_epaper_397` development target uses `<base>-<revision7>-ws397-dev`.
Startup, About and `/api/status` share `CROSSPOINT_VERSION` and the `crossmux-ar0c`
firmware name. Successful builds export an identical digest-named application
binary beside PlatformIO's `firmware.bin`; revision plus image digest identifies
local development artifacts. X4 Pro builds and exports are retired.

* **Standard**: C++20 (`-std=c++2a`). No Exceptions, No RTTI.
* **Logging**: ALWAYS use `LOG_INF`, `LOG_DBG`, or `LOG_ERR` from `Logging.h`. Raw Serial output is deprecated.
* **Environments** (in `platformio.ini`):
  * `waveshare_epaper_397`: Waveshare ePaper 3.97 development build
  * `waveshare_epaper_397_debug`: USB-only control/diagnostic build (`-ws397-dbg`), never an OTA target
  * `waveshare_epaper_397_nightly`: Waveshare Nightly build
  * `papermono`: M5Stack Paper Mono development build
  * `papermono_nightly`: M5Stack Paper Mono Nightly build
  * `simulator`: Native desktop simulator for UI development
  * `simulator_waveshare_ui`: Button-driven 800×480 Waveshare UI preview
  * `simulator_managed_acceptance`: Managed-service contract acceptance on the Waveshare UI profile

### Nightly version inputs

`waveshare_epaper_397_nightly` and `papermono_nightly` interpolate
`CROSSPOINT_RC_HASH` and `CROSSPOINT_BUILD_KIND` into the embedded version.
Set both before a direct Nightly build or the Nightly build step in `./bin/ci-check`:

```bash
export CROSSPOINT_RC_HASH="$(git rev-parse --short=7 HEAD)"
export CROSSPOINT_BUILD_KIND=rc
pio run -e waveshare_epaper_397_nightly
```

PowerShell equivalents are `$env:CROSSPOINT_RC_HASH = git rev-parse --short=7 HEAD`
and `$env:CROSSPOINT_BUILD_KIND = 'rc'`. GitHub's release workflow supplies these
automatically. The separate local-release preparer supplies a staged-tree hash
and `local`; follow [its release procedure](firmware-release.md#local-waveshare-nightly-test-release)
rather than assigning a commit identity to uncommitted source. A local build
does not publish a release or establish the exact identity of a dirty checkout.

### USB debug isolation

The optional debug build inherits the same board, optimization and LTO policy.
Only that environment defines `CROSSMUX_USB_DEBUG=1` and includes `src/debug/`;
the base source filter excludes it. HAL input and ActivityManager observations
are compile-time guarded, with no debug state or control parser in development
or Nightly images. The former unguarded `CMD:SCREENSHOT` parser now belongs to
the dedicated protocol; normal UI screenshot/export features remain available.

`scripts/debug_build_policy.py` rejects a debug define outside the explicit
environment, checks source filtering, and checks the final image identity.
`scripts/package_nightly_target.py` independently rejects that identity even
when presented with a correctly named ESP image and board marker. Debug is not
added to the canonical OTA matrix. Replacing a debug image with the ordinary
firmware removes the module; no settings/NVS migration is required.

The module uses fixed protocol/input storage, three render observation atomics,
and existing render/USB resources. It creates no task, heap allocation, network
listener or second framebuffer. Compare map/BSS/image size after changes rather
than assuming the debug cost or claiming a measured zero-cost release delta.
See [USB development sessions](testing-and-debugging.md#usb-development-sessions)
for commands and acceptance boundaries.

Development and Nightly environments build the same Waveshare board, with one unified
language firmware. Routine CI and Hardware CI build only this physical board.

Bluetooth Page Turner Beta is compiled into the Waveshare development, USB
debug and Nightly builds. No Stable firmware environment is configured.
The runtime Bluetooth switch defaults to off; native simulators use SDK stubs.
All maintained hardware environments inherit the Waveshare PSRAM and IPC
configuration and retain the prebuilt `dio_opi` core so the TinyUSB MSC component
graph remains intact.

The SDK's obsolete passkey callback is removed only from a generated source copy
under `$BUILD_DIR/ble-compat`; the SDK and NimBLE dependency sources are never
rewritten. The source is a build dependency and unexpected callback signatures
fail the build. The same translation unit includes the `_btLibraryInUse` weak
shim for both the custom-core bootstrap (which omits application sources) and
the final firmware, without suppressing NimBLE's Arduino BT usage header.

The pinned prebuilt S3 core still creates 1 KiB IPC stacks. BLE controller
interrupt allocation can overflow `ipc0`; upstream Arduino lib-builder #386
raises the budget to 2 KiB. S3 BLE builds use a narrow link adapter at task
creation to apply that minimum only to `ipc0`/`ipc1` on their matching cores.
It adds at most 2 KiB of internal stack RAM across both tasks and preserves
larger configured stacks, allocation failures, other tasks, and the prebuilt
TinyUSB core. The adapter travels with the same bootstrap-compatible source;
remove it when the pinned core supplies the upstream budget. BLE diagnostics
include both IPC stack high-water marks; check them after repeated starts.

When switching from a custom core to a prebuilt target, retain the framework's
`sdkconfig.orig` marker until PlatformIO restores the original core package.
Restoring only `sdkconfig` leaves custom IDF archives behind; mixing these with
an untouched `dio_opi` header can omit PSRAM initialization entirely.
`scripts/tests/test_pioarduino_cache.py` covers this transition.

For isolated cache-switch validation, run builds sequentially with all four
overrides below (the directories are gitignored). Do not copy compiled core
packages from an existing PlatformIO installation into this environment.

```bash
export PLATFORMIO_CORE_DIR="$PWD/.platformio/ble-psram"
export PLATFORMIO_BUILD_DIR="$PWD/.pio/ble-psram-build"
export PLATFORMIO_BUILD_CACHE_DIR="$PWD/.cache/ble-psram"
export IDF_COMPONENT_CACHE_PATH="$PWD/.cache/ble-psram-idf-components"
pio run -e waveshare_epaper_397_nightly
```

Use the same overrides when uploading. Check the resulting ELF for the actual
PSRAM initialization and heap-registration call paths, not just the
`BOARD_HAS_PSRAM` macro or `psramInit` symbol. Runtime BLE diagnostics must report
nonzero PSRAM capacity and a successful allocator probe before connection tests.

## Windows middleware compatibility

The pinned pioarduino Windows dispatcher ignores middleware file
patterns and temporarily replaces `Object()` with a function returning `None`.
This breaks BLE generated-source compilation and per-library configuration.
`scripts/patch_windows_middleware.py` applies a hash-guarded, idempotent repair
to that build-tool dispatcher, following the existing platform cache patch
mechanism. It preserves the original callback patterns, replacement sources,
and real object nodes; unmatched sources retain platform include shortening.
Custom callbacks retain their own compilation flags. SDK sources are untouched.
Review this patch when upgrading the pinned platform; unknown source fails closed.

The i18n summary uses ASCII escapes under SCons because its parent process's
console encoding cannot be inferred from captured stdout. Standalone diagnostic
output respects stdout and the outer console encoding; translations remain UTF-8.
Run the Windows regression tests with
`python -X utf8 -m unittest discover -s scripts/tests -p test_windows_build.py`.
The UTF-8 interpreter option is also needed by older tests that read UTF-8 files
without specifying an encoding.

## Desktop Simulator

Install SDL2 and `curl` (plus OpenSSL development headers on Linux), place EPUB
files under `fs_/books/`, and run:

```bash
pio run -e simulator -t run_simulator
```

The simulator implementation and launcher come from the pinned
[`0x1abin/crosspoint-simulator`](https://github.com/0x1abin/crosspoint-simulator)
fork; the exact revision is recorded in `platformio.ini`.

Use `pio run -e simulator_waveshare_ui -t run_simulator` for the maintained
board's button UI and 800×480 geometry. It uses the simulator's non-touch
profile, without emulating Waveshare GPIO, PMIC, PSRAM, SDMMC or panel waveforms.
`simulator_managed_acceptance` adds the managed-service acceptance mode; see
[local validation](weread-local-validation.md). These are native development
environments, not additional hardware or release targets.
The firmware repository does not carry a second host implementation. Arrow
keys are Up/Down, `P` is Power, mouse input provides touch, and `S` sleeps.

This simulator covers UI, input, RTC state,
and sleep/wake flows. It does not emulate EPD waveforms or ghosting, bus timing,
SDMMC contention, PSRAM, or power consumption.

Read Pico uses its 103,968-byte B/W framebuffer, sixteen-level image transactions,
and the same 12/12/14 pt SD UI font selection as the hardware. The window fits the
usable desktop area without upscaling; screenshots retain the logical panel size
and current rotation, independent of the window's scale or HiDPI density. Existing
device window and screenshot behavior is retained. Read Pico has no frontlight or
Home key; Up/Escape/Down represent its capacitive strip, `P` is Power, and only
Power wakes it. See [the device guide](read-pico.md#desktop-simulator).

## Critical Build Flags
These flags in `platformio.ini` fundamentally affect firmware behavior:

```cpp
-DEINK_DISPLAY_SINGLE_BUFFER_MODE=1  // Single framebuffer (saves 48KB RAM!)
-DARDUINO_USB_MODE=1                 // Enable USB CDC
-DARDUINO_USB_CDC_ON_BOOT=1          // Serial available immediately at boot
-DXML_CONTEXT_BYTES=1024             // XML parser memory limit (EPUB parsing)
-DUSE_UTF8_LONG_NAMES=1              // SD card long filename support
-DXML_GE=0                           // Disable XML general entities (security)
-DDESTRUCTOR_CLOSES_FILE=1           // FsFile destructor auto-closes (SdFat)
```

**DESTRUCTOR_CLOSES_FILE implications**:
- SdFat's `FsBaseFile` destructor calls `close()` automatically when the object goes out of scope
- **Do NOT add explicit `file.close()` calls** for local `FsFile` variables — the destructor handles it
- Explicit `close()` is still required in these cases:
  1. **Close before delete**: Must close before `Storage.remove()` on the same path
  2. **Close before reopen**: Must close before reopening the same `FsFile` variable (e.g., write then reopen for read, or rewrite the same path)
  3. **Member variables**: `FsFile` members persist beyond any single function scope, so close at the intended release point (e.g., in `onExit()`)

**SINGLE_BUFFER_MODE implications**:
- Only ONE framebuffer exists (not double-buffered)
- Grayscale rendering requires temporary buffer allocation (`renderer.storeBwBuffer()`)
- Must call `renderer.restoreBwBuffer()` to free temporary buffers
- See [lib/GfxRenderer/GfxRenderer.cpp:439-440](../../lib/GfxRenderer/GfxRenderer.cpp) for malloc usage

**Supported display implications**:
- The application uses the SDK board profiles for display initialization and
  waveform selection.
- X4 Pro probes its controller before display initialization; a unit may have
  SSD1677, UC8179, or UC8279 hardware.
- Waveshare 3.97 uses its own SSD1677 board profile and timing.

---

## Local Development Configuration

### platformio.local.ini (Personal Overrides)

**Purpose**: Personal development settings that should NEVER be committed.

**Use Cases**:
- Serial port configuration (varies by machine)
- Debug flags for specific testing
- Local build optimizations
- Developer-specific paths

**Example** `platformio.local.ini`:
```ini
# platformio.local.ini (gitignored)
[env:waveshare_epaper_397]
upload_port = COM7              # Windows: COMx, Linux: /dev/ttyUSBx
monitor_port = COM7

build_flags =
  ${waveshare_epaper_397_hardware.build_flags}
  -DMY_DEBUG_FLAG=1             # Personal debug flags
  -DTEST_FEATURE_ENABLED=1
```

**Configuration Hierarchy**:
1. `platformio.ini` - **Committed**, shared project settings
2. `platformio.local.ini` - **Gitignored**, personal overrides
3. Local file extends/overrides base config

**Rules**:
- **NEVER commit** `platformio.local.ini`
- **NEVER put** personal info (serial ports, credentials) in main `platformio.ini`
- Preserve the selected hardware and mode flags when overriding `build_flags`.

Display experiments belong in this ignored local file. For example, to inspect
Metalio text transitions without adding a shared build target:

```ini
[env:metalio_eink4]
build_flags =
  ${metalio_eink4_hardware.build_flags}
  ${mode_dev.build_flags}
  -DSSD1677_PROBE_DEBUG=1
```

Use the same pattern with `sticky_hardware` or `metalio_eink4_hardware` and
`-DFREEINK_SSD1677_COMBINED_AA=0` for a local AA rollback comparison. Remove the
override before producing release or acceptance images. Historical experiment
names are not available as compatibility aliases.

See also: [getting-started](../contributing/getting-started.md) for first-time toolchain setup, [testing-and-debugging.md](testing-and-debugging.md) for build/monitor commands.

### Historical local integration rehearsal (2026-10-02)

This dated record describes an earlier multi-device rehearsal. Its pins and
environment list are not the current build matrix; current firmware builds
are Waveshare-only and use the environments listed above.

The SDK/Simulator/Reader pins are `98b4e427`, `20e73803`, and `38280863`.
Use the real source exports recorded by `sync-upstream start --local-rehearsal`;
record their complete Git tree fingerprints with validation artifacts. The SDK
fork includes all six ReadPico fixes through `e3550ec`. Production dependency
commits remain unchanged during rehearsal; the ignored local PlatformIO config
selects reviewed exports. No commit, push, PR or flashing is part of this stage.

The rehearsal's planned matrix listed `default`, `gh_release`, `readpico`, `readpico_nightly`,
`metalio_eink4`, and six simulator environments. Those retired names are not
current build commands. Only the explicit ReadPico profiles used high-density
metrics. Host tests, whole-page visuals, Flash/static RAM and physical-device
acceptance remain separate results.

The integrated SD catalog retains at most 48KiB of row/container data and checks
32KiB free-heap plus 4KiB contiguous headroom before growth. Installed discovery
is bounded to 32 entries, reuses root lookup instead of keeping every seen name,
and rejects excess picker/history growth with a log. Manifest/title/description
inputs are bounded; JSON rows accept 768-byte fields, 64 bundle files and 4KiB
total captured text, with 32 nesting/path segments and 128-byte keys. Browse
responses remain on SD (up to 1MiB), while API responses retain the upstream
48KiB cap and fallible Arduino String reserve. TLS is released before downloads
and on exit. These limits protect C3 shared code; simulator heap numbers are
synthetic and do not verify hardware runtime headroom.

## Existing environments and build graph contracts

Routine builds reuse installed tools, packages, local overrides and caches.
Install/upgrade/re-download only for requested setup or an identified missing or
incompatible dependency, repairing the affected component after diagnosis.
`platformio.local.ini` is ignored. A local `build_flags` value replaces the
selected environment's list; preserve `${base.build_flags}` plus its device,
capability, logging and version flags. A branch/SHA change alone is not a reason
to clean unrelated objects. After an interrupted custom-core rebuild, diagnose
duplicate `app_main` and remove only generated core scaffolding; do not use
`git clean -fdX`, which also deletes personal overrides and unrelated work.

Preserve the pinned platform/dependencies and selected core graph. USB-MSC
profiles use the prebuilt Arduino/TinyUSB graph; custom-sdk profiles rebuild a
core. SdFat `USE_SPI_ARRAY_TRANSFER` / `USE_SEPARATE_FAT_CACHE` depend on
`scripts/patch_sdfat.py` and its pin; SPI array send adds stack use while SDMMC
uses the block-device interface. Miniz defines belong in
`lib/miniz/src/MinizConfig.h`, not obsolete global flags. `XML_GE=0` remains the
XML general-entity security boundary.

## Fixed local integration snapshot (2026-10-13)

Reader `ba39565ce7b3a8aab14ca86da4fa4c3ca140f007`, SDK
`7fcd3b34c108f28c086ade3b433924022dbc0998` and Simulator
`1915ee0a15564c3f49d74fa2334f773f282c5364` are the upstream inputs against
CrossMux base `83b0f810c8628701456e028c2d8566a9be149755`. Validation uses
reviewed source exports and their recorded Git tree fingerprints. This local
rehearsal does not commit, publish, flash, or change the Nightly/OTA registry.
Formal publication needs real dependency commits and renewed validation.

Keep the pioarduino 6.2.0 setup/preparation, CJK embedded fonts and the existing
Waveshare-only reader build/release matrix. Incoming SDK board adapters do not
add maintained reader targets to this fork. Preserve the selected profile's
effective loop-stack configuration when integrating reader or SDK changes.
Verify WeRead and other deep loop call chains with stack high-water logs; a
successful build does not establish that stack budget on hardware.

The documented `python scripts/patch_pioarduino_cache.py --prepare-platform`
step also repairs the pinned factory-image action. It invokes esptool through
the platform-managed Python interpreter (`-m esptool`) and propagates tool
failures and process-start exceptions to SCons. Check the actual image files
and packaging checksums; a printed success banner alone is insufficient.
