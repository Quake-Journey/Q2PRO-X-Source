/* DNS may block for seconds (including OS search suffixes/NetBIOS). Keep it
 * off both the game thread and the shared asset worker. At most four OS calls
 * may be outstanding; cancelled jobs retain only their own small allocation.
 * They never touch engine state, even after disconnect/shutdown. */
#include "shared/shared.h"
#include "common/net/net.h"
#include "connect_resolver.h"
#include <stdatomic.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <process.h>
#else
#include <pthread.h>
#endif

#define CONNECT_RESOLVE_MAX_WORKERS 4

struct connect_resolve_s {
    char endpoint[MAX_STRING_CHARS];
    int ipv6_mode;
    netadr_t address;
    bool success;
    atomic_bool done;
    atomic_uint references;
};

static atomic_uint resolve_workers;

static void resolve_release(connect_resolve_t *job)
{
    if (atomic_fetch_sub(&job->references, 1) == 1)
        free(job);
}

static void resolve_work(connect_resolve_t *job)
{
#ifdef _WIN32
    /* Hold our own Winsock reference: NET_Shutdown need not wait for DNS. */
    WSADATA data;
    if (!WSAStartup(MAKEWORD(2, 2), &data)) {
#endif
        job->success = NET_StringToAdrWithIPv6(job->endpoint, &job->address,
                                               PORT_SERVER, job->ipv6_mode);
#ifdef _WIN32
        WSACleanup();
    }
#endif
    atomic_store(&job->done, true);
    atomic_fetch_sub(&resolve_workers, 1);
    resolve_release(job);
}

#ifdef _WIN32
static unsigned __stdcall resolve_thread(void *arg)
{
    resolve_work(arg);
    return 0;
}
#else
static void *resolve_thread(void *arg)
{
    resolve_work(arg);
    return NULL;
}
#endif

connect_resolve_t *CL_ResolveStart(const char *endpoint, int ipv6_mode)
{
    connect_resolve_t *job;
    if (!endpoint || !*endpoint || strlen(endpoint) >= MAX_STRING_CHARS)
        return NULL;
    if (atomic_fetch_add(&resolve_workers, 1) >= CONNECT_RESOLVE_MAX_WORKERS) {
        atomic_fetch_sub(&resolve_workers, 1);
        return NULL;
    }
    job = calloc(1, sizeof(*job));
    if (!job) {
        atomic_fetch_sub(&resolve_workers, 1);
        return NULL;
    }
    strcpy(job->endpoint, endpoint);
    job->ipv6_mode = ipv6_mode;
    atomic_init(&job->done, false);
    atomic_init(&job->references, 2); /* main thread + worker */
#ifdef _WIN32
    uintptr_t thread = _beginthreadex(NULL, 0, resolve_thread, job, 0, NULL);
    if (thread) {
        CloseHandle((HANDLE)thread);
        return job;
    }
#else
    pthread_t thread;
    pthread_attr_t attr;
    if (!pthread_attr_init(&attr)) {
        int rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (!rc)
            rc = pthread_create(&thread, &attr, resolve_thread, job);
        pthread_attr_destroy(&attr);
        if (!rc)
            return job;
    }
#endif
    atomic_fetch_sub(&resolve_workers, 1);
    free(job);
    return NULL;
}

void CL_ResolveCancel(connect_resolve_t **pending)
{
    connect_resolve_t *job = *pending;
    *pending = NULL;
    if (job)
        resolve_release(job);
}

bool CL_ResolvePoll(connect_resolve_t **pending, netadr_t *address, bool *success)
{
    connect_resolve_t *job = *pending;
    if (!job || !atomic_load(&job->done))
        return false;
    *address = job->address;
    *success = job->success;
    CL_ResolveCancel(pending);
    return true;
}
