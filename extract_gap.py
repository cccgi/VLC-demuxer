#!/usr/bin/env python3
"""
extract_gap.py — pull out the byte range between two consecutive MJPEG
frames in a HomeKara .skp file (the likely audio-per-frame region), and
try decoding it as various raw audio formats via ffmpeg to see what sticks.

Usage:
    python3 extract_gap.py /path/to/sample.skp [frame_index]

frame_index defaults to 1 (the gap between frame 1 and frame 2).
"""

import sys
import os
import struct
import subprocess
import shutil

def find_jpeg_frames(data, limit=None):
    soi = b"\xff\xd8"
    eoi = b"\xff\xd9"
    frames = []
    pos = 0
    while True:
        start = data.find(soi, pos)
        if start == -1:
            break
        end = data.find(eoi, start)
        if end == -1:
            break
        end += 2
        frames.append((start, end - start))
        pos = end
        if limit and len(frames) >= limit:
            break
    return frames

def validate_id3(data, offset):
    """Strictly check whether an 'ID3' hit is a real ID3v2 header."""
    if data[offset:offset+3] != b"ID3":
        return False
    if offset + 10 > len(data):
        return False
    ver_major = data[offset+3]
    ver_minor = data[offset+4]
    flags = data[offset+5]
    size_bytes = data[offset+6:offset+10]
    if ver_major not in (2, 3, 4):
        return False
    if any(b & 0x80 for b in size_bytes):  # synchsafe ints must have high bit clear
        return False
    return True

def hex_preview(data, n=128):
    lines = []
    for i in range(0, min(n, len(data)), 16):
        chunk = data[i:i+16]
        hexpart = " ".join(f"{b:02x}" for b in chunk)
        asciipart = "".join(chr(b) if 32 <= b < 127 else "." for b in chunk)
        lines.append(f"{i:08x}: {hexpart:<48} {asciipart}")
    return "\n".join(lines)

def try_ffmpeg_decode(raw_path, fmt, extra_args=None):
    """Try decoding raw_path as `fmt` via ffmpeg, report basic stats."""
    out_path = raw_path + f".{fmt.replace(':','_')}.wav"
    cmd = ["ffmpeg", "-y", "-f", fmt]
    if extra_args:
        cmd += extra_args
    cmd += ["-i", raw_path, out_path]
    result = subprocess.run(cmd, capture_output=True, text=True)
    ok = result.returncode == 0 and os.path.exists(out_path) and os.path.getsize(out_path) > 44
    stats = None
    if ok:
        # get basic volume/silence stats
        probe = subprocess.run(
            ["ffmpeg", "-i", out_path, "-af", "volumedetect", "-f", "null", "-"],
            capture_output=True, text=True
        )
        for line in probe.stderr.splitlines():
            if "mean_volume" in line or "max_volume" in line:
                stats = (stats or "") + line.strip() + " | "
    return ok, out_path if ok else None, stats

def main():
    if len(sys.argv) < 2:
        print("Usage: python3 extract_gap.py /path/to/sample.skp [frame_index]")
        sys.exit(1)

    path = sys.argv[1]
    frame_idx = int(sys.argv[2]) if len(sys.argv) > 2 else 1

    with open(path, "rb") as f:
        data = f.read()

    print(f"File size: {len(data)} bytes")

    frames = find_jpeg_frames(data, limit=frame_idx + 2)
    if len(frames) <= frame_idx:
        print("Not enough frames found.")
        sys.exit(1)

    frame_a_start, frame_a_size = frames[frame_idx - 1]
    frame_b_start, frame_b_size = frames[frame_idx]
    gap_start = frame_a_start + frame_a_size
    gap_end = frame_b_start
    gap = data[gap_start:gap_end]

    print(f"\nFrame {frame_idx}: offset=0x{frame_a_start:x} size={frame_a_size}")
    print(f"Frame {frame_idx+1}: offset=0x{frame_b_start:x}")
    print(f"Gap region: 0x{gap_start:x} to 0x{gap_end:x} ({len(gap)} bytes)\n")

    print("--- First 128 bytes of the gap ---")
    print(hex_preview(gap, 128))

    print("\n--- Last 64 bytes of the gap ---")
    print(hex_preview(gap[-64:], 64))

    # Validate any ID3-looking hits inside this gap
    pos = 0
    real_id3 = []
    while True:
        idx = gap.find(b"ID3", pos)
        if idx == -1:
            break
        if validate_id3(gap, idx):
            real_id3.append(idx)
        pos = idx + 1
    print(f"\nValidated (real) ID3v2 headers inside this gap: {len(real_id3)} {real_id3[:5]}")

    # Save raw gap for manual inspection / ffmpeg testing
    raw_path = os.path.splitext(path)[0] + f".gap{frame_idx}.raw"
    with open(raw_path, "wb") as f:
        f.write(gap)
    print(f"\nSaved raw gap bytes to: {raw_path}")

    if not shutil.which("ffmpeg"):
        print("\nffmpeg not found on PATH — skipping automatic codec brute-force.")
        print("Install with: brew install ffmpeg")
        return

    print("\n--- Brute-forcing candidate raw audio formats via ffmpeg ---")
    candidates = [
        ("s16le", ["-ar", "44100", "-ac", "2"]),
        ("s16le", ["-ar", "48000", "-ac", "2"]),
        ("s16le", ["-ar", "44100", "-ac", "1"]),
        ("u8",    ["-ar", "44100", "-ac", "2"]),
        ("mulaw", ["-ar", "8000", "-ac", "1"]),
        ("alaw",  ["-ar", "8000", "-ac", "1"]),
        ("mp3",   None),
        ("aac",   None),
        ("adpcm_ima_wav", ["-ar", "44100", "-ac", "2"]),
    ]
    any_success = False
    for fmt, extra in candidates:
        ok, out_path, stats = try_ffmpeg_decode(raw_path, fmt, extra)
        label = f"{fmt} {extra if extra else ''}"
        if ok:
            any_success = True
            print(f"  [OK]   {label:45s} -> {out_path}")
            if stats:
                print(f"          {stats}")
        else:
            print(f"  [fail] {label}")

    if not any_success:
        print("\nNo candidate format decoded cleanly. The audio may need a custom")
        print("codec, a different chunk boundary than assumed, or per-track headers")
        print("we haven't identified yet. Send back this full output and the hex")
        print("preview above so we can refine the next hypothesis.")

if __name__ == "__main__":
    main()
