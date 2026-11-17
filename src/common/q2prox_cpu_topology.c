/*
===========================================================================
Q2PRO-X — which logical CPUs are the fast ones.

Lifted verbatim in behaviour from AVFX's job pool, which has read this since
1.5. Two callers now want the same answer - the pool, and the map generator
deciding how many threads to give a compiler - and one detection with two
readers is the only arrangement in which they cannot come to disagree about
what a P-core is.

The EfficiencyClass byte is read through an overlay rather than by name: it was
added in Windows 10 and older mingw headers do not declare it, while the field
offset inside PROCESSOR_RELATIONSHIP (Flags, EfficiencyClass, Reserved[20],
GroupCount, GroupMask) has been stable since it appeared.
===========================================================================
*/

#include "common/q2prox_cpu_topology.h"

#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

static q2prox_cpu_t s_cpus[Q2PROX_CPU_MAX];
static int          s_count;
static bool         s_queried;

static void query(void)
{
    if (s_queried)
        return;
    s_queried = true;
    s_count = 0;

#ifdef _WIN32
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, NULL, &len);
    if (!len)
        return;

    SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *buf = malloc(len);
    if (!buf)
        return;
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore, buf, &len)) {
        free(buf);
        return;
    }

    int next_smt_group = 0;
    BYTE *p = (BYTE *)buf;
    BYTE *end = p + len;
    while (p < end) {
        SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *info =
            (SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX *)p;
        if (info->Relationship == RelationProcessorCore) {
            const int eff = ((const BYTE *)&info->Processor)[1];
            for (DWORD g = 0; g < info->Processor.GroupCount; g++) {
                const KAFFINITY mask = info->Processor.GroupMask[g].Mask;
                for (int b = 0; b < 64; b++) {
                    if (!(mask & (((KAFFINITY)1) << b)))
                        continue;
                    if (s_count >= Q2PROX_CPU_MAX)
                        continue;
                    q2prox_cpu_t *c = &s_cpus[s_count++];
                    c->cpu_index = b;
                    c->efficiency_class = eff;
                    c->smt_sibling_group = next_smt_group;
                }
            }
            next_smt_group++;
        }
        p += info->Size;
    }
    free(buf);
#endif
}

int Q2PROX_Cpu_Topology(q2prox_cpu_t *out, int max)
{
    query();
    if (!out || max <= 0)
        return s_count;
    const int n = s_count < max ? s_count : max;
    memcpy(out, s_cpus, (size_t)n * sizeof(*out));
    return n;
}

int Q2PROX_Cpu_PerformanceClass(void)
{
    query();
    int highest = 0;
    for (int i = 0; i < s_count; i++)
        if (s_cpus[i].efficiency_class > highest)
            highest = s_cpus[i].efficiency_class;
    return highest;
}

int Q2PROX_Cpu_PerformanceCount(void)
{
    query();

    if (!s_count) {
        /* The topology could not be read. Every CPU is then as good as every
           other, which is exactly true of a non-hybrid machine. */
#ifdef _WIN32
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        const int all = (int)si.dwNumberOfProcessors;
        return all > 0 ? all : 1;
#else
        return 1;
#endif
    }

    const int threshold = Q2PROX_Cpu_PerformanceClass();
    int fast = 0;
    for (int i = 0; i < s_count; i++)
        if (s_cpus[i].efficiency_class >= threshold)
            fast++;
    return fast > 0 ? fast : 1;
}

int Q2PROX_Cpu_PreferredOrder(int *out, int max, bool with_ecores)
{
    query();
    if (!out || max <= 0 || !s_count)
        return 0;

    const int threshold = Q2PROX_Cpu_PerformanceClass();
    bool used_smt[Q2PROX_CPU_MAX] = { false };
    int n = 0;

    /* One per physical P-core: a pool that filled SMT siblings first would be
       two threads on one core while another core sat idle. */
    for (int i = 0; i < s_count && n < max; i++) {
        const q2prox_cpu_t *c = &s_cpus[i];
        if (!c->cpu_index || c->efficiency_class < threshold)
            continue;
        if (c->smt_sibling_group < Q2PROX_CPU_MAX
            && used_smt[c->smt_sibling_group])
            continue;
        out[n++] = c->cpu_index;
        if (c->smt_sibling_group < Q2PROX_CPU_MAX)
            used_smt[c->smt_sibling_group] = true;
    }
    /* then their siblings */
    for (int i = 0; i < s_count && n < max; i++) {
        const q2prox_cpu_t *c = &s_cpus[i];
        if (!c->cpu_index || c->efficiency_class < threshold)
            continue;
        bool already = false;
        for (int j = 0; j < n && !already; j++)
            already = out[j] == c->cpu_index;
        if (!already)
            out[n++] = c->cpu_index;
    }
    /* and the efficiency cores last, when the caller wants them at all */
    if (with_ecores) {
        for (int i = 0; i < s_count && n < max; i++) {
            const q2prox_cpu_t *c = &s_cpus[i];
            if (!c->cpu_index || c->efficiency_class >= threshold)
                continue;
            out[n++] = c->cpu_index;
        }
    }
    return n;
}
