/*
 * In-process synchronization primitives
 *
 * Copyright (C) 2021-2022 Elizabeth Figura for CodeWeavers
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

#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "winternl.h"

#include "file.h"
#include "handle.h"
#include "process.h"
#include "request.h"
#include "thread.h"
#ifdef __linux__
# include <sys/ioctl.h>
# include "wine/ntsync.h"
#endif

int ntsync_device = -1;

#ifdef __linux__
static int do_probe_ioctl( int fd, unsigned long request, void *arg, const char *name )
{
    int ret;

    do ret = ioctl( fd, request, arg );
    while (ret < 0 && errno == EINTR);
    if (ret < 0)
    {
        int error = errno;
        fprintf( stderr, "ntsync: %s failed: %s (errno %d), falling back.\n", name, strerror( error ), error );
    }
    return ret;
}
#define probe_ioctl(fd,request,arg) do_probe_ioctl( fd, request, arg, #request )

/* Probe only private objects, before publishing the device to any client.
 * Both waits use an expired absolute deadline and must succeed immediately. */
static int probe_ntsync( int fd )
{
    struct ntsync_event_args event = { .manual = 1 };
    struct ntsync_mutex_args mutex = { .owner = 1, .count = 1 };
    struct ntsync_sem_args sem = { .max = 1 };
    int objs[3] = { -1, -1, -1 };
    struct ntsync_wait_args wait = { .objs = (uintptr_t)objs, .count = 1, .owner = 1, .index = ~0u };
    unsigned int prev, release = 1, owner = 1;
    int success = 0;
    unsigned int i;

    if ((objs[0] = probe_ioctl( fd, NTSYNC_IOC_CREATE_EVENT, &event )) < 0) goto done;
    if ((objs[1] = probe_ioctl( fd, NTSYNC_IOC_CREATE_MUTEX, &mutex )) < 0) goto done;
    if ((objs[2] = probe_ioctl( fd, NTSYNC_IOC_CREATE_SEM, &sem )) < 0) goto done;

    if (probe_ioctl( objs[0], NTSYNC_IOC_EVENT_SET, &prev ) < 0) goto done;
    if (probe_ioctl( fd, NTSYNC_IOC_WAIT_ANY, &wait ) < 0) goto done;
    if (probe_ioctl( objs[0], NTSYNC_IOC_EVENT_READ, &event ) < 0) goto done;
    if (wait.index || !event.manual || !event.signaled)
    {
        fprintf( stderr, "ntsync: invalid WAIT_ANY result (index %u, manual %u, signaled %u), falling back.\n",
                 wait.index, event.manual, event.signaled );
        goto done;
    }

    if (probe_ioctl( objs[1], NTSYNC_IOC_MUTEX_UNLOCK, &mutex ) < 0) goto done;
    if (probe_ioctl( objs[2], NTSYNC_IOC_SEM_RELEASE, &release ) < 0) goto done;
    mutex.owner = mutex.count = 0;
    sem.count = 1;
    wait.count = ARRAY_SIZE(objs);
    if (probe_ioctl( fd, NTSYNC_IOC_WAIT_ALL, &wait ) < 0) goto done;
    if (probe_ioctl( objs[1], NTSYNC_IOC_MUTEX_READ, &mutex ) < 0) goto done;
    if (probe_ioctl( objs[2], NTSYNC_IOC_SEM_READ, &sem ) < 0) goto done;
    if (mutex.owner != owner || mutex.count != 1 || sem.count || sem.max != 1)
    {
        fprintf( stderr, "ntsync: invalid WAIT_ALL result (owner %u, count %u, semaphore %u/%u), falling back.\n",
                 mutex.owner, mutex.count, sem.count, sem.max );
        goto done;
    }

    if (probe_ioctl( objs[1], NTSYNC_IOC_MUTEX_KILL, &owner ) < 0) goto done;
    if (probe_ioctl( objs[0], NTSYNC_IOC_EVENT_RESET, &prev ) < 0) goto done;
    if (probe_ioctl( objs[0], NTSYNC_IOC_EVENT_PULSE, &prev ) < 0) goto done;
    success = 1;

done:
    for (i = 0; i < ARRAY_SIZE(objs); ++i)
        if (objs[i] >= 0) close( objs[i] );
    return success;
}
#undef probe_ioctl
#endif

void ntsync_init(void)
{
#ifdef __linux__
    const char *disable = getenv( "PROTON_NO_NTSYNC" );
    int fd;

    if (disable && atoi( disable ))
    {
        fprintf( stderr, "ntsync: disabled by PROTON_NO_NTSYNC.\n" );
        return;
    }
    if ((fd = open( "/dev/ntsync", O_RDONLY | O_CLOEXEC )) < 0)
    {
        int error = errno;
        fprintf( stderr, "ntsync: cannot open /dev/ntsync: %s (errno %d), falling back.\n", strerror( error ), error );
        return;
    }
    if (!probe_ntsync( fd ))
    {
        close( fd );
        return;
    }
    ntsync_device = fd;
    fprintf( stderr, "ntsync: up and running. Temporary handle cache fix active.\n" );
#endif
}

int create_inproc_mutex( struct inproc_sync *sync, thread_id_t owner )
{
#ifdef __linux__
    struct ntsync_mutex_args args = { .owner = owner, .count = !!owner };

    if ((sync->fd = ioctl( ntsync_device, NTSYNC_IOC_CREATE_MUTEX, &args )) < 0)
    {
        file_set_error();
        return 0;
    }
    sync->type = INPROC_SYNC_MUTEX;
    return 1;
#else
    return 0;
#endif
}

int create_inproc_semaphore( struct inproc_sync *sync, unsigned int initial, unsigned int max )
{
#ifdef __linux__
    struct ntsync_sem_args args = { .count = initial, .max = max };

    if ((sync->fd = ioctl( ntsync_device, NTSYNC_IOC_CREATE_SEM, &args )) < 0)
    {
        file_set_error();
        return 0;
    }
    sync->type = INPROC_SYNC_SEMAPHORE;
    return 1;
#else
    return 0;
#endif
}

void abandon_inproc_mutex( struct inproc_sync *sync, thread_id_t owner )
{
#ifdef __linux__
    if (ioctl( sync->fd, NTSYNC_IOC_MUTEX_KILL, &owner ) < 0 && errno != EPERM)
        perror( "ntsync: abandon mutex" );
#endif
}

void set_inproc_event( struct inproc_sync *sync, int state )
{
#ifdef __linux__
    unsigned int prev;

    if (sync->type == INPROC_SYNC_MUTEX || sync->type == INPROC_SYNC_SEMAPHORE) return;
    if (sync->fd < 0) sync->signaled = !!state;
    else if (ioctl( sync->fd, state ? NTSYNC_IOC_EVENT_SET : NTSYNC_IOC_EVENT_RESET, &prev ) < 0)
        perror( "ntsync: update event" );
#endif
}

int inproc_event_signaled( struct inproc_sync *sync )
{
#ifdef __linux__
    struct ntsync_event_args args;

    if (sync->fd >= 0)
    {
        if (!ioctl( sync->fd, NTSYNC_IOC_EVENT_READ, &args )) return args.signaled;
        file_set_error();
    }
#endif
    return sync->signaled;
}

int get_inproc_sync_fd( struct inproc_sync *sync )
{
#ifdef __linux__
    if (sync->fd < 0)
    {
        struct ntsync_event_args args = { .manual = sync->manual, .signaled = sync->signaled };
        if ((sync->fd = ioctl( ntsync_device, NTSYNC_IOC_CREATE_EVENT, &args )) < 0)
            file_set_error();
    }
#endif
    return sync->fd;
}

/* Diagnostic only. Remember a bounded sample of uncached, temporary handles.
 * A later event, mutex or semaphore at that number must be a different object. */
static void trace_temporary_handle( struct object *obj, obj_handle_t handle, unsigned int type )
{
    static struct { process_id_t pid; obj_handle_t handle; } recent[64];
    static unsigned int seen, reused;
    process_id_t pid = get_process_id( current->process );
    unsigned int slot = ((handle >> 2) ^ (pid >> 2)) % ARRAY_SIZE(recent);

    if (reused >= 16) return;
    if (obj->inproc_sync.type == INPROC_SYNC_DELEGATED)
    {
        recent[slot].pid = pid;
        recent[slot].handle = handle;
        if (seen < 8)
        {
            ++seen;
            fprintf( stderr, "ntsync: temporary wait pid=%04x tid=%04x handle=%04x (uncached)\n",
                     pid, current->id, handle );
        }
    }
    else if (recent[slot].pid == pid && recent[slot].handle == handle)
    {
        recent[slot].handle = 0;
        if (type != INPROC_SYNC_EVENT && type != INPROC_SYNC_MUTEX && type != INPROC_SYNC_SEMAPHORE) return;
        ++reused;
        fprintf( stderr, "ntsync: temporary handle reused pid=%04x tid=%04x handle=%04x as %s\n",
                 pid, current->id, handle, type == INPROC_SYNC_EVENT ? "event" :
                 type == INPROC_SYNC_MUTEX ? "mutex" : "semaphore" );
    }
}

DECL_HANDLER(get_inproc_sync_fd)
{
    struct object *obj;
    int fd = -1;

    if (!do_ntsync())
    {
        set_error( STATUS_NOT_IMPLEMENTED );
        return;
    }
    if (!(obj = get_handle_obj( current->process, req->handle, 0, NULL ))) return;

    reply->access = get_handle_access( current->process, req->handle );
    reply->type = obj->inproc_sync.type;
    if (obj->ops->get_inproc_sync_fd)
    {
        /* Console aliases and file handles can change their wait target. */
        reply->type = INPROC_SYNC_DELEGATED;
        fd = obj->ops->get_inproc_sync_fd( obj );
    }
    else if (reply->type != INPROC_SYNC_UNKNOWN)
        fd = get_inproc_sync_fd( &obj->inproc_sync );
    else if (!obj->ops->signaled) set_error( STATUS_OBJECT_TYPE_MISMATCH );
    else set_error( STATUS_NOT_IMPLEMENTED );

    if (fd >= 0)
    {
        if (!send_client_fd( current->process, fd, req->handle ))
            trace_temporary_handle( obj, req->handle, reply->type );
    }
    else if (!get_error()) set_error( STATUS_INVALID_HANDLE );
    release_object( obj );
}

DECL_HANDLER(get_inproc_alert_fd)
{
    int fd;

    if (!do_ntsync()) set_error( STATUS_NOT_IMPLEMENTED );
    else if ((fd = get_inproc_sync_fd( &current->alert_sync )) >= 0)
        send_client_fd( current->process, fd, current->id );
}
