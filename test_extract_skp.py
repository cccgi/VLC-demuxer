#!/usr/bin/env python3
"""
test_extract_skp.py -- validate the full .skp extraction pipeline on a
small sample before running it across the whole 56k-file library.

For each input .skp file:
  1. Read header field at offset 0x18 to find where the embedded MKV starts.
  2. Parse the MKV's own EBML structure (EBML header + Segment) to find
     precisely where it ends -- NOT by searching for byte patterns, which
     produced false positives earlier in this investigation.
  3. Validate an MP4/M4A ('ftyp' box) begins right there.
  4. Walk the MP4 box structure to find where THAT file truly ends --
     if there are more bytes after it, that's evidence of a second
     embedded audio file (possible backing track).
  5. Write out video.mkv, audio1.m4a, (audio2.m4a if found), and a
     remuxed combined.mkv with both video+audio via ffmpeg.
  6. Verify the combined file with ffprobe and report a summary.

Usage:
    python3 test_extract_skp.py /path/to/skp_folder /path/to/output_folder [count]

    count defaults to 10.
"""

import sys
import os
import struct
import subprocess
import csv


def read_vint_size(data, pos):
    """Read an EBML variable-length size integer (marker bit stripped)."""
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


def find_mkv_end(data, start):
    """Parse EBML Header + Segment starting at `start`, return offset
    where the Segment's declared content ends (i.e. where the MKV file
    should logically end)."""
    pos = start
    if data[pos:pos+4] != b"\x1a\x45\xdf\xa3":
        raise ValueError(f"No EBML header magic at offset {pos}")
    pos += 4
    ebml_size, n = read_vint_size(data, pos)
    pos += n + ebml_size  # skip past EBML header content

    if data[pos:pos+4] != b"\x18\x53\x80\x67":
        raise ValueError(f"No Segment element at offset {pos}")
    pos += 4
    seg_size, n2 = read_vint_size(data, pos)
    pos += n2
    segment_content_start = pos
    segment_content_end = pos + seg_size
    return segment_content_start, segment_content_end


def parse_mp4_boxes(data, start):
    """Walk top-level MP4/M4A boxes starting at `start`. Returns the
    offset where the container truly ends (should be start + its own
    declared total size, if well-formed)."""
    pos = start
    n = len(data)
    while pos + 8 <= n:
        size = int.from_bytes(data[pos:pos+4], "big")
        box_type = data[pos+4:pos+8]
        if not box_type.isalnum() and box_type not in (b"ftyp", b"moov", b"mdat", b"free", b"skip", b"udta"):
            # doesn't look like a plausible fourcc -- stop here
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


def find_ftyp_validated(data, near_offset, slack=256):
    """Look for a real 'ftyp' box very close to the expected offset,
    validating the box-size field looks sane (rules out coincidental
    byte matches deep in compressed video data)."""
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
            if 8 <= box_size <= 64:  # real ftyp boxes are small
                return box_start
        idx = rel + 1


def process_one(skp_path, out_dir):
    result = {"file": os.path.basename(skp_path), "status": "unknown"}
    with open(skp_path, "rb") as f:
        data = f.read()

    total_size = len(data)
    result["total_size"] = total_size

    header_end = struct.unpack_from("<I", data, 0x18)[0]

    try:
        seg_start, seg_end = find_mkv_end(data, header_end)
    except ValueError as e:
        result["status"] = f"FAILED parsing MKV structure: {e}"
        return result

    mp4_start = find_ftyp_validated(data, seg_end)
    if mp4_start is None:
        result["status"] = "FAILED: no valid ftyp found near expected MKV end"
        return result

    video_bytes = data[header_end:mp4_start]
    audio1_bytes_region_start = mp4_start

    audio1_end = parse_mp4_boxes(data, mp4_start)
    audio1_bytes = data[mp4_start:audio1_end]

    leftover = total_size - audio1_end
    result["leftover_after_audio1"] = leftover

    audio2_bytes = None
    if leftover > 1000:  # more than trivial padding -- check for a second file
        mp4_2_start = find_ftyp_validated(data, audio1_end, slack=64)
        if mp4_2_start is not None:
            audio2_end = parse_mp4_boxes(data, mp4_2_start)
            audio2_bytes = data[mp4_2_start:audio2_end]
            result["second_audio_found"] = True
            result["second_audio_size"] = len(audio2_bytes)
        else:
            result["second_audio_found"] = False
            result["unidentified_trailing_bytes"] = leftover
    else:
        result["second_audio_found"] = False

    base = os.path.splitext(os.path.basename(skp_path))[0]
    video_path = os.path.join(out_dir, base + ".video.mkv")
    audio1_path = os.path.join(out_dir, base + ".audio1.m4a")
    with open(video_path, "wb") as f:
        f.write(video_bytes)
    with open(audio1_path, "wb") as f:
        f.write(audio1_bytes)

    inputs = ["-i", video_path, "-i", audio1_path]
    if audio2_bytes:
        audio2_path = os.path.join(out_dir, base + ".audio2.m4a")
        with open(audio2_path, "wb") as f:
            f.write(audio2_bytes)
        inputs += ["-i", audio2_path]

    combined_path = os.path.join(out_dir, base + ".combined.mkv")
    cmd = ["ffmpeg", "-y"] + inputs + ["-c", "copy", combined_path]
    proc = subprocess.run(cmd, capture_output=True, text=True)

    if proc.returncode != 0 or not os.path.exists(combined_path):
        result["status"] = f"FAILED remux: {proc.stderr[-500:]}"
        return result

    probe = subprocess.run(
        ["ffprobe", "-v", "error", "-show_entries",
         "stream=codec_type,codec_name,duration", "-of", "csv=p=0", combined_path],
        capture_output=True, text=True
    )
    result["ffprobe_streams"] = probe.stdout.strip().replace("\n", " | ")
    result["combined_size"] = os.path.getsize(combined_path)
    result["status"] = "OK"
    return result


def main():
    if len(sys.argv) < 3:
        print("Usage: python3 test_extract_skp.py /path/to/skp_folder /path/to/output_folder [count]")
        sys.exit(1)

    skp_folder = sys.argv[1]
    out_dir = sys.argv[2]
    count = int(sys.argv[3]) if len(sys.argv) > 3 else 10

    os.makedirs(out_dir, exist_ok=True)

    skp_files = []
    for root, _, files in os.walk(skp_folder):
        for fn in files:
            if fn.lower().endswith(".skp"):
                skp_files.append(os.path.join(root, fn))
                if len(skp_files) >= count:
                    break
        if len(skp_files) >= count:
            break

    print(f"Found {len(skp_files)} .skp files to test.\n")

    results = []
    for i, path in enumerate(skp_files, 1):
        print(f"[{i}/{len(skp_files)}] {os.path.basename(path)}")
        try:
            r = process_one(path, out_dir)
        except Exception as e:
            r = {"file": os.path.basename(path), "status": f"EXCEPTION: {e}"}
        print(f"    -> {r['status']}")
        results.append(r)

    report_path = os.path.join(out_dir, "_test_report.csv")
    fieldnames = sorted({k for r in results for k in r.keys()})
    with open(report_path, "w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=fieldnames)
        writer.writeheader()
        writer.writerows(results)

    ok_count = sum(1 for r in results if r["status"] == "OK")
    print(f"\n{ok_count}/{len(results)} succeeded. Full report: {report_path}")


if __name__ == "__main__":
    main()
