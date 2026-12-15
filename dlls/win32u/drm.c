/*
 * Wait for vertical blank on a DRM output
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

#if defined(SONAME_LIBDRM) && defined(__linux__)
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#ifdef MAJOR_IN_SYSMACROS
# include <sys/sysmacros.h>
#endif
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#endif

#include "ntstatus.h"
#include "win32u_private.h"

#if defined(SONAME_LIBDRM) && defined(__linux__)

WINE_DEFAULT_DEBUG_CHANNEL(vblank);

#define DRM_FUNCS \
    X(drmCrtcQueueSequence) \
    X(drmIsMaster) \
    X(drmModeFreeResources) \
    X(drmModeGetConnectorTypeName) \
    X(drmModeGetResources)

#define X(f) static typeof(f) *p##f;
DRM_FUNCS
#undef X

struct drm_output
{
    uint32_t connector, type, index, encoder, crtc;
    uint32_t edid_prop, edid_blob;
    struct drm_mode_modeinfo mode;
};

/* Each waiter owns its event queue, with at most one request outstanding. */
struct drm_wait
{
    UINT64 serial;
    uint64_t cookie;
    struct drm_output output;
    int fd;
    DWORD failed_at;
    NTSTATUS probe_status;
    char name[32];
    unsigned int edid_len;
    unsigned char edid[];
};

static pthread_key_t wait_key;
static BOOL drm_available;

static void destroy_wait( void *arg )
{
    struct drm_wait *wait = arg;
    if (wait->fd != -1) close( wait->fd );
    free( wait );
}

static void init_drm(void)
{
    void *handle;

    if (!(handle = dlopen( SONAME_LIBDRM, RTLD_NOW ))) return;
#define X(f) if (!(p##f = dlsym( handle, #f ))) goto failed;
    DRM_FUNCS
#undef X
    if (pthread_key_create( &wait_key, destroy_wait )) goto failed;
    drm_available = TRUE;
    return;

failed:
    dlclose( handle );
}

/* Query just the current routing, EDID blob id and timings, without probing
 * the sink (count_modes must be nonzero) or allocating the full mode list. */
static BOOL get_output( int fd, uint32_t id, uint32_t edid_prop, struct drm_output *output )
{
    struct drm_mode_get_encoder encoder = {0};
    struct drm_mode_crtc crtc = {0};
    struct drm_mode_modeinfo mode;
    uint64_t values[64];
    uint32_t props[64], i;
    struct drm_mode_get_connector connector =
    {
        .connector_id = id, .count_modes = 1, .modes_ptr = (uintptr_t)&mode,
        .count_props = ARRAY_SIZE(props), .props_ptr = (uintptr_t)props, .prop_values_ptr = (uintptr_t)values,
    };

    if (ioctl( fd, DRM_IOCTL_MODE_GETCONNECTOR, &connector ) || connector.count_props > ARRAY_SIZE(props))
        return FALSE;
    if (connector.connection != DRM_MODE_CONNECTED || !connector.encoder_id ||
        connector.connector_type == DRM_MODE_CONNECTOR_VIRTUAL || connector.connector_type == DRM_MODE_CONNECTOR_WRITEBACK)
        return TRUE;
    encoder.encoder_id = connector.encoder_id;
    if (ioctl( fd, DRM_IOCTL_MODE_GETENCODER, &encoder )) return FALSE;
    if (!(crtc.crtc_id = encoder.crtc_id)) return TRUE;
    if (ioctl( fd, DRM_IOCTL_MODE_GETCRTC, &crtc )) return FALSE;
    if (!crtc.mode_valid) return TRUE;

    output->connector = id;
    output->type = connector.connector_type;
    output->index = connector.connector_type_id;
    output->encoder = connector.encoder_id;
    output->crtc = crtc.crtc_id;
    output->mode = crtc.mode;
    for (i = 0; i < connector.count_props; i++)
    {
        if (!edid_prop)
        {
            struct drm_mode_get_property prop = {.prop_id = props[i]};
            if (ioctl( fd, DRM_IOCTL_MODE_GETPROPERTY, &prop )) return FALSE;
            if (strcmp( prop.name, "EDID" )) continue;
        }
        else if (props[i] != edid_prop) continue;
        output->edid_prop = props[i];
        output->edid_blob = values[i];
        break;
    }
    return TRUE;
}

static BOOL matches_mode( const struct drm_output *output, const DEVMODEW *mode )
{
    BOOL rotated = mode->dmDisplayOrientation == DMDO_90 || mode->dmDisplayOrientation == DMDO_270;

    return output->mode.hdisplay == (rotated ? mode->dmPelsHeight : mode->dmPelsWidth) &&
           output->mode.vdisplay == (rotated ? mode->dmPelsWidth : mode->dmPelsHeight) &&
           (mode->dmDisplayFrequency <= 1 || output->mode.vrefresh == mode->dmDisplayFrequency);
}

static BOOL matches_name( const char *name, const char *connector )
{
    if (!strcmp( name, connector )) return TRUE;
    /* Mutter calls HDMI-A-n outputs HDMI-n. */
    return !strncmp( name, "HDMI-A-", 7 ) && !strncmp( connector, "HDMI-", 5 ) &&
           !strcmp( name + 7, connector + 5 );
}

/* Both discovery paths use the cache buffer for readback. A successful wait
 * re-reads the selected output's EDID; on failure we restore the caller's key. */
static int match_edid( struct drm_wait *wait, int fd, uint32_t id, const unsigned char *edid )
{
    struct drm_mode_get_blob blob = {.blob_id = id, .length = wait->edid_len, .data = (uintptr_t)wait->edid};

    if (!id) return 0;
    if (ioctl( fd, DRM_IOCTL_MODE_GETPROPBLOB, &blob )) return -1;
    return blob.length == wait->edid_len && !memcmp( wait->edid, edid, wait->edid_len );
}

static BOOL check_connector( struct drm_wait *wait, int fd, uint32_t id, const DEVMODEW *mode,
                             const unsigned char *edid )
{
    struct drm_crtc_get_sequence seq = {0};
    struct drm_output output = {0};

    if (!get_output( fd, id, 0, &output )) return FALSE;
    if (!output.crtc) return TRUE;
    if (wait->edid_len)
    {
        int match = match_edid( wait, fd, output.edid_blob, edid );
        if (match <= 0) return !match;
    }
    else
    {
        const char *type = pdrmModeGetConnectorTypeName( output.type );
        char name[sizeof(wait->name)];

        if (!type || output.type == DRM_MODE_CONNECTOR_Unknown || !matches_mode( &output, mode )) return TRUE;
        snprintf( name, sizeof(name), "%s-%u", type, output.index );
        if (!matches_name( name, wait->name )) return TRUE;
    }

    /* A CRTC can have a valid mode even while it is powered off. */
    seq.crtc_id = output.crtc;
    if (ioctl( fd, DRM_IOCTL_CRTC_GET_SEQUENCE, &seq )) return FALSE;
    if (!seq.active)
    {
        wait->probe_status = STATUS_DEVICE_NOT_READY;
        return TRUE;
    }

    /* Neither EDIDs nor connector names are necessarily unique across GPUs. */
    if (wait->fd != -1) return FALSE;
    wait->fd = fd;
    wait->output = output;
    return TRUE;
}

static ssize_t read_connector_attr( int dir, const char *connector, const char *attr, void *buf, size_t size )
{
    char path[NAME_MAX + sizeof("/status")];
    ssize_t len;
    int fd;

    snprintf( path, sizeof(path), "%s/%s", connector, attr );
    if ((fd = openat( dir, path, O_RDONLY | O_CLOEXEC )) == -1) return -1;
    len = read( fd, buf, size );
    close( fd );
    return len;
}

/* A primary node may belong to another seat. Only skip it if sysfs rules
 * out every connector; never use sysfs to select a CRTC. */
static BOOL exclude_card( struct drm_wait *wait, unsigned int index, const unsigned char *edid )
{
    BOOL found = FALSE, ret = FALSE;
    char path[64], status[16];
    struct dirent *entry;
    const char *card;
    size_t len;
    ssize_t size;
    DIR *dir;

    snprintf( path, sizeof(path), "/sys/class/drm/card%u", index );
    card = strrchr( path, '/' ) + 1;
    len = strlen( card );
    if (!(dir = opendir( path ))) return FALSE;
    for (;;)
    {
        errno = 0;
        if (!(entry = readdir( dir )))
        {
            ret = found && !errno;
            break;
        }
        if (strncmp( entry->d_name, card, len ) || entry->d_name[len] != '-') continue;
        found = TRUE;
        if (!wait->edid_len && !matches_name( entry->d_name + len + 1, wait->name )) continue;

        size = read_connector_attr( dirfd( dir ), entry->d_name, "status", status, sizeof(status) );
        if (size == 13 && !memcmp( status, "disconnected\n", 13 )) continue;
        if (!wait->edid_len || size != 10 || memcmp( status, "connected\n", 10 )) break;
        size = read_connector_attr( dirfd( dir ), entry->d_name, "edid", wait->edid, wait->edid_len );
        /* The other display may have fewer extension blocks. A difference
         * in the blocks we could read is enough to rule it out. */
        if (size <= 0 || size % 128 || !memcmp( wait->edid, edid, size )) break;
    }
    closedir( dir );
    return ret;
}

static BOOL find_output( struct drm_wait *wait, const DEVMODEW *mode, const unsigned char *edid )
{
    struct dirent *entry;
    drmModeResPtr res;
    struct stat st;
    BOOL ok = TRUE;
    DIR *dir;
    int i, fd;

    /* drmGetDevices2() silently skips nodes if it can't read their bus
     * information from sysfs. We must account for every visible primary. */
    if (!(dir = opendir( DRM_DIR_NAME ))) return FALSE;
    while (ok)
    {
        errno = 0;
        if (!(entry = readdir( dir )))
        {
            ok = !errno;
            break;
        }
        if (strncmp( entry->d_name, "card", 4 ) || !entry->d_name[4] ||
            entry->d_name[4 + strspn( entry->d_name + 4, "0123456789" )]) continue;
        if (fstatat( dirfd( dir ), entry->d_name, &st, 0 ))
        {
            ok = FALSE;
            break;
        }
        if (!S_ISCHR( st.st_mode ) || major( st.st_rdev ) != 226 /* DRM_MAJOR */) continue;
        fd = openat( dirfd( dir ), entry->d_name, O_RDONLY | O_CLOEXEC | O_NONBLOCK );
        if (fd == -1)
        {
            ok = (errno == EACCES || errno == EPERM) && exclude_card( wait, minor( st.st_rdev ), edid );
            continue;
        }
        /* Opening an unowned card can grant master. Never keep such an fd. */
        if (!pdrmIsMaster( fd ))
        {
            if ((res = pdrmModeGetResources( fd )))
            {
                for (i = 0; ok && i < res->count_connectors; i++)
                    ok = check_connector( wait, fd, res->connectors[i], mode, edid );
                pdrmModeFreeResources( res );
            }
            else ok = errno == EOPNOTSUPP;
        }
        if (wait->fd != fd) close( fd );
    }
    closedir( dir );
    return ok && wait->fd != -1;
}

static BOOL wait_for_sequence( struct drm_wait *wait, const unsigned char *edid )
{
    struct drm_crtc_get_sequence seq = {.crtc_id = wait->output.crtc};
    struct pollfd fd = {.fd = wait->fd, .events = POLLIN};
    struct drm_event_crtc_sequence event;
    struct drm_output output = {0};
    DWORD start = NtGetTickCount(), elapsed;
    uint64_t target;
    int ret;

    /* Unlike drmCrtcGetSequence(), the ioctl also reports the active bit. */
    if (ioctl( fd.fd, DRM_IOCTL_CRTC_GET_SEQUENCE, &seq ) || !seq.active) return FALSE;
    if (pdrmCrtcQueueSequence( fd.fd, seq.crtc_id, DRM_CRTC_SEQUENCE_RELATIVE | DRM_CRTC_SEQUENCE_NEXT_ON_MISS,
                               1, &target, ++wait->cookie ))
    {
        if (errno == ENOTTY || errno == EOPNOTSUPP || errno == ENOSYS) wait->probe_status = STATUS_DEVICE_NOT_READY;
        return FALSE;
    }
    if (target <= seq.sequence) return FALSE;

    while ((elapsed = NtGetTickCount() - start) < 500)
    {
        ret = poll( &fd, 1, 500 - elapsed );
        if (ret < 0 && errno == EINTR) continue;
        if (ret <= 0 || fd.revents != POLLIN) break;
        ret = read( fd.fd, &event, sizeof(event) );
        if (ret < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (ret <= 0) break;
        if (ret != sizeof(event) || event.base.type != DRM_EVENT_CRTC_SEQUENCE ||
            event.base.length != sizeof(event) || event.user_data != wait->cookie) continue;
        if (event.sequence < target || event.time_ns <= seq.sequence_ns) break;

        /* Disabling a CRTC can flush pending events. Check that it is still
         * scanning out the same mode to the same connector before accepting. */
        if (ioctl( fd.fd, DRM_IOCTL_CRTC_GET_SEQUENCE, &seq ) || !seq.active || seq.sequence < event.sequence ||
            !get_output( fd.fd, wait->output.connector, wait->output.edid_prop, &output ) ||
            memcmp( &output, &wait->output, sizeof(output) )) break;
        /* Blob IDs can be recycled across a disconnect and reconnect. */
        if (wait->edid_len && match_edid( wait, fd.fd, output.edid_blob, edid ) != 1) break;
        TRACE( "CRTC %u reached sequence %s.\n", seq.crtc_id, wine_dbgstr_longlong(event.sequence) );
        return TRUE;
    }
    return FALSE;
}

NTSTATUS wait_for_drm_vblank( const char *connector, const unsigned char *edid, unsigned int edid_len,
                              const DEVMODEW *mode, UINT64 serial )
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    struct drm_wait *wait;

    /* A compositor may scale or rename the output. Never fall back to a
     * weaker name/geometry match when the caller supplied an EDID. */
    if (edid_len)
    {
        if (!edid || edid_len > 256 * 128 || edid_len % 128) return STATUS_NOT_SUPPORTED;
        connector = "";
    }
    else if (!connector || !*connector || strlen( connector ) >= sizeof(wait->name)) return STATUS_NOT_SUPPORTED;

    pthread_once( &once, init_drm );
    if (!drm_available) return STATUS_NOT_SUPPORTED;
    wait = pthread_getspecific( wait_key );
    if (!wait || wait->serial != serial || strcmp( wait->name, connector ) || wait->edid_len != edid_len ||
        (edid_len && memcmp( wait->edid, edid, edid_len )))
    {
        struct drm_wait *new_wait;

        if (!(new_wait = calloc( 1, sizeof(*wait) + edid_len ))) return STATUS_DEVICE_NOT_READY;
        new_wait->fd = -1;
        if (pthread_setspecific( wait_key, new_wait ))
        {
            free( new_wait );
            return STATUS_DEVICE_NOT_READY;
        }
        if (wait) destroy_wait( wait );
        wait = new_wait;
        wait->serial = serial;
        strcpy( wait->name, connector );
        wait->edid_len = edid_len;
    }
    else if (wait->probe_status && NtGetTickCount() - wait->failed_at < 1000) return wait->probe_status;

    if (wait->fd == -1)
    {
        wait->probe_status = STATUS_NOT_SUPPORTED;
        if (!find_output( wait, mode, edid )) goto failed;
        wait->probe_status = STATUS_SUCCESS;
    }
    else if (!edid_len && !matches_mode( &wait->output, mode )) goto failed;
    if (wait_for_sequence( wait, edid )) return STATUS_SUCCESS;

failed:
    if (edid_len) memcpy( wait->edid, edid, edid_len );
    if (wait->fd != -1) close( wait->fd );
    wait->fd = -1;
    /* Throttle failed probes, not a timeout or reset of a working queue. */
    if (wait->probe_status) wait->failed_at = NtGetTickCount();
    return wait->probe_status ? wait->probe_status : STATUS_DEVICE_NOT_READY;
}

#else

NTSTATUS wait_for_drm_vblank( const char *connector, const unsigned char *edid, unsigned int edid_len,
                              const DEVMODEW *mode, UINT64 serial )
{
    return STATUS_NOT_SUPPORTED;
}

#endif
