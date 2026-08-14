# Architectural Plan & Next Steps: Real-Time VLC `.skp` Demuxer Plugin

Status as of 2026-08-07. This is the consolidated, authoritative plan for
the plugin going forward — it supersedes nothing in
`VLC_SKP_DEMUXER_RESEARCH_AND_ARCHITECTURE.md` (that document remains the
full research record, including the Architecture A vs. B evaluation and
risk register) but is the version to hand to anyone picking up
implementation work from here.

## 1. Executive Summary & Architecture Selection

To play proprietary HomeKara `.skp` files in real time within VLC —
without batch conversion or a custom VLC fork — this project uses VLC's
officially supported out-of-tree plugin system.

Based on the format analysis and VLC's public ABI capabilities, the
chosen approach is **aggregator-demux with sub-demux chaining**
(Architecture A, selected over the `stream_extractor` alternative — see
Part 1.3 of the research doc for why):

- **The plugin (`skp_demux`)**: registers as a standard VLC demuxer
  module with a capability score high enough that VLC tries it for files
  matching the `"HomeKara"` magic header.
- **Layout parsing**: uses the C-ported header/layout parser
  (`vlc-skp-demux/src/skp_header.c`) to determine the exact byte
  boundaries of the embedded Matroska (MKV) video track and the
  subsequent independent M4A audio tracks.
- **Stream chaining**: spawns internal sub-demuxers for the identified
  byte ranges, merging the resulting elementary video and dual audio
  streams into VLC's `es_out` so the UI natively presents a single video
  stream with two selectable audio tracks.

## 2. Development Roadmap (6 Phases)

### Phase 0 — Toolchain & Build Validation

**Objective:** confirm the local compilation environment (MSYS2/mingw-w64
on Windows) can successfully build and load an empty out-of-tree module
into VLC before writing any format-specific logic.

**Status:** DONE. MSYS2/mingw-w64 out-of-tree build pipeline validated
against a real VLC 3.0.2 SDK, including the `MODULE_STRING`/`VLC_MODULE_NAME`/
`N_()`/`poll()`-via-`WSAPoll()` shims and correct link ordering (`.o`
files before `-lvlccore`). See `BUILD_AND_TEST.md`.

### Phase 1 — Probe & Header Integration

**Objective:** hook `src/skp_header.c` into the module's `Open()`
callback.

**Status:** DONE. Byte offsets cross-validated exactly against the Python
oracle (`batch_extract_skp.py`) on a real sample file, including a genuine
off-by-16-bytes bug found and fixed (`video_end` was using the ftyp
padding-search result instead of the true EBML Segment boundary).

### Phase 2 — Single-Stream Video MVP

**Objective:** implement stream-slicing for the embedded MKV video range
and chain VLC's native Matroska demuxer to render the video portion in
real time.

**Status:** DONE. `skp_substream.c` (byte-range-clipped `stream_t`
wrapper) and child `demux_New()` spawning in `skp_demux.c`'s `Open()`
confirmed working via real playback testing.

### Phase 3 — Dual Audio Track Integration (full parity)

**Objective:** chain sub-demuxers for the accompanying M4A audio tracks,
mapping them to `es_out` with correct metadata labels (`Original
(Vocal)` and `Karaoke (Backing Track)` — same labels and native track
order already used by `batch_extract_skp.py`'s muxing logic, so behavior
stays consistent with the existing converted-file toolkit).

**Status:** DONE (functionally). Real-time dual-audio playback and track
switching both confirmed stable via real playback testing, after working
through several serious bugs -- all documented in `skp_demux.c`'s own
comments and worth reading before touching this file again:
- Three sequential broken PCR/pacing designs (shared es_out clock fight,
  then video-authoritative/audio-unthrottled, before landing on
  self-driven wall-clock PCR + PCR-swallowing `skp_esout_slave_t` for
  every child).
- A VLC 3.0.2 mkv-module limitation: `matroska_segment.cpp`'s `BlockGet()`
  unconditionally throws when its linear Cluster walk reaches an inline
  top-level `KaxCues` element ("find KaxCues FIXME"). Fixed by scanning
  for and excluding any top-level Cues element from the video byte range
  handed to the child (`skp_find_top_level_cues()` in `skp_header.c`).
- A VLC 3.0.2 mp4-module limitation: `mp4.c`'s `DemuxMoov()` skips any
  track that isn't currently `ES_OUT_GET_ES_STATE`-selected once the
  stream reports seekable -- the non-default audio track would die
  permanently within its first call. Fixed by having
  `skp_esout_slave_t` always report "selected" regardless of VLC's real
  track-selection UI state.
- A related mp4-module limitation: `DemuxMoov()` advances its own
  internal fake "movie time" by a fixed `DEMUX_INCREMENT` (250ms) on
  every call, unconditionally -- since we swallow its real PCR, calling
  it in a fast unthrottled burst (as VLC's initial buffering phase does)
  makes that internal clock race past the track's real duration and hit
  a false EOF. Fixed with a per-child real-time pump-rate limiter
  (`SKP_CHILD_PUMP_MIN_INTERVAL`, audio-only -- do NOT apply this to
  video, mkv has no equivalent per-call synthetic-clock model and needs
  pumping near every ~16ms for 60fps, not once per 250ms).

**Resolved follow-ups from real-world testing after the above landed:**
- Play/Pause was completely unresponsive: `DEMUX_SET_PAUSE_STATE` wasn't
  handled at all (fell through to `default: return VLC_EGENERIC`). Fixed
  by implementing it properly, including shifting `i_pcr_start_mdate`
  forward by the paused duration on resume so our wall-clock PCR doesn't
  jump forward by however long the pause lasted.
- Cues-exclusion (the Phase 3 mkv-crash fix above) had an unintended
  side effect: it also hid Cues from mkv's own legitimate SeekHead-driven
  random-access lookup, not just its crash-prone sequential walk, costing
  real seek precision/speed and very likely causing at least one observed
  garbage/out-of-range decoder timestamp. Fixed with a more surgical
  `video_hide_from` mechanism in `skp_substream.c`: the full true byte
  range (including Cues) is exposed again, but sequential Read()-driven
  advancement into the Cues region still hits a clean fake-EOF, while an
  explicit Seek() into that same region (matching exactly how mkv's
  `LoadSeekHeadItem()` behaves: seek in, read the whole element, seek
  back out) is allowed through. Gets crash-safety AND real Cues-based
  seeking.
- Playhead/remaining-time never updated (or, worse, pinned near 100%
  immediately after any seek): traced to mkv's own `EnsureDuration()`
  duration probe (which only runs successfully once Cues loads, per the
  fix above) polluting the same `track.i_last_dts` bookkeeping its
  `Demux()` uses to compute `DEMUX_GET_TIME`'s answer. Fixed by no longer
  trusting the video child's own GET_TIME/GET_POSITION at all -- Control()
  now computes both directly from this plugin's own already-reliable
  wall-clock PCR (`i_pcr_start_mdate`) instead.
- Scrub/track-switch responsiveness: root-caused to VLC's default local-
  file caching (1000ms), which forces a full Buffering-0%-to-100% refill
  on every seek/switch -- NOT slow data delivery on this plugin's part
  (directly measured: full post-seek pipeline, including 60 real video
  frames, delivers in single-digit milliseconds). Fixed by having
  `Control()`'s `DEMUX_GET_PTS_DELAY` report a small delay instead of
  forwarding to the video child. Confirmed via real testing: scrubbing is
  now as instant as a converted, non-aggregated MKV of the same content.
  **Follow-up regression, found during the Phase 5 release-build retest:**
  the first version of this fix reported 100ms, which introduced
  intermittent audio glitching/muting during ordinary steady-state
  playback (video stayed smooth; scrubbing "fixed" it, since a seek
  force-resets the audio pump timer). Root cause: audio children are only
  pumped once per `SKP_CHILD_PUMP_MIN_INTERVAL` (250ms -- see that
  constant's own comment for why it can't safely go lower), so a 100ms
  buffer left no margin and occasionally ran dry between pumps. Fixed by
  defining the reported delay as `SKP_CHILD_PUMP_MIN_INTERVAL + 150ms`
  (400ms total) instead of an independent constant, so it's structurally
  tied to, and always stays above, the audio pump floor.
  **Second follow-up regression, found immediately after the above:**
  raising the buffer margin only slowed the glitching down, it didn't
  eliminate it -- audio still glitched/muted after roughly 30s of
  continuous playback. Real root cause was a separate bug in the pump
  scheduler itself (`Demux()`'s audio loop): each pump rescheduled its own
  "last pumped" anchor to `mdate()` (the actual, slightly-late firing
  time, due to ordinary per-cycle scheduling jitter) instead of advancing
  it by a fixed step from where it was. Since the mp4 child's own internal
  fake clock (see `SKP_CHILD_PUMP_MIN_INTERVAL`'s comment) always advances
  by EXACTLY 250ms per call regardless of how much real time actually
  elapsed, that small per-cycle overshoot compounded across hundreds of
  cycles, pushing audio further and further behind real wall-clock time
  the longer playback ran -- until the accumulated deficit exceeded the
  buffer margin and audio audibly dropped out, consistent with the ~30s
  delay before it first appeared. An intermediate fix rescheduled with
  `+= SKP_CHILD_PUMP_MIN_INTERVAL` from the previous anchor instead of
  snapping to "now", which slowed the drift but was itself still
  open-loop (an accumulator built from a chain of previous
  approximations, just a better-behaved one). **Real fix:** replaced the
  whole scheduler with a closed-loop design -- `demux_sys_t` now tracks a
  plain pump COUNT per audio track (`i_audio_pump_count[]`) instead of a
  timestamp, and every `Demux()` cycle recomputes the target pump count
  fresh from the plugin's own already-authoritative wall-clock PCR
  (`elapsed_time / SKP_CHILD_PUMP_MIN_INTERVAL`) rather than extending a
  running total -- there is no accumulator left to drift, by
  construction. A bounded catch-up loop
  (`SKP_CHILD_PUMP_MAX_CATCHUP_PER_CYCLE` = 4/cycle) closes any real gap
  (after a seek, or a genuine stall) gradually rather than in one burst,
  and `SeekAllTo()` now syncs the counter directly to the post-seek
  position instead of resetting to 0, avoiding a needless catch-up burst
  on deep seeks. With drift eliminated structurally rather than just
  buffered against, `SKP_PTS_DELAY_US` was brought back down from 400ms
  to 300ms (250ms pump floor + 50ms margin) to restore scrub snappiness.
  Confirmed via real playback testing: audio stable through 4+ minutes of
  continuous playback (previously glitched around the 30s mark), with
  scrub/switch responsiveness reported as an acceptable compromise --
  not quite as instant as the original untested 100ms value, but close,
  and crucially glitch-free this time.

### Phase 4 — Robustness & Edge Cases

**Objective:** handle variable audio track counts (0, 1, 2, or N tracks)
and graceful error recovery for truncated or cloud-synced placeholder
files.

**Exit criterion:** clean error logging and fallback behavior matching
the Python validation checks (the same corrupt/incomplete-file detection
already implemented in `scan_skp_fast()`/`parse_skp()`, e.g. the
on-disk-size-vs-read-size mismatch check for un-synced cloud files).

**Status:** mostly done. Seeking across aggregated child demuxers,
Play/Pause, playhead/time display, and scrub/switch responsiveness are
all confirmed working via extensive real playback testing (see above).
Corrupt/truncated/cloud-placeholder detection is implemented in
`skp_header.c`'s `skp_parse_layout()` (up-front tail-readability probe,
clear diagnostics at every EBML/Segment parse failure point) but not yet
exercised against a real corrupt/truncated sample file. Variable audio
track counts: 0/1/2 tracks are exercised by the format's own structure
(0 confirmed via the no-embedded-audio code path, 2 via the main sample
file); 4+ tracks (confirmed to exist in the wild -- duet/male-only/
female-only/backing-track variants) are structurally supported
(`SKP_MAX_AUDIO_TRACKS` = 8, nothing in `skp_demux.c` hardcodes a track
count) but NOT yet tested against a real 4-track sample file.

### Phase 5 — Packaging & Distribution (current step)

**Objective:** build a release binary (`skp_demux.dll`) and package clear
installation instructions for drop-in installation into VLC's `plugins/`
directory, so the plugin can be handed to someone else without them
needing MSYS2/mingw-w64 or a VLC SDK themselves.

**Status:** in progress. `vlc-skp-demux/Makefile` (validated repeatedly
on Windows/MSYS2/mingw-w64 throughout Phases 0-4 -- see its own header
comment) is the build path; nothing new needs inventing here, just
turning a proven dev build into a distributable release. Concrete steps:

1. Do a clean `make clean && make` release build and confirm the
   resulting `libskp_plugin.dll` matches what's already been tested.
   **NOT YET DONE** -- needs a real Windows/MSYS2 machine; this is the
   one remaining step that can't be done from here.
2. **DONE.** Version tagged as `0.1.0`, recorded via `set_version()` in
   `skp_demux.c`'s module descriptor (shows up in `vlc -vvv`'s module
   listing) and in `RELEASE_NOTES.md`. Explicitly scoped to VLC 3.0.2
   only -- other VLC 3.x point releases are called out as unverified in
   both `README.md` and `INSTALL.md`.
3. **DONE.** `INSTALL.md` -- short, end-user-facing install steps (copy
   the `.dll`, reset the plugin cache, plus the "All Files" / file-
   association workarounds for the Open dialog not listing `.skp`),
   kept separate from `BUILD_AND_TEST.md` (a developer/build guide, not
   an end-user one).
4. **NOT YET DONE.** Zip `libskp_plugin.dll` (once step 1 produces it) +
   `INSTALL.md` + `RELEASE_NOTES.md` + `SKP_FORMAT_AND_
   RECONSTRUCTION_GUIDE.md` (for context) into a single release archive.
5. **DONE.** `RELEASE_NOTES.md` -- what works, what's still unverified
   (4+-track and corrupt-file samples untested against real files, the
   Open-dialog limitation, VLC-3.0.2-only scope), and a short changelog
   of the notable bugs fixed along the way.

### Phase 6 — macOS Port

**Objective:** get this plugin building and playing back correctly on
macOS, alongside the existing Windows build -- NOT a rewrite. The actual
`.skp`-parsing/playback C code (`src/skp_*.c`/`.h`) was checked during
Phase 5 wrap-up and needs no changes for macOS: the only platform-
specific code in this codebase is a small `poll()`/`<winsock2.h>` shim
(needed because mingw-w64 doesn't expose a native `poll()`), and it's
already wrapped in `#ifdef _WIN32` in every file that needs it, so it
simply compiles out on macOS. This phase is entirely about the macOS
toolchain and platform-level verification, not porting logic.

**Why this is its own phase, not a quick add-on:** unlike Windows, which
has a downloadable prebuilt VLC SDK archive, macOS has no such SDK --
getting `vlc-plugin.pc`/headers requires building VLC itself from source
at least once (confirmed via VideoLAN's own `OutOfTreeCompile` docs, not
an assumption). Separately, this project's entire Windows development
history (Phases 3-4) is proof that "the code should be portable" and "it
actually plays back correctly on this platform" are very different
claims -- nearly every real bug found on Windows (the mkv-module Cues
crash, the mp4-module track-switch death, the audio pump-scheduler
drift) was a genuine VLC-module-level or platform-timing-level issue only
ever found through extended real playback testing, never through code
review alone. Since VLC's `mkv`/`mp4` demux modules are the same C++
source cross-platform, the FIXES for those bugs (already in `skp_demux.c`)
are expected to still be needed on macOS too -- but the specific TUNING
constants (`SKP_CHILD_PUMP_MIN_INTERVAL`, `SKP_PTS_DELAY_US`) were
derived from Windows/mingw-w64's real-time scheduling behavior
specifically and may need re-verifying, even if the underlying
closed-loop algorithm itself doesn't need to change.

**Status:** not started -- blocked on access to a real Mac to build and
test on. `BUILD_AND_TEST_MACOS.md` has been substantially expanded with
a full walkthrough (VLC-from-source build, Phase 0 empty-module sanity
check, then a real six-point playback checklist mirroring exactly the
bug-discovery sequence from this project's Windows history), but every
step in it is still marked "Unverified" until someone actually runs it.
Concrete steps, in order:

1. Confirm the macOS toolchain itself (`BUILD_AND_TEST_MACOS.md` steps
   0-2): build VLC 3.0.2 from source (not `master` -- this project's
   fixes were derived by reading 3.0.2's exact source, and a newer VLC
   version could have different `mkv`/`mp4` module behavior that needs
   its own investigation), get `vlc-plugin.pc` resolving via
   `pkg-config`, and confirm a trivial empty module builds and loads.
2. `make clean && make` this project's real `skp_demux.c` as-is against
   that SDK -- expect some small `.dylib`/macOS-specific build hiccups to
   fix (per the Makefile's own macOS branch, `-bundle -undefined
   dynamic_lookup` vs. `-shared`), but no logic changes.
3. Run the full six-point real playback checklist in
   `BUILD_AND_TEST_MACOS.md` section 3b against at least one real
   multi-track `.skp` file, INCLUDING a several-minutes-long continuous
   playback soak test (not just the first 30 seconds -- that's exactly
   how long the Windows audio-drift bug took to first appear).
4. If any of Phases 3-4's Windows-discovered bugs resurface, they almost
   certainly don't need re-diagnosing from scratch -- re-read
   `ARCHITECTURAL_PLAN.md`'s existing Phase 3/4 write-ups first, since
   the root causes are VLC-module-level and should transfer directly;
   only the numeric tuning constants are genuinely in question.
5. Once stable, extend Phase 5's packaging (`INSTALL.md`,
   `RELEASE_NOTES.md`, the release archive) to cover a macOS
   `libskp_plugin.dylib` alongside the existing Windows `.dll`.

## 3. Immediate Next Steps

1. **Execute Phase 0.** Build and test the provided skeleton module
   (VLC's own empty example, per `PHASE0_TOOLCHAIN_VALIDATION.md` —
   *not* `skp_demux.c` yet) against your target VLC SDK version to
   validate the build environment.
2. **Review sub-demux hooking.** Once Phase 0 passes, proceed to
   implement the child-demuxer spawning logic inside
   `vlc-skp-demux/src/skp_demux.c`'s `Demux()`/`Open()`, using VLC's
   internal stream-advancement APIs — this is Phase 2's core work, and
   the point where `src/input/demux.c` needs to actually be read against
   the real current VLC source before coding further.

## Reference documents

- `SKP_FORMAT_AND_RECONSTRUCTION_GUIDE.md` — full `.skp` byte-format spec
  and how it was reverse-engineered (ground truth for all parsing logic)
- `VLC_SKP_DEMUXER_RESEARCH_AND_ARCHITECTURE.md` — full research record:
  plugin architecture confirmation, Architecture A vs. B evaluation,
  proposed source tree, testing strategy, risk register
- `vlc-skp-demux/README.md` — skeleton code inventory: what's implemented
  vs. stubbed, file by file
- `vlc-skp-demux/PHASE0_TOOLCHAIN_VALIDATION.md` — step-by-step Phase 0
  instructions and exit criterion
