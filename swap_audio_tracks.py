#!/usr/bin/env python3
"""
swap_audio_tracks.py -- swap the order of the two audio tracks in
already-reconstructed .mkv/.mp4 files (from batch_extract_skp.py or
mkv_to_mp4.py). Useful because the original SKPlayer Android app appears
to read audio tracks by raw stream index rather than by title metadata,
so files built with "karaoke first, vocal second" (for VLC/Photos
compatibility) end up backwards when played back in SKPlayer itself.

No re-encoding -- video and audio are stream-copied, so this is fast and
lossless. It just reorders which stream comes first.

Usage:
    # Single file
    python3 swap_audio_tracks.py "/path/to/song.mkv" /path/to/output_folder

    # Whole folder (recursive, preserves subfolder structure)
    python3 swap_audio_tracks.py /path/to/folder /path/to/output_folder

    # Swap in place (overwrite originals -- use with care, no undo)
    python3 swap_audio_tracks.py /path/to/folder --in-place

Options:
    --in-place            Overwrite the original files instead of writing
                           to a separate output folder (atomic per-file:
                           writes to a temp file, then replaces original
                           only on success)
    --limit N              Only process first N files (for testing)
    --overwrite            Reprocess even if output already exists
                            (ignored with --in-place)
    --on-low-space {exit,pause}   Behavior when output drive runs low on
                                   space (default: exit, resumable by
                                   just re-running the same command)
"""

import sys
import os
import subprocess
import shutil
import argparse
import csv
import time
import tempfile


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


def get_audio_tracks(path):
    """Returns list of (stream_index, title) for audio streams, in
    current file order."""
    probe = subprocess.run(
        ["ffprobe", "-v", "error", "-select_streams", "a",
         "-show_entries", "stream=index:stream_tags=title",
         "-of", "csv=p=0", path],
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


def swap_one(in_path, out_path):
    tracks = get_audio_tracks(in_path)
    if len(tracks) < 2:
        raise RuntimeError(f"Expected at least 2 audio tracks, found {len(tracks)} -- nothing to swap")
    if len(tracks) > 2:
        print(f"    (note: {len(tracks)} audio tracks found, not 2 -- reversing full order)")

    reversed_tracks = list(reversed(tracks))
    is_mp4 = os.path.splitext(out_path)[1].lower() == ".mp4"

    cmd = ["ffmpeg", "-y", "-i", in_path, "-map", "0:v"]
    for idx, _ in reversed_tracks:
        cmd += ["-map", f"0:{idx}"]
    cmd += ["-c", "copy"]

    for i, (_, title) in enumerate(reversed_tracks):
        if title:
            cmd += [f"-metadata:s:a:{i}", f"title={title}"]

    if is_mp4:
        cmd += ["-movflags", "+faststart"]
        for i, (_, title) in enumerate(reversed_tracks):
            is_vocal = "vocal" in title.lower()
            cmd += [f"-disposition:a:{i}", "default" if is_vocal else "0"]

    cmd += [out_path]
    proc = subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")
    if proc.returncode != 0 or not os.path.exists(out_path):
        raise RuntimeError(f"ffmpeg swap failed: {proc.stderr[-800:]}")

    return {"track_count": len(tracks), "output_size": os.path.getsize(out_path)}


def swap_in_place(path):
    ext = os.path.splitext(path)[1]
    fd, tmp_path = tempfile.mkstemp(suffix=ext, dir=os.path.dirname(path))
    os.close(fd)
    try:
        stats = swap_one(path, tmp_path)
        os.replace(tmp_path, path)  # atomic on same filesystem
        return stats
    except Exception:
        if os.path.exists(tmp_path):
            os.remove(tmp_path)
        raise


def gather_files(input_path, limit):
    if os.path.isfile(input_path):
        files = [input_path]
    else:
        files = []
        for root, _, fns in os.walk(input_path):
            for fn in fns:
                if fn.lower().endswith((".mkv", ".mp4")):
                    files.append(os.path.join(root, fn))
        files.sort()
    if limit:
        files = files[:limit]
    return files


def main():
    ap = argparse.ArgumentParser(description="Swap audio track order in reconstructed .mkv/.mp4 files (for SKPlayer compatibility)")
    ap.add_argument("input_path")
    ap.add_argument("output_folder", nargs="?", default=None,
                     help="Required unless --in-place is used")
    ap.add_argument("--in-place", action="store_true")
    ap.add_argument("--limit", type=int, default=None)
    ap.add_argument("--overwrite", action="store_true")
    ap.add_argument("--on-low-space", choices=["exit", "pause"], default="exit")
    args = ap.parse_args()

    if not args.in_place and not args.output_folder:
        print("ERROR: output_folder is required unless --in-place is used.")
        sys.exit(1)

    if not shutil.which("ffmpeg"):
        print("ERROR: ffmpeg not found on PATH.")
        sys.exit(1)

    base_dir = args.input_path if os.path.isdir(args.input_path) else os.path.dirname(args.input_path)
    files = gather_files(args.input_path, args.limit)
    print(f"Found {len(files)} file(s) to process.\n")

    if args.in_place:
        report_dir = base_dir
    else:
        os.makedirs(args.output_folder, exist_ok=True)
        report_dir = args.output_folder
    report_path = os.path.join(report_dir, "_swap_report.csv")

    results = []
    for i, path in enumerate(files, 1):
        rel = os.path.relpath(path, base_dir)
        print(f"[{i}/{len(files)}] {rel}")

        row = {"file": rel}

        if args.in_place:
            space_check_dir = os.path.dirname(path) or "."
            needed_estimate = os.path.getsize(path)
            if not check_disk_space(space_check_dir, needed_estimate, args.on_low_space):
                print(f"\nStopped at file {i}/{len(files)} due to low disk space.")
                break
            try:
                stats = swap_in_place(path)
                row.update(stats)
                row["status"] = "OK"
                print(f"    -> OK (tracks={stats['track_count']})")
            except Exception as e:
                row["status"] = f"FAILED: {e}"
                print(f"    -> FAILED: {e}")
        else:
            out_path = os.path.join(args.output_folder, rel)
            if os.path.exists(out_path) and not args.overwrite:
                print("    -> skipped (already exists)")
                results.append({"file": rel, "status": "skipped_existing"})
                continue

            os.makedirs(os.path.dirname(out_path) or ".", exist_ok=True)
            needed_estimate = os.path.getsize(path)
            if not check_disk_space(args.output_folder, needed_estimate, args.on_low_space):
                print(f"\nStopped at file {i}/{len(files)} due to low disk space.")
                break
            try:
                stats = swap_one(path, out_path)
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
