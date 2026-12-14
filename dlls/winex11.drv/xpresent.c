/*
 * X11 Present support
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#if 0
#pragma makedep unix
#endif

#include "config.h"

#if defined(HAVE_XRRGETPROVIDERRESOURCES) && (defined(SONAME_LIBXCB_PRESENT) || defined(SONAME_LIBDRM))

#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <sys/socket.h>
#ifdef SONAME_LIBXCB_PRESENT
#include <xcb/present.h>
#endif
#include "ntstatus.h"
#include "x11drv.h"

WINE_DEFAULT_DEBUG_CHANNEL(vblank);

#ifdef SONAME_LIBXCB_PRESENT
#define XCB_FUNCS \
    X(xcb_connect) \
    X(xcb_connection_has_error) \
    X(xcb_create_window) \
    X(xcb_destroy_window) \
    X(xcb_disconnect) \
    X(xcb_flush) \
    X(xcb_generate_id) \
    X(xcb_get_file_descriptor) \
    X(xcb_poll_for_event) \
    X(xcb_present_notify_msc) \
    X(xcb_present_query_version) \
    X(xcb_present_query_version_reply) \
    X(xcb_present_select_input)

#define X(f) static typeof(f) *p##f;
XCB_FUNCS
#undef X
#endif

/* Keep completion events separate from both the thread's input queue and
 * other waiters. No Xlib or display configuration lock is held during poll. */
struct present_wait
{
    struct x11drv_vblank_target target;
    XID output;
    UINT64 display_serial;
#ifdef SONAME_LIBXCB_PRESENT
    xcb_connection_t *connection;
    xcb_window_t window;
    xcb_present_event_t event;
    UINT64 msc;
    UINT serial;
#endif
};

static pthread_key_t present_key;
static BOOL use_drm, available;
#ifdef SONAME_LIBXCB_PRESENT
static int present_opcode;
#endif

static void destroy_wait( void *arg )
{
    struct present_wait *wait = arg;
#ifdef SONAME_LIBXCB_PRESENT
    if (wait->connection) pxcb_disconnect( wait->connection );
#endif
    if (wait->target.edid) XFree( wait->target.edid );
    free( wait );
}

static void init_present(void)
{
    int opcode, event, error;
#ifdef SONAME_LIBXCB_PRESENT
    void *handle;
#endif

    /* An unmapped window in Xwayland has no compositor presentation clock.
     * Only a local display can be matched against the host KMS connectors. */
    if (XQueryExtension( gdi_display, "XWAYLAND", &opcode, &event, &error ))
    {
#ifdef SONAME_LIBDRM
        struct sockaddr_storage addr;
        socklen_t len = sizeof(addr);
        if (!getsockname( ConnectionNumber( gdi_display ), (struct sockaddr *)&addr, &len ) &&
            addr.ss_family == AF_UNIX && !pthread_key_create( &present_key, destroy_wait ))
            use_drm = available = TRUE;
#endif
        return;
    }

#ifdef SONAME_LIBXCB_PRESENT
    if (!XQueryExtension( gdi_display, "Present", &opcode, &event, &error )) return;
    if (!(handle = dlopen( SONAME_LIBXCB_PRESENT, RTLD_NOW ))) return;
#define X(f) if (!(p##f = dlsym( handle, #f ))) goto failed;
    XCB_FUNCS
#undef X
    if (pthread_key_create( &present_key, destroy_wait )) goto failed;
    present_opcode = opcode;
    available = TRUE;
    return;

failed:
    dlclose( handle );
#endif
}

#ifdef SONAME_LIBXCB_PRESENT
static BOOL create_window( struct present_wait *wait )
{
    xcb_present_query_version_reply_t *reply;
    xcb_connection_t *conn = wait->connection;
    POINT point = wait->target.point;

    if (!conn)
    {
        wait->connection = conn = pxcb_connect( DisplayString( gdi_display ), NULL );
        if (pxcb_connection_has_error( conn )) return FALSE;
        if (!(reply = pxcb_present_query_version_reply( conn, pxcb_present_query_version( conn, 1, 0 ), NULL )))
            return FALSE;
        free( reply );
    }
    /* NotifyMSC can keep the previous CRTC if we just move the drawable. */
    if (wait->window) pxcb_destroy_window( conn, wait->window );
    wait->window = pxcb_generate_id( conn );
    wait->event = pxcb_generate_id( conn );
    pxcb_create_window( conn, XCB_COPY_FROM_PARENT, wait->window, root_window, point.x, point.y, 1, 1,
                        0, XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT, 0, NULL );
    pxcb_present_select_input( conn, wait->event, wait->window, XCB_PRESENT_EVENT_MASK_COMPLETE_NOTIFY );
    wait->msc = 0;
    return TRUE;
}

static BOOL wait_for_msc( struct present_wait *wait )
{
    xcb_connection_t *conn = wait->connection;
    struct pollfd fd = {.fd = pxcb_get_file_descriptor( conn ), .events = POLLIN};
    xcb_present_complete_notify_event_t *event;
    LARGE_INTEGER now, freq;
    LONGLONG deadline, remaining;
    int timeout, ret;
    BOOL match;

    /* Bound a stalled server, not the refresh period. A VRR display can
     * take several nominal intervals to produce its next MSC. */
    NtQueryPerformanceCounter( &now, &freq );
    deadline = now.QuadPart + freq.QuadPart / 4;

    /* A divisor of one requests the next MSC, even if the client missed frames. */
    pxcb_present_notify_msc( conn, wait->window, ++wait->serial, 0, 1, 0 );
    if (pxcb_flush( conn ) <= 0) return FALSE;
    for (;;)
    {
        if ((event = (void *)pxcb_poll_for_event( conn )))
        {
            if (!event->response_type) /* error from an unchecked request */
            {
                free( event );
                return FALSE;
            }
            match = event->response_type == XCB_GE_GENERIC && event->extension == present_opcode &&
                    event->length >= (sizeof(*event) - sizeof(xcb_generic_event_t)) / 4 &&
                    event->event_type == XCB_PRESENT_COMPLETE_NOTIFY && event->kind == XCB_PRESENT_COMPLETE_KIND_NOTIFY_MSC &&
                    event->event == wait->event && event->window == wait->window &&
                    event->serial == wait->serial && event->msc > wait->msc;
            if (match)
            {
                wait->msc = event->msc;
                TRACE( "window %x reached MSC %s.\n", wait->window, wine_dbgstr_longlong(wait->msc) );
            }
            free( event );
            if (match) return TRUE;

            /* Unsolicited events such as MappingNotify can precede the completion. */
            NtQueryPerformanceCounter( &now, NULL );
            if (now.QuadPart >= deadline) break;
            continue;
        }
        if (pxcb_connection_has_error( conn )) return FALSE;
        NtQueryPerformanceCounter( &now, NULL );
        if ((remaining = deadline - now.QuadPart) <= 0) break;
        timeout = (remaining * 1000 + freq.QuadPart - 1) / freq.QuadPart;
        ret = poll( &fd, 1, timeout );
        if (ret < 0 && errno == EINTR) continue;
        if (!ret) break;
        if (ret < 0 || !(fd.revents & POLLIN)) return FALSE;
    }

    TRACE( "Timed out waiting for MSC on window %x.\n", wait->window );
    return FALSE;
}
#endif

NTSTATUS X11DRV_WaitForVerticalBlank( const char *name, const DEVMODEW *mode, UINT64 serial )
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    struct present_wait *wait;
    struct x11drv_vblank_target *target;
    char *end;
    XID output = strtoul( name, &end, 16 );

    if (!output || *end) return STATUS_NOT_SUPPORTED;
    pthread_once( &once, init_present );
    if (!available) return STATUS_NOT_SUPPORTED;
    if (!(wait = pthread_getspecific( present_key )))
    {
        if (!(wait = calloc( 1, sizeof(*wait) ))) return STATUS_NO_MEMORY;
        if (pthread_setspecific( present_key, wait ))
        {
            free( wait );
            return STATUS_NO_MEMORY;
        }
    }

    target = &wait->target;
    if (wait->output != output || wait->display_serial != serial)
    {
        if (target->edid) XFree( target->edid );
        memset( target, 0, sizeof(*target) );
        wait->output = None;
        if (!xrandr_get_vblank_target( output, use_drm, target )) return STATUS_NOT_SUPPORTED;
#ifdef SONAME_LIBXCB_PRESENT
        if (!use_drm && !create_window( wait )) goto failed;
#endif
        wait->output = output;
        wait->display_serial = serial;
    }
    if (use_drm) return wait_for_drm_vblank( target->connector, target->edid, target->edid_len, mode, serial );
#ifdef SONAME_LIBXCB_PRESENT
    if (wait_for_msc( wait )) return STATUS_SUCCESS;
failed:
    /* Discard outstanding requests and their completions on a stalled clock. */
    if (!pthread_setspecific( present_key, NULL )) destroy_wait( wait );
#endif
    return STATUS_DEVICE_NOT_READY;
}

#endif
