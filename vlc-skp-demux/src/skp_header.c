/*****************************************************************************
 * skp_header.c : HomeKara .skp container -- byte-layout parser (C port)
 *
 * Ported from batch_extract_skp.py's read_vint_size() / find_mkv_segment_end()
 * / find_ftyp_validated() / parse_mp4_end() / scan_skp_fast(). Comments
 * reference the Python function each block corresponds to, so the two can
 * be diffed against each other when validating the port (see Part 4,
 * "Testing & Validation Strategy", in VLC_SKP_DEMUXER_RESEARCH_AND_ARCHITECTURE.md --
 * the Python implementation is the ground-truth oracle for this file).
 *
 * NOT YET BUILT/LINKED AGAINST A REAL VLC SDK -- this is Phase 1 code
 * (probe-only plugin), written and reviewed against the public
 * vlc_stream.h API surface but not yet compiled in a real out-of-tree
 * build. Phase 0 (toolchain validation) should be completed first; see
 * PHASE0_TOOLCHAIN_VALIDATION.md.
 *****************************************************************************/

#include "skp_header.h"
#include <string.h>
#include <stdlib.h>
#include <inttypes.h>

/* ---- small stream helpers ------------------------------------------- */

/* Seek to an absolute offset, then Read() `len` bytes into the caller's
 * buffer. Used throughout instead of vlc_stream_Peek() because most calls
 * here jump between unrelated offsets (header fields, EBML/Segment
 * boundaries, ftyp search windows) rather than reading sequentially from
 * the current position -- Peek() only looks ahead from "here". */
static int skp_read_at(stream_t *s, uint64_t offset, uint8_t *buf, size_t len)
{
    if (vlc_stream_Seek(s, offset) != VLC_SUCCESS)
        return -1;
    ssize_t got = vlc_stream_Read(s, buf, len);
    return (got == (ssize_t)len) ? 0 : -1;
}

static uint32_t rd_u32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t rd_u32be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint64_t rd_u64be(const uint8_t *p)
{
    uint64_t hi = rd_u32be(p);
    uint64_t lo = rd_u32be(p + 4);
    return (hi << 32) | lo;
}

/* ---- probe ------------------------------------------------------------ */
/* Python reference: parse_skp()'s implicit check (open + first 8 bytes),
 * scan_skp_fast()'s explicit `head[:8] != b"HomeKara"` check. */

bool skp_probe(stream_t *s)
{
    const uint8_t *peek;
    ssize_t got = vlc_stream_Peek(s, &peek, SKP_HEADER_MIN_SIZE);
    if (got < SKP_HEADER_MIN_SIZE)
        return false; /* too short to even hold the header -- not our file,
                          not necessarily an error (e.g. zero-byte file) */

    return memcmp(peek, SKP_MAGIC, SKP_MAGIC_LEN) == 0;
}

/* ---- EBML vint reader --------------------------------------------------
 * Python reference: read_vint_size(). Same semantics: the number of
 * leading zero bits (within the byte) before the first set bit gives the
 * vint's total length in bytes; the value is the remaining bits of the
 * first byte followed by all bits of the subsequent bytes. */

static int skp_read_vint_size(const uint8_t *data, size_t avail,
                               uint64_t *value_out, unsigned *len_out)
{
    if (avail < 1)
        return -1;

    uint8_t first = data[0];
    if (first == 0)
        return -1; /* invalid EBML vint (leading byte is 0) */

    unsigned length = 1;
    uint8_t mask = 0x80;
    while (!(first & mask))
    {
        mask >>= 1;
        length++;
        if (length > 8)
            return -1; /* invalid EBML vint (too long) */
    }
    if (avail < length)
        return -1;

    uint64_t value = first & (mask - 1);
    for (unsigned i = 1; i < length; i++)
        value = (value << 8) | data[i];

    *value_out = value;
    *len_out = length;
    return 0;
}

/* ---- MKV segment-end walk -----------------------------------------------
 * Python reference: find_mkv_segment_end(). Locates where the embedded
 * MKV's own Segment element content ends, i.e. where the first embedded
 * audio track (if any) begins. Only reads small fixed-size chunks via
 * seek+read -- never loads the (potentially huge) video payload itself. */

#define EBML_HEADER_MAGIC "\x1a\x45\xdf\xa3"
#define MKV_SEGMENT_MAGIC "\x18\x53\x80\x67"

static int skp_find_mkv_segment_end(stream_t *s, uint64_t start,
                                     uint64_t *end_out, uint64_t *content_start_out)
{
    uint8_t chunk[32];

    if (skp_read_at(s, start, chunk, sizeof(chunk)) != 0)
    {
        msg_Err(s, "skp: could not read %zu byte(s) at offset %" PRIu64
                " looking for the embedded MKV's EBML header -- file may be "
                "truncated or the header offset field is corrupt.",
                sizeof(chunk), start);
        return -1;
    }
    if (memcmp(chunk, EBML_HEADER_MAGIC, 4) != 0)
    {
        msg_Err(s, "skp: no EBML header magic at offset %" PRIu64
                " (the embedded video is expected to start here) -- this "
                ".skp file's header/layout doesn't match the known format, "
                "or is corrupt.", start);
        return -1;
    }

    uint64_t ebml_size;
    unsigned n;
    if (skp_read_vint_size(chunk + 4, sizeof(chunk) - 4, &ebml_size, &n) != 0)
    {
        msg_Err(s, "skp: malformed EBML header size field at offset %"
                PRIu64 " -- file is likely corrupt.", start);
        return -1;
    }

    uint64_t seg_offset = start + 4 + n + ebml_size;

    uint8_t seg_chunk[32];
    if (skp_read_at(s, seg_offset, seg_chunk, sizeof(seg_chunk)) != 0)
    {
        msg_Err(s, "skp: could not read %zu byte(s) at offset %" PRIu64
                " looking for the MKV Segment element -- file may be "
                "truncated.", sizeof(seg_chunk), seg_offset);
        return -1;
    }
    if (memcmp(seg_chunk, MKV_SEGMENT_MAGIC, 4) != 0)
    {
        msg_Err(s, "skp: no MKV Segment element at offset %" PRIu64
                " (right after the EBML header, as expected) -- file "
                "layout doesn't match the known .skp format, or is "
                "corrupt.", seg_offset);
        return -1;
    }

    uint64_t seg_size;
    unsigned n2;
    if (skp_read_vint_size(seg_chunk + 4, sizeof(seg_chunk) - 4, &seg_size, &n2) != 0)
    {
        msg_Err(s, "skp: malformed Segment element size field at offset %"
                PRIu64 " -- file is likely corrupt.", seg_offset);
        return -1;
    }

    /* Content start: right after the Segment element's own ID+size header
     * -- this is where the Segment's depth-1 CHILDREN begin (SeekHead,
     * Info, Tracks, Cluster..., Cues, ...), as opposed to `start` (the
     * EBML Header) or `seg_offset` (the Segment element's own ID, still
     * depth-0). Needed by skp_find_top_level_cues() below, which must
     * scan depth-1 siblings, not depth-0 -- an earlier version of this
     * code accidentally passed `start` (depth-0) there, so its scan saw
     * exactly 2 elements (the EBML Header, then the Segment element
     * itself spanning the whole rest of the file) and always terminated
     * immediately without ever finding Cues. */
    if (content_start_out != NULL)
        *content_start_out = seg_offset + 4 + n2;

    *end_out = seg_offset + 4 + n2 + seg_size;
    return 0;
}

/* ---- top-level Cues detection --------------------------------------------
 * NOT ported from the Python oracle -- this has no Python equivalent,
 * because the Python tooling only ever computed byte OFFSETS and never
 * actually fed the bytes through VLC's real "mkv" demux module the way
 * this plugin does. Added after real playback testing surfaced a hard
 * VLC 3.0.2 mkv-module limitation: modules/demux/mkv/matroska_segment.cpp's
 * BlockGet() has an UNCONDITIONAL bailout --
 *     E_CASE( KaxCues, kcue ) {
 *         msg_Warn( vars.p_demuxer, "find KaxCues FIXME" );
 *         throw VLC_EGENERIC;
 *     }
 * -- the moment its normal linear top-level walk (Cluster after Cluster)
 * reaches an actual KaxCues element inline in the byte stream, REGARDLESS
 * of whether Cues was already resolved earlier via the SeekHead. This
 * fires deterministically for any embedded MKV segment whose muxer wrote
 * Cues after the Clusters (e.g. ffmpeg/lavf, confirmed via this project's
 * own sample file's "ENCODER: Lavf57.25.100" tag) -- confirmed via a real
 * playback log showing the exact sequence: "find KaxCues FIXME" ->
 * "MKV/Ebml Parser: m_el[mi_level] == NULL" -> "warning: EOF" ->
 * "warning: cannot get block EOF?" -> our own child pf_demux returning a
 * literal, permanent 0 (real EOF), at the same relative point every run,
 * and again after every single seek (since a fresh seek's linear walk
 * forward eventually reaches the same Cues element again).
 *
 * Cues is a pure seek index -- discarding it costs only "seeking without
 * cues -> less precise" (a msg_Warn the mkv module already emits
 * gracefully elsewhere), not correctness. So: scan the Segment's
 * top-level (depth-1) elements for a KaxCues element ID, and if found,
 * clip video_end to stop right before it -- the child mkv demux then
 * hits our substream's ordinary, silent Read()-returns-0 clip boundary
 * instead of ever reaching this unconditional throw. */

#define MKV_ID_CUES 0x1C53BB6BUL

static int skp_read_ebml_id(const uint8_t *data, size_t avail,
                             uint32_t *id_out, unsigned *len_out)
{
    if (avail < 1)
        return -1;

    uint8_t first = data[0];
    if (first == 0)
        return -1;

    unsigned length = 1;
    uint8_t mask = 0x80;
    while (!(first & mask))
    {
        mask >>= 1;
        length++;
        if (length > 4)
            return -1; /* every real Matroska/WebM element ID is <= 4 bytes;
                           anything longer here means we've desynced */
    }
    if (avail < length)
        return -1;

    /* Unlike skp_read_vint_size()'s SIZE values, EBML element IDs are
     * compared as their full raw byte sequence INCLUDING the length-marker
     * bit(s) -- do not strip them here. */
    uint32_t id = 0;
    for (unsigned i = 0; i < length; i++)
        id = (id << 8) | data[i];

    *id_out = id;
    *len_out = length;
    return 0;
}

/* Walks depth-1 (Segment-child) elements from `seg_start` to `seg_end`,
 * jumping over each element's full size without descending into it
 * (Cluster elements especially can be hundreds of MB -- we never read
 * their content, just their ID+size header). Returns 0 and the element's
 * start offset in `*cues_start_out` if a top-level KaxCues is found,
 * -1 otherwise (no Cues present, or a parse desync -- either way, safe to
 * leave video_end untouched). */
static int skp_find_top_level_cues(stream_t *s, uint64_t seg_start,
                                    uint64_t seg_end, uint64_t *cues_start_out)
{
    uint64_t cursor = seg_start;

    while (cursor < seg_end)
    {
        uint8_t chunk[16];
        size_t want = sizeof(chunk);
        if (cursor + want > seg_end)
            want = (size_t)(seg_end - cursor);
        if (want < 2)
            break;
        if (skp_read_at(s, cursor, chunk, want) != 0)
            break;

        uint32_t id;
        unsigned id_len;
        if (skp_read_ebml_id(chunk, want, &id, &id_len) != 0)
            break;

        uint64_t size_val;
        unsigned size_len;
        if (skp_read_vint_size(chunk + id_len, want - id_len, &size_val, &size_len) != 0)
            break;

        if (id == MKV_ID_CUES)
        {
            *cues_start_out = cursor;
            return 0;
        }

        /* An EBML "unknown size" element (all size-value bits set to 1,
         * e.g. a Cluster written in streaming mode) would make size_val an
         * enormous sentinel here, not a real size -- jumping cursor by it
         * would blow straight past seg_end and abort the scan before ever
         * reaching a Cues element placed after it. Detect and bail
         * explicitly with a clear log line instead of silently mis-jumping,
         * so this is diagnosable from a log instead of just "didn't find
         * it". */
        if (cursor + (uint64_t)id_len + size_len + size_val < cursor)
        {
            msg_Warn(s, "skp: cues-scan overflow at cursor=%" PRIu64
                     " (likely unknown-size element) -- aborting scan", cursor);
            break;
        }

        uint64_t element_total = (uint64_t)id_len + size_len + size_val;
        if (element_total == 0)
            break; /* malformed/zero-size element -- avoid infinite loop */
        cursor += element_total;
    }

    return -1;
}

/* ---- ftyp boundary search ------------------------------------------------
 * Python reference: find_ftyp_validated() / find_ftyp_in_window(). Search
 * a slack window around an expected offset for a validated `ftyp` box
 * (plausible box-size sanity check, 8..64 bytes, to reject false-positive
 * ASCII "ftyp" occurring inside unrelated binary data). */

static int skp_find_ftyp_in_window(stream_t *s, uint64_t near_offset,
                                    uint64_t slack, uint64_t file_size,
                                    uint64_t *found_out)
{
    uint64_t win_start = (near_offset > slack) ? (near_offset - slack) : 0;
    uint64_t win_end = near_offset + slack;
    if (win_end > file_size)
        win_end = file_size;
    if (win_start >= win_end)
        return -1;

    size_t win_len = (size_t)(win_end - win_start);
    uint8_t *buf = malloc(win_len);
    if (!buf)
        return -1;

    if (skp_read_at(s, win_start, buf, win_len) != 0)
    {
        free(buf);
        return -1;
    }

    for (size_t i = 0; i + 4 <= win_len; i++)
    {
        if (memcmp(buf + i, "ftyp", 4) != 0)
            continue;
        if (i < 4)
            continue; /* need 4 bytes of box-size before "ftyp" */
        uint32_t box_size = rd_u32be(buf + i - 4);
        if (box_size >= 8 && box_size <= 64)
        {
            *found_out = win_start + (i - 4);
            free(buf);
            return 0;
        }
    }

    free(buf);
    return -1;
}

/* ---- MP4/M4A top-level box walk ------------------------------------------
 * Python reference: parse_mp4_end() / walk_mp4_boxes_seek(). Walks
 * top-level boxes from `start`, stopping at end-of-file OR at a second
 * `ftyp` box -- THE fix for the boundary bug found in the original
 * investigation (a valid ftyp/moov/mdat sequence looks identical whether
 * it's a continuation of the current file or the start of the next
 * concatenated one; a second ftyp is the only reliable signal). */

static const char *const SKP_KNOWN_BOX_TYPES[] = {
    "ftyp", "moov", "mdat", "free", "skip", "udta", "wide", "pnot",
};
#define SKP_KNOWN_BOX_TYPES_COUNT \
    (sizeof(SKP_KNOWN_BOX_TYPES) / sizeof(SKP_KNOWN_BOX_TYPES[0]))

static bool skp_is_known_box_type(const uint8_t *type4)
{
    for (size_t i = 0; i < SKP_KNOWN_BOX_TYPES_COUNT; i++)
        if (memcmp(type4, SKP_KNOWN_BOX_TYPES[i], 4) == 0)
            return true;
    return false;
}

static bool skp_type_is_alnum(const uint8_t *type4)
{
    for (int i = 0; i < 4; i++)
    {
        uint8_t c = type4[i];
        bool alnum = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
                     (c >= 'a' && c <= 'z');
        if (!alnum)
            return false;
    }
    return true;
}

static int skp_walk_mp4_boxes(stream_t *s, uint64_t start, uint64_t file_size,
                               uint64_t *end_out)
{
    uint64_t pos = start;

    while (pos + 8 <= file_size)
    {
        uint8_t head[16];
        size_t want = (pos + 16 <= file_size) ? 16 : 8;
        if (skp_read_at(s, pos, head, want) != 0)
            break;

        uint32_t size32 = rd_u32be(head);
        const uint8_t *box_type = head + 4;

        if (memcmp(box_type, "ftyp", 4) == 0 && pos != start)
            break; /* second ftyp -- new concatenated file begins here */

        if (!skp_is_known_box_type(box_type) && !skp_type_is_alnum(box_type))
            break;

        uint64_t box_size;
        if (size32 == 1)
        {
            if (want < 16)
                break;
            box_size = rd_u64be(head + 8);
        }
        else if (size32 == 0)
        {
            box_size = file_size - pos;
        }
        else
        {
            box_size = size32;
        }

        if (box_size == 0)
            break;

        pos += box_size;
    }

    *end_out = pos;
    return 0;
}

/* ---- top-level layout parse ---------------------------------------------
 * Python reference: scan_skp_fast() (the seek-based, memory-light variant
 * -- appropriate for VLC, unlike parse_skp()'s whole-file-in-RAM variant
 * which is fine for a one-off Python batch job but wrong for a demuxer
 * that must handle multi-GB files without loading them wholesale). */

int skp_parse_layout(stream_t *s, skp_layout_t *out)
{
    memset(out, 0, sizeof(*out));

    uint64_t file_size;
    if (vlc_stream_GetSize(s, &file_size) != VLC_SUCCESS)
        return VLC_EGENERIC;
    out->total_size = file_size;

    if (!skp_probe(s))
        return VLC_EGENERIC;

    if (file_size < SKP_HEADER_MIN_SIZE)
    {
        msg_Err(s, "skp: file reports only %" PRIu64 " byte(s) on disk -- "
                "too small to hold even the %d-byte .skp header. Likely "
                "corrupted or incomplete.", file_size,
                (int) SKP_HEADER_MIN_SIZE);
        return VLC_EGENERIC;
    }

    /* Ports the same up-front sanity check batch_extract_skp.py's
     * parse_skp()/scan_skp_fast() do before any real parsing: verify the
     * file is ACTUALLY readable out to (near) its reported size, not just
     * that its metadata size looks plausible. This specifically catches
     * cloud-sync placeholder files (OneDrive/Dropbox "online-only"
     * files, or a file still being copied/downloaded): the filesystem
     * preserves the correct SIZE in metadata even when the actual
     * content isn't locally available yet, so vlc_stream_GetSize() alone
     * would report a normal-looking size while real reads deep inside
     * this function's many small seek+read calls fail or return short/
     * garbage data -- producing a confusing low-level parse failure
     * instead of an actionable diagnostic. Checking this ONE cheap read
     * at the very end of the file, up front, catches the whole class of
     * "size looks right but content isn't really there" problems before
     * any real parsing work begins. */
    uint8_t tail_probe[16];
    size_t tail_probe_len = (file_size < sizeof(tail_probe))
                             ? (size_t) file_size : sizeof(tail_probe);
    if (skp_read_at(s, file_size - tail_probe_len, tail_probe, tail_probe_len) != 0)
    {
        msg_Err(s, "skp: could not read the last %zu byte(s) of this file, "
                "even though it reports %" PRIu64 " bytes on disk. This "
                "usually means the file is corrupted/incomplete, or (if on "
                "a cloud-sync drive like OneDrive/Dropbox) not fully "
                "downloaded yet -- try opening it once in a media player "
                "or forcing a sync, then try again.",
                tail_probe_len, file_size);
        return VLC_EGENERIC;
    }

    uint8_t head[SKP_HEADER_MIN_SIZE];
    if (skp_read_at(s, 0, head, sizeof(head)) != 0)
    {
        msg_Err(s, "skp: could not read the file's %d-byte header, despite "
                "the earlier end-of-file readability check succeeding -- "
                "unexpected read failure near the start of the file "
                "(possibly a transient I/O error).", (int) SKP_HEADER_MIN_SIZE);
        return VLC_EGENERIC;
    }

    uint64_t header_end = rd_u32le(head + SKP_HEADER_END_OFFSET);
    out->video_start = header_end;

    uint64_t seg_end;
    uint64_t seg_content_start;
    if (skp_find_mkv_segment_end(s, header_end, &seg_end, &seg_content_start) != 0)
        return VLC_EGENERIC;

    out->video_hide_from = UINT64_MAX; /* default: no hiding needed */

    uint64_t first_audio_start;
    if (skp_find_ftyp_in_window(s, seg_end, 1024, file_size, &first_audio_start) != 0)
    {
        /* No embedded audio at all -- video runs to EOF. Confirmed real
         * case in the Python tooling (track_count == 0). Still check for
         * a trailing Cues element even here -- a Cues-bearing file with
         * no audio tracks is just as susceptible to the "find KaxCues
         * FIXME" crash as one with audio. */
        out->video_end = file_size;
        out->audio_count = 0;
        out->unaccounted_bytes = 0;

        uint64_t cues_start_noaudio;
        if (skp_find_top_level_cues(s, seg_content_start, file_size,
                                     &cues_start_noaudio) == 0)
            out->video_hide_from = cues_start_noaudio;

        return VLC_SUCCESS;
    }

    /* Video ends where the MKV Segment element itself ends (matches
     * Python's video_bytes_approx = segment_content_end_abs - header_end),
     * NOT wherever the first audio ftyp box happens to be found -- there
     * can be a few bytes of padding between the two, and folding that
     * padding into "video" was an off-by-N bug caught by Phase 1 cross-
     * checking against the Python oracle (see BUILD_AND_TEST.md step 3).
     *
     * Deliberately kept as the FULL, true Segment end here -- an earlier
     * version of this code shrank video_end itself to stop right before
     * a trailing Cues element, which did fix VLC 3.0.2's mkv-module crash
     * (see skp_find_top_level_cues()'s big comment) but as a side effect
     * also hid Cues from mkv's OWN SeekHead-driven random-access lookup,
     * not just its normal sequential Cluster walk -- losing the seek
     * index entirely and forcing mkv's slow/imprecise seek-then-correct
     * fallback (confirmed via real testing: noticeable "spin up" lag on
     * every scrub, and at least one observed garbage/out-of-range
     * timestamp reaching the video decoder, most likely from that
     * fallback briefly misparsing a non-Cluster byte position before
     * self-correcting). video_hide_from below replaces that approach --
     * see skp_substream.c's big comment for how the two coordinate to
     * get BOTH crash-safety AND real Cues-based fast seeking. */
    out->video_end = seg_end;

    uint64_t cues_start;
    if (skp_find_top_level_cues(s, seg_content_start, seg_end, &cues_start) == 0)
        out->video_hide_from = cues_start;

    uint64_t cursor = first_audio_start;
    uint64_t last_end = cursor;
    while (out->audio_count < SKP_MAX_AUDIO_TRACKS)
    {
        uint64_t end;
        if (skp_walk_mp4_boxes(s, cursor, file_size, &end) != 0)
            break;

        out->audio[out->audio_count].start = cursor;
        out->audio[out->audio_count].end = end;
        out->audio_count++;
        last_end = end;

        uint64_t leftover = file_size - end;
        if (leftover <= 100)
        {
            out->unaccounted_bytes = leftover;
            return VLC_SUCCESS;
        }

        uint64_t next_start;
        if (skp_find_ftyp_in_window(s, end, 2048, file_size, &next_start) != 0)
        {
            out->unaccounted_bytes = leftover;
            return VLC_SUCCESS;
        }
        cursor = next_start;
    }

    /* Hit SKP_MAX_AUDIO_TRACKS without exhausting the file -- flag
     * remaining bytes as unaccounted rather than looping forever. Not a
     * case seen in any real sample yet (format guide: 0/1/2 confirmed,
     * 3+ unconfirmed); a real file that trips this is worth capturing for
     * the sample corpus. */
    out->unaccounted_bytes = file_size - last_end;
    return VLC_SUCCESS;
}
