/*****************************************************************************
 * skp_esout.c : es_out_t wrapper implementation -- see skp_esout.h
 *****************************************************************************/

#include "skp_esout.h"
#include <stdlib.h>

/* struct es_out_t is embedded FIRST so a pointer to skp_esout_slave_t can
 * be used directly as an es_out_t* -- same "vtable struct as first member"
 * pattern VLC's own code relies on throughout (e.g. demux_t/stream_t
 * themselves). Cast back via (skp_esout_slave_t *) in each callback. */
typedef struct
{
    es_out_t  out;
    es_out_t *real_out;  /* BORROWED, never deleted by us -- see header */
} skp_esout_slave_t;

static es_out_id_t *Add(es_out_t *out, const es_format_t *fmt)
{
    skp_esout_slave_t *sys = (skp_esout_slave_t *)out;
    return es_out_Add(sys->real_out, fmt);
}

static int Send(es_out_t *out, es_out_id_t *id, block_t *block)
{
    skp_esout_slave_t *sys = (skp_esout_slave_t *)out;
    return es_out_Send(sys->real_out, id, block);
}

static void Del(es_out_t *out, es_out_id_t *id)
{
    skp_esout_slave_t *sys = (skp_esout_slave_t *)out;
    es_out_Del(sys->real_out, id);
}

static int Control(es_out_t *out, int i_query, va_list args)
{
    skp_esout_slave_t *sys = (skp_esout_slave_t *)out;

    switch (i_query)
    {
        case ES_OUT_SET_PCR:
        case ES_OUT_SET_GROUP_PCR:
        case ES_OUT_RESET_PCR:
            /* Swallowed on purpose -- see skp_esout.h's root-cause
             * explanation. Only the video child (which uses the real
             * es_out_t directly, not this wrapper) is allowed to drive
             * the shared program clock. */
            return VLC_SUCCESS;

        case ES_OUT_GET_ES_STATE:
        {
            /* Lie: always report "selected", regardless of VLC's real
             * top-level track-selection UI state. Root-caused via VLC
             * 3.0.2's own modules/demux/mp4/mp4.c, DemuxMoov()'s track-
             * picking loop: `(!tk_tmp->b_selected && p_sys->b_seekable)`
             * makes the mp4 module skip a track ENTIRELY -- forever,
             * latching VLC_DEMUXER_EOF the moment no track gets picked --
             * the instant it believes its own track isn't currently
             * selected, since our skp_substream reports
             * STREAM_CAN_SEEK=true. That's reasonable for a normal
             * STANDALONE mp4 file (why demux an unselected track?), but
             * wrong here: only ONE audio child is ever "selected" in
             * VLC's real UI at a time (that's how audio-track switching
             * works), so the non-default audio child would permanently
             * die almost immediately at startup -- confirmed via a real
             * playback log showing the second audio track's mp4 child
             * returning EOF on its literal FIRST demux_Demux() call
             * (call #1), and the first (default) track dying the same
             * way later at a deterministic call count. This is also the
             * real root cause of "switching audio tracks mutes audio"
             * (see skp_demux.c's Demux() -- once a child latches
             * b_*_eof, we never call demux_Demux() on it again, so
             * switching to it later finds a permanently dead source).
             * We want every child to keep demuxing continuously
             * regardless of VLC's current track selection -- the real
             * es_out already cheaply drops blocks for an actually-
             * unselected ES at the decoder layer, so lying here costs
             * nothing except guaranteeing data is always flowing for
             * whichever track the user switches to. */
            (void) va_arg( args, es_out_id_t * );
            bool *pb_selected = va_arg( args, bool * );
            *pb_selected = true;
            return VLC_SUCCESS;
        }

        default:
            return es_out_vaControl(sys->real_out, i_query, args);
    }
}

static void Destroy(es_out_t *out)
{
    free(out);
}

es_out_t *skp_esout_slave_New(es_out_t *real_out)
{
    skp_esout_slave_t *sys = malloc(sizeof(*sys));
    if (unlikely(sys == NULL))
        return NULL;

    sys->out.pf_add     = Add;
    sys->out.pf_send    = Send;
    sys->out.pf_del     = Del;
    sys->out.pf_control = Control;
    sys->out.pf_destroy = Destroy;
    sys->out.p_sys      = NULL; /* unused -- we use the struct-cast pattern
                                    (sys->out is the FIRST member) instead
                                    of the generic p_sys indirection */
    sys->real_out = real_out;

    return &sys->out;
}
