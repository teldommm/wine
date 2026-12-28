/*
 * Process synchronisation
 *
 * Copyright 1996, 1997, 1998 Marcus Meissner
 * Copyright 1997, 1999 Alexandre Julliard
 * Copyright 1999, 2000 Juergen Schmied
 * Copyright 2003 Eric Pouech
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

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winternl.h"
#include "wine/server.h"
#include "wine/debug.h"

#include "unix_private.h"
#ifdef __linux__
# include <sys/ioctl.h>
# include "wine/ntsync.h"
#endif

WINE_DEFAULT_DEBUG_CHANNEL(ntsync);

int ntsync_device = -1;

#ifdef __linux__
static NTSTATUS linux_release_semaphore_obj( int obj, ULONG count, ULONG *prev_count )
{
    if (ioctl( obj, NTSYNC_IOC_SEM_RELEASE, &count ) < 0)
    {
        if (errno == EOVERFLOW) return STATUS_SEMAPHORE_LIMIT_EXCEEDED;
        return errno_to_status( errno );
    }
    if (prev_count) *prev_count = count;
    return STATUS_SUCCESS;
}

static NTSTATUS linux_query_semaphore_obj( int obj, SEMAPHORE_BASIC_INFORMATION *info )
{
    struct ntsync_sem_args args = {0};
    if (ioctl( obj, NTSYNC_IOC_SEM_READ, &args ) < 0) return errno_to_status( errno );
    info->CurrentCount = args.count;
    info->MaximumCount = args.max;
    return STATUS_SUCCESS;
}

static NTSTATUS linux_set_event_obj( int obj, LONG *prev_state )
{
    __u32 prev;
    if (ioctl( obj, NTSYNC_IOC_EVENT_SET, &prev ) < 0) return errno_to_status( errno );
    if (prev_state) *prev_state = prev;
    return STATUS_SUCCESS;
}

static NTSTATUS linux_reset_event_obj( int obj, LONG *prev_state )
{
    __u32 prev;
    if (ioctl( obj, NTSYNC_IOC_EVENT_RESET, &prev ) < 0) return errno_to_status( errno );
    if (prev_state) *prev_state = prev;
    return STATUS_SUCCESS;
}

static NTSTATUS linux_pulse_event_obj( int obj, LONG *prev_state )
{
    __u32 prev;
    if (ioctl( obj, NTSYNC_IOC_EVENT_PULSE, &prev ) < 0) return errno_to_status( errno );
    if (prev_state) *prev_state = prev;
    return STATUS_SUCCESS;
}

static NTSTATUS linux_query_event_obj( int obj, EVENT_BASIC_INFORMATION *info )
{
    struct ntsync_event_args args = {0};
    if (ioctl( obj, NTSYNC_IOC_EVENT_READ, &args ) < 0) return errno_to_status( errno );
    info->EventType = args.manual ? NotificationEvent : SynchronizationEvent;
    info->EventState = args.signaled;
    return STATUS_SUCCESS;
}

static NTSTATUS linux_release_mutex_obj( int obj, LONG *prev_count )
{
    struct ntsync_mutex_args args = {.owner = GetCurrentThreadId()};
    if (ioctl( obj, NTSYNC_IOC_MUTEX_UNLOCK, &args ) < 0)
    {
        if (errno == EOVERFLOW) return STATUS_MUTANT_LIMIT_EXCEEDED;
        if (errno == EPERM) return STATUS_MUTANT_NOT_OWNED;
        return errno_to_status( errno );
    }
    if (prev_count) *prev_count = 1 - args.count;
    return STATUS_SUCCESS;
}

static NTSTATUS linux_query_mutex_obj( int obj, MUTANT_BASIC_INFORMATION *info )
{
    struct ntsync_mutex_args args = {0};
    if (ioctl( obj, NTSYNC_IOC_MUTEX_READ, &args ) < 0)
    {
        if (errno == EOWNERDEAD)
        {
            info->AbandonedState = TRUE;
            info->OwnedByCaller = FALSE;
            info->CurrentCount = 1;
            return STATUS_SUCCESS;
        }
        return errno_to_status( errno );
    }
    info->AbandonedState = FALSE;
    info->OwnedByCaller = (args.owner == GetCurrentThreadId());
    info->CurrentCount = 1 - args.count;
    return STATUS_SUCCESS;
}

static NTSTATUS linux_wait_objs( int device, DWORD count, const int *objs, WAIT_TYPE type,
                                 int alert_fd, const LARGE_INTEGER *timeout )
{
    struct ntsync_wait_args args = {0};
    unsigned long request;
    struct timespec now;
    int ret;

    if (!timeout || timeout->QuadPart == TIMEOUT_INFINITE)
    {
        args.timeout = ~(__u64)0;
    }
    else if (timeout->QuadPart <= 0)
    {
        ULONGLONG ticks = 0 - (ULONGLONG)timeout->QuadPart;
        clock_gettime( CLOCK_MONOTONIC, &now );
        args.timeout = (ULONGLONG)now.tv_sec * 1000000000 + now.tv_nsec;
        if (ticks > (INT64_MAX - args.timeout) / 100) args.timeout = INT64_MAX;
        else args.timeout += ticks * 100;
    }
    else
    {
        ULONGLONG epoch = SECS_1601_TO_1970 * TICKSPERSEC;
        ULONGLONG ticks = timeout->QuadPart > epoch ? timeout->QuadPart - epoch : 0;
        args.timeout = ticks > INT64_MAX / 100 ? INT64_MAX : ticks * 100;
        args.flags |= NTSYNC_WAIT_REALTIME;
    }

    args.objs = (uintptr_t)objs;
    args.count = count;
    args.owner = GetCurrentThreadId();
    args.index = ~0u;
    args.alert = alert_fd;

    if (type != WaitAll || count == 1) request = NTSYNC_IOC_WAIT_ANY;
    else request = NTSYNC_IOC_WAIT_ALL;

    for (;;)
    {
        static const LARGE_INTEGER zero;

        if (ioctl( device, request, &args ) < 0)
        {
            if (errno == EINTR) continue;
            break;
        }
        if (!alert_fd || args.index != count) return type != WaitAll ? args.index : 0;

        /* An APC can be cancelled after the alert. Keep the original deadline. */
        ret = server_wait( NULL, 0, SELECT_INTERRUPTIBLE | SELECT_ALERTABLE, &zero );
        if (ret != STATUS_TIMEOUT) return ret;
    }
    if (errno == EOWNERDEAD) return STATUS_ABANDONED + (type != WaitAll ? args.index : 0);
    if (errno == ETIMEDOUT) return STATUS_TIMEOUT;
    if (errno == EINVAL && type == WaitAll) return STATUS_INVALID_PARAMETER;
    return errno_to_status( errno );
}
#else /* __linux__ */

static NTSTATUS linux_release_semaphore_obj( int obj, ULONG count, ULONG *prev_count )
{
    return STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS linux_query_semaphore_obj( int obj, SEMAPHORE_BASIC_INFORMATION *info )
{
    return STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS linux_set_event_obj( int obj, LONG *prev_state )
{
    return STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS linux_reset_event_obj( int obj, LONG *prev_state )
{
    return STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS linux_pulse_event_obj( int obj, LONG *prev_state )
{
    return STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS linux_query_event_obj( int obj, EVENT_BASIC_INFORMATION *info )
{
    return STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS linux_release_mutex_obj( int obj, LONG *prev_count )
{
    return STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS linux_query_mutex_obj( int obj, MUTANT_BASIC_INFORMATION *info )
{
    return STATUS_NOT_IMPLEMENTED;
}

static NTSTATUS linux_wait_objs( int device, DWORD count, const int *objs, WAIT_TYPE type,
                                 int alert_fd, const LARGE_INTEGER *timeout )
{
    return STATUS_NOT_IMPLEMENTED;
}

#endif /* __linux__ */


/* Each cached fd has one reference for the handle and one per active operation.
 * Close drops only the handle reference. A new object reusing that handle
 * stays uncached until all waiters on the original fd have returned. */
struct inproc_sync
{
    LONG           refcount;  /* reference count of the sync object */
    int            fd;        /* unix file descriptor */
    unsigned int   access;    /* handle access rights */
    unsigned short type;      /* enum inproc_sync_type as short to save space */
    unsigned short closed;    /* fd has been closed but sync is still referenced */
};

#define INPROC_SYNC_CACHE_BLOCK_SIZE  (65536 / sizeof(struct inproc_sync))
#define INPROC_SYNC_CACHE_ENTRIES     128

static struct inproc_sync *inproc_sync_cache[INPROC_SYNC_CACHE_ENTRIES];
static struct inproc_sync inproc_sync_cache_initial_block[INPROC_SYNC_CACHE_BLOCK_SIZE];

static inline unsigned int inproc_sync_handle_to_index( HANDLE handle, unsigned int *entry )
{
    unsigned int idx = (wine_server_obj_handle(handle) >> 2) - 1;
    *entry = idx / INPROC_SYNC_CACHE_BLOCK_SIZE;
    return idx % INPROC_SYNC_CACHE_BLOCK_SIZE;
}

static BOOL is_pseudo_handle( HANDLE handle )
{
    return ((ULONG)(ULONG_PTR)handle >= 0xfffffffa);
}

static struct inproc_sync *cache_inproc_sync( HANDLE handle, struct inproc_sync *sync )
{
    unsigned int entry, idx = inproc_sync_handle_to_index( handle, &entry );
    struct inproc_sync *cache;
    int refcount;

    /* don't cache pseudo-handles; waiting on them is pointless anyway */
    if (is_pseudo_handle( handle ) || sync->type == INPROC_SYNC_DELEGATED) return sync;

    if (entry >= INPROC_SYNC_CACHE_ENTRIES)
    {
        FIXME( "too many allocated handles, not caching %p\n", handle );
        return sync;
    }

    if (!inproc_sync_cache[entry])  /* do we need to allocate a new block of entries? */
    {
        if (!entry) __atomic_store_n( &inproc_sync_cache[0], inproc_sync_cache_initial_block, __ATOMIC_RELEASE );
        else
        {
            static const size_t size = INPROC_SYNC_CACHE_BLOCK_SIZE * sizeof(struct inproc_sync);
            void *ptr = anon_mmap_alloc( size, PROT_READ | PROT_WRITE );
            if (ptr == MAP_FAILED) return sync;
            __atomic_store_n( &inproc_sync_cache[entry], ptr, __ATOMIC_RELEASE );
        }
    }

    cache = &inproc_sync_cache[entry][idx];

    if (InterlockedCompareExchange( &cache->refcount, 0, 0 ))
    {
        /* The handle is currently being used for another object (i.e. it was
         * closed and then reused, but some thread is waiting on the old handle
         * or otherwise simultaneously using the old object). We can't cache
         * this object until the old one is completely destroyed. */
        return sync;
    }

    cache->fd = sync->fd;
    cache->access = sync->access;
    cache->type = sync->type;
    cache->closed = sync->closed;
    /* Make sure we set the other members before the refcount; this store needs
     * release semantics [paired with the load in get_cached_inproc_sync()].
     * Set the refcount to 2 (one for the handle, one for the caller). */
    refcount = InterlockedExchange( &cache->refcount, 2 );
    assert( !refcount );

    assert( sync->refcount == 1 );
    memset( sync, 0, sizeof(*sync) );

    return cache;
}

/* returns the previous value */
static inline LONG interlocked_inc_if_nonzero( LONG *dest )
{
    LONG val, tmp;
    for (val = __atomic_load_n( dest, __ATOMIC_RELAXED );; val = tmp)
    {
        if (!val || (tmp = InterlockedCompareExchange( dest, val + 1, val )) == val)
            break;
    }
    return val;
}

static void release_inproc_sync( struct inproc_sync *sync )
{
    /* save the fd now; as soon as the refcount hits 0 we cannot
     * access the cache anymore */
    int fd = sync->fd;
    LONG ref = InterlockedDecrement( &sync->refcount );

    assert( ref >= 0 );
    if (!ref) close( fd );
}

static struct inproc_sync *get_cached_inproc_sync( HANDLE handle )
{
    unsigned int entry, idx = inproc_sync_handle_to_index( handle, &entry );
    struct inproc_sync *cache;

    if (entry >= INPROC_SYNC_CACHE_ENTRIES) return NULL;
    if (!(cache = __atomic_load_n( &inproc_sync_cache[entry], __ATOMIC_ACQUIRE ))) return NULL;
    cache += idx;

    /* this load needs acquire semantics [paired with the store in
     * cache_inproc_sync()] */
    if (!interlocked_inc_if_nonzero( &cache->refcount )) return NULL;

    if (__atomic_load_n( &cache->closed, __ATOMIC_ACQUIRE ))
    {
        /* The object is still being used, but "handle" has been closed. The
         * handle value might have been reused for another object in the
         * meantime, in which case we have to report that valid object, so
         * force the caller to check the server. */
        release_inproc_sync( cache );
        return NULL;
    }

    return cache;
}

/* fd_cache_mutex must be held to avoid races with other thread receiving fds */
static NTSTATUS get_server_inproc_sync( HANDLE handle, struct inproc_sync *sync )
{
    NTSTATUS ret;

    SERVER_START_REQ( get_inproc_sync_fd )
    {
        req->handle = wine_server_obj_handle( handle );
        if (!(ret = wine_server_call( req )))
        {
            obj_handle_t fd_handle;
            sync->refcount = 1;
            sync->fd = receive_fd( &fd_handle );
            assert( fd_handle == wine_server_obj_handle( handle ) );
            if (sync->fd < 0) ret = STATUS_TOO_MANY_OPENED_FILES;
            sync->access = reply->access;
            sync->type = reply->type;
            sync->closed = 0;
        }
    }
    SERVER_END_REQ;

    return ret;
}

/* returns a pointer to a cache entry; if the object could not be cached,
 * returns "cache" instead, which should be allocated on stack */
static NTSTATUS get_inproc_sync( HANDLE handle, enum inproc_sync_type desired_type, ACCESS_MASK desired_access,
                                 struct inproc_sync *stack, struct inproc_sync **out )
{
    struct inproc_sync *sync;
    sigset_t sigset;
    NTSTATUS ret;

    /* try to find it in the cache already */
    if (!(sync = get_cached_inproc_sync( handle )))
    {
        /* We need to use fd_cache_mutex here to protect against races with
         * other threads trying to receive fds for the fd cache,
         * and we need to use an uninterrupted section to prevent reentrancy.
         * We also need fd_cache_mutex to protect against the same race with
         * NtClose, that is, to prevent the object from being cached again between
         * close_inproc_sync() and close_handle.
         *
         * The mutex also protects cache_inproc_sync(). Accessing the cache is
         * done without a lock, but populating it currently is not. */
        server_enter_uninterrupted_section( &fd_cache_mutex, &sigset );
        if (!(sync = get_cached_inproc_sync( handle )))
        {
            if ((ret = get_server_inproc_sync( handle, stack )))
            {
                server_leave_uninterrupted_section( &fd_cache_mutex, &sigset );
                return ret;
            }
            sync = cache_inproc_sync( handle, stack );
        }
        server_leave_uninterrupted_section( &fd_cache_mutex, &sigset );
    }

    if (desired_type != INPROC_SYNC_UNKNOWN && desired_type != sync->type)
    {
        release_inproc_sync( sync );
        return STATUS_OBJECT_TYPE_MISMATCH;
    }
    if ((sync->access & desired_access) != desired_access)
    {
        release_inproc_sync( sync );
        return STATUS_ACCESS_DENIED;
    }

    *out = sync;
    return STATUS_SUCCESS;
}

static NTSTATUS check_signal_access( struct inproc_sync *sync )
{
    switch (sync->type)
    {
    case INPROC_SYNC_DELEGATED:
    case INPROC_SYNC_QUEUE:
    case INPROC_SYNC_INTERNAL:
        return STATUS_OBJECT_TYPE_MISMATCH;
    case INPROC_SYNC_EVENT:
        if (!(sync->access & EVENT_MODIFY_STATE)) return STATUS_ACCESS_DENIED;
        return STATUS_SUCCESS;
    case INPROC_SYNC_MUTEX:
        if (!(sync->access & SYNCHRONIZE)) return STATUS_ACCESS_DENIED;
        return STATUS_SUCCESS;
    case INPROC_SYNC_SEMAPHORE:
        if (!(sync->access & SEMAPHORE_MODIFY_STATE)) return STATUS_ACCESS_DENIED;
        return STATUS_SUCCESS;
    }

    assert( 0 );
    return STATUS_OBJECT_TYPE_MISMATCH;
}

/* caller must hold fd_cache_mutex */
void close_inproc_sync( HANDLE handle )
{
    struct inproc_sync *cache;

    if (!do_ntsync()) return;
    if ((cache = get_cached_inproc_sync( handle )))
    {
        __atomic_store_n( &cache->closed, 1, __ATOMIC_RELEASE );
        /* once for the reference we just grabbed, and once for the handle */
        release_inproc_sync( cache );
        release_inproc_sync( cache );
    }
}

NTSTATUS inproc_release_semaphore( HANDLE handle, ULONG count, ULONG *prev_count )
{
    struct inproc_sync stack, *sync;
    NTSTATUS ret;


    if ((ret = get_inproc_sync( handle, INPROC_SYNC_SEMAPHORE, SEMAPHORE_MODIFY_STATE, &stack, &sync ))) return ret;
    ret = linux_release_semaphore_obj( sync->fd, count, prev_count );
    release_inproc_sync( sync );
    return ret;
}

NTSTATUS inproc_query_semaphore( HANDLE handle, SEMAPHORE_BASIC_INFORMATION *info )
{
    struct inproc_sync stack, *sync;
    NTSTATUS ret;


    if ((ret = get_inproc_sync( handle, INPROC_SYNC_SEMAPHORE, SEMAPHORE_QUERY_STATE, &stack, &sync ))) return ret;
    ret = linux_query_semaphore_obj( sync->fd, info );
    release_inproc_sync( sync );
    return ret;
}

NTSTATUS inproc_set_event( HANDLE handle, LONG *prev_state )
{
    struct inproc_sync stack, *sync;
    NTSTATUS ret;


    if ((ret = get_inproc_sync( handle, INPROC_SYNC_EVENT, EVENT_MODIFY_STATE, &stack, &sync ))) return ret;
    ret = linux_set_event_obj( sync->fd, prev_state );
    release_inproc_sync( sync );
    return ret;
}

NTSTATUS inproc_reset_event( HANDLE handle, LONG *prev_state )
{
    struct inproc_sync stack, *sync;
    NTSTATUS ret;


    if ((ret = get_inproc_sync( handle, INPROC_SYNC_EVENT, EVENT_MODIFY_STATE, &stack, &sync ))) return ret;
    ret = linux_reset_event_obj( sync->fd, prev_state );
    release_inproc_sync( sync );
    return ret;
}

NTSTATUS inproc_pulse_event( HANDLE handle, LONG *prev_state )
{
    struct inproc_sync stack, *sync;
    NTSTATUS ret;


    if ((ret = get_inproc_sync( handle, INPROC_SYNC_EVENT, EVENT_MODIFY_STATE, &stack, &sync ))) return ret;
    ret = linux_pulse_event_obj( sync->fd, prev_state );
    release_inproc_sync( sync );
    return ret;
}

NTSTATUS inproc_query_event( HANDLE handle, EVENT_BASIC_INFORMATION *info )
{
    struct inproc_sync stack, *sync;
    NTSTATUS ret;


    if ((ret = get_inproc_sync( handle, INPROC_SYNC_EVENT, EVENT_QUERY_STATE, &stack, &sync ))) return ret;
    ret = linux_query_event_obj( sync->fd, info );
    release_inproc_sync( sync );
    return ret;
}

NTSTATUS inproc_release_mutex( HANDLE handle, LONG *prev_count )
{
    struct inproc_sync stack, *sync;
    NTSTATUS ret;


    if ((ret = get_inproc_sync( handle, INPROC_SYNC_MUTEX, 0, &stack, &sync ))) return ret;
    ret = linux_release_mutex_obj( sync->fd, prev_count );
    release_inproc_sync( sync );
    return ret;
}

NTSTATUS inproc_query_mutex( HANDLE handle, MUTANT_BASIC_INFORMATION *info )
{
    struct inproc_sync stack, *sync;
    NTSTATUS ret;


    if ((ret = get_inproc_sync( handle, INPROC_SYNC_MUTEX, MUTANT_QUERY_STATE, &stack, &sync ))) return ret;
    ret = linux_query_mutex_obj( sync->fd, info );
    release_inproc_sync( sync );
    return ret;
}


static NTSTATUS get_inproc_alert_fd( int *out )
{
    struct ntdll_thread_data *data = ntdll_get_thread_data();
    sigset_t sigset;
    NTSTATUS ret = STATUS_SUCCESS;

    if (data->inproc_alert_fd < 0)
    {
        server_enter_uninterrupted_section( &fd_cache_mutex, &sigset );
        SERVER_START_REQ( get_inproc_alert_fd )
        {
            if (!(ret = wine_server_call( req )))
            {
                obj_handle_t tag;
                int fd = receive_fd( &tag );
                assert( tag == GetCurrentThreadId() );
                /* Zero denotes "no alert" in the kernel ABI. */
                if (!fd)
                {
                    fd = fcntl( 0, F_DUPFD_CLOEXEC, 1 );
                    close( 0 );
                }
                if (fd < 0) ret = STATUS_TOO_MANY_OPENED_FILES;
                else data->inproc_alert_fd = fd;
            }
        }
        SERVER_END_REQ;
        server_leave_uninterrupted_section( &fd_cache_mutex, &sigset );
    }
    *out = data->inproc_alert_fd;
    return ret;
}

static void set_inproc_msgwait( int active )
{
    SERVER_START_REQ( inproc_msgwait )
    {
        req->in_msgwait = active;
        wine_server_call( req );
    }
    SERVER_END_REQ;
}

NTSTATUS inproc_wait( DWORD count, const HANDLE *handles, WAIT_TYPE type,
                      BOOLEAN alertable, const LARGE_INTEGER *timeout )
{
    struct inproc_sync *syncs[MAXIMUM_WAIT_OBJECTS], stack[MAXIMUM_WAIT_OBJECTS];
    int objs[MAXIMUM_WAIT_OBJECTS] = {0}, alert_fd = 0;
    BOOL msgwait = FALSE;
    unsigned int i;
    NTSTATUS ret;

    assert( count <= ARRAY_SIZE(syncs) );
    for (i = 0; i < count; ++i)
    {
        ret = get_inproc_sync( handles[i], INPROC_SYNC_UNKNOWN, SYNCHRONIZE, &stack[i], &syncs[i] );
        /* Private async and completion handles require server-side satisfaction.
         * Never let the server consume stale local copies of kernel objects. */
        if (ret == STATUS_NOT_IMPLEMENTED && count > 1) ret = STATUS_OBJECT_TYPE_MISMATCH;
        if (ret) goto done;
        objs[i] = syncs[i]->fd;
        if (syncs[i]->type == INPROC_SYNC_QUEUE) msgwait = TRUE;
    }
    if (alertable && (ret = get_inproc_alert_fd( &alert_fd ))) goto done;
    if (msgwait) set_inproc_msgwait( 1 );
    ret = linux_wait_objs( ntsync_device, count, objs, type, alert_fd, timeout );
    if (msgwait) set_inproc_msgwait( 0 );
done:
    while (i) release_inproc_sync( syncs[--i] );
    return ret;
}

NTSTATUS inproc_signal_and_wait( HANDLE signal, HANDLE wait, BOOLEAN alertable,
                                 const LARGE_INTEGER *timeout )
{
    struct inproc_sync stack_signal, stack_wait, *signal_sync, *wait_sync;
    int alert_fd = 0;
    NTSTATUS ret;

    if ((ret = get_inproc_sync( signal, INPROC_SYNC_UNKNOWN, 0, &stack_signal, &signal_sync ))) return ret;
    if ((ret = check_signal_access( signal_sync ))) goto done;
    if ((ret = get_inproc_sync( wait, INPROC_SYNC_UNKNOWN, SYNCHRONIZE, &stack_wait, &wait_sync ))) goto done;
    if (alertable && (ret = get_inproc_alert_fd( &alert_fd ))) goto release_wait;

    /* Both references and the alert fd must be valid before changing the signal object. */
    switch (signal_sync->type)
    {
    case INPROC_SYNC_EVENT:     ret = linux_set_event_obj( signal_sync->fd, NULL ); break;
    case INPROC_SYNC_MUTEX:     ret = linux_release_mutex_obj( signal_sync->fd, NULL ); break;
    case INPROC_SYNC_SEMAPHORE: ret = linux_release_semaphore_obj( signal_sync->fd, 1, NULL ); break;
    default: ret = STATUS_OBJECT_TYPE_MISMATCH; break;
    }
    if (!ret)
    {
        if (wait_sync->type == INPROC_SYNC_QUEUE) set_inproc_msgwait( 1 );
        ret = linux_wait_objs( ntsync_device, 1, &wait_sync->fd, WaitAny, alert_fd, timeout );
        if (wait_sync->type == INPROC_SYNC_QUEUE) set_inproc_msgwait( 0 );
    }
release_wait:
    release_inproc_sync( wait_sync );
done:
    release_inproc_sync( signal_sync );
    return ret;
}
