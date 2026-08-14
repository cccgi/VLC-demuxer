/* Out-of-tree build shims (not needed when building inside the real VLC
 * tree, where the build system supplies these automatically):
 *  - N_(): gettext macro, not auto-defined out-of-tree. See
 *    https://wiki.videolan.org/OutOfTreeCompile/
 *  - poll()/struct pollfd: mingw-w64 only exposes these from <winsock2.h>
 *    when _WIN32_WINNT >= 0x0600, and only as WSAPoll(), not poll(). VLC's
 *    own vlc_threads.h assumes a native poll() is already visible, which
 *    is true in-tree (via config.h-gated compat shims) but not here. */
#ifdef _WIN32
# include <winsock2.h>
# define poll(fds, nfds, timeout) WSAPoll((fds), (nfds), (timeout))
#endif

#ifndef N_
# define N_(str) (str)
#endif

#include <vlc_common.h>
#include <vlc_plugin.h>

static int Open(vlc_object_t *p_this)
{
    msg_Info(p_this, "skp phase0 empty module: loaded successfully");
    return VLC_EGENERIC; /* decline to actually handle anything */
}

vlc_module_begin()
    set_shortname("SKPPhase0")
    set_description(N_("SKP Phase 0 toolchain check (no-op)"))
    set_capability("demux", 0)
    set_callbacks(Open, NULL)
vlc_module_end()