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
