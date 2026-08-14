#!/usr/bin/env python3
"""
analyze_wav_and_search_skp.py

Two jobs:
  1. Inspect the WAV file Antigravity extracted (sample rate, channels,
     bit depth, duration, size) so we know exactly what we're looking for.
  2. Scan the .skp file's embedded H.264 bitstream for NAL unit types,
     with special attention to SEI (type 6) units -- a legitimate part of
     the H.264 spec that can carry arbitrary custom payloads (ignored by
     normal decoders). If audio is hidden in the video stream rather than
     as a separate MKV track, this is the most likely place.
  3. Also do a raw byte search: look for a chunk of the WAV's raw PCM
     sample bytes appearing verbatim anywhere in the .skp file (in case
     audio is embedded uncompressed and byte-exact somewhere).

Usage:
    python3 analyze_wav_and_search_skp.py /path/to/extracted.wav /path/to/original.skp
"""

import sys
import os
import wave
import struct

def inspect_wav(path):
    print(f"=== WAV: {path} ===")
    size = os.path.getsize(path)
    print(f"File size: {size} bytes ({size/1024/1024:.2f} MB)")
    try:
        with wave.open(path, 'rb') as w:
            nchannels = w.getnchannels()
            sampwidth = w.getsampwidth()
            framerate = w.getframerate()
            nframes = w.getnframes()
            duration = nframes / framerate if framerate else 0
            print(f"Channels: {nchannels}")
            print(f"Sample width: {sampwidth} bytes ({sampwidth*8}-bit)")
            print(f"Sample rate: {framerate} Hz")
            print(f"Frame count: {nframes}")
            print(f"Duration: {duration:.2f} sec ({duration/60:.2f} min)")
            # Grab a representative chunk of raw PCM bytes from a few
            # seconds in (skip likely-silent intro) for byte searching
            w.setpos(min(int(framerate * 5), max(nframes - 1, 0)))
            sample_bytes = w.readframes(min(int(framerate * 0.25), nframes))
            return {
                "channels": nchannels, "sampwidth": sampwidth,
                "framerate": framerate, "nframes": nframes,
                "duration": duration, "sample_chunk": sample_bytes
            }
    except wave.Error as e:
        print(f"Could not parse as standard PCM WAV ({e}) -- "
              f"it may be float/extended format. Reading raw fmt chunk instead.")
        return inspect_wav_raw_fmt(path)

def inspect_wav_raw_fmt(path):
    with open(path, "rb") as f:
        data = f.read(200)
    if data[:4] != b"RIFF" or data[8:12] != b"WAVE":
        print("Not a RIFF/WAVE file at all.")
        return None
    idx = data.find(b"fmt ")
    if idx == -1:
        print("No fmt chunk found in first 200 bytes.")
        return None
    fmt_size = struct.unpack_from("<I", data, idx+4)[0]
    audio_format, channels, sample_rate, byte_rate, block_align, bits = \
        struct.unpack_from("<HHIIHH", data, idx+8)
    print(f"Audio format code: {audio_format} (1=PCM, 3=IEEE float, 0xFFFE=extensible)")
    print(f"Channels: {channels}, Sample rate: {sample_rate}, Bits: {bits}")
    return {"channels": channels, "sampwidth": bits//8, "framerate": sample_rate,
            "nframes": None, "duration": None, "sample_chunk": None}

def parse_nal_units(data, max_units=None):
    """Find Annex-B style NAL units (00 00 01 or 00 00 00 01 start codes)."""
    nals = []
    i = 0
    n = len(data)
    while i < n - 4:
        if data[i:i+3] == b"\x00\x00\x01":
            start = i + 3
        elif data[i:i+4] == b"\x00\x00\x00\x01":
            start = i + 4
        else:
            i += 1
            continue
        if start >= n:
            break
        nal_header = data[start]
        nal_type = nal_header & 0x1F
        # find next start code to know where this NAL ends
        next_pos = data.find(b"\x00\x00\x01", start)
        end = next_pos if next_pos != -1 else n
        nals.append((start, end - start, nal_type))
        i = end
        if max_units and len(nals) >= max_units:
            break
    return nals

def analyze_skp_nals(annexb_path):
    print(f"\n=== Scanning proper Annex-B H.264 stream: {annexb_path} ===")
    with open(annexb_path, "rb") as f:
        video_data = f.read()

    nals = parse_nal_units(video_data)
    print(f"Total NAL units found: {len(nals)}")

    from collections import Counter
    type_names = {
        0: "unspecified", 1: "non-IDR slice", 5: "IDR slice", 6: "SEI",
        7: "SPS", 8: "PPS", 9: "AUD", 10: "end of seq", 11: "end of stream",
        12: "filler", 13: "SPS ext", 14: "prefix", 19: "aux slice"
    }
    counts = Counter(t for _, _, t in nals)
    for t, c in sorted(counts.items()):
        sizes = [sz for _, sz, tt in nals if tt == t]
        avg_sz = sum(sizes) / len(sizes) if sizes else 0
        print(f"  NAL type {t:2d} ({type_names.get(t, 'other'):15s}): "
              f"{c:6d} units, avg size {avg_sz:8.0f} bytes, "
              f"total {sum(sizes):10d} bytes")

    sei_units = [(off, sz) for off, sz, t in nals if t == 6]
    if sei_units:
        print(f"\n{len(sei_units)} SEI units found. Extracting all SEI payloads...")
        sei_blob = b"".join(video_data[off:off+sz] for off, sz in sei_units)
        out_path = "/tmp/" + os.path.basename(annexb_path) + ".sei_payload.bin"
        with open(out_path, "wb") as f:
            f.write(sei_blob)
        print(f"Total SEI payload size: {len(sei_blob)} bytes "
              f"({len(sei_blob)/1024/1024:.2f} MB)")
        print(f"Saved combined SEI payload to: {out_path}")
        print("If this is many MB (comparable to a compressed audio track for "
              "the song's full duration), this is very likely where the audio "
              "is hidden. Try feeding it to ffmpeg with various format guesses, "
              "or share the hex preview of its first 64 bytes for identification.")
        print("\nFirst 64 bytes of combined SEI payload:")
        preview = sei_blob[:64]
        for i in range(0, len(preview), 16):
            chunk = preview[i:i+16]
            hexpart = " ".join(f"{b:02x}" for b in chunk)
            asciipart = "".join(chr(b) if 32 <= b < 127 else "." for b in chunk)
            print(f"{i:08x}: {hexpart:<48} {asciipart}")
    else:
        print("\nNo SEI NAL units found at all -- audio is not hidden this way.")

    return nals

def search_raw_pcm_match(search_path, sample_chunk):
    if not sample_chunk:
        print("\n(No raw PCM sample chunk available to search for -- "
              "WAV wasn't standard integer PCM.)")
        return
    print(f"\n=== Searching {search_path} for a verbatim byte match of "
          f"WAV sample chunk ({len(sample_chunk)} bytes) ===")
    with open(search_path, "rb") as f:
        data = f.read()
    idx = data.find(sample_chunk)
    if idx != -1:
        print(f"MATCH FOUND at offset 0x{idx:x} ({idx}) -- audio is embedded "
              f"as raw, uncompressed, byte-identical PCM at this location!")
    else:
        print("No verbatim match found. Audio (if embedded) is either "
              "compressed, byte-swapped/different endianness, resampled, "
              "or not stored as raw PCM anywhere in this file.")

def main():
    if len(sys.argv) != 3:
        print("Usage: python3 analyze_wav_and_search_skp.py /path/to/extracted.wav /path/to/video_annexb.h264")
        print("(Pass the ANNEX-B converted stream, not the raw .skp/.mkv -- "
              "see conversion command in the accompanying instructions.)")
        sys.exit(1)

    wav_path, annexb_path = sys.argv[1], sys.argv[2]

    wav_info = inspect_wav(wav_path)

    try:
        analyze_skp_nals(annexb_path)
    except Exception as e:
        print(f"\n(NAL scan failed: {e})")

    if wav_info:
        try:
            search_raw_pcm_match(annexb_path, wav_info.get("sample_chunk"))
        except Exception as e:
            print(f"\n(Raw PCM search failed: {e})")

if __name__ == "__main__":
    main()
