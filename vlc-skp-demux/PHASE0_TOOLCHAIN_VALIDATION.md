# Phase 0 — Toolchain Validation

Deliberately scoped to be low-effort with a clear pass/fail exit criterion,
**before** any `.skp`-specific code is trusted or debugged. The goal is to
isolate two kinds of problems that are easy to conflate later: "the build
toolchain/plugin-discovery pipeline doesn't work" vs. "our format-parsing
logic has a bug." Phase 0 proves the first category is *not* the problem,
so any issue found once real `.skp` logic (Phase 1+, `src/skp_demux.c` /
`src/skp_header.c`) is added can be trusted to be an actual logic bug, not
a build/environment red herring.

This does **not** use any of this repo's `src/` files. It uses VLC's own
official minimal example module, unmodified.

## Steps

1. **Install the toolchain** (Windows target, per the confirmed working
   precedent in `github.com/amCap1712/vlc-listenbrainz-plugin`):
   - MSYS2, then the mingw-w64 GCC toolchain inside it
   - `pkg-config` available inside the MSYS2 shell

2. **Get the VLC SDK.** Download `vlc-*-win64.7z` matching the VLC version
   you actually run day to day (VLC 3.x recommended for now — see the ABI
   note in `VLC_SKP_DEMUXER_RESEARCH_AND_ARCHITECTURE.md` §1.1). Unpack it;
   the `sdk/` folder inside contains the headers and import libraries.

3. **Point `PKG_CONFIG_PATH`** at the SDK's `sdk/lib/pkgconfig` (or
   equivalent) directory so `pkg-config --cflags --libs vlc-plugin` resolves
   without error. Confirm with:
   ```bash
   pkg-config --cflags vlc-plugin
   pkg-config --libs vlc-plugin
   ```
   Both must print real flags, not an error, before continuing.

4. **Build VLC's own official minimal/empty example module** (from VLC's
   own source tree or the Hacker Guide's "How To Write a Module" page) —
   not this repo's code. This isolates the test to "does the build+load
   pipeline work" with zero risk of a real bug in our own code muddying
   the result.

5. **Install it**: copy the built `.dll` into VLC's `plugins/` folder
   (subfolder doesn't matter much for an arbitrary test module, but
   matching the real target — `plugins/demux/` — is fine too since that's
   where the real plugin will eventually live).

6. **Force a plugin-cache rebuild and check the log:**
   ```
   vlc -vvv --reset-plugins-cache
   ```
   Look for your test module's name in the verbose log output, confirming
   VLC's module scanner found and loaded it.

## Exit criterion (pass/fail, no partial credit)

**Pass:** the trivial empty module appears in VLC's verbose log as
successfully loaded/registered.

**Fail:** anything else — build errors, missing `pkg-config` resolution,
module not found in the log, VLC crashing on cache rebuild. If this
happens, **stop here** and resolve it before writing or debugging any
`.skp`-specific code. Do not move on to Phase 1 with an unresolved Phase 0
failure — every problem found later will be ambiguous (toolchain vs.
logic) until this passes cleanly.

## Once Phase 0 passes

Only then move to Phase 1 (`src/skp_demux.c`'s `Open()` probe +
`src/skp_header.c`'s layout parser, both already sketched in this repo) —
see the phased plan in `VLC_SKP_DEMUXER_RESEARCH_AND_ARCHITECTURE.md` for
Phase 1's own exit criterion and beyond.
