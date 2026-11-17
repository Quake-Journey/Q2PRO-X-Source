/* Private, bounded DNS jobs for interactive client connections. */
#pragma once

typedef struct connect_resolve_s connect_resolve_t;

/* Main-thread API. NULL means the bounded worker pool is busy or unavailable.
 * Poll never waits; success consumes the handle. Cancel only releases ownership,
 * never waits for OS DNS. The worker owns its remaining lifetime independently. */
connect_resolve_t *CL_ResolveStart(const char *endpoint, int ipv6_mode);
bool CL_ResolvePoll(connect_resolve_t **job, netadr_t *address, bool *success);
void CL_ResolveCancel(connect_resolve_t **job);
