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
