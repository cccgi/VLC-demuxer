# ============================================================================
# setup_windows.ps1
# One-time setup for the SKP/VOB karaoke reconstruction toolkit on Windows.
#
# What this does:
#   1. Checks for Python and ffmpeg, offers to install via winget if missing
#   2. Creates a project folder and a Python virtual environment inside it
#   3. Writes out all three tool scripts (embedded below, no internet
#      download needed for the scripts themselves)
#   4. Optionally installs audio-separator (for the AI karaoke script) --
#      this step is heavy (pulls PyTorch) and is skipped unless you confirm
#
# Usage (run in PowerShell -- right-click Start menu > "Windows PowerShell",
# or search "PowerShell"; you do NOT need Administrator rights for this):
#
#   Set-ExecutionPolicy -Scope Process -ExecutionPolicy Bypass
#   .\setup_windows.ps1
#
# Or, to install into a specific folder:
#   .\setup_windows.ps1 -InstallPath "D:\KaraokeTools"
# ============================================================================

param(
    [string]$InstallPath = "$HOME\KaraokeTools"
)

Write-Host "=== SKP Karaoke Toolkit Setup ===" -ForegroundColor Cyan
Write-Host "Install location: $InstallPath`n"

# ---------- Step 1: Check Python ----------
Write-Host "[1/5] Checking for Python..." -ForegroundColor Yellow
$pythonCmd = $null
foreach ($cmd in @("python", "python3", "py")) {
    if (Get-Command $cmd -ErrorAction SilentlyContinue) {
        $ver = & $cmd --version 2>&1
        Write-Host "  Found: $cmd -> $ver"
        $pythonCmd = $cmd
        break
    }
}
if (-not $pythonCmd) {
    Write-Host "  Python not found." -ForegroundColor Red
    if (Get-Command winget -ErrorAction SilentlyContinue) {
        Write-Host "  Attempting install via winget (this may take a minute)..."
        winget install --id Python.Python.3.12 -e --source winget
        $pythonCmd = "python"
    } else {
        Write-Host "  Please install Python from https://www.python.org/downloads/" -ForegroundColor Red
        Write-Host "  (check 'Add python.exe to PATH' during install), then re-run this script."
        exit 1
    }
}

# ---------- Step 2: Check ffmpeg ----------
Write-Host "`n[2/5] Checking for ffmpeg..." -ForegroundColor Yellow
if (Get-Command ffmpeg -ErrorAction SilentlyContinue) {
    Write-Host "  Found ffmpeg on PATH."
} else {
    Write-Host "  ffmpeg not found." -ForegroundColor Red
    if (Get-Command winget -ErrorAction SilentlyContinue) {
        Write-Host "  Attempting install via winget..."
        winget install --id Gyan.FFmpeg -e --source winget
        Write-Host "  NOTE: you may need to open a NEW PowerShell window for PATH changes to take effect."
    } else {
        Write-Host "  Please download a build from https://www.gyan.dev/ffmpeg/builds/ " -ForegroundColor Red
        Write-Host "  (get the 'release essentials' zip), extract it, and add its 'bin' folder to your PATH."
        Write-Host "  Then re-run this script."
        exit 1
    }
}

# ---------- Step 3: Create project folder + venv ----------
Write-Host "`n[3/5] Setting up project folder and virtual environment..." -ForegroundColor Yellow
New-Item -ItemType Directory -Force -Path $InstallPath | Out-Null
Set-Location $InstallPath

& $pythonCmd -m venv venv
$venvPython = Join-Path $InstallPath "venv\Scripts\python.exe"
$venvActivate = Join-Path $InstallPath "venv\Scripts\Activate.ps1"

Write-Host "  Virtual environment created at: $InstallPath\venv"

# ---------- Step 4: Write out the tool scripts ----------
Write-Host "`n[4/5] Writing tool scripts..." -ForegroundColor Yellow

$scriptContent_main = @'
#!/usr/bin/env python3
"""
batch_extract_skp.py -- reconstruct HomeKara .skp files (and standard DVD
.vob rips) into playable .mkv files with karaoke/backing audio first,
original vocal second.

.skp format (fully reverse-engineered):
    [8 bytes]  "HomeKara" magic
    [24 bytes] header fields (offset 0x18 = end offset of JPEG thumbnail)
    [1 JPEG]   thumbnail image
    [1 MKV]    video-only Matroska file (H.264 or HEVC)
    [1+ M4A]   one or more complete, independently concatenated M4A files
               (0, 1, 2, or more -- auto-detected)

.vob format: standard DVD MPEG-PS container, already has 2 real audio
streams -- no custom parsing needed, just probed and remuxed directly.

Usage:
    # Process a whole folder
    python3 batch_extract_skp.py <input_folder> <output_folder> [options]

    # Process a single file
    python3 batch_extract_skp.py "/path/to/one/song.skp" <output_folder> [options]

    # Fuzzy-match a CSV list of (song, singer) against a search root and
    # process only the matches found
    python3 batch_extract_skp.py "<search_root>" <output_folder> \\
        --csv-list songs.csv [options]

Options:
    --swap              Swap track order for .skp files (use if audio
                         file #1 turns out to be vocal instead of backing
                         -- confirm from a manual test first!)
    --vob-swap          Same, but for .vob DVD rips (independent flag --
                         DVD stream order may differ from .skp convention;
                         unconfirmed until tested on a real sample)
    --limit N           Only process the first N files found (for testing)
    --overwrite         Reprocess files even if output already exists
                         (default: skip existing outputs, resumable)
    --delete-source     Delete the original file after successful,
                         verified extraction (use once you trust the
                         pipeline -- saves needing 2x storage)
    --dry-run           Do everything except delete source files, even
                         if --delete-source is passed (safety check mode)
    --csv-list PATH     CSV with columns: song,singer (singer optional/
                         can be blank per row). Fuzzy-matches each row
                         against every .skp/.vob file found under the
                         input_folder path (used as search root in this
                         mode), tolerating typos and missing accents.
    --match-threshold F Minimum fuzzy match score (0-1) to auto-process
                         a CSV row's best match. Default 0.72. Matches
                         below this are reported but not processed.

Requires ffmpeg/ffprobe on PATH.
"""

import sys
import os
import struct
import subprocess
import csv
import time
import argparse
import tempfile
import shutil
import difflib
import unicodedata
import re


# ---------- low-level format parsing (same logic validated earlier) ----------

def read_vint_size(data, pos):
    first = data[pos]
    if first == 0:
        raise ValueError("invalid EBML vint (leading byte is 0)")
    length = 1
    mask = 0x80
    while not (first & mask):
        mask >>= 1
        length += 1
        if length > 8:
            raise ValueError("invalid EBML vint (too long)")
    value = first & (mask - 1)
    for i in range(1, length):
        value = (value << 8) | data[pos + i]
    return value, length


def find_mkv_segment_end(data, start):
    pos = start
    if data[pos:pos+4] != b"\x1a\x45\xdf\xa3":
        raise ValueError(f"No EBML header magic at offset {pos}")
    pos += 4
    ebml_size, n = read_vint_size(data, pos)
    pos += n + ebml_size

    if data[pos:pos+4] != b"\x18\x53\x80\x67":
        raise ValueError(f"No Segment element at offset {pos}")
    pos += 4
    seg_size, n2 = read_vint_size(data, pos)
    pos += n2
    return pos + seg_size  # segment content end


def find_ftyp_validated(data, near_offset, slack=2048):
    search_start = max(0, near_offset - slack)
    search_end = min(len(data), near_offset + slack)
    region = data[search_start:search_end]
    idx = 0
    while True:
        rel = region.find(b"ftyp", idx)
        if rel == -1:
            return None
        abs_idx = search_start + rel
        box_start = abs_idx - 4
        if box_start >= 0:
            box_size = int.from_bytes(data[box_start:box_start+4], "big")
            if 8 <= box_size <= 64:
                return box_start
        idx = rel + 1


def parse_mp4_end(data, start):
    """Walk top-level MP4 boxes from `start`, return offset where this
    container's own declared content ends. Critically: a 'ftyp' box
    should only ever legitimately appear as the FIRST box of a container.
    If we encounter a second one mid-walk, that means a new concatenated
    file has begun right there -- stop instead of walking through it."""
    pos = start
    n = len(data)
    known_types = {b"ftyp", b"moov", b"mdat", b"free", b"skip", b"udta", b"wide", b"pnot"}
    while pos + 8 <= n:
        size = int.from_bytes(data[pos:pos+4], "big")
        box_type = data[pos+4:pos+8]
        if box_type == b"ftyp" and pos != start:
            break
        if box_type not in known_types and not box_type.isalnum():
            break
        if size == 1:
            if pos + 16 > n:
                break
            box_size = int.from_bytes(data[pos+8:pos+16], "big")
        elif size == 0:
            box_size = n - pos
        else:
            box_size = size
        if box_size <= 0:
            break
        pos += box_size
    return pos


def parse_skp(path):
    """Returns dict with video_bytes and a LIST of audio track byte
    blobs (however many are actually embedded -- 0, 1, 2, or more)."""
    with open(path, "rb") as f:
        data = f.read()

    total_size = len(data)
    on_disk_size = os.path.getsize(path)
    if total_size < 32 or total_size != on_disk_size:
        raise ValueError(
            f"File could not be read properly: expected {on_disk_size} bytes "
            f"on disk, only read {total_size} bytes. This usually means the "
            f"file is corrupted/incomplete, or (if on a cloud-sync drive like "
            f"OneDrive/Dropbox) not fully downloaded yet -- try opening it "
            f"once in a media player to force it to sync, then re-run.")

    header_end = struct.unpack_from("<I", data, 0x18)[0]

    seg_end = find_mkv_segment_end(data, header_end)
    first_audio_start = find_ftyp_validated(data, seg_end)
    if first_audio_start is None:
        video_bytes = data[header_end:]
        return {
            "total_size": total_size, "video_bytes": video_bytes,
            "audio_tracks": [], "unaccounted_bytes": 0, "trak_count_single": None,
        }

    video_bytes = data[header_end:first_audio_start]

    audio_tracks = []
    cursor = first_audio_start
    while True:
        end = parse_mp4_end(data, cursor)
        audio_tracks.append(data[cursor:end])
        leftover = total_size - end
        if leftover <= 100:  # trivial padding -- genuinely done
            unaccounted = leftover
            break
        next_start = find_ftyp_validated(data, end, slack=2048)
        if next_start is None:
            unaccounted = leftover  # leftover data we can't identify as another file
            break
        cursor = next_start

    trak_count_single = None
    if len(audio_tracks) == 1:
        trak_count_single = count_trak_atoms(audio_tracks[0], 0, len(audio_tracks[0]))

    return {
        "total_size": total_size,
        "video_bytes": video_bytes,
        "audio_tracks": audio_tracks,
        "unaccounted_bytes": unaccounted,
        "trak_count_single": trak_count_single,
    }



def find_ftyp_in_window(window, window_abs_start):
    idx = 0
    while True:
        rel = window.find(b"ftyp", idx)
        if rel == -1:
            return None
        abs_idx = window_abs_start + rel
        box_start = abs_idx - 4
        if box_start >= window_abs_start:
            box_size_bytes = window[rel-4:rel] if rel >= 4 else None
            if box_size_bytes and len(box_size_bytes) == 4:
                box_size = int.from_bytes(box_size_bytes, "big")
                if 8 <= box_size <= 64:
                    return box_start
        idx = rel + 1
    return None


def walk_mp4_boxes_seek(f, start, total_size):
    """Same box-walking logic as parse_mp4_end, but reads only small
    headers via seeks instead of loading whole box contents -- fast
    and memory-light for scanning thousands of large files. Stops at
    a second 'ftyp' box (signals a new concatenated file has begun)."""
    pos = start
    known_types = {b"ftyp", b"moov", b"mdat", b"free", b"skip", b"udta", b"wide", b"pnot"}
    while pos + 8 <= total_size:
        f.seek(pos)
        head = f.read(16)
        if len(head) < 8:
            break
        size = int.from_bytes(head[0:4], "big")
        box_type = head[4:8]
        if box_type == b"ftyp" and pos != start:
            break
        if box_type not in known_types and not box_type.isalnum():
            break
        if size == 1:
            if len(head) < 16:
                break
            box_size = int.from_bytes(head[8:16], "big")
        elif size == 0:
            box_size = total_size - pos
        else:
            box_size = size
        if box_size <= 0:
            break
        pos += box_size
    return pos


def scan_skp_fast(path):
    """Read-only, memory-light scan: determine track count and byte
    accounting for a .skp file without extracting anything."""
    total_size = os.path.getsize(path)
    with open(path, "rb") as f:
        head = f.read(32)
        if len(head) < 32:
            raise ValueError(
                f"File could not be read properly: expected at least 32 header "
                f"bytes, only read {len(head)} (file reports {total_size} bytes "
                f"on disk). Likely corrupted/incomplete, or an un-synced cloud "
                f"placeholder file.")
        if head[:8] != b"HomeKara":
            raise ValueError("Missing HomeKara magic header")
        header_end = struct.unpack_from("<I", head, 0x18)[0]

        f.seek(header_end)
        chunk = f.read(64)
        if chunk[0:4] != b"\x1a\x45\xdf\xa3":
            raise ValueError("No EBML header magic at expected offset")
        pos = 4
        ebml_size, n = read_vint_size(chunk, pos)
        pos += n
        ebml_content_end_abs = header_end + pos + ebml_size

        f.seek(ebml_content_end_abs)
        seg_chunk = f.read(32)
        if seg_chunk[0:4] != b"\x18\x53\x80\x67":
            raise ValueError("No Segment element at expected offset")
        pos2 = 4
        seg_size, n2 = read_vint_size(seg_chunk, pos2)
        pos2 += n2
        segment_content_end_abs = ebml_content_end_abs + pos2 + seg_size

        slack = 1024
        window_start = max(0, segment_content_end_abs - slack)
        f.seek(window_start)
        window = f.read(slack * 2)
        first_audio_start = find_ftyp_in_window(window, window_start)
        if first_audio_start is None:
            return {"status": "OK", "total_size": total_size, "track_count": 0,
                    "unaccounted_bytes": total_size - segment_content_end_abs,
                    "video_bytes_approx": segment_content_end_abs - header_end,
                    "trak_count_single": None}

        track_count = 0
        cursor = first_audio_start
        last_end = None
        while True:
            end = walk_mp4_boxes_seek(f, cursor, total_size)
            track_count += 1
            last_end = end
            leftover = total_size - end
            if leftover <= 100:
                unaccounted = leftover
                break
            slack2 = 2048
            f.seek(end)
            window2 = f.read(slack2 * 2)
            next_start = find_ftyp_in_window(window2, end)
            if next_start is None:
                unaccounted = leftover
                break
            cursor = next_start

        trak_count_single = None
        if track_count == 1:
            f.seek(first_audio_start)
            audio1_data = f.read(last_end - first_audio_start)
            trak_count_single = count_trak_atoms(audio1_data, 0, len(audio1_data))

    return {
        "status": "OK",
        "total_size": total_size,
        "track_count": track_count,
        "unaccounted_bytes": unaccounted,
        "video_bytes_approx": segment_content_end_abs - header_end,
        "trak_count_single": trak_count_single,
    }


def count_trak_atoms(data, start, end):
    """Cheap heuristic: count validated 'trak' box occurrences within a
    byte range, to detect a single MP4 file that internally contains
    multiple tracks in one moov (as opposed to two concatenated files)."""
    count = 0
    idx = start
    region = data[start:end]
    pos = 0
    while True:
        rel = region.find(b"trak", pos)
        if rel == -1:
            break
        abs_box_start = start + rel - 4
        if abs_box_start >= start:
            box_size = int.from_bytes(data[abs_box_start:abs_box_start+4], "big")
            if 8 <= box_size <= (end - abs_box_start):
                count += 1
        pos = rel + 1
    return count


# ---------- fuzzy filename matching (CSV-list mode) ----------

def normalize_for_match(s):
    """Lowercase, strip accents, collapse to alphanumeric+space, for
    tolerant fuzzy comparison (handles typos and missing diacritics)."""
    if s is None:
        return ""
    s = s.lower().strip()
    s = unicodedata.normalize("NFKD", s)
    s = "".join(c for c in s if not unicodedata.combining(c))
    s = re.sub(r"[^a-z0-9]+", " ", s).strip()
    return s


def split_song_singer(basename):
    """Filenames follow 'song name - singer name.ext'. Split on the
    FIRST ' - ' occurrence."""
    if " - " in basename:
        song, singer = basename.split(" - ", 1)
        return song.strip(), singer.strip()
    return basename.strip(), ""


def build_media_index(search_root):
    """Recursively index every .skp/.vob file under search_root once,
    so we don't re-walk the filesystem per CSV row."""
    index = []
    for root, _, files in os.walk(search_root):
        for fn in files:
            ext = os.path.splitext(fn)[1].lower()
            if ext in (".skp", ".vob"):
                base = os.path.splitext(fn)[0]
                song_part, singer_part = split_song_singer(base)
                index.append({
                    "path": os.path.join(root, fn),
                    "song_norm": normalize_for_match(song_part),
                    "singer_norm": normalize_for_match(singer_part),
                    "ext": ext,
                })
    return index


def find_best_match(song_query, singer_query, index):
    song_q = normalize_for_match(song_query)
    singer_q = normalize_for_match(singer_query) if singer_query else ""

    best = None
    best_score = -1.0
    for entry in index:
        song_score = difflib.SequenceMatcher(None, song_q, entry["song_norm"]).ratio()
        if singer_q and entry["singer_norm"]:
            # Both sides have singer info -- use the real combined score.
            # (Do NOT fall back to song-only here: many songs have several
            # different singers' versions with an identical title, which
            # would make song_score alone tie at 1.0 across all of them --
            # singer comparison is exactly what breaks that tie correctly.)
            singer_score = difflib.SequenceMatcher(None, singer_q, entry["singer_norm"]).ratio()
            score = 0.6 * song_score + 0.4 * singer_score
        else:
            # No singer info on one side or the other -- song-only is the
            # best we can do.
            score = song_score
        if score > best_score:
            best_score = score
            best = entry

    return best, best_score


# ---------- .vob (standard DVD rip) handling ----------

def process_vob(vob_path, out_path, vob_swap, container="mkv", default_track="vocal"):
    """VOB is a standard MPEG-PS container with 2 real audio streams
    already -- no custom byte parsing needed, just probe and remux."""
    probe = subprocess.run(
        ["ffprobe", "-v", "error", "-show_entries", "stream=index,codec_type",
         "-of", "csv=p=0", vob_path],
        capture_output=True, text=True, encoding="utf-8", errors="replace"
    )
    if probe.returncode != 0:
        raise RuntimeError(f"ffprobe failed on VOB: {probe.stderr[-500:]}")

    audio_indices = []
    video_index = None
    for line in probe.stdout.strip().splitlines():
        parts = line.split(",")
        if len(parts) != 2:
            continue
        idx, codec_type = parts
        if codec_type == "video" and video_index is None:
            video_index = idx
        elif codec_type == "audio":
            audio_indices.append(idx)

    if video_index is None:
        raise RuntimeError("No video stream found in VOB")

    track_count = len(audio_indices)
    cmd = ["ffmpeg", "-y", "-i", vob_path, "-map", f"0:{video_index}"]

    titles = []
    if track_count == 2:
        # Default: keep native stream order (stream 0 = vocal, stream 1 =
        # backing, matching the .skp convention now that it's also
        # native-order-by-default). --vob-swap reorders to karaoke-first
        # if a real sample turns out reversed once tested.
        if not vob_swap:
            order_indices = [audio_indices[0], audio_indices[1]]
            titles = ["Original (Vocal)", "Karaoke (Backing Track)"]
        else:
            order_indices = [audio_indices[1], audio_indices[0]]
            titles = ["Karaoke (Backing Track)", "Original (Vocal)"]
        for ai in order_indices:
            cmd += ["-map", f"0:{ai}"]
        for i, title in enumerate(titles):
            cmd += [f"-metadata:s:a:{i}", f"title={title}"]
    else:
        for ai in audio_indices:
            cmd += ["-map", f"0:{ai}"]

    cmd += ["-c", "copy"]

    if container == "mp4":
        cmd += ["-movflags", "+faststart"]
        for i, title in enumerate(titles):
            is_default_track = (
                (default_track == "karaoke" and "Karaoke" in title) or
                (default_track == "vocal" and "Vocal" in title)
            )
            cmd += [f"-disposition:a:{i}", "default" if is_default_track else "0"]

    cmd += [out_path]
    proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if proc.returncode != 0 or not os.path.exists(out_path):
        raise RuntimeError(f"ffmpeg VOB remux failed: {proc.stderr[-800:]}")

    return {"track_count": track_count, "output_size": os.path.getsize(out_path),
            "unaccounted_bytes": 0, "total_size": os.path.getsize(vob_path),
            "trak_count_single": None}


# ---------- per-file processing ----------

def build_mux_command(inputs_with_titles, video_tmp, out_path, container, default_track):
    """inputs_with_titles: list of (audio_file_path, title_string) in the
    order they'll appear as audio streams 0,1,2...
    container: 'mkv' or 'mp4'
    default_track: 'karaoke' or 'vocal' -- only relevant for mp4, controls
    which stream gets the disposition flag Photos/AVPlayer will honor.
    """
    cmd = ["ffmpeg", "-y", "-i", video_tmp]
    for path, _ in inputs_with_titles:
        cmd += ["-i", path]
    cmd += ["-map", "0:v"]
    for i in range(len(inputs_with_titles)):
        cmd += ["-map", f"{i+1}:a"]
    cmd += ["-c", "copy"]
    for i, (_, title) in enumerate(inputs_with_titles):
        cmd += [f"-metadata:s:a:{i}", f"title={title}"]

    if container == "mp4":
        cmd += ["-movflags", "+faststart"]
        # Set disposition: exactly one track marked default (what Photos
        # will play), others explicitly non-default (still present and
        # selectable in apps like VLC-iOS/Infuse that expose track switching)
        for i, (_, title) in enumerate(inputs_with_titles):
            is_default_track = (
                (default_track == "karaoke" and "Karaoke" in title) or
                (default_track == "vocal" and "Vocal" in title)
            )
            cmd += [f"-disposition:a:{i}", "default" if is_default_track else "0"]

    cmd += [out_path]
    return cmd


def process_file(path, out_path, swap, vob_swap, tmpdir, container="mkv", default_track="vocal"):
    """Dispatch based on file extension -- .skp uses our custom parser,
    .vob uses standard ffprobe/ffmpeg since it's already a normal DVD
    container with real audio tracks."""
    ext = os.path.splitext(path)[1].lower()
    if ext == ".vob":
        return process_vob(path, out_path, vob_swap, container, default_track)
    return process_skp(path, out_path, swap, tmpdir, container, default_track)


def process_skp(skp_path, out_path, swap, tmpdir, container="mkv", default_track="vocal"):
    parsed = parse_skp(skp_path)

    video_tmp = os.path.join(tmpdir, "video.mkv")
    with open(video_tmp, "wb") as f:
        f.write(parsed["video_bytes"])

    audio_tracks = parsed["audio_tracks"]
    track_count = len(audio_tracks)

    audio_paths = []
    for i, blob in enumerate(audio_tracks):
        p = os.path.join(tmpdir, f"audio{i+1}.m4a")
        with open(p, "wb") as f:
            f.write(blob)
        audio_paths.append(p)

    if track_count == 2:
        # Confirmed via listening test: audio file #1 (first embedded) = vocal,
        # audio file #2 (second embedded) = karaoke/backing track.
        # Default: keep this exact native order (matches what the original
        # SKPlayer Android app expects by stream index).
        # --swap reorders to karaoke-first/vocal-second instead (was the old
        # default, useful for VLC/casual listening where karaoke-first is
        # more intuitive -- use swap_audio_tracks.py to convert existing
        # files between the two conventions instead of re-extracting).
        if not swap:
            order = [(audio_paths[0], "Original (Vocal)"),
                     (audio_paths[1], "Karaoke (Backing Track)")]
        else:
            order = [(audio_paths[1], "Karaoke (Backing Track)"),
                     (audio_paths[0], "Original (Vocal)")]
    elif track_count == 1:
        order = [(audio_paths[0], "Audio")]
    elif track_count == 0:
        order = []
    else:
        # 3+ tracks found -- unexpected/unconfirmed scenario. Preserve
        # original file order and label generically rather than guessing
        # at semantics; flagged in the report for manual review.
        order = [(p, f"Audio Track {i+1}") for i, p in enumerate(audio_paths)]

    cmd = build_mux_command(order, video_tmp, out_path, container, default_track)
    proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if proc.returncode != 0 or not os.path.exists(out_path):
        raise RuntimeError(f"ffmpeg remux failed: {proc.stderr[-800:]}")

    return {
        "track_count": track_count,
        "unaccounted_bytes": parsed["unaccounted_bytes"],
        "total_size": parsed["total_size"],
        "output_size": os.path.getsize(out_path),
        "trak_count_single": parsed.get("trak_count_single"),
    }


def check_disk_space(output_folder, needed_bytes, on_low_space, poll_interval=30, safety_factor=1.15):
    """Returns True if it's OK to proceed, False if the caller should stop
    (only happens in 'exit' mode). In 'pause' mode, blocks and polls until
    enough space is free, then returns True -- so the run can continue
    unattended once the issue is resolved."""
    required = int(needed_bytes * safety_factor)
    while True:
        free = shutil.disk_usage(output_folder).free
        if free >= required:
            return True
        msg = (f"\n  LOW DISK SPACE on output destination: "
               f"{free/1e9:.2f} GB free, need ~{required/1e9:.2f} GB for this file.")
        if on_low_space == "exit":
            print(msg)
            print("  Stopping here. Free up space and re-run the same command --")
            print("  already-completed files are skipped automatically (resumable).")
            return False
        else:  # pause
            print(msg)
            print(f"  Waiting ({poll_interval}s poll) -- free up space on the "
                  f"destination drive and this will continue automatically.")
            time.sleep(poll_interval)


def gather_files_for_normal_mode(input_path, limit):
    """Single file, or recursive folder walk for .skp/.vob files."""
    if os.path.isfile(input_path):
        return [input_path]
    files = []
    for root, _, fns in os.walk(input_path):
        for fn in fns:
            if fn.lower().endswith((".skp", ".vob")):
                files.append(os.path.join(root, fn))
    files.sort()
    if limit:
        files = files[:limit]
    return files


def run_extraction(files, base_dir, output_folder, args):
    """Shared extraction loop used by normal mode and CSV mode.
    base_dir is used to compute relative output paths (preserving
    folder structure); pass os.path.dirname(f) per-file for flat CSV mode."""
    os.makedirs(output_folder, exist_ok=True)
    report_path = os.path.join(output_folder, "_batch_report.csv")

    if args.scan_only:
        print("Running in --scan-only mode: no media files will be written.\n")
        results = []
        for i, path in enumerate(files, 1):
            rel = os.path.relpath(path, base_dir)
            row = {"file": rel}
            try:
                if path.lower().endswith(".vob"):
                    row["status"] = "skipped_scan_not_supported_for_vob"
                else:
                    stats = scan_skp_fast(path)
                    row.update(stats)
            except Exception as e:
                row["status"] = f"FAILED: {e}"
            results.append(row)
            if i % 25 == 0 or i == len(files):
                print(f"[{i}/{len(files)}] scanned...")
                fieldnames = sorted({k for r in results for k in r.keys()})
                with open(report_path, "w", newline="", encoding="utf-8") as f:
                    writer = csv.DictWriter(f, fieldnames=fieldnames)
                    writer.writeheader()
                    writer.writerows(results)
        from collections import Counter
        track_counts = Counter(r.get("track_count") for r in results if "track_count" in r)
        failed = sum(1 for r in results if str(r.get("status", "")).startswith("FAILED"))
        print(f"\nScan complete. Report: {report_path}")
        print(f"Track count distribution: {dict(track_counts)}")
        print(f"Failed to parse: {failed}")
        return results

    results = []
    for i, path in enumerate(files, 1):
        rel = os.path.relpath(path, base_dir)
        rel_out = os.path.splitext(rel)[0] + f".{args.container}"
        out_path = os.path.join(output_folder, rel_out)

        print(f"[{i}/{len(files)}] {rel}")

        if os.path.exists(out_path) and not args.overwrite:
            print("    -> skipped (already exists)")
            results.append({"file": rel, "status": "skipped_existing"})
            continue

        os.makedirs(os.path.dirname(out_path), exist_ok=True)

        needed_estimate = os.path.getsize(path)  # output is always <= input size
        if not check_disk_space(output_folder, needed_estimate, args.on_low_space):
            print(f"\nStopped at file {i}/{len(files)} due to low disk space. "
                  f"Report so far written to {os.path.join(output_folder, '_batch_report.csv')}")
            break

        row = {"file": rel}
        with tempfile.TemporaryDirectory() as tmpdir:
            try:
                stats = process_file(path, out_path, args.swap, args.vob_swap, tmpdir,
                                      args.container, args.iphone_default_track)
                row.update(stats)
                tc = stats["track_count"]
                if tc == 2:
                    row["status"] = "OK"
                elif tc > 2:
                    row["status"] = f"OK_but_UNUSUAL_{tc}_audio_tracks_review_needed"
                else:
                    row["status"] = f"OK_but_only_{tc}_audio_tracks"
                print(f"    -> {row['status']} "
                      f"(tracks={stats['track_count']}, "
                      f"unaccounted_bytes={stats.get('unaccounted_bytes')})")

                if args.delete_source and not args.dry_run:
                    os.remove(path)
                    print("    -> source deleted")
                elif args.delete_source and args.dry_run:
                    print("    -> (dry-run: would delete source)")

            except Exception as e:
                row["status"] = f"FAILED: {e}"
                print(f"    -> FAILED: {e}")
                if os.path.exists(out_path):
                    os.remove(out_path)

        results.append(row)
        fieldnames = sorted({k for r in results for k in r.keys()})
        with open(report_path, "w", newline="", encoding="utf-8") as f:
            writer = csv.DictWriter(f, fieldnames=fieldnames)
            writer.writeheader()
            writer.writerows(results)

    ok = sum(1 for r in results if str(r["status"]).startswith("OK"))
    failed = sum(1 for r in results if str(r["status"]).startswith("FAILED"))
    skipped = sum(1 for r in results if r["status"] == "skipped_existing")
    print(f"\nDone. {ok} OK, {failed} failed, {skipped} skipped. Report: {report_path}")
    return results


def run_csv_mode(search_root, output_folder, args):
    print(f"Indexing all .skp/.vob files under: {search_root}\n(this may take a moment for a large library)")
    index = build_media_index(search_root)
    print(f"Indexed {len(index)} candidate files.\n")

    with open(args.csv_list, newline="", encoding="utf-8-sig") as f:
        reader = csv.reader(f)
        rows = [r for r in reader if r and r[0].strip()]

    # tolerate an optional header row
    if rows and rows[0][0].strip().lower() in ("song", "song name", "title"):
        rows = rows[1:]

    match_results = []
    to_process = []
    for row in rows:
        song = row[0].strip() if len(row) > 0 else ""
        singer = row[1].strip() if len(row) > 1 else ""
        best, score = find_best_match(song, singer, index)
        entry = {
            "requested_song": song, "requested_singer": singer,
            "matched_file": os.path.relpath(best["path"], search_root) if best else None,
            "score": round(score, 3) if best else 0,
        }
        if best and score >= args.match_threshold:
            entry["match_status"] = "will_process"
            to_process.append(best["path"])
        elif best:
            entry["match_status"] = "low_confidence_skipped"
        else:
            entry["match_status"] = "no_candidates_found"
        match_results.append(entry)
        print(f"  '{song}' / '{singer}' -> {entry['match_status']} "
              f"(score={entry['score']}) {entry['matched_file'] or ''}")

    os.makedirs(output_folder, exist_ok=True)
    match_report_path = os.path.join(output_folder, "_csv_match_report.csv")
    with open(match_report_path, "w", newline="", encoding="utf-8") as f:
        writer = csv.DictWriter(f, fieldnames=["requested_song", "requested_singer",
                                                "matched_file", "score", "match_status"])
        writer.writeheader()
        writer.writerows(match_results)
    print(f"\nMatch report written: {match_report_path}")
    print(f"{len(to_process)}/{len(rows)} rows matched above threshold and will be processed.\n")

    if to_process:
        run_extraction(to_process, search_root, output_folder, args)


def main():
    ap = argparse.ArgumentParser(description="Reconstruct .skp/.vob karaoke files into playable .mkv files")
    ap.add_argument("input_folder", help="A folder to walk, a single file to process, "
                                          "or (with --csv-list) the search root to match against")
    ap.add_argument("output_folder")
    ap.add_argument("--swap", action="store_true",
                     help="Swap which embedded audio file is labeled karaoke vs vocal (.skp files)")
    ap.add_argument("--vob-swap", action="store_true",
                     help="Same, but for .vob DVD rips (independent of --swap)")
    ap.add_argument("--limit", type=int, default=None)
    ap.add_argument("--overwrite", action="store_true")
    ap.add_argument("--delete-source", action="store_true")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--scan-only", action="store_true",
                     help="Only scan and report track counts/byte accounting to CSV -- "
                          "does NOT extract, mux, or write any media files.")
    ap.add_argument("--csv-list", default=None,
                     help="CSV file with columns: song,singer. Fuzzy-matches each row "
                          "against every .skp/.vob file under input_folder.")
    ap.add_argument("--match-threshold", type=float, default=0.72,
                     help="Minimum fuzzy match score (0-1) to auto-process a CSV row (default 0.72)")
    ap.add_argument("--container", choices=["mkv", "mp4"], default="mkv",
                     help="Output container. 'mp4' is iPhone/Photos-app compatible "
                          "(both tracks embedded for apps like VLC-iOS/Infuse that "
                          "support track switching; one marked default for Photos, "
                          "which has no track-switching UI at all). Default: mkv.")
    ap.add_argument("--iphone-default-track", choices=["vocal", "karaoke"], default="vocal",
                     help="Which track plays by default in Photos/AVPlayer when "
                          "--container mp4 is used (default: vocal)")
    ap.add_argument("--on-low-space", choices=["exit", "pause"], default="exit",
                     help="What to do when the output drive runs low on space: "
                          "'exit' stops cleanly (just re-run the same command "
                          "later -- completed files are skipped automatically); "
                          "'pause' waits and polls, resuming automatically once "
                          "space is freed up, no need to re-run anything.")
    args = ap.parse_args()

    if not shutil.which("ffmpeg"):
        print("ERROR: ffmpeg not found on PATH.")
        sys.exit(1)

    if args.csv_list:
        run_csv_mode(args.input_folder, args.output_folder, args)
        return

    files = gather_files_for_normal_mode(args.input_folder, args.limit)
    base_dir = args.input_folder if os.path.isdir(args.input_folder) else os.path.dirname(args.input_folder)
    print(f"Found {len(files)} file(s) to process.\n")
    run_extraction(files, base_dir, args.output_folder, args)


if __name__ == "__main__":
    main()

'@
Set-Content -Path (Join-Path $InstallPath "batch_extract_skp.py") -Value $scriptContent_main -Encoding UTF8

$scriptContent_mkv2mp4 = @'
#!/usr/bin/env python3
"""
mkv_to_mp4.py -- convert already-reconstructed .mkv files (from
batch_extract_skp.py) into Apple/iPhone-compatible .mp4 files, preserving
both audio tracks (karaoke + vocal). One track is marked as the MP4
"default" disposition (what Apple's Photos app will play, since Photos
has no track-switching UI at all); both tracks remain present and
selectable in apps that DO support track switching (VLC-iOS, Infuse, etc).

No re-encoding happens -- video and audio are stream-copied, so this is
fast and lossless. It just rewraps the container and sets metadata.

Usage:
    # Single file
    python3 mkv_to_mp4.py "/path/to/song.mkv" /path/to/output_folder

    # Whole folder (recursive, preserves subfolder structure)
    python3 mkv_to_mp4.py /path/to/mkv_folder /path/to/output_folder

Options:
    --default-track {vocal,karaoke}   Which track plays by default in
                                       Photos (default: vocal)
    --limit N                         Only process first N files (testing)
    --overwrite                       Reprocess even if output exists
    --on-low-space {exit,pause}       Behavior when output drive runs low
                                       on space (default: exit, resumable
                                       by just re-running the same command)
"""

import sys
import os
import subprocess
import shutil
import argparse
import csv
import time


def check_disk_space(output_folder, needed_bytes, on_low_space, poll_interval=30, safety_factor=1.15):
    required = int(needed_bytes * safety_factor)
    while True:
        free = shutil.disk_usage(output_folder).free
        if free >= required:
            return True
        msg = (f"\n  LOW DISK SPACE on output destination: "
               f"{free/1e9:.2f} GB free, need ~{required/1e9:.2f} GB for this file.")
        if on_low_space == "exit":
            print(msg)
            print("  Stopping here. Free up space and re-run the same command --")
            print("  already-completed files are skipped automatically (resumable).")
            return False
        else:
            print(msg)
            print(f"  Waiting ({poll_interval}s poll) -- free up space and this "
                  f"will continue automatically.")
            time.sleep(poll_interval)


def get_audio_track_titles(mkv_path):
    """Returns list of (stream_index, title) for audio streams, in order."""
    probe = subprocess.run(
        ["ffprobe", "-v", "error", "-select_streams", "a",
         "-show_entries", "stream=index:stream_tags=title",
         "-of", "csv=p=0", mkv_path],
        capture_output=True, text=True, encoding="utf-8", errors="replace"
    )
    if probe.returncode != 0:
        raise RuntimeError(f"ffprobe failed: {probe.stderr[-500:]}")

    tracks = []
    for line in probe.stdout.strip().splitlines():
        parts = line.split(",", 1)
        idx = parts[0]
        title = parts[1] if len(parts) > 1 else ""
        tracks.append((idx, title))
    return tracks


def convert_one(mkv_path, out_path, default_track):
    tracks = get_audio_track_titles(mkv_path)
    if not tracks:
        raise RuntimeError("No audio streams found in this MKV")

    cmd = ["ffmpeg", "-y", "-i", mkv_path, "-map", "0:v"]
    for idx, _ in tracks:
        cmd += ["-map", f"0:{idx}"]
    cmd += ["-c", "copy", "-movflags", "+faststart"]

    for i, (_, title) in enumerate(tracks):
        is_default = (
            (default_track == "karaoke" and "karaoke" in title.lower()) or
            (default_track == "vocal" and "vocal" in title.lower())
        )
        cmd += [f"-disposition:a:{i}", "default" if is_default else "0"]
        if title:
            cmd += [f"-metadata:s:a:{i}", f"title={title}"]

    cmd += [out_path]
    proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if proc.returncode != 0 or not os.path.exists(out_path):
        raise RuntimeError(f"ffmpeg conversion failed: {proc.stderr[-800:]}")

    return {"track_count": len(tracks), "output_size": os.path.getsize(out_path)}


def gather_files(input_path, limit):
    if os.path.isfile(input_path):
        files = [input_path]
    else:
        files = []
        for root, _, fns in os.walk(input_path):
            for fn in fns:
                if fn.lower().endswith(".mkv"):
                    files.append(os.path.join(root, fn))
        files.sort()
    if limit:
        files = files[:limit]
    return files


def main():
    ap = argparse.ArgumentParser(description="Convert reconstructed .mkv files to Apple-compatible .mp4")
    ap.add_argument("input_path")
    ap.add_argument("output_folder")
    ap.add_argument("--default-track", choices=["vocal", "karaoke"], default="vocal")
    ap.add_argument("--limit", type=int, default=None)
    ap.add_argument("--overwrite", action="store_true")
    ap.add_argument("--on-low-space", choices=["exit", "pause"], default="exit")
    args = ap.parse_args()

    if not shutil.which("ffmpeg"):
        print("ERROR: ffmpeg not found on PATH.")
        sys.exit(1)

    base_dir = args.input_path if os.path.isdir(args.input_path) else os.path.dirname(args.input_path)
    files = gather_files(args.input_path, args.limit)
    print(f"Found {len(files)} .mkv file(s) to convert.\n")

    os.makedirs(args.output_folder, exist_ok=True)
    report_path = os.path.join(args.output_folder, "_mkv_to_mp4_report.csv")

    results = []
    for i, path in enumerate(files, 1):
        rel = os.path.relpath(path, base_dir)
        rel_out = os.path.splitext(rel)[0] + ".mp4"
        out_path = os.path.join(args.output_folder, rel_out)

        print(f"[{i}/{len(files)}] {rel}")

        if os.path.exists(out_path) and not args.overwrite:
            print("    -> skipped (already exists)")
            results.append({"file": rel, "status": "skipped_existing"})
            continue

        os.makedirs(os.path.dirname(out_path) or ".", exist_ok=True)

        needed_estimate = os.path.getsize(path)
        if not check_disk_space(args.output_folder, needed_estimate, args.on_low_space):
            print(f"\nStopped at file {i}/{len(files)} due to low disk space. "
                  f"Report so far: {report_path}")
            break

        row = {"file": rel}
        try:
            stats = convert_one(path, out_path, args.default_track)
            row.update(stats)
            row["status"] = "OK"
            print(f"    -> OK (tracks={stats['track_count']})")
        except Exception as e:
            row["status"] = f"FAILED: {e}"
            print(f"    -> FAILED: {e}")
            if os.path.exists(out_path):
                os.remove(out_path)

        results.append(row)
        fieldnames = sorted({k for r in results for k in r.keys()})
        with open(report_path, "w", newline="", encoding="utf-8") as f:
            writer = csv.DictWriter(f, fieldnames=fieldnames)
            writer.writeheader()
            writer.writerows(results)

    ok = sum(1 for r in results if r["status"] == "OK")
    failed = sum(1 for r in results if str(r["status"]).startswith("FAILED"))
    skipped = sum(1 for r in results if r["status"] == "skipped_existing")
    print(f"\nDone. {ok} OK, {failed} failed, {skipped} skipped. Report: {report_path}")


if __name__ == "__main__":
    main()

'@
Set-Content -Path (Join-Path $InstallPath "mkv_to_mp4.py") -Value $scriptContent_mkv2mp4 -Encoding UTF8

$scriptContent_aikaraoke = @'
#!/usr/bin/env python3
"""
generate_ai_karaoke.py -- replace low-quality embedded karaoke/backing
tracks with a professionally-separated instrumental, generated from the
clean "Original (Vocal)" track using AI vocal separation (via the
`audio-separator` package, which wraps the actual UVR model weights --
MDX-Net, VR-Arch, Demucs, and the current best-in-class MDXC/Roformer
models like BS-Roformer / Mel-Roformer).

SETUP (run once):
    pip install "audio-separator[cpu]" --break-system-packages
    # or, if you have an Nvidia GPU:
    pip install "audio-separator[gpu]" --break-system-packages

    # See what models are available (do this first -- exact filenames
    # change as new models are added):
    audio-separator --list_models

    # Pick a top-scoring vocal/instrumental model from that list (look
    # for high SDR on the "Instrumental" or "Vocals" stem -- current
    # best-in-class are typically named with "Roformer" or "MDX-NET" in
    # 2026) and pass it via --model below.

Usage:
    # Single reconstructed MKV (from batch_extract_skp.py output)
    python3 generate_ai_karaoke.py "/path/to/song.mkv" /path/to/output --model MODEL_FILENAME

    # Whole folder of reconstructed MKVs
    python3 generate_ai_karaoke.py /path/to/mkv_folder /path/to/output --model MODEL_FILENAME

    # Directly from raw .skp/.vob (skips needing the intermediate MKV step)
    python3 generate_ai_karaoke.py "/path/to/song.skp" /path/to/output --model MODEL_FILENAME

Options:
    --model FILENAME      Model to use with audio-separator (required --
                           run `audio-separator --list_models` to see options)
    --keep-original-karaoke
                          Include the ORIGINAL embedded karaoke track as a
                          3rd audio stream, so you can A/B compare against
                          the new AI-separated one before trusting it fully
    --compare-only        Just produce vocal + new instrumental as separate
                          files (no muxing/video) -- fastest way to quickly
                          listen and judge quality on a handful of songs
    --output-format FMT   Final audio codec: aac (default, matches library
                           convention) or flac (lossless, larger files)
    --limit N             Only process first N files (for testing/timing)
    --overwrite           Reprocess even if output already exists
    --keep-temp           Don't delete intermediate WAV files (for debugging)

IMPORTANT: this is computationally heavy (transformer-based ML inference
per song). Time a handful of songs first with --limit before committing
to a large batch -- on Apple Silicon in particular, expect CPU-only
fallback for some model types, which is much slower than a real GPU.
"""

import sys
import os
import subprocess
import shutil
import argparse
import tempfile
import csv
import time
import glob


def check_disk_space(output_folder, needed_bytes, on_low_space, poll_interval=30, safety_factor=1.15):
    required = int(needed_bytes * safety_factor)
    while True:
        free = shutil.disk_usage(output_folder).free
        if free >= required:
            return True
        msg = (f"\n  LOW DISK SPACE on output destination: "
               f"{free/1e9:.2f} GB free, need ~{required/1e9:.2f} GB for this file.")
        if on_low_space == "exit":
            print(msg)
            print("  Stopping here. Free up space and re-run the same command --")
            print("  already-completed files are skipped automatically (resumable).")
            return False
        else:
            print(msg)
            print(f"  Waiting ({poll_interval}s poll) -- free up space and this "
                  f"will continue automatically.")
            time.sleep(poll_interval)


def find_vocal_track_from_mkv(mkv_path, tmpdir):
    """Extract the audio stream titled 'Original (Vocal)' from an
    already-reconstructed MKV (produced by batch_extract_skp.py)."""
    probe = subprocess.run(
        ["ffprobe", "-v", "error", "-show_entries", "stream=index:stream_tags=title",
         "-of", "csv=p=0", mkv_path],
        capture_output=True, text=True, encoding="utf-8", errors="replace"
    )
    vocal_stream_index = None
    for line in probe.stdout.strip().splitlines():
        parts = line.split(",", 1)
        if len(parts) == 2 and "vocal" in parts[1].lower():
            vocal_stream_index = parts[0]
            break

    if vocal_stream_index is None:
        raise RuntimeError("Could not find an audio stream titled 'Original (Vocal)' in this MKV. "
                            "Was it produced by batch_extract_skp.py?")

    vocal_wav = os.path.join(tmpdir, "vocal.wav")
    cmd = ["ffmpeg", "-y", "-i", mkv_path, "-map", f"0:{vocal_stream_index}",
           "-ar", "44100", vocal_wav]
    proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if proc.returncode != 0:
        raise RuntimeError(f"Failed to extract vocal track: {proc.stderr[-500:]}")
    return vocal_wav


def get_video_and_original_karaoke(mkv_path, tmpdir, keep_original_karaoke):
    video_mkv = os.path.join(tmpdir, "video_only.mkv")
    cmd = ["ffmpeg", "-y", "-i", mkv_path, "-map", "0:v", "-c", "copy", video_mkv]
    subprocess.run(cmd, capture_output=True, text=True, check=True, encoding="utf-8", errors="replace")

    original_karaoke_wav = None
    if keep_original_karaoke:
        probe = subprocess.run(
            ["ffprobe", "-v", "error", "-show_entries", "stream=index:stream_tags=title",
             "-of", "csv=p=0", mkv_path],
            capture_output=True, text=True, encoding="utf-8", errors="replace"
        )
        for line in probe.stdout.strip().splitlines():
            parts = line.split(",", 1)
            if len(parts) == 2 and "karaoke" in parts[1].lower():
                idx = parts[0]
                original_karaoke_wav = os.path.join(tmpdir, "orig_karaoke.wav")
                subprocess.run(["ffmpeg", "-y", "-i", mkv_path, "-map", f"0:{idx}",
                                original_karaoke_wav], capture_output=True, text=True, check=True, encoding="utf-8", errors="replace")
                break
    return video_mkv, original_karaoke_wav


def run_vocal_separation(vocal_wav, model_filename, tmpdir, use_cuda=False):
    """Run audio-separator on the clean vocal track to produce a fresh
    instrumental. Returns path to the generated instrumental WAV."""
    sep_out_dir = os.path.join(tmpdir, "separated")
    os.makedirs(sep_out_dir, exist_ok=True)

    cmd = ["audio-separator", vocal_wav,
           "--model_filename", model_filename,
           "--output_dir", sep_out_dir,
           "--output_format", "WAV"]
    if use_cuda:
        cmd.append("--use_cuda")
    proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if proc.returncode != 0:
        raise RuntimeError(f"audio-separator failed: {proc.stderr[-1000:] or proc.stdout[-1000:]}")

    # audio-separator names outputs like "vocal_(Instrumental)_MODEL.wav" --
    # glob for it rather than hardcoding the exact naming convention
    candidates = glob.glob(os.path.join(sep_out_dir, "*nstrumental*.wav"))
    if not candidates:
        # some models/presets use different stem naming -- list what we got
        all_files = glob.glob(os.path.join(sep_out_dir, "*"))
        raise RuntimeError(f"Could not find an Instrumental output file. "
                            f"Files produced: {all_files}")
    return candidates[0]


def mux_final(video_mkv, instrumental_wav, vocal_wav, original_karaoke_wav,
              out_path, output_format):
    inputs = ["-i", video_mkv, "-i", instrumental_wav, "-i", vocal_wav]
    titles = ["Karaoke (AI Instrumental)", "Original (Vocal)"]
    if original_karaoke_wav:
        inputs += ["-i", original_karaoke_wav]
        titles.append("Original Karaoke (Embedded)")

    codec = "aac" if output_format == "aac" else "flac"
    cmd = ["ffmpeg", "-y"] + inputs + ["-map", "0:v"]
    for i in range(len(titles)):
        cmd += ["-map", f"{i+1}:a"]
    cmd += ["-c:v", "copy", "-c:a", codec]
    if codec == "aac":
        cmd += ["-b:a", "256k"]
    for i, title in enumerate(titles):
        cmd += [f"-metadata:s:a:{i}", f"title={title}"]
    cmd += [out_path]

    proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if proc.returncode != 0 or not os.path.exists(out_path):
        raise RuntimeError(f"Final mux failed: {proc.stderr[-800:]}")


def process_one(input_path, out_path, model_filename, args, tmpdir):
    t0 = time.time()
    ext = os.path.splitext(input_path)[1].lower()

    if ext in (".skp", ".vob"):
        raise RuntimeError(
            "Direct .skp/.vob input not yet wired up in this script -- "
            "run batch_extract_skp.py first to produce the .mkv, then "
            "point this script at that output. (Straightforward to add "
            "if you'd rather skip the intermediate file -- let me know.)")

    vocal_wav = find_vocal_track_from_mkv(input_path, tmpdir)

    if args.compare_only:
        instrumental = run_vocal_separation(vocal_wav, model_filename, tmpdir, args.use_cuda)
        shutil.copy(vocal_wav, out_path.replace(".mkv", ".vocal.wav"))
        shutil.copy(instrumental, out_path.replace(".mkv", ".instrumental.wav"))
        return {"elapsed_sec": round(time.time() - t0, 1), "mode": "compare_only"}

    video_mkv, original_karaoke_wav = get_video_and_original_karaoke(
        input_path, tmpdir, args.keep_original_karaoke)
    instrumental = run_vocal_separation(vocal_wav, model_filename, tmpdir, args.use_cuda)
    mux_final(video_mkv, instrumental, vocal_wav, original_karaoke_wav,
              out_path, args.output_format)

    return {"elapsed_sec": round(time.time() - t0, 1),
            "output_size": os.path.getsize(out_path)}


def gather_inputs(input_path, limit):
    if os.path.isfile(input_path):
        files = [input_path]
    else:
        files = []
        for root, _, fns in os.walk(input_path):
            for fn in fns:
                if fn.lower().endswith(".mkv"):
                    files.append(os.path.join(root, fn))
        files.sort()
    if limit:
        files = files[:limit]
    return files


def main():
    ap = argparse.ArgumentParser(description="Generate AI-separated karaoke tracks to replace low-quality embedded ones")
    ap.add_argument("input_path")
    ap.add_argument("output_folder")
    ap.add_argument("--model", required=True,
                     help="Model filename for audio-separator (run `audio-separator --list_models` to see options)")
    ap.add_argument("--use-cuda", dest="use_cuda", action="store_true", default=True,
                     help="Use Nvidia GPU via CUDA (default: on). Requires audio-separator "
                          "installed with CUDA-enabled torch/onnxruntime (e.g. via conda: "
                          "conda install pytorch=*=*cuda* onnxruntime=*=*cuda* audio-separator "
                          "-c pytorch -c conda-forge)")
    ap.add_argument("--no-cuda", dest="use_cuda", action="store_false",
                     help="Force CPU instead (slower, but works without a GPU setup)")
    ap.add_argument("--keep-original-karaoke", action="store_true")
    ap.add_argument("--compare-only", action="store_true")
    ap.add_argument("--output-format", choices=["aac", "flac"], default="aac")
    ap.add_argument("--limit", type=int, default=None)
    ap.add_argument("--overwrite", action="store_true")
    ap.add_argument("--keep-temp", action="store_true")
    ap.add_argument("--on-low-space", choices=["exit", "pause"], default="exit",
                     help="Behavior when output drive runs low on space (default: exit, "
                          "resumable by just re-running the same command)")
    args = ap.parse_args()

    if not shutil.which("ffmpeg"):
        print("ERROR: ffmpeg not found on PATH.")
        sys.exit(1)
    if not shutil.which("audio-separator"):
        print("ERROR: audio-separator not found on PATH.")
        print('Install with: pip install "audio-separator[cpu]" --break-system-packages')
        print("(or [gpu] if you have an Nvidia card)")
        sys.exit(1)

    if args.use_cuda:
        print("Checking GPU/CUDA availability (audio-separator --env_info)...")
        env_check = subprocess.run(["audio-separator", "--env_info"], capture_output=True, text=True, encoding="utf-8", errors="replace")
        env_output = env_check.stdout + env_check.stderr
        if "CUDAExecutionProvider available" in env_output:
            print("  CUDA is available and will be used.\n")
        else:
            print("  WARNING: --use-cuda was requested, but CUDAExecutionProvider was")
            print("  NOT reported as available. This run will likely fall back to CPU")
            print("  (much slower). Check your conda env has CUDA-enabled torch/onnxruntime:")
            print("    conda install pytorch=*=*cuda* onnxruntime=*=*cuda* audio-separator -c pytorch -c conda-forge")
            print(f"  Full --env_info output for reference:\n{env_output}\n")

    base_dir = args.input_path if os.path.isdir(args.input_path) else os.path.dirname(args.input_path)
    files = gather_inputs(args.input_path, args.limit)
    print(f"Found {len(files)} file(s) to process.\n")

    os.makedirs(args.output_folder, exist_ok=True)
    report_path = os.path.join(args.output_folder, "_ai_karaoke_report.csv")

    results = []
    for i, path in enumerate(files, 1):
        rel = os.path.relpath(path, base_dir)
        out_path = os.path.join(args.output_folder, rel)
        print(f"[{i}/{len(files)}] {rel}")

        if os.path.exists(out_path) and not args.overwrite:
            print("    -> skipped (already exists)")
            results.append({"file": rel, "status": "skipped_existing"})
            continue

        os.makedirs(os.path.dirname(out_path) or ".", exist_ok=True)

        needed_estimate = os.path.getsize(path)
        if not check_disk_space(args.output_folder, needed_estimate, args.on_low_space):
            print(f"\nStopped at file {i}/{len(files)} due to low disk space. "
                  f"Report so far: {report_path}")
            break

        row = {"file": rel}

        tmpdir_ctx = tempfile.TemporaryDirectory()
        try:
            stats = process_one(path, out_path, args.model, args, tmpdir_ctx.name)
            row.update(stats)
            row["status"] = "OK"
            print(f"    -> OK ({stats['elapsed_sec']}s)")
        except Exception as e:
            row["status"] = f"FAILED: {e}"
            print(f"    -> FAILED: {e}")
        finally:
            if not args.keep_temp:
                tmpdir_ctx.cleanup()

        results.append(row)
        fieldnames = sorted({k for r in results for k in r.keys()})
        with open(report_path, "w", newline="", encoding="utf-8") as f:
            writer = csv.DictWriter(f, fieldnames=fieldnames)
            writer.writeheader()
            writer.writerows(results)

    ok = sum(1 for r in results if r["status"] == "OK")
    failed = sum(1 for r in results if str(r["status"]).startswith("FAILED"))
    times = [r["elapsed_sec"] for r in results if "elapsed_sec" in r]
    print(f"\nDone. {ok} OK, {failed} failed. Report: {report_path}")
    if times:
        avg = sum(times) / len(times)
        print(f"Average time per song: {avg:.1f}s")
        print(f"Estimated time for 56,353 songs at this rate: {avg * 56353 / 3600:.1f} hours")


if __name__ == "__main__":
    main()

'@
Set-Content -Path (Join-Path $InstallPath "generate_ai_karaoke.py") -Value $scriptContent_aikaraoke -Encoding UTF8


Write-Host "  Wrote: batch_extract_skp.py"
Write-Host "  Wrote: mkv_to_mp4.py"
Write-Host "  Wrote: generate_ai_karaoke.py"

# ---------- Step 5: Optional AI karaoke dependency ----------
Write-Host "`n[5/5] Optional: install AI vocal separation (audio-separator)?" -ForegroundColor Yellow
Write-Host "  This is only needed for generate_ai_karaoke.py, and pulls in"
Write-Host "  PyTorch (~1-2 GB download). You can skip this now and run it"
Write-Host "  later with:"
Write-Host "    $InstallPath\venv\Scripts\pip.exe install ""audio-separator[cpu]"""
$answer = Read-Host "  Install now? (y/N)"
if ($answer -eq "y" -or $answer -eq "Y") {
    & "$InstallPath\venv\Scripts\pip.exe" install "audio-separator[cpu]"
} else {
    Write-Host "  Skipped. Install later if you want the AI karaoke feature."
}

Write-Host "`n=== Setup complete! ===" -ForegroundColor Green
Write-Host "Project folder: $InstallPath"
Write-Host "`nTo use the tools, open PowerShell and run:"
Write-Host "  cd `"$InstallPath`""
Write-Host "  .\venv\Scripts\Activate.ps1"
Write-Host "  python batch_extract_skp.py <input> <output> [options]"
Write-Host "`nSee PARAMETERS.md (in this folder) for the full command reference."
