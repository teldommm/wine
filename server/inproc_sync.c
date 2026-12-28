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
#include <unistd.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "winternl.h"

#include "file.h"
#include "handle.h"
#include "request.h"
#include "thread.h"
#ifdef __linux__
# include <sys/ioctl.h>
# include "wine/ntsync.h"
#endif

int ntsync_device = -1;

void ntsync_init(void)
{
#ifdef __linux__
    const char *disable = getenv( "PROTON_NO_NTSYNC" );
    struct ntsync_event_args event = { .manual = 1, .signaled = 1 };
    struct ntsync_wait_args wait = { .count = 1, .owner = 1 };
    int fd, probe, ret;

    if (disable && atoi( disable )) return;
    if ((fd = open( "/dev/ntsync", O_RDONLY | O_CLOEXEC )) < 0) return;

    /* Some Android kernels expose a partial ABI or restrict ioctls. */
    if ((probe = ioctl( fd, NTSYNC_IOC_CREATE_EVENT, &event )) >= 0)
    {
        wait.objs = (uintptr_t)&probe;
        do ret = ioctl( fd, NTSYNC_IOC_WAIT_ANY, &wait );
        while (ret < 0 && errno == EINTR);
        close( probe );
        if (!ret)
        {
            ntsync_device = fd;
            fprintf( stderr, "ntsync: up and running.\n" );
            return;
        }
    }
    close( fd );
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

    if (fd >= 0) send_client_fd( current->process, fd, req->handle );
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
