/*****************************************************************************
 * skp_substream.h : byte-range-clipped stream_t wrapper
 *
 * Phase 2 (see VLC_SKP_DEMUXER_RESEARCH_AND_ARCHITECTURE.md, Architecture A):
 * presents a fixed [start, end) byte range of an already-open, seekable
 * parent stream_t as its own self-contained stream_t, so an unmodified
 * VLC demuxer (e.g. "mkv") can be pointed at just the embedded video (or
 * later, audio) region of a .skp file without ever seeing the rest of it.
 *
 * Modeled on modules/demux/adaptive/plumbing/SourceStream.cpp's
 * ChunksSourceStream (the closest real precedent in VLC's own tree for a
 * hand-built stream_t handed to demux_New()), but simpler: that stream
 * wraps a live, non-seekable network chunk source and always reports
 * STREAM_CAN_SEEK=false; ours wraps a plain seekable file region and can
 * genuinely seek within its clipped range.
 *****************************************************************************/

#ifndef SKP_SUBSTREAM_H
#define SKP_SUBSTREAM_H

/* Out-of-tree build shims -- see the matching comment in skp_demux.c /
 * skp_header.h and BUILD_AND_TEST.md for why these are needed on
 * mingw-w64. Guarded so it's harmless if another TU's copy already ran
 * first via translation-unit/include ordering. */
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

/**
 * Creates a stream_t that exposes exactly the [start, end) byte range of
 * `source` as its own independent, zero-based, seekable stream.
 *
 * `hide_from` (absolute offset, same coordinate space as start/end, or
 * UINT64_MAX to disable) implements a "hidden region" within [start, end):
 * bytes at or after this offset are only readable if the CURRENT read
 * position was reached via an explicit Seek() targeting at/after
 * hide_from -- ordinary sequential Read()-driven advancement into the
 * hidden region (i.e. a caller just kept reading forward without ever
 * seeking there on purpose) instead gets a clean, silent EOF (Read()
 * returns 0), exactly as if `end` were actually `hide_from`.
 *
 * Why: VLC 3.0.2's own mkv demux module (matroska_segment.cpp's
 * BlockGet()) unconditionally crashes if its NORMAL, sequential, forward
 * Cluster-walk ever reaches an inline top-level KaxCues element -- see
 * skp_header.c's skp_find_top_level_cues() for the full story. But mkv
 * ALSO wants genuine random-access to that same Cues element via its own
 * SeekHead-driven lookup (LoadSeekHeadItem() in matroska_segment.cpp:
 * save current position, seek DIRECTLY to the element, read it fully,
 * seek back to the saved position) -- an entirely different access
 * pattern that should be allowed through, since without it mkv falls
 * back to slow/imprecise seeking. `hide_from` lets a single stream_t
 * serve both: sequential walks hit a clean wall at hide_from, but an
 * explicit seek straight into the hidden region (matching exactly how
 * LoadSeekHeadItem behaves) opens it back up until the next seek that
 * lands back below hide_from.
 *
 * `source` is NOT owned by the returned stream: it must remain open and
 * valid for the lifetime of the returned stream, and this function's
 * caller remains responsible for eventually deleting `source` itself
 * (typically it's p_demux->s of the parent .skp module, which VLC's input
 * core already owns and will delete on its own).
 *
 * The returned stream IS owned by the caller in the normal stream_t way:
 * either call vlc_stream_Delete() on it directly, or -- more typically --
 * hand it to demux_New() and let the resulting child demux_t's
 * demux_Delete() delete it automatically (VLC's demux_DestroyDemux() does
 * this for any non-NULL demux_t.s).
 *
 * Returns NULL on allocation failure only; does not validate the range
 * against the parent stream's actual size (the caller -- skp_header.c's
 * already-validated layout parse -- is the source of truth for that).
 */
stream_t *skp_substream_New(vlc_object_t *obj, stream_t *source,
                             uint64_t start, uint64_t end, uint64_t hide_from);

#endif /* SKP_SUBSTREAM_H */
