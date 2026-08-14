/*****************************************************************************
 * skp_header.h : HomeKara .skp container -- byte-layout parser
 *
 * Direct C port of the format logic already validated in the Python
 * reference toolkit (batch_extract_skp.py: parse_skp() / scan_skp_fast()).
 * Do NOT re-derive this logic -- every rule here (header offset, EBML vint
 * decoding, MKV segment-end walk, ftyp boundary detection, the "second
 * ftyp means a new concatenated file" fix) was already discovered and
 * fixed against real files. This file's only job is a faithful port.
 *
 * .skp format (see SKP_FORMAT_AND_RECONSTRUCTION_GUIDE.md for the full
 * writeup of how this was reverse-engineered):
 *
 *   [8 bytes]   "HomeKara" magic
 *   [24 bytes]  header fields (u32 LE at offset 0x18 = end offset of the
 *               JPEG thumbnail == start offset of the embedded MKV)
 *   [N bytes]   1 JPEG thumbnail (unused by playback, skipped over)
 *   [N bytes]   1 complete, standard .mkv file -- video only (H.264/HEVC)
 *   [N bytes]   1 complete, standard .m4a file -- audio track #1 (if any)
 *   [N bytes]   1 complete, standard .m4a file -- audio track #2 (if any)
 *   ...         0, 1, 2, or (unconfirmed but handled) more audio tracks
 *
 * Known variance handled here (ported straight from the Python tooling):
 *   - Padding of 0-16+ bytes before each embedded file's header -- we
 *     search a slack window rather than assuming a fixed offset.
 *   - A `ftyp` box is only ever legitimate as the FIRST box of an MP4/M4A
 *     file. Hitting a second one mid-walk means a new concatenated file
 *     has begun -- this is the exact boundary bug fixed in the Python
 *     tooling; the C port must not rediscover it.
 *****************************************************************************/

#ifndef SKP_HEADER_H
#define SKP_HEADER_H

#include <stdint.h>
#include <stdbool.h>

/* Out-of-tree build shims -- see the matching comment in skp_demux.c and
 * BUILD_AND_TEST.md for why these are needed on mingw-w64. Guarded so it's
 * harmless if skp_demux.c's copy of this shim already ran first via
 * translation-unit ordering. */
#ifdef _WIN32
# include <winsock2.h>
# ifndef poll
#  define poll(fds, nfds, timeout) WSAPoll((fds), (nfds), (timeout))
# endif
#endif

#ifndef N_
# define N_(str) (str)
#endif

#include <vlc_common.h>
#include <vlc_stream.h>

/* Format constants */
#define SKP_MAGIC           "HomeKara"
#define SKP_MAGIC_LEN        8
#define SKP_HEADER_MIN_SIZE  32   /* magic + header fields, must be readable
                                     before we even attempt a probe */
#define SKP_HEADER_END_OFFSET 0x18 /* u32 LE: byte offset where the JPEG
                                       thumbnail ends / embedded MKV begins */

/* Practical cap -- format guide notes 0/1/2 tracks confirmed in the wild,
 * 3+ unconfirmed but the walk logic generalizes to any count. Cap exists
 * only to keep the layout struct fixed-size and bound worst-case parsing
 * time on a corrupt/adversarial file; raise if real files are ever found
 * with more. */
#define SKP_MAX_AUDIO_TRACKS 8

/* One embedded audio track's byte range within the .skp file */
typedef struct
{
    uint64_t start;
    uint64_t end;   /* exclusive */
} skp_range_t;

/* Fully parsed layout of one .skp file: the byte ranges of the embedded
 * video (MKV) and each embedded audio (M4A) sub-stream. Everything here is
 * a byte offset into the ORIGINAL .skp stream -- nothing is copied out.
 * This is exactly the information the aggregator demux (Architecture A)
 * needs in order to hand each range to VLC's own MKV/MP4 demuxers as a
 * byte-range-clipped sub-stream. */
typedef struct
{
    uint64_t   video_start;
    uint64_t   video_end;      /* exclusive; the TRUE end of the embedded MKV
                                   Segment (== first audio_start, or EOF if
                                   there are no embedded audio tracks). This
                                   is the real, full byte range -- it
                                   INCLUDES a trailing top-level Cues element
                                   if one is present. Do NOT shrink this to
                                   exclude Cues (an earlier version of this
                                   code did) -- see video_hide_from below for
                                   why, and skp_substream.c's big comment for
                                   how the two work together. */

    /* Absolute offset (same coordinate space as video_start/video_end) of
     * a trailing top-level KaxCues element within the video range, or
     * UINT64_MAX if none was found. NOT a second content boundary --
     * video_end above is still the real, full end. This tells
     * skp_substream_New() (see its big comment) where to draw the line
     * between "ordinary sequential Cluster-walk reads" (which must hit a
     * clean EOF here, or VLC 3.0.2's own mkv module crashes -- see
     * skp_demux.c's Phase 3 history comment) and "explicit SeekHead-
     * driven random-access reads" (which must be allowed through, or mkv
     * can't load Cues at all and falls back to slow/imprecise seeking). */
    uint64_t   video_hide_from;

    unsigned   audio_count;    /* 0 .. SKP_MAX_AUDIO_TRACKS */
    skp_range_t audio[SKP_MAX_AUDIO_TRACKS];

    uint64_t   total_size;
    uint64_t   unaccounted_bytes; /* trailing bytes past the last recognized
                                      track -- expected to be small/zero;
                                      large values indicate an unrecognized
                                      trailing structure worth flagging */
} skp_layout_t;

/**
 * Cheap probe: does this stream start with the "HomeKara" magic and have
 * enough bytes to plausibly be a valid header? Uses vlc_stream_Peek only
 * (non-destructive, does not advance the stream position) so it is safe
 * to call from a demux module's Open() probe callback even if this module
 * ultimately declines to handle the file.
 *
 * Returns true if the file looks like a .skp container, false otherwise.
 */
bool skp_probe(stream_t *s);

/**
 * Full layout parse: locate the embedded video and every embedded audio
 * track's byte range. Requires a SEEKABLE stream (uses vlc_stream_Seek
 * to jump between header fields, EBML/Segment boundaries, and each
 * candidate ftyp search window, mirroring scan_skp_fast()'s seek-based
 * approach rather than parse_skp()'s whole-file-in-memory approach --
 * appropriate for VLC, which should never need to load a multi-GB file
 * fully into memory just to find track boundaries).
 *
 * On success, returns VLC_SUCCESS and fills *out. On failure (bad magic,
 * corrupt/truncated EBML structure, etc.), returns VLC_EGENERIC and *out
 * is left in an undefined state.
 */
int skp_parse_layout(stream_t *s, skp_layout_t *out);

#endif /* SKP_HEADER_H */
