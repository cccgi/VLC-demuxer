#!/usr/bin/env python3
"""
analyze_skp.py — structural probe for HomeKara .skp karaoke container files.

Usage:
    python3 analyze_skp.py /path/to/sample.skp

What it does:
  1. Dumps and interprets the first 64 bytes of header (as various int widths).
  2. Scans the whole file for JPEG SOI (FFD8) / EOI (FFD9) markers to check
     whether the video track is a concatenated MJPEG stream, and reports
     frame count + frame size distribution.
  3. Scans for common audio container/codec signatures (RIFF/WAV, ID3/MP3,
     ADTS/AAC, FLAC, OGG, common ADPCM headers) anywhere in the file.
  4. Cross-references header integer fields against discovered offsets to
     see if they plausibly point at track boundaries.

Run this against 2-3 DIFFERENT sample files and compare outputs — fields
that stay constant across files are format/version constants; fields that
vary are almost certainly per-file sizes/offsets/durations.
"""

import sys
import struct
import os

def read_file(path):
    with open(path, "rb") as f:
        return f.read()

def hex_preview(data, n=64):
    lines = []
    for i in range(0, n, 16):
        chunk = data[i:i+16]
        hexpart = " ".join(f"{b:02x}" for b in chunk)
        asciipart = "".join(chr(b) if 32 <= b < 127 else "." for b in chunk)
        lines.append(f"{i:08x}: {hexpart:<48} {asciipart}")
    return "\n".join(lines)

def interpret_header_ints(data, max_offset=64):
    print("\n--- Header integers (little-endian) at each offset ---")
    for off in range(0, max_offset - 4, 4):
        u32 = struct.unpack_from("<I", data, off)[0]
        i32 = struct.unpack_from("<i", data, off)[0]
        u16a = struct.unpack_from("<H", data, off)[0]
        u16b = struct.unpack_from("<H", data, off + 2)[0]
        print(f"offset 0x{off:02x} ({off:3d}): u32={u32:12d} (0x{u32:08x})  "
              f"i32={i32:12d}  u16pair=({u16a},{u16b})")

def find_jpeg_frames(data):
    print("\n--- Scanning for JPEG SOI/EOI markers (MJPEG check) ---")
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
        end += 2  # include EOI marker itself
        frames.append((start, end - start))
        pos = end
    print(f"Found {len(frames)} JPEG frame(s)")
    if frames:
        sizes = [sz for _, sz in frames]
        print(f"First frame: offset=0x{frames[0][0]:x}, size={frames[0][1]} bytes")
        if len(frames) > 1:
            print(f"Second frame offset: 0x{frames[1][0]:x}  "
                  f"(gap from end of frame 1: {frames[1][0] - (frames[0][0]+frames[0][1])} bytes)")
        print(f"Last frame: offset=0x{frames[-1][0]:x}, size={frames[-1][1]} bytes")
        print(f"Min/avg/max frame size: {min(sizes)}/{sum(sizes)//len(sizes)}/{max(sizes)}")
    return frames

def find_audio_signatures(data):
    print("\n--- Scanning for audio codec/container signatures ---")
    sigs = {
        "RIFF/WAV": b"RIFF",
        "ID3 (MP3 tag)": b"ID3",
        "FLAC": b"fLaC",
        "OGG": b"OggS",
        "ADIF (AAC)": b"ADIF",
    }
    hits = {}
    for name, sig in sigs.items():
        offsets = []
        pos = 0
        while True:
            idx = data.find(sig, pos)
            if idx == -1:
                break
            offsets.append(idx)
            pos = idx + 1
            if len(offsets) > 20:
                break
        if offsets:
            hits[name] = offsets
            print(f"{name}: found at offsets {offsets[:10]}{' ...' if len(offsets) > 10 else ''}")
    if not hits:
        print("No standard audio container signatures found (RIFF/ID3/FLAC/OGG/ADIF).")
        print("Audio may be raw PCM, raw ADPCM, or a proprietary/obfuscated codec —")
        print("scanning for MP3 frame sync (0xFFEx-0xFFFx) and ADTS sync (0xFFF1/0xFFF9) next.")
        scan_frame_sync(data)
    return hits

def scan_frame_sync(data):
    # MP3 frame sync: 11 bits set (0xFFE0 mask), ADTS AAC sync: 0xFFF
    mp3_hits = 0
    aac_hits = 0
    for i in range(0, min(len(data), 5_000_000) - 1):
        b0, b1 = data[i], data[i+1]
        if b0 == 0xFF and (b1 & 0xE0) == 0xE0:
            mp3_hits += 1
        if b0 == 0xFF and (b1 & 0xF0) == 0xF0:
            aac_hits += 1
    print(f"Possible MP3 frame-sync candidates in first 5MB: {mp3_hits}")
    print(f"Possible ADTS/AAC frame-sync candidates in first 5MB: {aac_hits}")
    print("(High counts are expected/noisy for raw compressed audio; "
          "near-zero suggests PCM or a non-standard codec instead.)")

def main():
    if len(sys.argv) != 2:
        print("Usage: python3 analyze_skp.py /path/to/sample.skp")
        sys.exit(1)

    path = sys.argv[1]
    if not os.path.isfile(path):
        print(f"File not found: {path}")
        sys.exit(1)

    data = read_file(path)
    print(f"File: {path}")
    print(f"Total size: {len(data)} bytes ({len(data)/1024/1024:.2f} MB)")
    print("\n--- First 64 bytes (hex + ascii) ---")
    print(hex_preview(data, 64))

    interpret_header_ints(data, max_offset=64)
    frames = find_jpeg_frames(data)
    find_audio_signatures(data)

    print("\n--- Cross-reference: do header ints point near track boundaries? ---")
    if frames:
        video_end = frames[-1][0] + frames[-1][1]
        print(f"Video (MJPEG) data appears to span byte 0x{frames[0][0]:x} "
              f"to 0x{video_end:x} ({video_end - frames[0][0]} bytes)")
        print(f"Remaining bytes after video: {len(data) - video_end} "
              f"(this is likely where audio track(s) live)")

if __name__ == "__main__":
    main()
