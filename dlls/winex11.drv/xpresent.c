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

#if defined(SONAME_LIBXCB_PRESENT) && defined(HAVE_XRRGETPROVIDERRESOURCES)

#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <xcb/present.h>
#include "x11drv.h"

WINE_DEFAULT_DEBUG_CHANNEL(x11drv);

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

/* Keep completion events separate from both the thread's input queue and
 * other waiters. No Xlib or display configuration lock is held during poll. */
struct present_wait
{
    xcb_connection_t *connection;
    xcb_window_t window;
    xcb_present_event_t event;
    UINT64 display_serial;
    UINT64 msc;
    POINTL position;
    DWORD width, height;
    UINT serial;
    DWORD last_timeout;
};

static pthread_key_t present_key;
static int present_opcode;

static void destroy_wait( void *arg )
{
    struct present_wait *wait = arg;
    if (wait->connection) pxcb_disconnect( wait->connection );
    free( wait );
}

static void init_present(void)
{
    int opcode, event, error;
    void *handle;

    /* Xwayland uses a per-window clock, and software X servers can emulate
     * Present with a single fixed-rate timer unrelated to any output. */
    if (XQueryExtension( gdi_display, "XWAYLAND", &opcode, &event, &error ) ||
        !XQueryExtension( gdi_display, "DRI3", &opcode, &event, &error ) ||
        !XQueryExtension( gdi_display, "Present", &opcode, &event, &error )) return;
    if (!(handle = dlopen( SONAME_LIBXCB_PRESENT, RTLD_NOW ))) return;
#define X(f) if (!(p##f = dlsym( handle, #f ))) goto failed;
    XCB_FUNCS
#undef X
    if (pthread_key_create( &present_key, destroy_wait )) goto failed;
    present_opcode = opcode;
    return;

failed:
    dlclose( handle );
}

static struct present_wait *create_wait(void)
{
    xcb_present_query_version_reply_t *reply;
    struct present_wait *wait;
    xcb_connection_t *conn;

    if (!(wait = calloc( 1, sizeof(*wait) ))) return NULL;
    wait->connection = conn = pxcb_connect( DisplayString( gdi_display ), NULL );
    if (pxcb_connection_has_error( conn )) goto failed;
    if (!(reply = pxcb_present_query_version_reply( conn, pxcb_present_query_version( conn, 1, 0 ), NULL )))
        goto failed;
    free( reply );
    if (!pthread_setspecific( present_key, wait )) return wait;

failed:
    destroy_wait( wait );
    return NULL;
}

static BOOL wait_for_msc( struct present_wait *wait, UINT rate )
{
    xcb_connection_t *conn = wait->connection;
    struct pollfd fd = {.fd = pxcb_get_file_descriptor( conn ), .events = POLLIN};
    xcb_present_complete_notify_event_t *event;
    LARGE_INTEGER now, freq;
    LONGLONG deadline, remaining;
    int timeout, ret;
    BOOL match;

    /* The shared tick count can advance by more than a frame between reads. */
    NtQueryPerformanceCounter( &now, &freq );
    deadline = now.QuadPart + freq.QuadPart / rate + freq.QuadPart / 1000;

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

    /* Some servers stop advancing the MSC when the output is idle. We
     * already waited a refresh interval, so don't sleep a second time. */
    TRACE( "Timed out waiting for MSC on window %x.\n", wait->window );
    pxcb_disconnect( conn );
    wait->connection = NULL;
    wait->last_timeout = NtGetTickCount();
    return TRUE;
}

BOOL X11DRV_WaitForVerticalBlank( const DEVMODEW *mode, UINT64 serial )
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    struct present_wait *wait;
    xcb_connection_t *conn;
    BOOL same_output;
    POINT point;

    pthread_once( &once, init_present );
    if (!present_opcode) return FALSE;
    wait = pthread_getspecific( present_key );
    same_output = wait && wait->window && wait->display_serial == serial &&
                  wait->position.x == mode->dmPosition.x && wait->position.y == mode->dmPosition.y &&
                  wait->width == mode->dmPelsWidth && wait->height == mode->dmPelsHeight;
    if (wait && !wait->connection)
    {
        /* Don't enqueue more requests on a stalled clock. */
        if (same_output && NtGetTickCount() - wait->last_timeout < 1000) return FALSE;
        if (pthread_setspecific( present_key, NULL )) return FALSE;
        destroy_wait( wait );
        wait = NULL;
        same_output = FALSE;
    }
    if (!same_output && !xrandr_get_present_point( mode, &point )) return FALSE;
    if (!wait && !(wait = create_wait())) return FALSE;
    conn = wait->connection;
    if (!same_output)
    {
        /* NotifyMSC can retain a window's previous CRTC. Recreate the unmapped
         * drawable instead of moving it when the output changes. */
        if (wait->window) pxcb_destroy_window( conn, wait->window );
        wait->window = pxcb_generate_id( conn );
        wait->event = pxcb_generate_id( conn );
        pxcb_create_window( conn, XCB_COPY_FROM_PARENT, wait->window, root_window, point.x, point.y, 1, 1,
                            0, XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT, 0, NULL );
        pxcb_present_select_input( conn, wait->event, wait->window, XCB_PRESENT_EVENT_MASK_COMPLETE_NOTIFY );
        wait->msc = 0;
        wait->position = mode->dmPosition;
        wait->width = mode->dmPelsWidth;
        wait->height = mode->dmPelsHeight;
        wait->display_serial = serial;
    }
    if (wait_for_msc( wait, mode->dmDisplayFrequency )) return TRUE;

    if (!pthread_setspecific( present_key, NULL )) destroy_wait( wait );
    return FALSE;
}

#endif
