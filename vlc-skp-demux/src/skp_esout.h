/*****************************************************************************
 * skp_esout.h : es_out_t wrapper that suppresses PCR from "slave" children
 *
 * Phase 3 fix (see the multi-child clock conflict caught during real
 * playback testing -- symptoms were "ES_OUT_SET_(GROUP_)PCR is called too
 * late" jitter warnings growing unbounded, "buffer deadlock prevented",
 * and eventually decoder/hardware failures once the clock desynced badly
 * enough).
 *
 * Root cause: skp_demux.c hands the SAME shared es_out_t (this module's
 * own p_demux->out) directly to every child demuxer (one "mkv" for video,
 * one "mp4" per audio track). Each child independently calls
 * ES_OUT_SET_PCR / ES_OUT_SET_GROUP_PCR based on its OWN internal
 * demuxing pace, with no coordination between them -- three unrelated
 * clocks all fighting to drive the one shared program clock VLC's input
 * core expects. See include/vlc_es_out.h's own comment on
 * ES_OUT_SET_PCR: "SET_PCR(_GROUP) are in charge of the pace control."
 *
 * Fix: video keeps using the real es_out_t directly and remains the sole
 * PCR/pace authority (a reasonable choice -- video is the primary track
 * users watch, and VLC's UI/seekbar timing is normally driven by it
 * anyway). Every audio child instead gets one of these wrapper es_out_t
 * objects, which forwards es_out_Add/Send/Del and every OTHER control
 * query straight through to the real es_out_t untouched, but silently
 * swallows ES_OUT_SET_PCR / ES_OUT_SET_GROUP_PCR / ES_OUT_RESET_PCR
 * (returns VLC_SUCCESS without forwarding). Audio ES blocks still carry
 * their own real PTS/DTS from the mp4 demux, which VLC's decoder/output
 * pipeline schedules against the single clock video established -- since
 * both tracks encode the same underlying song starting from the same t=0,
 * their timestamps are already mutually consistent without needing each
 * audio child to also assert its own PCR.
 *****************************************************************************/

#ifndef SKP_ESOUT_H
#define SKP_ESOUT_H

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
#include <vlc_es.h>
#include <vlc_es_out.h>

/**
 * Wraps `real_out` in a new es_out_t that forwards everything except PCR-
 * related control queries, which it silently swallows.
 *
 * `real_out` is NOT owned by the returned es_out_t -- it must remain valid
 * for the wrapper's lifetime, and the caller remains responsible for it
 * (typically it's p_demux->out, owned by VLC's input core, well outside
 * this module's concern).
 *
 * The returned es_out_t IS owned by the caller: unlike a child demux_t
 * (which never destroys the es_out_t it's handed), nothing else will ever
 * call es_out_Delete() on this -- the caller (skp_demux.c's Close()) must
 * do so explicitly once the audio child demux_t that was given this
 * wrapper has itself already been demux_Delete()'d.
 *
 * Returns NULL on allocation failure only.
 */
es_out_t *skp_esout_slave_New(es_out_t *real_out);

#endif /* SKP_ESOUT_H */
