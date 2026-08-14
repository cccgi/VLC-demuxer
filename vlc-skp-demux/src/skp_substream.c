/*****************************************************************************
 * skp_substream.c : byte-range-clipped stream_t wrapper (implementation)
 *
 * See skp_substream.h for the design rationale. Callback shapes and the
 * vlc_stream_CommonNew() allocation pattern are taken directly from VLC
 * 3.0.2's include/vlc_stream.h and modules/demux/adaptive/plumbing/
 * SourceStream.cpp (ChunksSourceStream), pulled and reviewed during
 * Phase 2's API research pass -- see the chat/session notes referenced
 * from VLC_SKP_DEMUXER_RESEARCH_AND_ARCHITECTURE.md.
 *****************************************************************************/

#include "skp_substream.h"
#include <stdlib.h>
#include <stdint.h> /* UINT64_MAX */

typedef struct
{
    stream_t *source;   /* parent stream -- BORROWED, never deleted here */
    uint64_t  start;    /* absolute offset into `source` where we begin */
    uint64_t  end;      /* absolute offset into `source`, exclusive */
    uint64_t  pos;      /* current read position, RELATIVE to `start` */

    /* See skp_substream.h's big comment on skp_substream_New()'s
     * hide_from parameter. hide_from stores the RELATIVE (to `start`)
     * offset, or UINT64_MAX if disabled -- kept relative to match `pos`/
     * `end-start` so Read()'s hot path never needs to re-derive it.
     * b_hidden_access_open tracks whether the CURRENT position was
     * reached via an explicit Seek() into the hidden region (true) or
     * via ordinary sequential Read()-driven advancement (false) -- only
     * Seek() ever changes this; Read() advancing `pos` does not, so a
     * multi-Read() sequence started by one explicit seek (exactly how
     * mkv's LoadSeekHeadItem() reads a whole Cues element) stays open
     * throughout. */
    uint64_t  hide_from;
    bool      b_hidden_access_open;
} skp_substream_sys_t;

static ssize_t Read(stream_t *s, void *buf, size_t len)
{
    skp_substream_sys_t *sys = s->p_sys;

    uint64_t clip_size = sys->end - sys->start;

    if (sys->hide_from != UINT64_MAX && sys->pos >= sys->hide_from &&
        !sys->b_hidden_access_open)
    {
        /* Ordinary sequential walk reached the hidden region without ever
         * having explicitly seeked into it on purpose -- give a clean,
         * silent EOF here exactly as if `end` were `hide_from`. This is
         * what keeps VLC 3.0.2's mkv module from crashing on an inline
         * top-level Cues element during its normal Cluster walk (see
         * skp_header.c's skp_find_top_level_cues() for the full story),
         * while still leaving the real bytes reachable via an explicit
         * seek (see Seek() below). */
        return 0;
    }

    if (sys->pos >= clip_size)
        return 0; /* EOF at our clip boundary, regardless of parent's own EOF */

    uint64_t remaining = clip_size - sys->pos;
    if (sys->hide_from != UINT64_MAX && sys->pos < sys->hide_from &&
        sys->hide_from - sys->pos < remaining)
    {
        /* Not yet in the hidden region, but this read would otherwise run
         * PAST its start -- clip it to stop exactly at the boundary so
         * the NEXT Read() call is the one that (correctly) sees pos ==
         * hide_from and decides whether to allow or block it, rather
         * than silently handing back bytes from inside the hidden region
         * as part of a read that started outside it. */
        remaining = sys->hide_from - sys->pos;
    }
    if ((uint64_t)len > remaining)
        len = (size_t)remaining;

    if (vlc_stream_Seek(sys->source, sys->start + sys->pos) != VLC_SUCCESS)
    {
        msg_Warn(s, "skp_substream: Read() parent seek FAILED to abs offset %llu (pos=%llu start=%llu)",
                 (unsigned long long)(sys->start + sys->pos),
                 (unsigned long long)sys->pos, (unsigned long long)sys->start);
        return -1;
    }

    ssize_t got = vlc_stream_Read(sys->source, buf, len);
    if (got > 0)
        sys->pos += (uint64_t)got;

    return got;
}

static int Seek(stream_t *s, uint64_t offset)
{
    skp_substream_sys_t *sys = s->p_sys;

    uint64_t clip_size = sys->end - sys->start;
    if (offset > clip_size)
    {
        msg_Warn(s, "skp_substream: Seek() REFUSED offset=%llu > clip_size=%llu (start=%llu end=%llu, cur pos=%llu)",
                 (unsigned long long)offset, (unsigned long long)clip_size,
                 (unsigned long long)sys->start, (unsigned long long)sys->end,
                 (unsigned long long)sys->pos);
        return VLC_EGENERIC; /* refuse to seek past our own clipped end */
    }

    /* Every explicit Seek() call re-decides whether hidden-region access
     * is "open": landing AT OR PAST hide_from means the caller just
     * jumped there on purpose (matches mkv's LoadSeekHeadItem() pattern:
     * seek straight to the target element and read it), so open it up.
     * Landing BEFORE hide_from -- including the "seek back to where I
     * was before" step LoadSeekHeadItem() also does once it's done --
     * closes it again, restoring normal sequential-walk protection. See
     * skp_substream.h's big comment for the full rationale. */
    if (sys->hide_from != UINT64_MAX)
        sys->b_hidden_access_open = (offset >= sys->hide_from);

    /* Deliberately don't touch `source` here -- Read() seeks the parent
     * lazily on the next actual read. This avoids an extra seek syscall
     * on every Seek() call when several Seek()s happen back-to-back
     * before any Read() (a real pattern: EBML/MP4 box-header probing does
     * exactly this), and keeps this stream's Seek() a pure, cheap,
     * always-succeeds-if-in-range operation. */
    sys->pos = offset;
    return VLC_SUCCESS;
}

static int Control(stream_t *s, int i_query, va_list args)
{
    skp_substream_sys_t *sys = s->p_sys;

    switch (i_query)
    {
        case STREAM_GET_SIZE:
            *va_arg(args, uint64_t *) = sys->end - sys->start;
            return VLC_SUCCESS;

        case STREAM_CAN_SEEK:
        case STREAM_CAN_FASTSEEK:
            /* Backed by a plain seekable file region (unlike the adaptive
             * module's live network-chunk stream, which always reports
             * false here) -- genuinely seekable within our clipped range. */
            *va_arg(args, bool *) = true;
            return VLC_SUCCESS;

        case STREAM_CAN_PAUSE:
        case STREAM_CAN_CONTROL_PACE:
            *va_arg(args, bool *) = true;
            return VLC_SUCCESS;

        default:
            /* Deliberately not implemented: STREAM_GET_CONTENT_TYPE (the
             * child demux is spawned with an explicit module name --
             * "mkv" for the video range -- so content-type sniffing is
             * never needed), STREAM_GET_PTS_DELAY (child demux falls back
             * to its own default), and anything else not read-only-safe
             * for a plain byte-range clip. */
            break;
    }
    return VLC_EGENERIC;
}

static void Close(stream_t *s)
{
    /* sys->source is BORROWED, not owned -- must not be deleted here (see
     * skp_substream.h's ownership note). We DO own and must free the
     * skp_substream_sys_t itself -- vlc_stream_CommonNew()'s teardown
     * frees the stream_t object but knows nothing about our p_sys. */
    free(s->p_sys);
}

stream_t *skp_substream_New(vlc_object_t *obj, stream_t *source,
                             uint64_t start, uint64_t end, uint64_t hide_from)
{
    stream_t *s = vlc_stream_CommonNew(obj, Close);
    if (unlikely(s == NULL))
        return NULL;

    skp_substream_sys_t *sys = malloc(sizeof(*sys));
    if (unlikely(sys == NULL))
    {
        vlc_stream_Delete(s);
        return NULL;
    }

    sys->source = source;
    sys->start  = start;
    sys->end    = end;
    sys->pos    = 0;

    /* Convert hide_from from the caller's absolute coordinate space to
     * our RELATIVE-to-start one (see the struct field's comment); the
     * UINT64_MAX sentinel passes through unchanged either way, disabling
     * the mechanism entirely. */
    sys->hide_from = (hide_from == UINT64_MAX) ? UINT64_MAX : (hide_from - start);
    sys->b_hidden_access_open = false;

    s->p_sys      = sys;
    s->pf_read    = Read;
    s->pf_block   = NULL;
    s->pf_readdir = NULL;
    s->pf_seek    = Seek;
    s->pf_control = Control;

    return s;
}
