# vlc-skp-demux

Out-of-tree VLC 3.0.2 demux plugin for the HomeKara `.skp` karaoke
container — plays `.skp` files natively, with full seeking and audio-track
switching, without any prior conversion to MKV. Companion to the two
research docs one level up in the project folder:

- `SKP_FORMAT_AND_RECONSTRUCTION_GUIDE.md` — the `.skp` format itself
  (fully reverse-engineered; this plugin's parsing logic is a direct C
  port of it, not a re-derivation)
- `VLC_SKP_DEMUXER_RESEARCH_AND_ARCHITECTURE.md` — why a plugin (not a
  fork), the two candidate architectures, the full 6-phase plan, risk
  register
- `ARCHITECTURAL_PLAN.md` (one level up) — the authoritative, up-to-date
  phase-by-phase status and history of every bug found/fixed along the way

## Status

Phases 0-4 are done: the plugin builds on MSYS2/mingw-w64 against a real
VLC 3.0.2 SDK, and real playback testing (including a 4+ minute
continuous-playback soak test) has confirmed working video + multi-track
audio with no glitching, seeking, pause/resume, an accurate live
playhead, and scrub/track-switch responsiveness close to a converted MKV
of the same content. See `ARCHITECTURAL_PLAN.md` for the full history of
what broke and how each fix was root-caused — worth reading before
touching `src/skp_demux.c` again.

Phase 5 (packaging & distribution) is in progress -- see `INSTALL.md`
(end-user setup) and `RELEASE_NOTES.md` (what works / known limitations
for the first `v0.1.0` release). The one remaining step is a clean
release build (`make clean && make`) on a real Windows/MSYS2 machine to
produce the final `.dll`.

## Source layout

| File | Role |
|---|---|
| `src/skp_header.h` / `.c` | Parses the `.skp` byte layout: magic probe, header offset, EBML vint decode, MKV segment-end walk, top-level Cues detection, ftyp boundary search, variable audio-track-count handling (0/1/2/N), and up-front corrupt/truncated/cloud-placeholder file detection. Operates on VLC's `stream_t` via seek+read, not a whole-file buffer. |
| `src/skp_substream.c` / `.h` | Byte-range-clipped `stream_t` wrapper handed to each child demuxer, plus the "hidden region" mechanism that lets the video range's trailing Cues element stay reachable for real SeekHead-driven seeking while still being invisible to the crash-prone sequential Cluster walk. |
| `src/skp_esout.c` / `.h` | `es_out_t` wrapper given to every child demuxer: forwards ES data untouched but swallows each child's own PCR assertions (this plugin drives one shared wall-clock PCR itself) and lies about track-selection state so unselected audio children keep demuxing instead of dying. |
| `src/skp_demux.c` | The module itself: `Open()` spawns one child `mkv` demux over the video range and one child `mp4` demux per audio track; `Demux()` drives the shared PCR and round-robins pumping each child; `Control()` handles seeking, pause/resume, and time/position reporting. |
| `Makefile` | OS-detecting (`uname`-based: macOS/Linux/Windows), builds against `vlc-plugin` via pkg-config. Validated repeatedly on Windows/MSYS2/mingw-w64; Linux/macOS branches are unvalidated (documentation-only). |
| `PHASE0_TOOLCHAIN_VALIDATION.md` | Platform-agnostic Phase 0 goal/exit criterion. |
| `BUILD_AND_TEST.md` / `BUILD_AND_TEST_MACOS.md` | Exact copy-pasteable terminal commands, per platform. |
| `test/` | Placeholder for a headless smoke-test harness and sample `.skp` test files (not yet populated). |

## Building

See `BUILD_AND_TEST.md` for the full Windows/MSYS2 walkthrough (the
platform this plugin has actually been built and tested on). Short
version once the VLC SDK's pkgconfig directory is on `PKG_CONFIG_PATH`:

```
make
make install
vlc -vvv --reset-plugins-cache
```

## Known open items

- Real playback testing has only exercised a 0-track and a 2-track
  `.skp` sample. 4+-track files (duet/male-only/female-only/backing-track
  variants, confirmed to exist in the wild) are structurally supported
  (`SKP_MAX_AUDIO_TRACKS` = 8, no code hardcodes a track count) but not
  yet tested against a real sample.
- Corrupt/truncated/cloud-placeholder detection in `skp_parse_layout()`
  is implemented but not yet exercised against a real corrupt file.
