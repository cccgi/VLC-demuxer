# Release Notes

## v0.1.0 — first release

Built and tested against VLC 3.0.2 on Windows/MSYS2/mingw-w64. See
`INSTALL.md` for end-user setup, `BUILD_AND_TEST.md` for building from
source, and `ARCHITECTURAL_PLAN.md` for the full development history.

### What works

- Native playback of HomeKara `.skp` karaoke files — no prior conversion
  to MKV required.
- Video plays smoothly; all embedded audio tracks are independently
  selectable and switchable during playback without dropouts.
- Seeking/scrubbing anywhere in the file, with an accurate, live-updating
  playhead and remaining-time display.
- Play/Pause responds immediately.
- Corrupt, truncated, or not-fully-downloaded (cloud-sync placeholder)
  `.skp` files are detected up front with a clear, actionable error
  message instead of crashing VLC.
- Handles a variable number of embedded audio tracks (0, 1, 2, or more —
  real HomeKara files can have 2 tracks, or 4+ for duet/male-only/
  female-only/backing-track variants).

### Known limitations

- Only verified against real `.skp` samples with 0, 1, or 2 audio tracks.
  4+-track files are structurally supported but not yet tested against a
  real sample.
- Corrupt/truncated-file detection is implemented but not yet exercised
  against a real corrupted sample file.
- Scrub/seek and audio-track-switch responsiveness is close to, but
  slightly behind, a converted MKV of the same content — a deliberate
  trade-off to keep audio glitch-free on a wider range of systems (see
  `ARCHITECTURAL_PLAN.md`'s Phase 3 section for the full story on why).
- Only built/tested against VLC 3.0.2 specifically. Other VLC 3.x point
  releases are unverified.
- `.skp` does not appear in VLC's own Open-file-dialog filter dropdowns
  (that list is hardcoded in VLC itself, not plugin-extensible) — see
  `INSTALL.md` for the "All Files" and file-association workarounds.

### Notable fixes along the way (see `ARCHITECTURAL_PLAN.md` for full detail)

- Worked around a VLC 3.0.2 mkv-module crash on embedded top-level Cues
  elements, while preserving fast/precise SeekHead-based seeking.
- Worked around an mp4-module bug that silently killed non-default audio
  tracks on track switch.
- Fixed a self-driven wall-clock PCR/pacing design after three earlier,
  broken attempts (documented in `skp_demux.c`'s own comments).
- Fixed Play/Pause unresponsiveness and a permanently-broken/frozen
  playhead.
- Diagnosed and fixed an audio pump-scheduler drift bug that caused
  intermittent audio glitching after roughly 30 seconds of continuous
  playback — replaced with a closed-loop scheduler that can't drift by
  construction.
