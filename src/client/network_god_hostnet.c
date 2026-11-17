/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * network_god_hostnet.c — bounded host-network facts for Network God.
 *
 * One initial sample identifies the route, link and first hop.  The optional
 * continuous traffic monitor is separately gated by
 * cl_network_god_traffic_monitor (default off).  When enabled it samples the
 * operational physical carriers every five seconds, subtracts physical
 * Q2PRO-X traffic in each direction when applicable, and feeds a pure
 * sustained/hysteretic evaluator. This intentionally differs from the game
 * route: a split-routed VPN may carry Quake while Steam uses Ethernet.
 * Known-app
 * discovery has its own default-off cl_network_god_traffic_app_scan permission;
 * even then it is requested only while sustained pressure exists and runs on
 * a sleeping worker.  The game thread never enumerates processes or endpoint
 * tables.
 *
 * The result is deliberately qualified.  Interface counters include headers
 * and LAN traffic, while a process owning a socket is only a possible source.
 * No packet payload, endpoint, command line, path, update title or torrent name
 * is collected.  Nothing here changes or throttles another application.
 */

#include "client.h"
#include "network_god_internal.h"
#include "system/pthread.h"

#include <limits.h>
#include <stdlib.h>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <icmpapi.h>
#include <tlhelp32.h>
#include <winsvc.h>
#endif

static ng_hostnet_t s_hostnet;
static uint32_t     s_hostnet_next_ms;
static bool         s_link_sampled;
static bool         s_monitor_was_enabled;
static bool         s_source_was_enabled;
static uint32_t     s_source_next_ms;

#define NG_HOSTNET_INTERVAL_MS       5000u
#define NG_HOSTNET_SOURCE_INTERVAL  10000u
#define NG_HOSTNET_CLEAR_MS         15000u

#if defined(_WIN32)

typedef struct {
    DWORD    pid;
    uint32_t kind;
} ng_candidate_pid_t;

#define NG_CANDIDATE_MAX 96

typedef struct {
    uint64_t luid;
    uint64_t rx_bytes;
    uint64_t tx_bytes;
} ng_carrier_baseline_t;

static ng_carrier_baseline_t *s_carrier_baseline;
static size_t                 s_carrier_baseline_count;

typedef struct {
    uint32_t generation;
    uint32_t requested_at;
    netadr_t remote;
    bool     local_endpoint;
    bool     traffic_monitor;
    bool     scan_sources;
} ng_host_worker_job_t;

typedef struct {
    uint32_t generation;
    uint32_t requested_at;
    bool     valid;
    bool     local_endpoint;
    bool     have_route;
    uint64_t route_luid;
    bool     have_link;
    bool     wireless;
    bool     link_up;
    bool     route_virtual;
    int      link_mbps;
    bool     physical_carriers;
    uint32_t carrier_count;
    uint64_t carrier_signature;
    uint64_t rx_bytes;
    uint64_t tx_bytes;
    bool     have_gateway;
    int      gateway_rtt_ms;
    uint32_t gateway_samples;
    bool     source_requested;
    ng_host_scan_status_t source_status;
    uint32_t source_mask;
} ng_host_worker_result_t;

static pthread_t       s_host_thread;
static pthread_mutex_t s_host_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  s_host_cond = PTHREAD_COND_INITIALIZER;
static bool            s_host_thread_running;
static bool            s_host_shutdown;
static bool            s_host_request;
static bool            s_host_busy;
static ng_host_worker_job_t    s_host_job;
static ng_host_worker_result_t s_host_result;
static uint32_t        s_host_result_serial;
static uint32_t        s_host_consumed_serial;
static uint32_t        s_host_generation = 1;
static uint32_t        s_worker_carrier_generation;

static const char      s_icmp_payload[8] = "q2prox-x";

static uint32_t ng_u64_rate(uint64_t bytes, uint32_t dt)
{
    uint64_t v;

    if (!dt)
        return 0;
    if (bytes > UINT64_MAX / 1000ull)
        return UINT32_MAX;
    v = bytes * 1000ull / dt;
    return v > UINT32_MAX ? UINT32_MAX : (uint32_t)v;
}

static bool ng_hostnet_route_for(const netadr_t *to, NET_LUID *out_luid,
                                 ULONG *out_index, IPAddr *out_gateway)
{
    SOCKADDR_INET dst, best_source;
    MIB_IPFORWARD_ROW2 route;
    DWORD err;

    if (!to || !out_luid || !out_index || !out_gateway)
        return false;
    memset(&dst, 0, sizeof(dst));
    if (to->type == NA_IP) {
        dst.si_family = AF_INET;
        memcpy(&dst.Ipv4.sin_addr, to->ip.u8, 4);
    } else if (to->type == NA_IP6) {
        dst.si_family = AF_INET6;
        memcpy(&dst.Ipv6.sin6_addr, to->ip.u8, 16);
        dst.Ipv6.sin6_scope_id = to->scope_id;
    } else {
        return false;
    }
    memset(&route, 0, sizeof(route));
    memset(&best_source, 0, sizeof(best_source));
    err = GetBestRoute2(NULL, 0, NULL, &dst, 0, &route, &best_source);
    if (err != NO_ERROR)
        return false;
    *out_luid = route.InterfaceLuid;
    *out_index = route.InterfaceIndex;
    *out_gateway = route.NextHop.si_family == AF_INET
                 ? route.NextHop.Ipv4.sin_addr.S_un.S_addr : 0;
    return true;
}

static bool ng_hostnet_physical_carriers(uint64_t game_route_luid,
                                         ng_host_carrier_result_t *out)
{
    PMIB_IF_TABLE2 table = NULL;
    PMIB_IPFORWARD_TABLE2 routes = NULL;
    PMIB_IFSTACK_TABLE stacks = NULL;
    ng_host_iface_fact_t *facts = NULL;
    ng_carrier_baseline_t *next_baseline = NULL;
    bool *eligible = NULL;
    size_t count = 0, pass;
    ULONG i, j;

    if (!out)
        return false;
    memset(out, 0, sizeof(*out));
    if (GetIfTable2(&table) != NO_ERROR || !table)
        return false;
    if (!table->NumEntries)
        goto done;
    facts = calloc(table->NumEntries, sizeof(*facts));
    eligible = calloc(table->NumEntries, sizeof(*eligible));
    next_baseline = calloc(table->NumEntries, sizeof(*next_baseline));
    if (!facts || !eligible || !next_baseline)
        goto done;

    /* A hardware flag means "implemented by hardware", not "carries IP to
     * the Internet". Start with the exact game route and every IPv4/IPv6
     * default route; the interface stack below then follows VPNs to their
     * physical underlay. Route-less controller adapters stay excluded. */
    for (i = 0; i < table->NumEntries; i++)
        if (table->Table[i].InterfaceLuid.Value == game_route_luid)
            eligible[i] = true;
    if (GetIpForwardTable2(AF_UNSPEC, &routes) == NO_ERROR && routes) {
        for (i = 0; i < routes->NumEntries; i++) {
            const MIB_IPFORWARD_ROW2 *route = &routes->Table[i];
            if (route->DestinationPrefix.PrefixLength != 0)
                continue;
            for (j = 0; j < table->NumEntries; j++)
                if (table->Table[j].InterfaceLuid.Value ==
                    route->InterfaceLuid.Value)
                    eligible[j] = true;
        }
    }
    if (GetIfStackTable(&stacks) == NO_ERROR && stacks) {
        /* Interface stacks may contain more than one layer. Propagate the
         * route eligibility downward to a fixed point. */
        for (pass = 0; pass < table->NumEntries; pass++) {
            bool changed = false;
            for (i = 0; i < stacks->NumEntries; i++) {
                long hi = -1, lo = -1;
                for (j = 0; j < table->NumEntries; j++) {
                    if (table->Table[j].InterfaceIndex ==
                        stacks->Table[i].HigherLayerInterfaceIndex)
                        hi = (long)j;
                    if (table->Table[j].InterfaceIndex ==
                        stacks->Table[i].LowerLayerInterfaceIndex)
                        lo = (long)j;
                }
                if (hi >= 0 && lo >= 0 && eligible[hi] && !eligible[lo]) {
                    eligible[lo] = true;
                    changed = true;
                }
            }
            if (!changed)
                break;
        }
    }

    for (i = 0; i < table->NumEntries; i++) {
        const MIB_IF_ROW2 *row = &table->Table[i];
        ng_host_iface_fact_t *f = &facts[count];
        size_t p;

        f->luid = row->InterfaceLuid.Value;
        f->rx_bytes = row->InOctets;
        f->tx_bytes = row->OutOctets;
        f->link_mbps = (int)min(row->TransmitLinkSpeed / 1000000ull,
                                (uint64_t)INT_MAX);
        f->up = row->OperStatus == IfOperStatusUp &&
                row->MediaConnectState == MediaConnectStateConnected;
        f->hardware = row->InterfaceAndOperStatusFlags.HardwareInterface != 0;
        f->loopback_or_tunnel = row->Type == IF_TYPE_SOFTWARE_LOOPBACK ||
                                row->Type == IF_TYPE_TUNNEL;
        f->filter_or_endpoint =
            row->InterfaceAndOperStatusFlags.FilterInterface != 0 ||
            row->InterfaceAndOperStatusFlags.EndPointInterface != 0;
        f->internet_eligible = eligible[i];
        f->wireless = row->Type == IF_TYPE_IEEE80211;
        for (p = 0; p < s_carrier_baseline_count; p++) {
            if (s_carrier_baseline[p].luid != f->luid)
                continue;
            if (f->rx_bytes >= s_carrier_baseline[p].rx_bytes &&
                f->tx_bytes >= s_carrier_baseline[p].tx_bytes) {
                f->rx_delta = f->rx_bytes - s_carrier_baseline[p].rx_bytes;
                f->tx_delta = f->tx_bytes - s_carrier_baseline[p].tx_bytes;
                f->have_delta = true;
            }
            break;
        }
        next_baseline[count].luid = f->luid;
        next_baseline[count].rx_bytes = f->rx_bytes;
        next_baseline[count].tx_bytes = f->tx_bytes;
        count++;
    }
    NG_HostCarrierSelect(facts, count, game_route_luid, out);
    free(s_carrier_baseline);
    s_carrier_baseline = next_baseline;
    s_carrier_baseline_count = count;
    next_baseline = NULL;

done:
    if (stacks)
        FreeMibTable(stacks);
    if (routes)
        FreeMibTable(routes);
    if (table)
        FreeMibTable(table);
    free(facts);
    free(eligible);
    free(next_baseline);
    return out->found;
}

static void ng_gateway_sample(IPAddr gateway, ng_host_worker_result_t *out)
{
    unsigned char reply[sizeof(ICMP_ECHO_REPLY) + 64];
    int values[3];
    unsigned n = 0, i;
    HANDLE icmp;

    if (!gateway || !out)
        return;
    icmp = IcmpCreateFile();
    if (icmp == INVALID_HANDLE_VALUE)
        return;
    for (i = 0; i < q_countof(values); i++) {
        DWORD count;
        memset(reply, 0, sizeof(reply));
        count = IcmpSendEcho(icmp, gateway, (LPVOID)s_icmp_payload,
                             sizeof(s_icmp_payload), NULL, reply,
                             sizeof(reply), 60);
        if (count > 0) {
            const ICMP_ECHO_REPLY *er = (const ICMP_ECHO_REPLY *)reply;
            values[n++] = (int)er->RoundTripTime;
        }
    }
    IcmpCloseHandle(icmp);
    out->gateway_samples = n;
    /* One lucky or delayed packet is not a robust first-hop diagnosis. */
    if (n >= 2) {
        out->gateway_rtt_ms = ng_median_int(values, (int)n);
        out->have_gateway = true;
    }
}

static uint32_t ng_process_kind(const WCHAR *name)
{
    static const WCHAR *const torrent[] = {
        L"qbittorrent.exe", L"utorrent.exe", L"transmission-qt.exe",
        L"deluge.exe", L"biglybt.exe", L"bitcomet.exe", L"tixati.exe"
    };
    unsigned i;

    if (!name)
        return 0;
    if (!_wcsicmp(name, L"steam.exe") ||
        !_wcsicmp(name, L"steamservice.exe") ||
        !_wcsicmp(name, L"steamwebhelper.exe"))
        return NG_HOST_SOURCE_STEAM;
    for (i = 0; i < sizeof(torrent) / sizeof(torrent[0]); i++)
        if (!_wcsicmp(name, torrent[i]))
            return NG_HOST_SOURCE_TORRENT;
    return 0;
}

static void ng_candidate_add(ng_candidate_pid_t *out, unsigned *count,
                             DWORD pid, uint32_t kind)
{
    unsigned i;

    if (!pid || !kind || !out || !count)
        return;
    for (i = 0; i < *count; i++) {
        if (out[i].pid == pid) {
            out[i].kind |= kind;
            return;
        }
    }
    if (*count < NG_CANDIDATE_MAX) {
        out[*count].pid = pid;
        out[*count].kind = kind;
        (*count)++;
    }
}

static void ng_candidate_service(ng_candidate_pid_t *out, unsigned *count,
                                 SC_HANDLE scm, const WCHAR *name)
{
    SC_HANDLE service;
    SERVICE_STATUS_PROCESS status;
    DWORD needed = 0;

    if (!scm)
        return;
    service = OpenServiceW(scm, name, SERVICE_QUERY_STATUS);
    if (!service)
        return;
    memset(&status, 0, sizeof(status));
    if (QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
                             (LPBYTE)&status, sizeof(status), &needed) &&
        status.dwCurrentState == SERVICE_RUNNING)
        ng_candidate_add(out, count, status.dwProcessId,
                         NG_HOST_SOURCE_WINDOWS_UPDATE);
    CloseServiceHandle(service);
}

static ng_host_scan_status_t ng_collect_candidates(ng_candidate_pid_t *out,
                                                    unsigned *out_count)
{
    HANDLE snap;
    PROCESSENTRY32W pe;
    SC_HANDLE scm;
    unsigned count = 0;
    DWORD err;

    if (out_count)
        *out_count = 0;

    snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        err = GetLastError();
        return err == ERROR_ACCESS_DENIED ? NG_HOST_SCAN_ACCESS_DENIED
                                          : NG_HOST_SCAN_ERROR;
    }
    memset(&pe, 0, sizeof(pe));
    pe.dwSize = sizeof(pe);
    if (!Process32FirstW(snap, &pe)) {
        err = GetLastError();
        CloseHandle(snap);
        return err == ERROR_ACCESS_DENIED ? NG_HOST_SCAN_ACCESS_DENIED
                                          : NG_HOST_SCAN_ERROR;
    }
    do {
        ng_candidate_add(out, &count, pe.th32ProcessID,
                         ng_process_kind(pe.szExeFile));
    } while (Process32NextW(snap, &pe));
    CloseHandle(snap);

    scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (scm) {
        ng_candidate_service(out, &count, scm, L"DoSvc");
        ng_candidate_service(out, &count, scm, L"BITS");
        ng_candidate_service(out, &count, scm, L"wuauserv");
        CloseServiceHandle(scm);
    }
    if (out_count)
        *out_count = count;
    return NG_HOST_SCAN_IDLE;
}

static uint32_t ng_kind_for_pid(const ng_candidate_pid_t *pids,
                                unsigned count, DWORD pid)
{
    unsigned i;
    for (i = 0; i < count; i++)
        if (pids[i].pid == pid)
            return pids[i].kind;
    return 0;
}

static uint32_t ng_scan_tcp4(const ng_candidate_pid_t *pids, unsigned count,
                             bool *any_success, DWORD *first_error)
{
    PMIB_TCPTABLE_OWNER_PID table = NULL;
    ULONG size = 0, i;
    uint32_t mask = 0;

    DWORD err = GetExtendedTcpTable(NULL, &size, FALSE, AF_INET,
                                    TCP_TABLE_OWNER_PID_ALL, 0);
    if (err != ERROR_INSUFFICIENT_BUFFER) {
        if (first_error && !*first_error)
            *first_error = err;
        return 0;
    }
    table = (PMIB_TCPTABLE_OWNER_PID)malloc(size);
    if (!table) {
        if (first_error && !*first_error)
            *first_error = ERROR_NOT_ENOUGH_MEMORY;
        return 0;
    }
    err = GetExtendedTcpTable(table, &size, FALSE, AF_INET,
                              TCP_TABLE_OWNER_PID_ALL, 0);
    if (err == NO_ERROR) {
        if (any_success)
            *any_success = true;
        for (i = 0; i < table->dwNumEntries; i++) {
            const MIB_TCPROW_OWNER_PID *r = &table->table[i];
            if (r->dwState != MIB_TCP_STATE_LISTEN &&
                r->dwState != MIB_TCP_STATE_CLOSED &&
                r->dwState != MIB_TCP_STATE_TIME_WAIT)
                mask |= ng_kind_for_pid(pids, count, r->dwOwningPid);
        }
    } else if (first_error && !*first_error)
        *first_error = err;
    free(table);
    return mask;
}

static uint32_t ng_scan_tcp6(const ng_candidate_pid_t *pids, unsigned count,
                             bool *any_success, DWORD *first_error)
{
    PMIB_TCP6TABLE_OWNER_PID table = NULL;
    ULONG size = 0, i;
    uint32_t mask = 0;

    DWORD err = GetExtendedTcpTable(NULL, &size, FALSE, AF_INET6,
                                    TCP_TABLE_OWNER_PID_ALL, 0);
    if (err != ERROR_INSUFFICIENT_BUFFER) {
        if (first_error && !*first_error)
            *first_error = err;
        return 0;
    }
    table = (PMIB_TCP6TABLE_OWNER_PID)malloc(size);
    if (!table) {
        if (first_error && !*first_error)
            *first_error = ERROR_NOT_ENOUGH_MEMORY;
        return 0;
    }
    err = GetExtendedTcpTable(table, &size, FALSE, AF_INET6,
                              TCP_TABLE_OWNER_PID_ALL, 0);
    if (err == NO_ERROR) {
        if (any_success)
            *any_success = true;
        for (i = 0; i < table->dwNumEntries; i++) {
            const MIB_TCP6ROW_OWNER_PID *r = &table->table[i];
            if (r->dwState != MIB_TCP_STATE_LISTEN &&
                r->dwState != MIB_TCP_STATE_CLOSED &&
                r->dwState != MIB_TCP_STATE_TIME_WAIT)
                mask |= ng_kind_for_pid(pids, count, r->dwOwningPid);
        }
    } else if (first_error && !*first_error)
        *first_error = err;
    free(table);
    return mask;
}

static uint32_t ng_scan_udp(int family, const ng_candidate_pid_t *pids,
                            unsigned count, bool *any_success,
                            DWORD *first_error)
{
    void *table = NULL;
    ULONG size = 0, i, rows = 0;
    uint32_t mask = 0;

    DWORD err = GetExtendedUdpTable(NULL, &size, FALSE, family,
                                    UDP_TABLE_OWNER_PID, 0);
    if (err != ERROR_INSUFFICIENT_BUFFER) {
        if (first_error && !*first_error)
            *first_error = err;
        return 0;
    }
    table = malloc(size);
    if (!table) {
        if (first_error && !*first_error)
            *first_error = ERROR_NOT_ENOUGH_MEMORY;
        return 0;
    }
    err = GetExtendedUdpTable(table, &size, FALSE, family,
                              UDP_TABLE_OWNER_PID, 0);
    if (err == NO_ERROR) {
        if (any_success)
            *any_success = true;
        if (family == AF_INET) {
            PMIB_UDPTABLE_OWNER_PID t = (PMIB_UDPTABLE_OWNER_PID)table;
            rows = t->dwNumEntries;
            for (i = 0; i < rows; i++)
                mask |= ng_kind_for_pid(pids, count, t->table[i].dwOwningPid);
        } else {
            PMIB_UDP6TABLE_OWNER_PID t = (PMIB_UDP6TABLE_OWNER_PID)table;
            rows = t->dwNumEntries;
            for (i = 0; i < rows; i++)
                mask |= ng_kind_for_pid(pids, count, t->table[i].dwOwningPid);
        }
    } else if (first_error && !*first_error)
        *first_error = err;
    free(table);
    return mask;
}

static ng_host_scan_status_t ng_scan_source_mask(uint32_t *out_mask)
{
    ng_candidate_pid_t pids[NG_CANDIDATE_MAX];
    unsigned count;
    uint32_t mask = 0;
    ng_host_scan_status_t status;
    bool any_success = false;
    DWORD first_error = 0;

    if (out_mask)
        *out_mask = 0;
    memset(pids, 0, sizeof(pids));
    status = ng_collect_candidates(pids, &count);
    if (status != NG_HOST_SCAN_IDLE)
        return status;
    if (!count)
        return NG_HOST_SCAN_NO_MATCH;
    mask = ng_scan_tcp4(pids, count, &any_success, &first_error) |
           ng_scan_tcp6(pids, count, &any_success, &first_error);
    mask |= ng_scan_udp(AF_INET, pids, count, &any_success, &first_error);
    mask |= ng_scan_udp(AF_INET6, pids, count, &any_success, &first_error);
    if (out_mask)
        *out_mask = mask;
    if (mask)
        return NG_HOST_SCAN_MATCH;
    if (any_success)
        return NG_HOST_SCAN_NO_MATCH;
    if (first_error == ERROR_ACCESS_DENIED)
        return NG_HOST_SCAN_ACCESS_DENIED;
    if (first_error == ERROR_NOT_SUPPORTED || first_error == ERROR_CALL_NOT_IMPLEMENTED)
        return NG_HOST_SCAN_UNAVAILABLE;
    return NG_HOST_SCAN_ERROR;
}

static void ng_host_worker_collect(const ng_host_worker_job_t *job,
                                   ng_host_worker_result_t *out);

static void *ng_host_worker(void *unused)
{
    (void)unused;
    for (;;) {
        ng_host_worker_job_t job;
        ng_host_worker_result_t result;

        pthread_mutex_lock(&s_host_lock);
        while (!s_host_shutdown && !s_host_request)
            pthread_cond_wait(&s_host_cond, &s_host_lock);
        if (s_host_shutdown) {
            pthread_mutex_unlock(&s_host_lock);
            break;
        }
        job = s_host_job;
        s_host_request = false;
        s_host_busy = true;
        pthread_mutex_unlock(&s_host_lock);

        memset(&result, 0, sizeof(result));
        result.gateway_rtt_ms = NG_NO_VALUE;
        result.source_status = job.scan_sources ? NG_HOST_SCAN_ERROR
                                                : NG_HOST_SCAN_IDLE;
        ng_host_worker_collect(&job, &result);

        pthread_mutex_lock(&s_host_lock);
        s_host_busy = false;
        /* Publish with the job generation. The consumer rejects a result
         * completed after mode-off, disconnect or route-generation reset. */
        s_host_result = result;
        s_host_result_serial++;
        pthread_mutex_unlock(&s_host_lock);
    }
    return NULL;
}

static bool ng_host_worker_start(void)
{
    int rc;

    pthread_mutex_lock(&s_host_lock);
    if (s_host_thread_running) {
        pthread_mutex_unlock(&s_host_lock);
        return true;
    }
    s_host_shutdown = false;
    s_host_request = false;
    s_host_busy = false;
    s_host_result_serial = 0;
    s_host_consumed_serial = 0;
    s_host_thread_running = true;
    pthread_mutex_unlock(&s_host_lock);
    rc = pthread_create(&s_host_thread, NULL, ng_host_worker, NULL);
    if (rc != 0) {
        pthread_mutex_lock(&s_host_lock);
        s_host_thread_running = false;
        pthread_mutex_unlock(&s_host_lock);
        return false;
    }
    return true;
}

static bool ng_host_worker_request(const ng_host_worker_job_t *job)
{
    bool queued = false;

    if (!job || !ng_host_worker_start())
        return false;
    pthread_mutex_lock(&s_host_lock);
    if (!s_host_request && !s_host_busy) {
        s_host_job = *job;
        s_host_request = true;
        pthread_cond_signal(&s_host_cond);
        queued = true;
    }
    pthread_mutex_unlock(&s_host_lock);
    return queued;
}

static bool ng_host_worker_poll(ng_host_worker_result_t *out)
{
    bool have = false;

    pthread_mutex_lock(&s_host_lock);
    if (s_host_result_serial != s_host_consumed_serial) {
        if (out)
            *out = s_host_result;
        s_host_consumed_serial = s_host_result_serial;
        have = true;
    }
    pthread_mutex_unlock(&s_host_lock);
    return have;
}

static void ng_host_worker_invalidate(void)
{
    pthread_mutex_lock(&s_host_lock);
    s_host_generation++;
    if (!s_host_generation)
        s_host_generation = 1;
    s_host_request = false;
    s_host_consumed_serial = s_host_result_serial;
    pthread_mutex_unlock(&s_host_lock);
}

static void ng_host_worker_shutdown(void)
{
    bool join = false;

    pthread_mutex_lock(&s_host_lock);
    if (s_host_thread_running) {
        s_host_shutdown = true;
        s_host_request = false;
        pthread_cond_broadcast(&s_host_cond);
        join = true;
    }
    pthread_mutex_unlock(&s_host_lock);
    if (join)
        pthread_join(s_host_thread, NULL);
    pthread_mutex_lock(&s_host_lock);
    s_host_thread_running = false;
    s_host_shutdown = false;
    s_host_busy = false;
    s_host_request = false;
    pthread_mutex_unlock(&s_host_lock);
}

static void ng_host_worker_collect(const ng_host_worker_job_t *job,
                                   ng_host_worker_result_t *out)
{
    NET_LUID luid;
    ULONG ifindex = 0;
    IPAddr gateway = 0;
    MIB_IF_ROW2 row;
    ng_host_carrier_result_t carriers;
    bool have_carriers = false;
    bool have_route;

    if (!job || !out)
        return;
    out->generation = job->generation;
    out->requested_at = job->requested_at;
    out->local_endpoint = job->local_endpoint;
    out->gateway_rtt_ms = NG_NO_VALUE;

    if (s_worker_carrier_generation != job->generation) {
        free(s_carrier_baseline);
        s_carrier_baseline = NULL;
        s_carrier_baseline_count = 0;
        s_worker_carrier_generation = job->generation;
    }

    memset(&luid, 0, sizeof(luid));
    memset(&carriers, 0, sizeof(carriers));
    have_route = ng_hostnet_route_for(&job->remote, &luid,
                                      &ifindex, &gateway);
    out->have_route = have_route;
    out->route_luid = luid.Value;
    if (!have_route) {
        /* A local listen-server has no routable game adapter, but background
         * Steam traffic still crosses the physical carriers. Monitoring must
         * not become blind merely because the match itself is loopback. */
        if (!job->traffic_monitor ||
            !ng_hostnet_physical_carriers(0, &carriers))
            goto source;
        have_carriers = true;
        luid.Value = carriers.primary_luid;
    }

    memset(&row, 0, sizeof(row));
    row.InterfaceLuid = luid;
    if (GetIfEntry2(&row) != NO_ERROR)
        goto source;

    out->have_link = true;
    out->wireless = row.Type == IF_TYPE_IEEE80211;
    out->link_mbps = (int)min(row.TransmitLinkSpeed / 1000000ull,
                              (uint64_t)INT_MAX);
    out->link_up = row.OperStatus == IfOperStatusUp &&
                   row.MediaConnectState == MediaConnectStateConnected;
    out->route_virtual = have_route &&
        (!row.InterfaceAndOperStatusFlags.HardwareInterface ||
         row.InterfaceAndOperStatusFlags.FilterInterface ||
         row.InterfaceAndOperStatusFlags.EndPointInterface ||
         row.Type == IF_TYPE_SOFTWARE_LOOPBACK || row.Type == IF_TYPE_TUNNEL);
    if (gateway)
        ng_gateway_sample(gateway, out);

    if (!job->traffic_monitor)
        goto source;

    if (!have_carriers)
        have_carriers = ng_hostnet_physical_carriers(out->route_luid, &carriers);
    if (have_carriers) {
        out->physical_carriers = true;
        out->carrier_count = carriers.interface_count;
        out->carrier_signature = carriers.signature;
        out->rx_bytes = carriers.rx_bytes;
        out->tx_bytes = carriers.tx_bytes;
        out->wireless = carriers.primary_wireless;
        out->link_mbps = carriers.primary_link_mbps;
        out->link_up = true;
    } else {
        /* Unusual OS topology: keep a marked fallback to the exact game row.
         * It is never described as a proven physical Internet carrier. */
        out->physical_carriers = false;
        out->carrier_count = 1;
        out->carrier_signature = luid.Value ^ UINT64_C(0xA5A5A5A5A5A5A5A5);
        out->rx_bytes = row.InOctets;
        out->tx_bytes = row.OutOctets;
    }

source:
    if (job->scan_sources) {
        out->source_requested = true;
        out->source_status = ng_scan_source_mask(&out->source_mask);
    }
    out->valid = out->have_link || out->physical_carriers ||
                 out->source_requested;
}

static void ng_hostnet_apply_result(ng_hostnet_t *h,
                                    const ng_host_worker_result_t *r)
{
    bool route_changed, carrier_changed;
    bool subtract_game;

    if (!h || !r || !r->valid ||
        !NG_HostResultGenerationValid(s_host_generation, r->generation))
        return;
    route_changed = h->interface_luid &&
                    h->interface_luid != r->route_luid;
    carrier_changed = h->traffic_carrier_signature &&
                      h->traffic_carrier_signature != r->carrier_signature;

    h->interface_luid = r->route_luid;
    h->have_link = r->have_link;
    h->wireless = r->wireless;
    h->link_mbps = r->link_mbps;
    h->link_up = r->link_up;
    h->game_route_local = r->local_endpoint;
    h->game_route_virtual = r->route_virtual;
    h->have_gateway = r->have_gateway;
    h->gateway_rtt_ms = r->gateway_rtt_ms;
    h->gateway_samples = r->gateway_samples;

    if (!h->traffic_monitor) {
        if (h->source_scan_enabled && r->source_requested) {
            h->source_status = r->source_status;
            h->source_mask = r->source_mask;
            h->source_scanned = r->source_status == NG_HOST_SCAN_MATCH ||
                                r->source_status == NG_HOST_SCAN_NO_MATCH;
        }
        return;
    }

    h->traffic_physical_carriers = r->physical_carriers;
    h->traffic_carrier_count = r->carrier_count;
    h->traffic_carrier_signature = r->carrier_signature;
    if (route_changed || carrier_changed) {
        h->have_bytes = false;
        h->traffic_load = NG_TRAFFIC_LOAD_UNKNOWN;
        h->source_scanned = false;
        h->source_status = h->source_scan_enabled ? NG_HOST_SCAN_IDLE
                                                  : NG_HOST_SCAN_DISABLED;
        h->source_mask = 0;
        ng_traffic_eval_reset(&h->traffic_eval);
        ng.hostnet_game_rx_bytes = 0;
        ng.hostnet_game_tx_bytes = 0;
    }

    h->traffic_rx_threshold = (uint32_t)ng_clamp_int(
        Cvar_VariableInteger("cl_network_god_traffic_rx_kbps"), 64, 65536)
        * 1024u;
    h->traffic_tx_threshold = (uint32_t)ng_clamp_int(
        Cvar_VariableInteger("cl_network_god_traffic_tx_kbps"), 16, 65536)
        * 1024u;

    if (h->have_bytes && r->requested_at > h->sampled_at) {
        ng_traffic_input_t in;
        uint32_t dt = r->requested_at - h->sampled_at;
        uint64_t drx = r->rx_bytes >= h->rx_bytes
                     ? r->rx_bytes - h->rx_bytes : 0;
        uint64_t dtx = r->tx_bytes >= h->tx_bytes
                     ? r->tx_bytes - h->tx_bytes : 0;
        uint64_t game_rx, game_tx;
        uint64_t orx, otx;
        uint64_t sum;

        subtract_game = !r->local_endpoint;
        game_rx = subtract_game ? ng.hostnet_game_rx_bytes : 0;
        game_tx = subtract_game ? ng.hostnet_game_tx_bytes : 0;
        orx = drx > game_rx ? drx - game_rx : 0;
        otx = dtx > game_tx ? dtx - game_tx : 0;

        h->other_rx_bytes_per_sec = ng_u64_rate(orx, dt);
        h->other_tx_bytes_per_sec = ng_u64_rate(otx, dt);
        sum = (uint64_t)h->other_rx_bytes_per_sec +
              (uint64_t)h->other_tx_bytes_per_sec;
        h->other_bytes_per_sec = sum > UINT32_MAX ? UINT32_MAX : (uint32_t)sum;

        memset(&in, 0, sizeof(in));
        in.now = r->requested_at;
        in.enabled = true;
        in.have_sample = true;
        in.rx_bytes_per_sec = h->other_rx_bytes_per_sec;
        in.tx_bytes_per_sec = h->other_tx_bytes_per_sec;
        in.rx_threshold = h->traffic_rx_threshold;
        in.tx_threshold = h->traffic_tx_threshold;
        in.sustain_ms = (uint32_t)ng_clamp_int(
            Cvar_VariableInteger("cl_network_god_traffic_sustain_sec"), 5, 60)
            * 1000u;
        in.clear_ms = NG_HOSTNET_CLEAR_MS;
        ng_traffic_eval_tick(&h->traffic_eval, &in);
        h->traffic_load = NG_TrafficLoadClassify(&h->traffic_eval, &in);
        if (h->traffic_eval.state == NG_TRAFFIC_QUIET) {
            h->source_scanned = false;
            h->source_status = h->source_scan_enabled ? NG_HOST_SCAN_IDLE
                                                      : NG_HOST_SCAN_DISABLED;
            h->source_mask = 0;
        }
    } else {
        ng_traffic_input_t in;
        memset(&in, 0, sizeof(in));
        in.enabled = true;
        in.rx_threshold = h->traffic_rx_threshold;
        in.tx_threshold = h->traffic_tx_threshold;
        ng_traffic_eval_tick(&h->traffic_eval, &in);
        h->traffic_load = NG_TrafficLoadClassify(&h->traffic_eval, &in);
    }
    h->rx_bytes = r->rx_bytes;
    h->tx_bytes = r->tx_bytes;
    h->have_bytes = r->carrier_count != 0;
    h->sampled_at = r->requested_at;
    ng.hostnet_game_rx_bytes = 0;
    ng.hostnet_game_tx_bytes = 0;

    if (h->source_scan_enabled && r->source_requested) {
        h->source_status = r->source_status;
        h->source_mask = r->source_mask;
        h->source_scanned = r->source_status == NG_HOST_SCAN_MATCH ||
                            r->source_status == NG_HOST_SCAN_NO_MATCH;
    }
}

#endif /* _WIN32 */

static void ng_hostnet_disable_source_scan(void)
{
    s_source_was_enabled = false;
    s_source_next_ms = 0;
    s_hostnet.source_scan_enabled = false;
    s_hostnet.source_scanned = false;
    s_hostnet.source_status = NG_HOST_SCAN_DISABLED;
    s_hostnet.source_mask = 0;
}

static void ng_hostnet_disable_monitor(void)
{
    ng_hostnet_disable_source_scan();
    s_monitor_was_enabled = false;
    s_hostnet.traffic_monitor = false;
    s_hostnet.have_bytes = false;
    s_hostnet.traffic_physical_carriers = false;
    s_hostnet.traffic_carrier_count = 0;
    s_hostnet.traffic_carrier_signature = 0;
    s_hostnet.other_rx_bytes_per_sec = 0;
    s_hostnet.other_tx_bytes_per_sec = 0;
    s_hostnet.other_bytes_per_sec = 0;
    s_hostnet.traffic_rx_threshold = 0;
    s_hostnet.traffic_tx_threshold = 0;
    s_hostnet.traffic_load = NG_TRAFFIC_LOAD_UNKNOWN;
    s_hostnet.source_scanned = false;
    s_hostnet.source_status = NG_HOST_SCAN_DISABLED;
    s_hostnet.source_mask = 0;
    ng_traffic_eval_reset(&s_hostnet.traffic_eval);
    ng.hostnet_game_rx_bytes = 0;
    ng.hostnet_game_tx_bytes = 0;
}

void NG_HostNet_Tick(uint32_t now)
{
    bool monitor, source_scan;

    if (!CL_NetworkGod_Active() || cls.state != ca_active)
        return;
    monitor = Cvar_VariableInteger("cl_network_god_traffic_monitor") != 0;
    if (!monitor && s_monitor_was_enabled)
        ng_hostnet_disable_monitor();
    if (monitor && !s_monitor_was_enabled) {
        s_monitor_was_enabled = true;
        s_hostnet.traffic_monitor = true;
        s_hostnet.have_bytes = false;
        s_hostnet.traffic_carrier_signature = 0;
        s_hostnet.traffic_carrier_count = 0;
        s_hostnet.traffic_physical_carriers = false;
        s_hostnet_next_ms = 0;
        ng_traffic_eval_reset(&s_hostnet.traffic_eval);
        s_hostnet.traffic_eval.state = NG_TRAFFIC_LEARNING;
        s_hostnet.traffic_load = NG_TRAFFIC_LOAD_UNKNOWN;
    }
    source_scan = monitor &&
        Cvar_VariableInteger("cl_network_god_traffic_app_scan") != 0;
    if (!source_scan && s_source_was_enabled)
        ng_hostnet_disable_source_scan();
    if (source_scan && !s_source_was_enabled) {
        s_source_was_enabled = true;
        s_source_next_ms = 0;
        s_hostnet.source_scan_enabled = true;
        s_hostnet.source_scanned = false;
        s_hostnet.source_status = NG_HOST_SCAN_IDLE;
        s_hostnet.source_mask = 0;
    }

#if defined(_WIN32)
    {
        ng_host_worker_result_t result;
        if (ng_host_worker_poll(&result)) {
            ng_hostnet_apply_result(&s_hostnet, &result);
            if (s_hostnet.have_link)
                s_link_sampled = true;
        }
    }
#endif

    /* With the continuous monitor off, identify the link and first hop once.
     * This preserves useful local facts without a permanent sampler. */
    if (!monitor && s_link_sampled)
        return;
    if (s_hostnet_next_ms && (int32_t)(now - s_hostnet_next_ms) < 0)
        return;
#if defined(_WIN32)
    {
        ng_host_worker_job_t job;
        bool sustained = s_hostnet.traffic_eval.state == NG_TRAFFIC_RX ||
                         s_hostnet.traffic_eval.state == NG_TRAFFIC_TX ||
                         s_hostnet.traffic_eval.state == NG_TRAFFIC_BOTH;
        bool scan_now = source_scan && sustained &&
            (!s_source_next_ms || (int32_t)(now - s_source_next_ms) >= 0);

        memset(&job, 0, sizeof(job));
        job.generation = s_host_generation;
        job.requested_at = now;
        job.remote = cls.netchan.remote_address;
        job.local_endpoint = NG_IsLocalEndpoint(&job.remote);
        job.traffic_monitor = monitor;
        job.scan_sources = scan_now;
        if (ng_host_worker_request(&job)) {
            s_hostnet_next_ms = now + NG_HOSTNET_INTERVAL_MS;
            ng.c_hostnet_probes++;
            if (scan_now) {
                s_source_next_ms = now + NG_HOSTNET_SOURCE_INTERVAL;
                s_hostnet.source_status = NG_HOST_SCAN_PENDING;
                s_hostnet.source_scanned = false;
            }
        }
    }
#else
    s_hostnet_next_ms = now + NG_HOSTNET_INTERVAL_MS;
    (void)now;
#endif
}

void NG_HostNet_Reset(void)
{
#if defined(_WIN32)
    /* Never wait for Windows enumeration/process scanning in a live frame.
     * In-flight work is invalidated by generation and discarded on publish. */
    ng_host_worker_invalidate();
#endif
    memset(&s_hostnet, 0, sizeof(s_hostnet));
    s_hostnet.gateway_rtt_ms = NG_NO_VALUE;
    s_hostnet.source_status = NG_HOST_SCAN_DISABLED;
    ng_traffic_eval_reset(&s_hostnet.traffic_eval);
    s_hostnet.traffic_load = NG_TRAFFIC_LOAD_UNKNOWN;
    s_hostnet_next_ms = 0;
    s_source_next_ms = 0;
    s_link_sampled = false;
    s_monitor_was_enabled = false;
    s_source_was_enabled = false;
    ng.hostnet_game_rx_bytes = 0;
    ng.hostnet_game_tx_bytes = 0;
}

void NG_HostNet_Shutdown(void)
{
    NG_HostNet_Reset();
#if defined(_WIN32)
    ng_host_worker_shutdown();
    free(s_carrier_baseline);
    s_carrier_baseline = NULL;
    s_carrier_baseline_count = 0;
    s_worker_carrier_generation = 0;
#endif
}

const ng_hostnet_t *NG_HostNet_Get(void)
{
    return &s_hostnet;
}
