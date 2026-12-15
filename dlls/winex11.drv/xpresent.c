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
#include <signal.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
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
static typeof(xcb_randr_select_input) *pxcb_randr_select_input;
#endif

/* Keep completion events separate from both the thread's input queue and
 * other waiters. No Xlib or display configuration lock is held during poll. */
struct present_wait
{
    struct x11drv_vblank_target target;
    XID output;
    UINT64 display_serial;
    NTSTATUS status;
    BOOL ready, abandoned;
#ifdef SONAME_LIBXCB_PRESENT
    xcb_connection_t *connection;
    xcb_window_t window;
    xcb_present_event_t event;
    UINT64 msc;
    UINT serial;
#endif
};

static pthread_key_t present_key;
static pthread_mutex_t setup_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t setup_cond;
static clockid_t setup_clock = CLOCK_REALTIME;
static struct present_wait *pending;
static BOOL have_key, initialized, use_drm, available;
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

static void release_wait( void *arg )
{
    struct present_wait *wait = arg;

    pthread_mutex_lock( &setup_mutex );
    if (pending == wait)
    {
        wait->abandoned = TRUE;
        wait = NULL;
    }
    pthread_mutex_unlock( &setup_mutex );
    if (wait) destroy_wait( wait );
}

static void init_key(void)
{
    pthread_condattr_t attr;

    pthread_condattr_init( &attr );
#if defined(_POSIX_CLOCK_SELECTION) && _POSIX_CLOCK_SELECTION >= 0
    if (!pthread_condattr_setclock( &attr, CLOCK_MONOTONIC )) setup_clock = CLOCK_MONOTONIC;
#endif
    if (!pthread_cond_init( &setup_cond, &attr )) have_key = !pthread_key_create( &present_key, release_wait );
    pthread_condattr_destroy( &attr );
}

static void init_present(void)
{
    int opcode, event, error;
#ifdef SONAME_LIBXCB_PRESENT
    void *handle, *randr;
#endif

    /* An unmapped window in Xwayland has no compositor presentation clock.
     * Only a local display can be matched against the host KMS connectors. */
    if (XQueryExtension( gdi_display, "XWAYLAND", &opcode, &event, &error ))
    {
#ifdef SONAME_LIBDRM
        struct sockaddr_storage addr;
        socklen_t len = sizeof(addr);
        if (!getsockname( ConnectionNumber( gdi_display ), (struct sockaddr *)&addr, &len ) &&
            addr.ss_family == AF_UNIX)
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
    if (!(randr = dlopen( SONAME_LIBXCB_RANDR, RTLD_NOW ))) goto failed;
    if (!(pxcb_randr_select_input = dlsym( randr, "xcb_randr_select_input" )))
    {
        dlclose( randr );
        goto failed;
    }
    present_opcode = opcode;
    available = TRUE;
    return;

failed:
    dlclose( handle );
#endif
}

#ifdef SONAME_LIBXCB_PRESENT
static BOOL open_connection( struct present_wait *wait )
{
    xcb_present_query_version_reply_t *reply;
    xcb_connection_t *conn = wait->connection;
    xcb_generic_event_t *event;

    if (conn)
    {
        if (!(event = pxcb_poll_for_event( conn ))) return !pxcb_connection_has_error( conn );
        /* Don't carry old errors or RandR events into the new snapshot. */
        free( event );
        pxcb_disconnect( conn );
        wait->window = 0;
    }

    wait->connection = conn = pxcb_connect( DisplayString( gdi_display ), NULL );
    if (pxcb_connection_has_error( conn )) return FALSE;
    /* Subscribe before the round trip, so a change between reading the
     * geometry and receiving the MSC cannot go unnoticed. */
    pxcb_randr_select_input( conn, root_window, XCB_RANDR_NOTIFY_MASK_CRTC_CHANGE |
                             XCB_RANDR_NOTIFY_MASK_OUTPUT_CHANGE | XCB_RANDR_NOTIFY_MASK_RESOURCE_CHANGE );
    if (!(reply = pxcb_present_query_version_reply( conn, pxcb_present_query_version( conn, 1, 0 ), NULL )))
        return FALSE;
    free( reply );
    return TRUE;
}

static void create_window( struct present_wait *wait )
{
    xcb_connection_t *conn = wait->connection;
    POINT point = wait->target.point;

    /* NotifyMSC can keep the previous CRTC if we just move the drawable. */
    if (wait->window) pxcb_destroy_window( conn, wait->window );
    wait->window = pxcb_generate_id( conn );
    wait->event = pxcb_generate_id( conn );
    pxcb_create_window( conn, XCB_COPY_FROM_PARENT, wait->window, root_window, point.x, point.y, 1, 1,
                        0, XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT, 0, NULL );
    pxcb_present_select_input( conn, wait->event, wait->window, XCB_PRESENT_EVENT_MASK_COMPLETE_NOTIFY );
    wait->msc = 0;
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
            /* Reject unchecked request errors and geometry changes, even
             * before the desktop has processed its own RandR events. */
            if (!event->response_type || event->response_type == xrandr14_event_base + XCB_RANDR_NOTIFY)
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

/* Xlib queries and the XCB handshake can block before there is an event
 * fd to poll. Keep at most one such request outstanding, even on retry.
 * The worker never needs a pointer into the caller's stack or display cache. */
static void *setup_output( void *arg )
{
    struct present_wait *wait = arg;
    NTSTATUS status = STATUS_NOT_SUPPORTED;
    BOOL abandoned;

    if (!initialized) init_present();
#ifdef SONAME_LIBXCB_PRESENT
    if (available && !use_drm && !open_connection( wait )) status = STATUS_DEVICE_NOT_READY;
    else
#endif
    if (available && xrandr_get_vblank_target( wait->output, use_drm, &wait->target ))
    {
#ifdef SONAME_LIBXCB_PRESENT
        if (!use_drm) create_window( wait );
#endif
        status = STATUS_SUCCESS;
    }

    pthread_mutex_lock( &setup_mutex );
    wait->status = status;
    abandoned = wait->abandoned;
    initialized = TRUE;
    pending = NULL;
    pthread_cond_broadcast( &setup_cond );
    pthread_mutex_unlock( &setup_mutex );
    if (abandoned) destroy_wait( wait );
    return NULL;
}

static NTSTATUS prepare_output( struct present_wait *wait, XID output, UINT64 serial )
{
    NTSTATUS status = STATUS_PENDING;
    struct timespec timeout;
    sigset_t set, old_set;
    pthread_t thread;

    clock_gettime( setup_clock, &timeout );
    timeout.tv_nsec += 250000000;
    timeout.tv_sec += timeout.tv_nsec / 1000000000;
    timeout.tv_nsec %= 1000000000;

    /* The worker has no Wine signal stack. Also defer thread termination
     * while holding the mutex which the TLS destructor needs. */
    sigemptyset( &set );
    sigaddset( &set, SIGINT );
    sigaddset( &set, SIGQUIT );
    sigaddset( &set, SIGUSR1 );
    pthread_sigmask( SIG_BLOCK, &set, &old_set );
    pthread_mutex_lock( &setup_mutex );
    for (;;)
    {
        /* A slow handshake can outlive the first call. Reuse its result,
         * but always submit a fresh MSC request after setup completes. */
        if (pending != wait && wait->output == output && wait->display_serial == serial)
        {
            status = wait->status;
            break;
        }
        if (!pending)
        {
            if (initialized && !available)
            {
                status = STATUS_NOT_SUPPORTED;
                break;
            }
            if (wait->target.edid) XFree( wait->target.edid );
            memset( &wait->target, 0, sizeof(wait->target) );
            wait->output = output;
            wait->display_serial = serial;
            if (pthread_create( &thread, NULL, setup_output, wait ))
            {
                status = STATUS_NO_MEMORY;
                break;
            }
            pthread_detach( thread );
            pending = wait;
        }
        if (pthread_cond_timedwait( &setup_cond, &setup_mutex, &timeout )) break;
    }
    pthread_mutex_unlock( &setup_mutex );
    pthread_sigmask( SIG_SETMASK, &old_set, NULL );
    return status;
}

NTSTATUS X11DRV_WaitForVerticalBlank( const char *name, const DEVMODEW *mode, UINT64 serial )
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    struct x11drv_vblank_target *target;
    struct present_wait *wait;
    NTSTATUS status;
    char *end;
    XID output = strtoul( name, &end, 16 );

    if (!xrandr14_event_base || !output || *end) return STATUS_NOT_SUPPORTED;
    pthread_once( &once, init_key );
    if (!have_key) return STATUS_NO_MEMORY;
    if (!(wait = pthread_getspecific( present_key )))
    {
        if (!(wait = calloc( 1, sizeof(*wait) ))) return STATUS_NO_MEMORY;
        if (pthread_setspecific( present_key, wait ))
        {
            free( wait );
            return STATUS_NO_MEMORY;
        }
    }

    if (!wait->ready || wait->output != output || wait->display_serial != serial)
    {
        wait->ready = FALSE;
        if ((status = prepare_output( wait, output, serial )))
        {
            if (status == STATUS_PENDING) return STATUS_DEVICE_NOT_READY;
            if (!pthread_setspecific( present_key, NULL )) destroy_wait( wait );
            return status;
        }
        wait->ready = TRUE;
    }

    TRACE( "Waiting on output %lx.\n", output );
    target = &wait->target;
    if (use_drm) return wait_for_drm_vblank( target->connector, target->edid, target->edid_len, mode, serial );
#ifdef SONAME_LIBXCB_PRESENT
    if (wait_for_msc( wait )) return STATUS_SUCCESS;
    /* Discard outstanding requests and their completions on a stalled clock. */
    if (!pthread_setspecific( present_key, NULL )) destroy_wait( wait );
#endif
    return STATUS_DEVICE_NOT_READY;
}

#endif
