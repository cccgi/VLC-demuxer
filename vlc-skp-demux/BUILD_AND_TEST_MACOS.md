# Build & Test — macOS

`pacman` (MSYS2's package manager) doesn't exist on macOS — `BUILD_AND_TEST.md`
is Windows-only. This is the macOS equivalent, and the toolchain situation
is genuinely different, not just a different package manager:

**On Windows, VideoLAN ships a downloadable SDK archive
(`vlc-*-win64.7z`) containing prebuilt headers, import libraries, and the
`vlc-plugin.pc` pkg-config file — you just unpack it.**

**On macOS, no such SDK archive exists.** The official `.dmg`/`VLC.app`
download does not include `libvlccore` headers or `vlc-plugin.pc` — per
VideoLAN's own `OutOfTreeCompile` wiki page, those files only come from
installing VLC's *development package*, and on macOS that means building
VLC itself from source at least once to produce them. This is confirmed
directly in VideoLAN's docs, not an assumption — see Sources below.

This is a heavier lift than the Windows path. Budget real time for it —
this is not a "brew install vlc-dev" five-minute step, because no such
package exists on macOS.

## Status of this document

**Written from VideoLAN's own documentation, NOT yet confirmed against a
real macOS build.** Every step below marked "Unverified" is a specific,
named claim that needs checking empirically the first time someone
actually runs this on a Mac — that's exactly what Phase 6 (see
`ARCHITECTURAL_PLAN.md`) exists to do. Treat this whole document as a
well-researched starting point for that work, not a proven recipe.

Separately, and more reassuringly: **the actual `.skp`-parsing/playback C
code (`src/skp_*.c`/`.h`) has already been checked for portability and
needs NO changes for macOS.** The only Windows-specific code in this
codebase is the `poll()`/`<winsock2.h>` shim needed because mingw-w64
doesn't expose a native `poll()` (see the comment next to it in each
file) — and it's wrapped in `#ifdef _WIN32` in all four headers/sources
that need it (`skp_demux.c`, `skp_header.h`, `skp_substream.h`,
`skp_esout.h`), so it simply compiles out entirely on macOS. Everything
else is standard C and public VLC APIs. So this whole document is about
getting a working macOS VLC SDK and toolchain, not about porting logic —
once `pkg-config --cflags vlc-plugin` resolves cleanly, `make` should
just work against the exact same `src/` files already used for the
Windows build.

**This project's own Windows development history (see
`ARCHITECTURAL_PLAN.md`'s Phase 3/4 sections) surfaced several real bugs
in VLC 3.0.2's own `mkv`/`mp4` demux modules** — not this project's code,
VLC's own bundled modules, which are the same C++ source on every
platform VLC ships for. That means the fixes for them (the Cues-crash
workaround, the `ES_OUT_GET_ES_STATE` lie, the per-child pump-rate
limiter, the closed-loop audio scheduler) are almost certainly still
NEEDED on macOS too, since they're not Windows-specific fixes — but this
has never been directly confirmed on macOS, and it's plausible (though
unconfirmed) that macOS's audio/video decode pipeline has different
enough real-time characteristics that the *tuning* (specifically
`SKP_CHILD_PUMP_MIN_INTERVAL` and `SKP_PTS_DELAY_US` in `skp_demux.c`)
needs re-verifying, even if the underlying fixes themselves transfer
directly. Budget real playback testing time for this, not just a build
check — this project's Windows history is proof that "it builds and
probes correctly" is a long way from "it plays back correctly," and nearly
every real bug found here (the mkv crash, the audio track-switch death,
the audio drift) was only ever found through extended real playback
testing, never through code review alone.

## 0. Prerequisites

- **Xcode (the full app from the App Store, not just Command Line
  Tools)**. VideoLAN's macOS compile guide is explicit that building VLC
  itself requires full Xcode — Command Line Tools alone is called out as
  unsupported for this.
- **Homebrew**, for `git`/`python3`/`pkg-config` and general convenience —
  but VideoLAN's docs warn to keep Homebrew *out of your PATH* during the
  actual VLC contrib/source build (to avoid its libraries conflicting with
  VLC's own "contribs" system). Only relevant during step 2 below.
- Confirm Xcode (not just CLT) is selected:
  ```bash
  xcode-select --print-path
  # must print .../Xcode.app/Contents/Developer, not .../CommandLineTools
  xcrun clang    # should print "clang: error: no input files" (i.e. it runs)
  ```

## 1. Build VLC from source (this is what produces the SDK files you need)

```bash
git clone https://code.videolan.org/videolan/vlc.git vlc
cd vlc
```

**Unverified — confirm in Phase 6:** this project has only ever been
built/tested against VLC **3.0.2** specifically (see `README.md` /
`RELEASE_NOTES.md`) — every VLC-module-level bug documented in
`ARCHITECTURAL_PLAN.md` was root-caused by reading that exact version's
source (`https://raw.githubusercontent.com/videolan/vlc/3.0.2/...`).
Building the current `master`/latest tag instead of checking out the
`3.0.2` tag specifically risks those fixes not applying cleanly (VLC's
`mkv`/`mp4` modules may have changed) or new, different bugs existing
instead. Strongly prefer:

```bash
git checkout 3.0.2
```

before proceeding, unless a deliberate decision is made to target a
newer VLC version instead (which would itself need the same kind of
real-source-reading investigation this project's Windows history
required, redone against whatever version is chosen).

```bash
mkdir build && cd build

# Prebuilt contribs (much faster than building all 3rd-party libs from
# source). Omit -c below to use prebuilt contribs; add -c only if you
# specifically need to rebuild them from source.
../extras/package/macosx/build.sh
```

This produces `VLC.app` inside `build/`, and — more importantly for our
purposes — an internal build tree containing the headers and, once
installed, the `vlc-plugin.pc` file this project's `Makefile` needs.

To actually get `vlc-plugin.pc` installed somewhere `pkg-config` can find
it, do a real `make install` into a local prefix rather than only
building the `.app` bundle:

```bash
# from the build/ directory created above, after build.sh has run once
# (so all the configure/contrib setup already happened):
make install DESTDIR="$HOME/vlc-sdk-macos"
```

**Unverified — confirm in Phase 6:** the exact location of `vlc-plugin.pc`
inside that install tree hasn't been checked against a real build yet in
this project. Look for it with:

```bash
find "$HOME/vlc-sdk-macos" -name 'vlc-plugin.pc'
```

Once found, point `PKG_CONFIG_PATH` at its containing directory:

```bash
export PKG_CONFIG_PATH="$(dirname "$(find "$HOME/vlc-sdk-macos" -name 'vlc-plugin.pc')")"
pkg-config --cflags vlc-plugin   # must print real flags, not an error
pkg-config --libs vlc-plugin
```

If this doesn't resolve cleanly, stop here and fix it — this is exactly
the "toolchain problem, not `.skp`-logic problem" Phase 0 exists to
isolate before writing/debugging any format-specific code.

## 2. Phase 0 — empty module sanity check

Same idea as the Windows doc: build and load a trivial no-op module
first, independent of this repo's `skp_*` sources, so a failure here is
unambiguous.

```c
// phase0_empty.c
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

```bash
cc -std=gnu11 -Wall -O2 -fPIC $(pkg-config --cflags vlc-plugin) \
   -bundle -undefined dynamic_lookup $(pkg-config --libs vlc-plugin) \
   phase0_empty.c -o libskp_phase0_empty_plugin.dylib
```

**Unverified — confirm in Phase 6:** `-bundle -undefined dynamic_lookup`
is the conventional macOS clang/ld flag combination for a dlopen()-style
loadable module (the same pattern Python C extensions use), used here
because it's the closest documented analogue to `-shared` on Linux/Windows
for this kind of plugin. Whether VLC's own macOS module loader expects
exactly this, or something else VLC's own build system does differently
internally, is genuinely not confirmed yet — if this step fails to link
or VLC refuses to load the resulting `.dylib`, that's the first thing to
investigate.

### Loading it — prefer `VLC_PLUGIN_PATH` over copying into VLC.app

Don't copy plugin files directly into `/Applications/VLC.app/Contents/MacOS/plugins/`
as a first move: **writing into a signed `.app` bundle invalidates its
code signature**, which can cause Gatekeeper to refuse to launch VLC
afterward (macOS's signature enforcement has gotten stricter release over
release). Use the environment variable VLC provides for exactly this
instead:

```bash
mkdir -p ~/vlc-external-plugins/demux
cp libskp_phase0_empty_plugin.dylib ~/vlc-external-plugins/demux/

VLC_PLUGIN_PATH=~/vlc-external-plugins /Applications/VLC.app/Contents/MacOS/VLC -vvv --reset-plugins-cache
```

**Unverified — confirm in Phase 6:** `VLC_PLUGIN_PATH` supporting an
*additional* external plugin search path (rather than only ever
overriding the built-in one) is the expected VLC 3.x behavior per general
VLC documentation, but hasn't been confirmed against your specific VLC
version yet. If it doesn't pick up the module, the fallback is copying
into the app bundle and then re-signing it locally:

```bash
cp libskp_phase0_empty_plugin.dylib "/Applications/VLC.app/Contents/MacOS/plugins/demux/"
xattr -cr /Applications/VLC.app
codesign --force --deep --sign - /Applications/VLC.app
```

(Ad-hoc re-signing like this is fine for local development; it just
means the app is no longer signed by VideoLAN's real certificate, which
is expected and harmless for a dev build you're running yourself.)

**Exit criterion:** the verbose log (grep for `skp` or `SKPPhase0`) shows
the module being scanned/loaded during the plugin-cache rebuild. If it
crashes, doesn't appear, or the build itself fails, resolve that before
touching `skp_demux.c`.

## 3. Build and test the real plugin

Unlike when this document was first written, `skp_demux.c` is now a
COMPLETE, feature-full demuxer (see `ARCHITECTURAL_PLAN.md` — Phases 0-4
are all done on Windows), not a Phase-1-only probe stub. So once the
toolchain from steps 0-2 above is confirmed working, the realistic test
plan here is full real playback testing, not just a byte-range-probe
log check.

```bash
cd /path/to/vlc-skp-demux
make clean && make        # produces libskp_plugin.dylib
```

Load it via `VLC_PLUGIN_PATH` (recommended, avoids touching the app
bundle):

```bash
mkdir -p ~/vlc-external-plugins/demux
cp libskp_plugin.dylib ~/vlc-external-plugins/demux/
VLC_PLUGIN_PATH=~/vlc-external-plugins /Applications/VLC.app/Contents/MacOS/VLC -vvv --reset-plugins-cache
```

(Or `make install`, which copies to `~/Library/Application Support/org.videolan.vlc/plugins/demux`
by default — see the Makefile's own `VLC_PLUGIN_DEST` default for macOS.)

### 3a. Probe/layout check (quick, do this first)

```bash
VLC_PLUGIN_PATH=~/vlc-external-plugins /Applications/VLC.app/Contents/MacOS/VLC -vvv "/path/to/song.skp" 2>&1 | grep -i skp
```

The logged video/audio byte ranges should match
`batch_extract_skp.py --scan-only`'s output for the same file exactly.
This alone does NOT confirm playback works — it only confirms the file
format detection and layout parsing (`skp_header.c`) are working, which
is platform-independent logic anyway (no VLC `stream_t`/demux-specific
code involved in the actual byte-math). The real test is 3b below.

### 3b. Real playback test (do this before trusting a macOS build)

Open a real `.skp` file in the VLC GUI (or `VLC.app`'s CLI with the
`VLC_PLUGIN_PATH` prefix above) and manually verify, in this order —
this mirrors exactly the bug-discovery sequence from this project's
Windows development history, since each of these was a REAL bug found
only through hands-on testing, not code review:

1. **Video plays, audio is audible on the default track.** (Confirms the
   basic child-demuxer spawning and PCR pacing work at all.)
2. **Switch to the other audio track (and back).** Audio should keep
   playing on the newly selected track with no dropout. (This exact
   behavior was broken on Windows by an mp4-module bug — see
   `ARCHITECTURAL_PLAN.md`'s Phase 3 section, "`ES_OUT_GET_ES_STATE`" fix
   — before being fixed. If this breaks on macOS, that fix is the first
   place to check, since it depends on VLC's own mp4.cpp/mp4.c behavior,
   which should be identical cross-platform, but hasn't been confirmed.)
3. **Scrub/seek around the timeline**, including seeking into the later
   part of the file (past any embedded Cues element). Should not crash,
   freeze, or show a garbage/out-of-range timestamp. (Broken on Windows
   by a VLC 3.0.2 mkv-module crash on inline top-level Cues elements —
   see the same Phase 3 section.)
4. **Watch the playhead/remaining-time display** during normal playback
   AND immediately after a seek. Should move smoothly and match what's
   actually playing, not freeze or jump toward the end. (Broken on
   Windows by an `EnsureDuration()`-pollution bug in VLC's mkv module.)
5. **Play/Pause** should respond immediately.
6. **Let it play continuously for AT LEAST 4-5 minutes**, watching/
   listening for any audio glitching or muting. Do not shortcut this
   step — the most recently fixed Windows bug (an audio pump-scheduler
   drift) was invisible in the first 30 seconds of any test and only
   showed up with sustained playback. If glitching appears on macOS
   despite the closed-loop scheduler fix already being in `skp_demux.c`,
   the `SKP_CHILD_PUMP_MIN_INTERVAL` (250ms) and `SKP_PTS_DELAY_US`
   (300ms) constants are the first things to reconsider — they were
   tuned against Windows/mingw-w64's real-time scheduling behavior
   specifically, and macOS's may differ enough to need different values,
   even though the underlying closed-loop algorithm itself should not
   need to change.

**Exit criterion for Phase 6:** all six checks above pass on a real
macOS + VLC 3.0.2 setup, with at least one real multi-track `.skp` file.
Only then should a macOS build be considered as reliable as the existing
Windows one.

## Recommended shortcut for iterating on the C parsing logic itself

Because the macOS VLC-SDK build above is slow to redo, and
`src/skp_header.c`'s logic doesn't actually depend on anything
VLC-specific once you strip out the `stream_t` calls, consider writing a
small standalone CLI test harness (a `main()` that opens a file with
plain `fopen`/`fseek` instead of `vlc_stream_*`, calling the same parsing
functions) to validate the parsing logic against real `.skp` files and
the Python oracle quickly, without a full VLC rebuild each time. This
isn't set up yet in this repo — worth doing before sinking more time into
the full macOS SDK build if the parsing logic itself still needs
debugging (unlikely at this point, since it's identical, already-tested
code shared with the Windows build, but worth knowing about as an option
either way).

## Sources

- [OutOfTreeCompile — VideoLAN Wiki](https://wiki.videolan.org/OutOfTreeCompile/) — confirms `vlc-plugin.pc`/headers aren't bundled with ordinary VLC installs and must come from a real dev/install tree
- [macOSCompile — VideoLAN Wiki](https://wiki.videolan.org/MacOSCompile) — official macOS build-from-source steps (Xcode requirement, `build.sh`, contrib system)
