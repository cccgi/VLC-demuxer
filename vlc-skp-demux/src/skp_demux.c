/*****************************************************************************
 * skp_demux.c : demux module for HomeKara .skp karaoke containers
 *
 * Architecture A (aggregator demux -- see VLC_SKP_DEMUXER_RESEARCH_AND_
 * ARCHITECTURE.md Part 1.3 for why this was picked over the
 * stream_extractor alternative): this module registers as a normal
 * VLC `demux` capability module. It does NOT parse MKV or MP4/AAC itself
 * -- it locates the embedded video/audio byte ranges (skp_header.c) and
 * hands each range to VLC's OWN existing demuxers as a child, then
 * forwards their elementary streams into this module's own es_out_t so
 * VLC's UI sees one program: 1 video track + up to 2 audio tracks.
 *
 * STATUS: Phase 1 (probe-only detection) is complete and validated against
 * real .skp files (byte offsets cross-checked against the Python oracle --
 * see BUILD_AND_TEST.md step 3). Phase 2 (video-only playback) and Phase 3
 * (multi-track audio) are both implemented below: Open() spawns one child
 * "mkv" demuxer over the video range and one child "mp4" demuxer per
 * embedded audio track, EVERY child wrapped in a skp_esout_slave_t (see
 * skp_esout.h) that passes ES data through untouched but swallows PCR
 * control queries -- no child is allowed to assert its own clock. Demux()
 * instead drives ONE real-time PCR itself (off mdate()) once per call,
 * and round-robins demux_Demux() across whichever children are still
 * alive. Phase 4 seeking (DEMUX_SET_TIME/DEMUX_SET_POSITION) is now also
 * implemented, via SeekAllTo() below -- seeks every live child to the
 * same absolute time and re-anchors the PCR baseline together, rather
 * than treating any one child as authoritative.
 *
 * This went through THREE broken intermediate designs before landing
 * here, all confirmed broken against a real multi-track .skp file, not
 * just in theory -- see the big comment on demux_sys_t and on Demux()
 * below for what each one did wrong and why: (1) every child sharing the
 * real es_out_t directly caused a PCR fight (unbounded "PCR called too
 * late" jitter, buffer deadlock, decoder failure); (2) making video alone
 * the direct/authoritative clock while swallowing audio's PCR entirely
 * fixed that but silently broke audio pacing instead (audio raced through
 * its whole file unthrottled, hit EOF in seconds); (3) after fixing
 * pacing with a self-driven wall-clock PCR, EVERY child (not just audio)
 * would permanently die on the very next Demux() call after ANY seek,
 * and audio still died on every track switch -- root cause turned out to
 * be Demux() treating VLC_DEMUXER_EGENERIC (-1, often a TRANSIENT "not
 * ready this cycle" signal, e.g. right after a child's own internal seek
 * preroll) identically to VLC_DEMUXER_EOF (0, real permanent end of
 * stream), permanently latching a child as dead over what was often just
 * a one-cycle hiccup. If A/V behavior regresses again, re-read those
 * three comments before re-deriving the same three dead ends.
 *
 * Built and confirmed compiling/linking against a real VLC 3.0.2 SDK on
 * MSYS2/mingw-w64 -- see BUILD_AND_TEST.md for the out-of-tree build shims
 * (N_()/poll() near the top of this file and skp_header.h/skp_substream.h)
 * required to get there.
 *****************************************************************************/

#ifdef HAVE_CONFIG_H
# include "config.h"
#endif

#include <stdarg.h>
#include <inttypes.h>
#include <stdlib.h>

/* Out-of-tree build shims (not needed inside the real VLC tree, where the
 * build system supplies these automatically). See BUILD_AND_TEST.md /
 * PHASE0_TOOLCHAIN_VALIDATION.md for how these were worked out:
 *  - N_(): gettext macro, not auto-defined out-of-tree. See
 *    https://wiki.videolan.org/OutOfTreeCompile/
 *  - poll()/struct pollfd: mingw-w64 only exposes these from <winsock2.h>
 *    when _WIN32_WINNT >= 0x0600, and only as WSAPoll(), not poll(). VLC's
 *    own vlc_threads.h assumes a native poll() is already visible. */
#ifdef _WIN32
# include <winsock2.h>
# define poll(fds, nfds, timeout) WSAPoll((fds), (nfds), (timeout))
#endif

#ifndef N_
# define N_(str) (str)
#endif

#include <vlc_common.h>
#include <vlc_plugin.h>
#include <vlc_demux.h>
#include <vlc_es.h>

#include "skp_header.h"
#include "skp_substream.h"
#include "skp_esout.h"

/*****************************************************************************
 * Module descriptor
 *****************************************************************************/
static int  Open ( vlc_object_t * );
static void Close( vlc_object_t * );

/* Phase 5 release version -- bump this on every release build so
 * `vlc -vvv`'s module listing and any bug report naturally identify
 * exactly which build is in use. Only built/tested against VLC 3.0.2 so
 * far (see README.md / BUILD_AND_TEST.md) -- other VLC 3.x point
 * releases are unverified, not assumed compatible. */
#define SKP_PLUGIN_VERSION "0.1.0"

vlc_module_begin ()
    set_shortname( "SKP" )
    set_description( N_("HomeKara .skp karaoke demuxer") )
    set_version( SKP_PLUGIN_VERSION )
    set_capability( "demux", 5 )
        /* Priority score: deliberately low-ish but positive. .skp has a
         * strong 8-byte ASCII magic ("HomeKara") that nothing else in
         * VLC's own demux set will match, so there is no real collision
         * risk -- score just needs to be > 0 so VLC tries us at all
         * during probing. Revisit once Phase 1 confirms via `vlc -vvv`
         * that we're not shadowing or being shadowed by another module. */
    set_category( CAT_INPUT )
    set_subcategory( SUBCAT_INPUT_DEMUX )
    set_callbacks( Open, Close )
    add_shortcut( "skp" )
vlc_module_end ()

/*****************************************************************************
 * Local prototypes
 *****************************************************************************/
static int Demux  ( demux_t * );
static int Control( demux_t *, int, va_list );

struct demux_sys_t
{
    skp_layout_t layout;

    /* Every child (video AND audio, as of the PCR-pacing fix below) is
     * spawned with a skp_esout_slave_t wrapper (skp_esout.c), never
     * p_demux->out directly. The wrapper forwards everything except PCR
     * control queries, which it swallows -- because NO child is allowed
     * to assert its own free-running clock onto the shared es_out_t
     * anymore. WE (Demux(), below) are the sole PCR authority, driven off
     * mdate() once per Demux() call.
     *
     * This replaces an earlier, INCORRECT design that let video call the
     * real p_demux->out directly (making it "the" clock) while audio was
     * wrapped/swallowed with no pacing of its own at all. That seemed to
     * work at first (video played smoothly) but silently broke audio:
     * swallowing ES_OUT_SET_PCR removes the blocking/pace-control it's
     * responsible for (see vlc_es_out.h's own comment on ES_OUT_SET_PCR),
     * so the audio children raced through their ENTIRE files unthrottled
     * within seconds of playback start, hit real EOF, and stopped -- it
     * only appeared to work briefly because VLC was still draining an
     * already-fully-buffered backlog. Switching audio tracks triggered a
     * buffer flush on the deselected track, which then had nothing left
     * behind it to resume from, and the newly selected track had already
     * finished too. See the git history / chat log around this comment
     * for the actual symptom if this regresses again.
     *
     * p_*_stream is owned by the corresponding child demux_t once
     * demux_New() succeeds (demux_Delete() deletes demux_t.s
     * automatically -- see src/input/demux.c's demux_DestroyDemux()); do
     * NOT delete it separately in that case. p_*_esout is DIFFERENT --
     * nothing else ever deletes an es_out_t handed to a child demux, so
     * WE must es_out_Delete() each one ourselves in Close(), after that
     * child's demux_Delete(). */
    stream_t *p_video_stream;
    demux_t  *p_video_demux;
    es_out_t *p_video_esout;
    bool      b_video_eof;

    /* Indexed 0..layout.audio_count-1. A NULL p_audio_demux[i] means that
     * particular track failed to open (logged as a warning, not a hard
     * Open() failure -- one bad audio track shouldn't block video + the
     * other audio track from playing; see the demux_New() failure branch
     * below) and is simply skipped everywhere else in this file. */
    stream_t *p_audio_stream[SKP_MAX_AUDIO_TRACKS];
    demux_t  *p_audio_demux[SKP_MAX_AUDIO_TRACKS];
    es_out_t *p_audio_esout[SKP_MAX_AUDIO_TRACKS];
    bool      b_audio_eof[SKP_MAX_AUDIO_TRACKS];

    /* Our own real-time clock, driven off mdate() in Demux() -- see the
     * comment there. Not started until the first Demux() call. */
    bool      b_pcr_started;
    mtime_t   i_pcr_start_mdate;

    /* Pause state -- see Control()'s DEMUX_SET_PAUSE_STATE case. An
     * earlier version of this code didn't handle this query at all
     * (fell through to `default: return VLC_EGENERIC`), which is the
     * confirmed root cause of the Play/Pause button not responding at
     * all in real testing. Because Demux() drives its own wall-clock PCR
     * off mdate() (real time), simply ignoring pause would also desync
     * that clock: mdate() keeps advancing during a pause regardless, so
     * without correction the next post-resume Demux() call would compute
     * a PCR far ahead of where playback actually is, jumping forward by
     * however long the pause lasted. */
    bool      b_paused;
    mtime_t   i_pause_started_mdate;

    /* Diagnostic call counters (see the "audio dies after exactly 1222
     * calls" investigation, root-caused below in Demux()) -- kept
     * permanently, not just temporary, since they're cheap and useful for
     * any future regression. */
    unsigned  i_video_demux_calls;
    unsigned  i_audio_demux_calls[SKP_MAX_AUDIO_TRACKS];

    /* CLOSED-LOOP per-child audio pump scheduler -- see Demux()'s big
     * comment on SKP_CHILD_PUMP_MIN_INTERVAL for why audio needs pacing
     * at all, and the comment on this field's use in Demux() for why it
     * replaced an earlier, OPEN-LOOP "rate limiter" design (a real mtime_t
     * "last pumped at" timestamp, rescheduled to mdate() after every
     * pump) that was confirmed, via real playback testing, to accumulate
     * unbounded drift over sustained playback -- audio would glitch/mute
     * after roughly 30s of continuous play, worse the longer playback
     * ran. i_audio_pump_count[i] is simply "how many times has this
     * track's child been pumped since playback (or the last seek)
     * started" -- compared each cycle against a TARGET freshly computed
     * from our own absolute, drift-free wall-clock PCR
     * (elapsed / SKP_CHILD_PUMP_MIN_INTERVAL), so there is no accumulator
     * to drift in the first place: every single check is re-derived from
     * true elapsed real time, not from a chain of previous approximations. */
    unsigned  i_audio_pump_count[SKP_MAX_AUDIO_TRACKS];
};

/* How often (real wall-clock time) each child's demux_Demux() may be
 * called, at most. Root cause (confirmed against VLC 3.0.2's own
 * modules/demux/mp4/mp4.c source): DemuxMoov() advances its OWN internal
 * "movie time" bookkeeping (p_sys->i_nztime) by a FIXED
 * DEMUX_INCREMENT == CLOCK_FREQ/4 (250ms) on EVERY call, unconditionally
 * -- it has no other way to know how much real time actually elapsed,
 * because it normally relies on its own ES_OUT_SET_PCR call blocking to
 * naturally pace itself to real time, and we swallow that PCR entirely
 * (see skp_esout.h). Combined with VLC's initial buffering phase calling
 * our own Demux() in a tight, unthrottled burst (no real playback yet to
 * create backpressure), an mp4 child got pumped 1222 times within ~218ms
 * of real time in testing -- advancing its internal fake clock by
 * 1222 * 250ms =~ 305.5s, matching that track's real ~305.4s duration
 * almost exactly. It didn't run out of real data; its own synthetic
 * clock just outraced real time and it correctly (from its own,
 * violated-assumption point of view) concluded it must be done. Video
 * showed the same signature (18318 calls in under 750ms is not a
 * plausible real read rate for a 400MB file either). Capping how often
 * we pump each child, independent of how fast VLC's own outer loop calls
 * OUR Demux(), keeps every child's own internal pacing assumptions
 * intact regardless of buffering bursts. Matches mp4.c's own
 * DEMUX_INCREMENT value exactly (250ms) since that's the one confirmed,
 * evidence-derived constant here -- not an arbitrary guess. */
#define SKP_CHILD_PUMP_MIN_INTERVAL ((mtime_t)250000) /* 250ms in microseconds */

/* Ceiling on how many catch-up pumps Demux() will issue to ONE audio
 * child in a SINGLE call, when that child's i_audio_pump_count has fallen
 * behind the target computed from real elapsed time (see Demux()'s audio
 * loop). Needed because the closed-loop scheduler recomputes its target
 * from ABSOLUTE elapsed time every cycle -- correct and drift-free, but
 * it also means a child that's fallen behind for any reason (a genuinely
 * slow cycle, a brief stall) is, by design, allowed to catch up rather
 * than permanently lose that time. Without a per-cycle ceiling, a large
 * enough gap (e.g. right after a deep seek, before SeekAllTo()'s target
 * resync below takes effect, or a real stall) could otherwise make this
 * child pump many times in a tight loop within one Demux() call --
 * recreating the exact unthrottled-burst bug SKP_CHILD_PUMP_MIN_INTERVAL
 * exists to prevent in the first place. 4 pumps/cycle = up to 1 full
 * second of catch-up per Demux() call, spread across however many
 * cycles it actually takes to fully close the gap -- gradual, not a
 * burst. */
#define SKP_CHILD_PUMP_MAX_CATCHUP_PER_CYCLE 4

/* Value reported by Control()'s DEMUX_GET_PTS_DELAY case -- see that
 * case's own big comment for the full story. Deliberately defined
 * relative to SKP_CHILD_PUMP_MIN_INTERVAL rather than as an independent
 * number: this value MUST stay comfortably above the audio pump floor
 * above it, or VLC's real audio output can outrun our own audio delivery
 * rate and briefly run dry between pumps (confirmed regression: audio
 * glitching/muting during steady-state playback, video unaffected). Now
 * that Demux()'s audio pump scheduler is closed-loop and drift-free (see
 * i_audio_pump_count's own comment), this margin only has to cover
 * ordinary single-cycle latency, not unbounded accumulated drift -- in
 * STEADY STATE (no backlog) the closed-loop scheduler delivers audio at
 * exactly one pump per SKP_CHILD_PUMP_MIN_INTERVAL, matching mp4.c's own
 * per-call assumption exactly, so only a modest margin above that floor
 * is needed now (unlike the earlier open-loop scheduler, where drift
 * meant no fixed margin was ever really safe for long enough playback).
 * A catch-up burst (see SKP_CHILD_PUMP_MAX_CATCHUP_PER_CYCLE) only ever
 * ADDS buffered data faster than steady-state, never creates a dry
 * spell, so it doesn't need covering here. If this value needs
 * retuning after further real-world testing, this is the one knob to
 * turn -- lower values trade scrub/seek/track-switch snappiness for
 * safety margin against audio underrun, higher values trade the reverse. */
#define SKP_PTS_DELAY_US ( SKP_CHILD_PUMP_MIN_INTERVAL + (mtime_t)50000 ) /* 300ms */

/*****************************************************************************
 * Open: probe for "HomeKara" magic and parse the header layout.
 *
 * Direct C port of the probe step already validated in
 * batch_extract_skp.py: scan_skp_fast()'s `head[:8] != b"HomeKara"` check
 * plus the offset-0x18 header field read. Matches Phase 1's exit
 * criterion: "opening a .skp file in VLC shows your plugin's log output
 * confirming successful format detection, even though playback doesn't
 * work yet."
 *****************************************************************************/
static int Open( vlc_object_t *p_this )
{
    demux_t *p_demux = (demux_t*)p_this;

    if ( !skp_probe( p_demux->s ) )
        return VLC_EGENERIC; /* not a .skp file -- let other demuxers try */

    demux_sys_t *p_sys = calloc( 1, sizeof( *p_sys ) );
    if ( unlikely( p_sys == NULL ) )
        return VLC_ENOMEM;

    if ( skp_parse_layout( p_demux->s, &p_sys->layout ) != VLC_SUCCESS )
    {
        msg_Warn( p_demux, "HomeKara magic matched but header/layout parse "
                  "failed -- treating as corrupt/unsupported .skp variant" );
        free( p_sys );
        return VLC_EGENERIC;
    }

    msg_Info( p_demux,
        "skp: video range [0x%" PRIx64 ", 0x%" PRIx64 "), "
        "%u audio track(s), %" PRIu64 " unaccounted trailing byte(s)",
        p_sys->layout.video_start, p_sys->layout.video_end,
        p_sys->layout.audio_count, p_sys->layout.unaccounted_bytes );

    for ( unsigned i = 0; i < p_sys->layout.audio_count; i++ )
        msg_Info( p_demux, "skp: audio track %u range [0x%" PRIx64 ", 0x%" PRIx64 ")",
                  i, p_sys->layout.audio[i].start, p_sys->layout.audio[i].end );

    /* Phase 2/3: spawn a child demuxer over the video byte range. Named
     * "mkv" explicitly rather than "any" -- our sub-stream has no
     * psz_file/extension for auto-detection to key off of, and we already
     * know the answer from skp_header.c's format guide, so content-type
     * sniffing (which would require implementing STREAM_GET_CONTENT_TYPE
     * in skp_substream.c) is unnecessary machinery.
     *
     * Wrapped with skp_esout_slave_New() same as audio -- see the big
     * comment on demux_sys_t above for why video does NOT get
     * p_demux->out directly (an earlier version that did caused audio to
     * silently race through its entire file unthrottled and die). */
    p_sys->p_video_stream = skp_substream_New( p_this, p_demux->s,
        p_sys->layout.video_start, p_sys->layout.video_end,
        p_sys->layout.video_hide_from );
    if ( unlikely( p_sys->p_video_stream == NULL ) )
    {
        free( p_sys );
        return VLC_ENOMEM;
    }

    p_sys->p_video_esout = skp_esout_slave_New( p_demux->out );
    if ( unlikely( p_sys->p_video_esout == NULL ) )
    {
        vlc_stream_Delete( p_sys->p_video_stream );
        free( p_sys );
        return VLC_ENOMEM;
    }

    p_sys->p_video_demux = demux_New( p_this, "mkv", "",
        p_sys->p_video_stream, p_sys->p_video_esout );
    if ( p_sys->p_video_demux == NULL )
    {
        msg_Warn( p_demux, "skp: could not open embedded video range as MKV "
                  "-- video sub-stream may not start with a valid EBML "
                  "header, or the \"mkv\" demux module is unavailable" );
        es_out_Delete( p_sys->p_video_esout );
        vlc_stream_Delete( p_sys->p_video_stream );
        free( p_sys );
        return VLC_EGENERIC;
    }

    /* Phase 3: same pattern for each embedded audio track, named "mp4"
     * (VLC's mp4 demux module also handles bare .m4a/AAC-in-MP4, which is
     * exactly what these embedded ranges are per skp_header.h's format
     * doc). One failed track is logged and skipped rather than aborting
     * the whole Open() -- video (and any other audio track) should still
     * play rather than nothing at all. */
    for ( unsigned i = 0; i < p_sys->layout.audio_count; i++ )
    {
        p_sys->p_audio_stream[i] = skp_substream_New( p_this, p_demux->s,
            p_sys->layout.audio[i].start, p_sys->layout.audio[i].end,
            UINT64_MAX /* no hidden region -- audio tracks don't have this
                          issue, only the video/mkv range does */ );
        if ( unlikely( p_sys->p_audio_stream[i] == NULL ) )
        {
            msg_Warn( p_demux, "skp: out of memory opening audio track %u "
                      "sub-stream -- skipping that track", i );
            continue;
        }

        p_sys->p_audio_esout[i] = skp_esout_slave_New( p_demux->out );
        if ( unlikely( p_sys->p_audio_esout[i] == NULL ) )
        {
            msg_Warn( p_demux, "skp: out of memory opening audio track %u "
                      "es_out wrapper -- skipping that track", i );
            vlc_stream_Delete( p_sys->p_audio_stream[i] );
            p_sys->p_audio_stream[i] = NULL;
            continue;
        }

        p_sys->p_audio_demux[i] = demux_New( p_this, "mp4", "",
            p_sys->p_audio_stream[i], p_sys->p_audio_esout[i] );
        if ( p_sys->p_audio_demux[i] == NULL )
        {
            msg_Warn( p_demux, "skp: could not open audio track %u as MP4 "
                      "-- skipping that track", i );
            es_out_Delete( p_sys->p_audio_esout[i] );
            p_sys->p_audio_esout[i] = NULL;
            vlc_stream_Delete( p_sys->p_audio_stream[i] );
            p_sys->p_audio_stream[i] = NULL;
            continue;
        }
    }

    p_demux->p_sys     = p_sys;
    p_demux->pf_demux   = Demux;
    p_demux->pf_control = Control;

    return VLC_SUCCESS;
}

/*****************************************************************************
 * Close
 *****************************************************************************/
static void Close( vlc_object_t *p_this )
{
    demux_t *p_demux = (demux_t*)p_this;
    demux_sys_t *p_sys = p_demux->p_sys;

    /* demux_Delete() deletes p_video_demux's own demux_t.s (our
     * p_video_stream) automatically -- see src/input/demux.c's
     * demux_DestroyDemux(). Do NOT also vlc_stream_Delete() it here, that
     * would be a double-free. This only runs when p_video_demux was
     * actually created; the demux_New()-failure path in Open() already
     * deletes p_video_stream itself, since ownership never transferred.
     * p_video_esout follows the same "we own it, delete after the demux
     * that's using it" rule as the audio esouts below. */
    if ( p_sys->p_video_demux != NULL )
        demux_Delete( p_sys->p_video_demux );
    if ( p_sys->p_video_esout != NULL )
        es_out_Delete( p_sys->p_video_esout );

    /* Same ownership rule as video: demux_Delete() on an audio child
     * deletes its own backing p_audio_stream[i] automatically. A NULL
     * entry here means that track either was never opened or already had
     * its stream deleted directly on the demux_New() failure path in
     * Open() -- either way, nothing to do for that slot.
     *
     * p_audio_esout[i] is different: unlike the stream, nothing else ever
     * deletes an es_out_t handed to a child demux, so WE must
     * es_out_Delete() it ourselves -- and only AFTER demux_Delete() on
     * that track's child, so the wrapper stays valid for the full
     * lifetime of the demux that's using it. */
    for ( unsigned i = 0; i < p_sys->layout.audio_count; i++ )
    {
        if ( p_sys->p_audio_demux[i] != NULL )
            demux_Delete( p_sys->p_audio_demux[i] );
        if ( p_sys->p_audio_esout[i] != NULL )
            es_out_Delete( p_sys->p_audio_esout[i] );
    }

    free( p_sys );
}

/*****************************************************************************
 * Demux: Phase 3 -- drives our OWN real-time PCR once per call (see the
 * big comment on demux_sys_t for why: every child's own PCR assertions
 * are swallowed by their skp_esout_slave_t wrapper, because letting
 * multiple children each assert their own free-running clock caused a
 * jitter/deadlock spiral, and letting exactly one assert its own clock
 * with no throttling on the others caused THEM to race ahead unthrottled
 * and die early -- neither is correct. Explicitly driving the clock
 * ourselves off mdate() is the standard fix: it gives VLC's real es_out_t
 * ONE coherent, real-time-paced reference, and that same es_out_Control()
 * call's own internal blocking-until-caught-up behavior (see
 * vlc_es_out.h's comment on ES_OUT_SET_PCR) is what throttles how fast
 * THIS function itself gets called again by VLC's input thread, which in
 * turn naturally throttles how often we pump every child underneath it.
 *
 * Then round-robins one demux_Demux() call across the video child and
 * every successfully-opened audio child, so all tracks progress together
 * rather than one racing ahead of (or lagging behind) the others. Each
 * child's own demuxed data lands straight in VLC's normal ES pipeline via
 * its wrapper with no extra forwarding code needed here -- this function
 * only decides WHEN to pump each child and WHAT the shared clock says,
 * not what happens to the actual ES data.
 *****************************************************************************/
static int Demux( demux_t *p_demux )
{
    demux_sys_t *p_sys = p_demux->p_sys;
    bool b_any_alive = false;

    /* Belt-and-suspenders: if VLC's core still calls pf_demux while we're
     * paused (some architectures/versions do, relying on the demux to
     * self-suppress), don't pump anything or touch the PCR anchor --
     * just report "still alive" so VLC doesn't think we hit EOF while
     * paused. The real pause/resume PCR-anchor correction happens in
     * Control()'s DEMUX_SET_PAUSE_STATE case. */
    if ( p_sys->b_paused )
        return VLC_DEMUXER_SUCCESS;

    if ( !p_sys->b_pcr_started )
    {
        p_sys->i_pcr_start_mdate = mdate();
        p_sys->b_pcr_started = true;
    }
    mtime_t i_pcr = VLC_TS_0 + ( mdate() - p_sys->i_pcr_start_mdate );
    es_out_Control( p_demux->out, ES_OUT_SET_GROUP_PCR, 0, i_pcr );

    /* NOTE: SKP_CHILD_PUMP_MIN_INTERVAL is deliberately NOT applied to
     * video. That constant's value (250ms) is specifically derived from
     * mp4.c's own DEMUX_INCREMENT constant -- an mp4/audio-only artifact
     * of how THAT module tracks its internal fake "movie time" once per
     * call. mkv's own Demux() has no equivalent per-call synthetic-clock
     * advance; it produces roughly one block per call tied to real
     * cluster timecodes, and 1920x1080@60fps needs pumping close to
     * every ~16ms, not once per 250ms. An earlier version of this code
     * applied the same 250ms floor to video too, which starved it down
     * to ~4 pumps/sec and looked exactly like a frozen/static picture
     * (while the playhead kept moving, since GET_TIME is forwarded
     * independently of how many frames actually got decoded) --
     * confirmed by real playback testing. */
    if ( p_sys->p_video_demux != NULL && !p_sys->b_video_eof )
    {
        p_sys->i_video_demux_calls++;
        int i_ret = demux_Demux( p_sys->p_video_demux );
        if ( i_ret == VLC_DEMUXER_SUCCESS )
        {
            b_any_alive = true;
        }
        else
        {
            /* VLC_DEMUXER_EOF (0) is real, permanent end of stream.
             * VLC_DEMUXER_EGENERIC (-1) is NOT the same thing -- it can be
             * a transient "not ready this cycle" from the child (e.g.
             * right after a seek, while it's still working through its
             * own preroll). Treating both identically as permanent death
             * was the actual bug behind BOTH the track-switch-kills-audio
             * symptom AND every child dying immediately after every seek
             * -- confirmed by this same log line firing for ALL children,
             * including video, right after every single SeekAllTo() call.
             * Only latch b_*_eof permanently on a real EOF(0); log but
             * KEEP RETRYING on EGENERIC(-1) instead of giving up on it. */
            msg_Warn( p_demux, "skp: video child demux pf_demux returned %d "
                      "at PCR ~%" PRId64 "ms (call #%u)%s", i_ret,
                      ( mdate() - p_sys->i_pcr_start_mdate ) / 1000,
                      p_sys->i_video_demux_calls,
                      ( i_ret == VLC_DEMUXER_EOF ) ? " (real EOF)"
                                                    : " (transient -- retrying)" );
            if ( i_ret == VLC_DEMUXER_EOF )
                p_sys->b_video_eof = true;
            else
                b_any_alive = true; /* don't let a transient hiccup on ONE
                                        child make Demux() report overall
                                        EOF to VLC this cycle */
        }
    }

    /* CLOSED-LOOP audio pump scheduling. An earlier, OPEN-LOOP design
     * (a plain "pump at most once per SKP_CHILD_PUMP_MIN_INTERVAL, timed
     * from when I last actually pumped" rate limiter) was confirmed, via
     * extended real playback testing, to accumulate slow unbounded drift:
     * every real Demux() cycle has a little scheduling jitter, and
     * rebasing the "last pumped" timestamp to the ACTUAL (slightly late)
     * firing time each time baked that overshoot permanently into the
     * next interval's start too. The mp4 child's own internal fake clock
     * (see SKP_CHILD_PUMP_MIN_INTERVAL's comment on DEMUX_INCREMENT) only
     * ever advances by EXACTLY 250ms per call -- no more -- so it fell
     * further behind true elapsed wall-clock time the longer playback
     * ran, symptomatic as audio glitching/muting that only appeared after
     * roughly 30s of continuous playback (long enough for the drift to
     * finally exceed DEMUX_GET_PTS_DELAY's buffer).
     *
     * This closed-loop version instead re-derives, EVERY cycle, exactly
     * how many pumps this track SHOULD have received by now, straight
     * from our own already-authoritative, drift-free wall-clock PCR --
     * not from any running total of previous approximations. There is no
     * accumulator left to drift, by construction: each check either
     * matches real elapsed time or doesn't, with no memory of how it got
     * there. i_pcr computed above already IS "elapsed time since
     * playback/seek start" (see its own declaration a few lines up), so
     * reuse it directly rather than recomputing mdate() - i_pcr_start_mdate
     * a second time. */
    for ( unsigned i = 0; i < p_sys->layout.audio_count; i++ )
    {
        if ( p_sys->p_audio_demux[i] == NULL || p_sys->b_audio_eof[i] )
            continue;

        unsigned i_target_pumps = (unsigned)
            ( ( i_pcr - VLC_TS_0 ) / SKP_CHILD_PUMP_MIN_INTERVAL );

        if ( p_sys->i_audio_pump_count[i] >= i_target_pumps )
        {
            b_any_alive = true; /* already caught up -- not due yet */
            continue;
        }

        /* Bounded catch-up: pump repeatedly THIS cycle until caught up to
         * the target, or until SKP_CHILD_PUMP_MAX_CATCHUP_PER_CYCLE is
         * hit -- see that constant's own comment for why the ceiling
         * exists (avoiding a recreation of the original unthrottled-burst
         * bug when a large gap needs closing, e.g. right after a seek or
         * a genuine stall). If the gap is bigger than the ceiling, the
         * remainder simply gets caught up over however many subsequent
         * Demux() cycles it takes -- gradual, not a burst, and every one
         * of those later cycles re-derives its own target fresh from real
         * elapsed time too, so nothing here can compound into new drift. */
        for ( unsigned c = 0; c < SKP_CHILD_PUMP_MAX_CATCHUP_PER_CYCLE &&
                               p_sys->i_audio_pump_count[i] < i_target_pumps; c++ )
        {
            p_sys->i_audio_demux_calls[i]++;
            p_sys->i_audio_pump_count[i]++;
            int i_ret = demux_Demux( p_sys->p_audio_demux[i] );
            if ( i_ret == VLC_DEMUXER_SUCCESS )
                b_any_alive = true;
            else
            {
                msg_Warn( p_demux, "skp: audio track %u child demux pf_demux "
                          "returned %d at PCR ~%" PRId64 "ms (call #%u)%s", i, i_ret,
                          ( mdate() - p_sys->i_pcr_start_mdate ) / 1000,
                          p_sys->i_audio_demux_calls[i],
                          ( i_ret == VLC_DEMUXER_EOF ) ? " (real EOF)"
                                                        : " (transient -- retrying)" );
                if ( i_ret == VLC_DEMUXER_EOF )
                {
                    p_sys->b_audio_eof[i] = true;
                    break; /* stop trying to catch this dead child up */
                }
                else
                {
                    b_any_alive = true;
                    break; /* transient -- don't hammer it again THIS
                              cycle, try again next cycle instead */
                }
            }
        }
    }

    /* covers both a clean EOF and any error, on every child at once --
     * consistent with this project's existing "fail clearly, don't guess"
     * philosophy */
    return b_any_alive ? VLC_DEMUXER_SUCCESS : VLC_DEMUXER_EOF;
}

/*****************************************************************************
 * SeekAllTo: Phase 4 -- seek every live child (video + all audio) to the
 * same absolute time, then reset our own PCR baseline (Demux()) and every
 * child's EOF flag to match.
 *
 * This is the piece the risk register flagged as needing its own design
 * pass rather than improvising: seeking has to touch THREE separate,
 * independently-seeking child demuxers (each seeking within its own
 * skp_substream_t byte-range clip -- see skp_substream.c, which already
 * supports arbitrary seeks inside its clipped range) AND reset the
 * artificial wall-clock PCR Demux() drives, all atomically from this
 * module's point of view, or video/audio will drift out of sync
 * immediately after the seek instead of just resuming together.
 *
 * One child failing to seek is logged and left at whatever position it
 * ended up at (its own DEMUX_SET_TIME implementation decides what "best
 * effort" means) rather than aborting the whole seek -- consistent with
 * this module's existing "one bad track shouldn't break everything else"
 * philosophy from Open().
 *****************************************************************************/
static int SeekAllTo( demux_t *p_demux, mtime_t i_time, bool b_precise )
{
    demux_sys_t *p_sys = p_demux->p_sys;

    if ( p_sys->p_video_demux == NULL )
        return VLC_EGENERIC;

    if ( demux_Control( p_sys->p_video_demux, DEMUX_SET_TIME, i_time, b_precise )
         != VLC_SUCCESS )
    {
        msg_Warn( p_demux, "skp: seek failed on video child demux -- "
                  "video may not resume at the requested position" );
    }
    p_sys->b_video_eof = false;
    /* Video has no pump-rate limiter of its own to reset here -- see
     * Demux()'s NOTE on why SKP_CHILD_PUMP_MIN_INTERVAL deliberately
     * doesn't apply to video. */

    for ( unsigned i = 0; i < p_sys->layout.audio_count; i++ )
    {
        if ( p_sys->p_audio_demux[i] == NULL )
            continue;

        if ( demux_Control( p_sys->p_audio_demux[i], DEMUX_SET_TIME,
                             i_time, b_precise ) != VLC_SUCCESS )
        {
            msg_Warn( p_demux, "skp: seek failed on audio track %u child "
                      "demux -- that track may not resume at the "
                      "requested position", i );
        }
        p_sys->b_audio_eof[i] = false;

        /* Sync our closed-loop pump counter (see its own declaration in
         * demux_sys_t) to where the child's own internal fake clock
         * SHOULD now legitimately sit after DEMUX_SET_TIME repositioned
         * it to i_time -- deliberately NOT reset to 0. i_target_pumps in
         * Demux() is computed as (elapsed_time / SKP_CHILD_PUMP_MIN_INTERVAL),
         * so setting the count to that same ratio for i_time keeps the
         * scheduler already caught up the instant playback resumes,
         * instead of believing it's an entire deep-seek's worth of pumps
         * behind and trying to catch up via a large burst next cycle
         * (bounded by SKP_CHILD_PUMP_MAX_CATCHUP_PER_CYCLE, but still
         * needless work, and needlessly slow to actually resume audio
         * for a seek deep into a long file). */
        p_sys->i_audio_pump_count[i] =
            (unsigned)( i_time / SKP_CHILD_PUMP_MIN_INTERVAL );
    }

    /* Re-anchor our own wall-clock PCR (see Demux()) so the NEXT call
     * computes i_pcr close to i_time, then keeps advancing forward from
     * there in real time -- instead of jumping back to wherever the old
     * anchor would put it (which would immediately conflict with where
     * every child demux now actually is after the seek).
     *
     * Deliberately NOT calling es_out_Control(p_demux->out, ES_OUT_RESET_PCR)
     * here anymore -- a prior version did, and testing showed EVERY child
     * (video + all audio) would return a silent, literal VLC_DEMUXER_EOF(0)
     * on essentially the very next Demux() cycle after every single seek,
     * with NO error logged by the child itself first. Working theory: some
     * demux modules (mkv included) treat an es_out_Send() that lands right
     * in the middle of a PCR discontinuity/reset window as "downstream
     * rejected this, nothing more to do" and return 0 defensively -- NOT
     * genuine end-of-data. We already re-anchor i_pcr_start_mdate above and
     * the very next Demux() call asserts a fresh, correct SET_GROUP_PCR
     * anyway, so the explicit RESET_PCR was redundant AND is suspected to
     * be actively harmful here. If seeking regresses to "every child dies
     * immediately after every seek" again, this is the first thing to
     * re-check before reintroducing RESET_PCR. */
    p_sys->i_pcr_start_mdate = mdate() - i_time;

    msg_Dbg( p_demux, "skp: seek to %" PRId64 "ms complete", i_time / 1000 );
    return VLC_SUCCESS;
}

/*****************************************************************************
 * Control: forwards a small set of known-read-only queries straight to the
 * video child demuxer (video's own idea of length/time/position is treated
 * as authoritative for the aggregate -- reasonable since Phase 3's PCR is
 * itself driven off wall-clock time that all children are kept in sync
 * with via SeekAllTo). DEMUX_SET_POSITION/DEMUX_SET_TIME are now real
 * (Phase 4) via SeekAllTo() above, and DEMUX_CAN_SEEK correctly reports
 * true to match.
 *****************************************************************************/
static int Control( demux_t *p_demux, int i_query, va_list args )
{
    demux_sys_t *p_sys = p_demux->p_sys;

    if ( p_sys->p_video_demux == NULL )
        return VLC_EGENERIC;

    switch ( i_query )
    {
        case DEMUX_GET_LENGTH:
        case DEMUX_CAN_PAUSE:
        case DEMUX_CAN_CONTROL_PACE:
            return demux_vaControl( p_sys->p_video_demux, i_query, args );

        case DEMUX_GET_PTS_DELAY:
        {
            /* Rather than forwarding to the video child (which only
             * reflects ITS OWN opinion, not the aggregate of up to N
             * independent children), explicitly report a small delay
             * ourselves. Root cause of the original scrub/track-switch
             * stall was VLC's default local-file caching (1000ms), which
             * forces a full Buffering-0%-to-100% refill on every seek/
             * track-switch before visible playback resumes -- independent
             * of how fast we actually deliver data (measured elsewhere in
             * this file's development history at single-digit
             * milliseconds for 60 frames, i.e. never the real bottleneck).
             *
             * This value went through two follow-up regressions before
             * landing on SKP_PTS_DELAY_US's current definition -- both
             * confirmed via real, extended (not just first-minute)
             * playback testing, both worth remembering if audio glitching
             * ever reappears:
             *   1. An initial 100ms flat value fixed scrub/switch
             *      responsiveness but left too little buffer margin for
             *      audio's SKP_CHILD_PUMP_MIN_INTERVAL (250ms) pump floor,
             *      causing steady-state audio underrun/glitching.
             *   2. Widening the margin (to 400ms) only slowed that
             *      glitching down, it didn't fix it -- the REAL bug was in
             *      Demux()'s audio pump scheduler itself: an open-loop
             *      "last pumped" timestamp that re-anchored to its own
             *      slightly-late firing time every cycle, accumulating
             *      unbounded drift over sustained playback (see
             *      i_audio_pump_count's declaration in demux_sys_t for the
             *      closed-loop redesign that actually fixed this). No
             *      buffer-margin value could have been a real fix for an
             *      unbounded, ever-growing drift -- only postponed when it
             *      became audible.
             * Now that the scheduler is closed-loop and drift-free,
             * SKP_PTS_DELAY_US's own comment covers why this value can
             * stay modest. */
            int64_t *pi_pts_delay = va_arg( args, int64_t * );
            *pi_pts_delay = SKP_PTS_DELAY_US;
            return VLC_SUCCESS;
        }

        case DEMUX_GET_TIME:
        {
            /* Deliberately NOT forwarded to the video child anymore -- an
             * earlier version did, and diagnostic logging proved mkv's
             * OWN reported time (p_sys->i_pcr, via matroska mkv.cpp's
             * Control()) races to near the full duration within a
             * handful of calls, real-world milliseconds after playback
             * starts, while actual displayed content is still near the
             * beginning. Root cause (traced against VLC 3.0.2's mkv
             * module source): now that our Cues-surgical-fix lets Cues
             * load successfully (b_cues == true), mkv's own
             * EnsureDuration() -- previously skipped, since it used to
             * fail without a working Cues index -- now actually runs
             * during Preload(), seeks to and parses the file's LAST
             * cluster purely to compute total duration, and that probe
             * appears to pollute the same track.i_last_dts bookkeeping
             * Demux() uses to compute its own "current position" (p_sys
             * ->i_pcr) -- making mkv think playback already reached the
             * end before we've pumped a single real frame. Confirmed via
             * real playback logs and matches the exact symptom reported:
             * playhead jumps to a scrub target then snaps toward the
             * end, pinned near position 1.0 throughout.
             *
             * We don't need the child's value anyway -- we already
             * maintain our OWN reliable, real-time-paced clock
             * (i_pcr_start_mdate), asserted via ES_OUT_SET_GROUP_PCR
             * every Demux() cycle and correctly re-anchored to the seek
             * target by SeekAllTo() on every seek. Report time from
             * THAT instead of trusting the child. */
            int64_t *pi64 = va_arg( args, int64_t * );
            *pi64 = p_sys->b_pcr_started
                    ? ( VLC_TS_0 + ( mdate() - p_sys->i_pcr_start_mdate ) )
                    : VLC_TS_0;
            return VLC_SUCCESS;
        }

        case DEMUX_GET_POSITION:
        {
            /* Same reasoning as DEMUX_GET_TIME above -- compute from our
             * own clock instead of the video child's polluted one.
             * GET_LENGTH itself is a separate, one-time-computed field in
             * mkv (p_sys->f_duration, from the segment's own duration
             * metadata) and is NOT observed to be affected by the same
             * bug -- the total time shown in the UI has been correct
             * throughout this investigation, only the CURRENT position
             * was wrong -- so it's still safe to forward that one query
             * to the child. */
            double *pf = va_arg( args, double * );

            int64_t i_length;
            if ( demux_Control( p_sys->p_video_demux, DEMUX_GET_LENGTH,
                                 &i_length ) != VLC_SUCCESS || i_length <= 0 )
                return VLC_EGENERIC;

            mtime_t i_our_time = p_sys->b_pcr_started
                    ? ( mdate() - p_sys->i_pcr_start_mdate ) : 0;
            double f_pos = (double) i_our_time / (double) i_length;
            if ( f_pos < 0.0 )
                f_pos = 0.0;
            else if ( f_pos > 1.0 )
                f_pos = 1.0;
            *pf = f_pos;
            return VLC_SUCCESS;
        }

        case DEMUX_CAN_SEEK:
            *va_arg( args, bool * ) = true;
            return VLC_SUCCESS;

        case DEMUX_SET_TIME:
        {
            int64_t i_time = va_arg( args, int64_t );
            bool b_precise = (bool) va_arg( args, int ); /* bool promotes
                                                              to int in a
                                                              va_list */
            return SeekAllTo( p_demux, (mtime_t) i_time, b_precise );
        }

        case DEMUX_SET_POSITION:
        {
            double f_pos = va_arg( args, double );
            bool b_precise = (bool) va_arg( args, int );

            int64_t i_length;
            if ( demux_Control( p_sys->p_video_demux, DEMUX_GET_LENGTH,
                                 &i_length ) != VLC_SUCCESS || i_length <= 0 )
            {
                msg_Warn( p_demux, "skp: can't seek by position -- video "
                          "child demux doesn't know its own length" );
                return VLC_EGENERIC;
            }
            return SeekAllTo( p_demux, (mtime_t)( f_pos * (double) i_length ),
                               b_precise );
        }

        case DEMUX_SET_PAUSE_STATE:
        {
            /* Confirmed via real testing: NOT handling this query at all
             * (previously fell through to `default: return VLC_EGENERIC`)
             * is why the Play/Pause button didn't respond. VLC's own
             * children (mkv/mp4) are forwarded the same pause state so
             * their own internal bookkeeping (if any) stays consistent,
             * but we don't depend on their return value -- best-effort,
             * a child failing to acknowledge pause shouldn't fail the
             * whole request. */
            bool b_pause = (bool) va_arg( args, int ); /* bool promotes to
                                                            int in a va_list,
                                                            same as
                                                            DEMUX_SET_TIME's
                                                            b_precise above */

            if ( p_sys->p_video_demux != NULL )
                demux_Control( p_sys->p_video_demux, DEMUX_SET_PAUSE_STATE, b_pause );
            for ( unsigned i = 0; i < p_sys->layout.audio_count; i++ )
                if ( p_sys->p_audio_demux[i] != NULL )
                    demux_Control( p_sys->p_audio_demux[i], DEMUX_SET_PAUSE_STATE, b_pause );

            if ( b_pause && !p_sys->b_paused )
            {
                p_sys->b_paused = true;
                p_sys->i_pause_started_mdate = mdate();
            }
            else if ( !b_pause && p_sys->b_paused )
            {
                /* Shift our PCR anchor forward by however long we were
                 * paused, so the very next Demux() call's
                 * i_pcr = VLC_TS_0 + (mdate() - i_pcr_start_mdate)
                 * computes the SAME value it would have right before the
                 * pause, instead of jumping forward by the pause's real
                 * wall-clock duration. */
                p_sys->i_pcr_start_mdate += ( mdate() - p_sys->i_pause_started_mdate );
                p_sys->b_paused = false;
            }

            return VLC_SUCCESS;
        }

        default:
            return VLC_EGENERIC;
    }
}
