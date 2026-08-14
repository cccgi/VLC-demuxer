# Build & Test — MSYS2 / mingw-w64

Exact commands for Phase 0 (toolchain validation) and Phase 1 (probe
build + real-file test). Run everything inside the **MSYS2 MINGW64**
shell specifically (not the plain MSYS2 or UCRT64 shell — the mingw-w64
GCC in MINGW64 is what produces a DLL VLC's own (mingw-built) binary can
load).

## 0. One-time environment setup

```bash
# Install the toolchain (run once, from an MSYS2 shell)
pacman -Syu                      # update package DB, may ask to restart the shell
pacman -S --needed \
  mingw-w64-x86_64-toolchain \
  mingw-w64-x86_64-pkg-config \
  make unzip

# Download the VLC SDK matching the VLC version you run day-to-day
# (VLC 3.x recommended for now -- see ABI note in
# VLC_SKP_DEMUXER_RESEARCH_AND_ARCHITECTURE.md §1.1). From
# https://get.videolan.org/vlc/ grab vlc-3.0.x-win64.7z (or the .zip
# variant if you don't have 7z), then:
mkdir -p ~/vlc-sdk
cd ~/vlc-sdk
# unpack the archive you downloaded here, e.g.:
#   7z x /path/to/vlc-3.0.21-win64.7z
# The sdk/ folder inside is what matters.

# Point pkg-config at the SDK. Add this to ~/.bashrc (MSYS2 home) to
# persist it across sessions:
export PKG_CONFIG_PATH="$HOME/vlc-sdk/vlc-3.0.21/sdk/lib/pkgconfig"

# Confirm it resolves -- BOTH commands must print real flags, not an error:
pkg-config --cflags vlc-plugin
pkg-config --libs vlc-plugin
```

If `pkg-config --exists vlc-plugin` fails, stop here and fix
`PKG_CONFIG_PATH` before doing anything else — every step below assumes
it already works.

## 1. Phase 0 — empty module sanity check (do this BEFORE building skp_demux)

This isolates "does the build/install/plugin-cache pipeline work" from
"does our `.skp` code work." Use VLC's own minimal example module, not
this repo's sources, for this step. If you don't have a copy of VLC's
`modules/demux/subtitle.c`-style empty example handy, this 15-line
stand-in serves the same purpose — save it as `phase0_empty.c` next to
this file:

```c
#include <vlc_common.h>
#include <vlc_plugin.h>

static int Open(vlc_object_t *p_this)
{
    msg_Info(p_this, "skp phase0 empty module: loaded successfully");
    return VLC_EGENERIC; /* decline to actually handle anything */
}

vlc_module_begin()
    set_shortname("SKPPhase0")
    set_description(N_("SKP Phase 0 toolchain check (no-op)"))
    set_capability("demux", 0)
    set_callbacks(Open, NULL)
vlc_module_end()
```

Build and install it:

```bash
gcc -std=gnu11 -Wall -O2 -fPIC $(pkg-config --cflags vlc-plugin) \
    -shared -Wl,--no-undefined $(pkg-config --libs vlc-plugin) \
    phase0_empty.c -o libskp_phase0_empty_plugin.dll

cp libskp_phase0_empty_plugin.dll "/c/Program Files/VideoLAN/VLC/plugins/demux/"

vlc -vvv --reset-plugins-cache
```

**Exit criterion:** the verbose log output includes a line referencing
`skp_phase0_empty` (or `SKPPhase0`) being scanned/loaded during the
plugin cache rebuild. If VLC crashes, the module doesn't appear, or the
build itself fails, stop and fix the environment before moving on —
don't proceed to `skp_demux.c` with an unresolved Phase 0 failure.

Once confirmed, remove the throwaway module so it doesn't linger
alongside the real plugin:

```bash
rm "/c/Program Files/VideoLAN/VLC/plugins/demux/libskp_phase0_empty_plugin.dll"
```

## 2. Phase 1 — build the real skp_demux plugin

```bash
cd /path/to/vlc-skp-demux
make clean
make
```

Expected output: `libskp_plugin.dll` in the current directory, no
compiler errors. Warnings are worth reading (the Makefile builds with
`-Wall -Wextra`) but not necessarily blocking at this stage.

Install it and force a plugin-cache rebuild:

```bash
make install
vlc -vvv --reset-plugins-cache
```

Check the log for `skp_demux` (or `SKP`) being registered as a `demux`
module, with no load errors.

## 3. Test against a real `.skp` file

```bash
vlc -vvv "/path/to/some/song.skp" 2>&1 | grep -i skp
```

**Phase 1 exit criterion:** the log shows lines like:

```
skp: video range [0x..., 0x...), N audio track(s), K unaccounted trailing byte(s)
skp: audio track 0 range [0x..., 0x...)
skp: audio track 1 range [0x..., 0x...)
```

Cross-check these exact byte offsets against the Python oracle for the
*same file*:

```bash
python3 ../scan_skp_fast_cli.py "/path/to/some/song.skp"
# or, if you don't have a standalone CLI wrapper yet, run the existing
# scan-only mode over a folder containing just this one file:
python3 ../batch_extract_skp.py "/path/to/some/song.skp" /tmp/skp_scan --scan-only
cat /tmp/skp_scan/_batch_report.csv
```

The `video_bytes_approx`, `track_count`, and `unaccounted_bytes` columns
in the CSV should match what `skp_demux` logged. Any mismatch is a real
bug in the C port (`src/skp_header.c`) to fix before moving on to
Phase 2 — do not proceed with a known offset mismatch.

Note: playback itself will NOT work yet at this stage. VLC should show
an error like "no suitable demux module" or a blank/failed player window
after the log lines above appear — that's expected. `Demux()` is still a
stub that returns EOF immediately (see the TODOs in `src/skp_demux.c`);
real playback starts in Phase 2.

## Troubleshooting quick-reference

| Symptom | Likely cause |
|---|---|
| `pkg-config: command not found` | `mingw-w64-x86_64-pkg-config` not installed, or wrong MSYS2 shell (must be MINGW64) |
| `Package vlc-plugin was not found` | `PKG_CONFIG_PATH` not pointing at the SDK's `sdk/lib/pkgconfig` |
| Undefined reference to `vlc_entry__...` at link time | SDK/VLC version mismatch, or missing `-shared` in `LDFLAGS` |
| Module builds but never appears in `vlc -vvv` log | Wrong `plugins/demux/` path (see `VLC_PLUGIN_DEST` override in the `Makefile`), or plugin cache not actually reset |
| `skp_demux` never even gets tried on the file | Capability score too low / VLC's own demuxers claiming the file first — check the log for what handled it instead |
