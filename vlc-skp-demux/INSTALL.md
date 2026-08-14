# Installing the SKP demuxer plugin (end users)

This installs a VLC plugin that lets VLC play HomeKara `.skp` karaoke
files directly — no conversion to MKV needed.

Requirements: VLC 3.0.2 on Windows. (This plugin has only been built and
tested against VLC 3.0.2 specifically — other VLC 3.x point releases are
unverified, not assumed compatible. If you're on a different version and
it doesn't work, that's the first thing to check.)

## 1. Copy the plugin file

Copy `libskp_plugin.dll` into VLC's demux plugin folder. The default
install location is:

```
C:\Program Files\VideoLAN\VLC\plugins\demux\
```

(If you installed VLC somewhere else, use that folder's `plugins\demux\`
subfolder instead.) You'll likely need administrator permission to copy
into `Program Files`.

## 2. Rebuild VLC's plugin cache

Plugin `.dll` files are only picked up after VLC rebuilds its internal
plugin cache. Easiest way: open a terminal (Command Prompt or PowerShell)
and run:

```
"C:\Program Files\VideoLAN\VLC\vlc.exe" -vvv --reset-plugins-cache
```

Let it fully open and then close VLC once. You only need to do this once
per install/update of the plugin — VLC won't need this again on future
normal launches unless the plugin file changes.

## 3. Open a `.skp` file

The Windows "Open File" dialog inside VLC won't list `.skp` in its
default filter dropdowns (that list is baked into VLC itself, not
something a plugin can add to) — this doesn't mean it isn't supported,
just that you need one of these two workarounds:

- In the Open dialog, change the file-type dropdown (bottom-right corner)
  to **"All Files (\*)"**, then browse to and select your `.skp` file
  normally.
- **Recommended for everyday use:** associate `.skp` files with VLC in
  Windows itself, so double-clicking a `.skp` file just opens it in VLC
  directly, with no dialog involved:
  1. Right-click any `.skp` file → **Open with** → **Choose another app**
  2. Pick **VLC media player**
  3. Check **"Always use this app to open .skp files"**
  4. Click **OK**

  From then on, double-clicking any `.skp` file launches straight into
  VLC with full playback (video + selectable audio tracks + seeking).

## Known limitations (as of this release)

- Only tested against `.skp` files with 0, 1, or 2 audio tracks. Files
  with 4+ audio tracks (some real HomeKara files have a duet, male-only,
  female-only, and backing-track variant all in one file) are expected to
  work — the code doesn't assume a fixed track count — but haven't been
  verified against a real 4-track sample yet.
- Corrupt, truncated, or not-fully-downloaded (e.g. cloud-sync
  placeholder) `.skp` files are detected up front with a clear error
  message rather than crashing, but this hasn't been verified against a
  real corrupted sample file yet.
- Scrub/seek and audio-track-switch responsiveness is close to, but not
  quite as instant as, playing a converted MKV of the same content — this
  is a deliberate, tested trade-off against a very small chance of audio
  glitching on some systems, not an oversight.

If you hit an issue, running VLC from a terminal with `-vvv` and sharing
the log output (especially any lines starting with `skp:`) is the most
useful thing to include in a bug report.
