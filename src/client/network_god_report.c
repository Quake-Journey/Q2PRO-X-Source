/*
Copyright (C) 2026 Q2PRO-X

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.
*/

/*
 * network_god_report.c — Q2PRO-X 1.5 Network God, TXT and JSON reports.
 *
 * Both builders read ONE already-published immutable snapshot and write into
 * a caller-owned bounded buffer.  They never sample packets, never touch the
 * filesystem and never allocate.
 *
 * Privacy is a property of the snapshot, not of this file: the literal server
 * address exists in `endpoint_literal` only when the player explicitly set
 * `cl_network_god_report_include_server 1`; otherwise only the stable
 * pseudonym is available.  Passwords, rcon values, tokens, chat, raw
 * userinfo, raw packet payloads, the config and filesystem paths outside the
 * report location are never part of the snapshot at all, so they cannot leak
 * here by accident.
 */

#include "client.h"
#include "network_god_internal.h"
#include "network_god_overlay.h"

/* ======================================================================
 * bounded appender
 * ====================================================================== */

typedef struct {
    char  *buf;
    size_t size;
    size_t len;
    bool   truncated;
} ng_sink_t;

static void ng_put(ng_sink_t *k, const char *fmt, ...) q_printf(2, 3);
static void ng_put(ng_sink_t *k, const char *fmt, ...)
{
    va_list ap;
    size_t room;
    int n;

    if (!k || !k->buf || k->len + 1 >= k->size) {
        if (k) k->truncated = true;
        return;
    }
    room = k->size - k->len;
    va_start(ap, fmt);
    n = Q_vsnprintf(k->buf + k->len, room, fmt, ap);
    va_end(ap);
    if (n < 0) {
        k->truncated = true;
        return;
    }
    if ((size_t)n >= room) {
        k->len = k->size - 1;
        k->truncated = true;
        return;
    }
    k->len += (size_t)n;
}

static const char *ng_yes(bool v) { return v ? "yes" : "no"; }
static const char *ng_jbool(bool v) { return v ? "true" : "false"; }

static const char *ng_traffic_text(ng_traffic_state_t state, bool ru)
{
    switch (state) {
    case NG_TRAFFIC_OFF:      return ru ? "выключен" : "off";
    case NG_TRAFFIC_LEARNING: return ru ? "сбор базы" : "learning";
    case NG_TRAFFIC_QUIET:    return ru ? "низкая фоновая нагрузка" : "quiet";
    case NG_TRAFFIC_RX:       return ru ? "устойчивая загрузка" : "sustained receive";
    case NG_TRAFFIC_TX:       return ru ? "устойчивая отдача" : "sustained transmit";
    case NG_TRAFFIC_BOTH:     return ru ? "загрузка и отдача" : "receive and transmit";
    }
    return ru ? "неизвестно" : "unknown";
}

static const char *ng_traffic_load_text(ng_traffic_load_t load, bool ru)
{
    switch (load) {
    case NG_TRAFFIC_LOAD_UNKNOWN: return ru ? "нет данных" : "unknown";
    case NG_TRAFFIC_LOAD_GREEN:   return ru ? "низкая" : "low";
    case NG_TRAFFIC_LOAD_YELLOW:  return ru ? "повышенная" : "elevated";
    case NG_TRAFFIC_LOAD_ORANGE:  return ru ? "высокая" : "high";
    case NG_TRAFFIC_LOAD_RED:     return ru ? "критическая" : "critical";
    }
    return ru ? "нет данных" : "unknown";
}

static const char *ng_source_status_text(ng_host_scan_status_t status, bool ru)
{
    switch (status) {
    case NG_HOST_SCAN_DISABLED: return ru ? "выключен" : "disabled";
    case NG_HOST_SCAN_IDLE: return ru ? "ожидает нагрузки" : "idle";
    case NG_HOST_SCAN_PENDING: return ru ? "выполняется" : "pending";
    case NG_HOST_SCAN_MATCH: return ru ? "есть возможные источники" : "possible sources found";
    case NG_HOST_SCAN_NO_MATCH: return ru ? "совпадений нет" : "no matches";
    case NG_HOST_SCAN_UNAVAILABLE: return ru ? "недоступен" : "unavailable";
    case NG_HOST_SCAN_ACCESS_DENIED: return ru ? "отказано в доступе" : "access denied";
    case NG_HOST_SCAN_ERROR: return ru ? "ошибка Windows" : "Windows error";
    }
    return ru ? "неизвестно" : "unknown";
}

static const char *ng_impact_text(ng_traffic_impact_t impact, bool ru)
{
    switch (impact) {
    case NG_TRAFFIC_IMPACT_UNKNOWN:    return ru ? "нет данных" : "unknown";
    case NG_TRAFFIC_IMPACT_NONE:       return ru ? "не подтверждено" : "not measured";
    case NG_TRAFFIC_IMPACT_POSSIBLE:   return ru ? "возможно" : "possible";
    case NG_TRAFFIC_IMPACT_CORRELATED: return ru ? "совпало с ухудшением" : "correlated";
    }
    return ru ? "нет данных" : "unknown";
}

static const char *ng_check_text(ng_traffic_check_state_t state, bool ru)
{
    switch (state) {
    case NG_TRAFFIC_CHECK_IDLE:         return ru ? "не запущена" : "idle";
    case NG_TRAFFIC_CHECK_RUNNING:      return ru ? "идёт 30 секунд" : "running";
    case NG_TRAFFIC_CHECK_IMPROVED:     return ru ? "стало лучше" : "improved";
    case NG_TRAFFIC_CHECK_NO_CHANGE:    return ru ? "изменений нет" : "no change";
    case NG_TRAFFIC_CHECK_INSUFFICIENT: return ru ? "недостаточно данных" : "insufficient data";
    }
    return ru ? "нет данных" : "unknown";
}

/* A value that is not published yet must read as `collecting`, never 0. */
static const char *ng_num(int v, char *tmp, size_t size)
{
    if (v == NG_NO_VALUE) {
        Q_strlcpy(tmp, "collecting", size);
        return tmp;
    }
    Q_snprintf(tmp, size, "%d", v);
    return tmp;
}

static void ng_json_string(ng_sink_t *k, const char *s)
{
    ng_put(k, "\"");
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\')
            ng_put(k, "\\%c", c);
        else if (c < 0x20)
            ng_put(k, "\\u%04X", c);
        else
            ng_put(k, "%c", c);
    }
    ng_put(k, "\"");
}

/* ======================================================================
 * TXT — localized and paste-ready
 * ====================================================================== */

size_t NG_Report_BuildText(char *buf, size_t size,
                           const network_god_snapshot_t *s)
{
    const bool ru = CL_RussianDisplayEnabled();
    ng_sink_t k = { buf, size, 0, false };
    char t1[32], t2[32], t3[32];
    unsigned i;

    if (!buf || !size)
        return 0;
    buf[0] = 0;
    if (!s)
        return 0;

    ng_put(&k, "=== Q2PRO-X Network God %s ===\n",
           ru ? "— отчёт о соединении" : "connection report");
    ng_put(&k, "%s: %s\n", ru ? "Сборка" : "Build", com_version->string);
    ng_put(&k, "%s: %s (%s)%s\n", ru ? "Состояние" : "Health",
           ng_health_name(s->health), ng_confidence_name(s->health_confidence),
           s->synthetic ? (ru ? "  [СИНТЕТИКА: Network Lab включён]"
                              : "  [SYNTHETIC: Network Lab armed]") : "");
    ng_put(&k, "%s: %s", ru ? "Сервер" : "Server", s->endpoint_redacted);
    if (s->endpoint_literal[0])
        ng_put(&k, " (%s)", s->endpoint_literal);
    ng_put(&k, "\n%s: %d   %s: %s   %s: %u\n",
           ru ? "Протокол" : "Protocol", s->protocol,
           ru ? "Мод" : "Mod", s->mod,
           ru ? "Поколение" : "Generation", s->generation);

    /* Corrective TZ 6.8: the localized what-to-do block — the SAME semantic
     * model every presenter consumes; the report cannot disagree with the
     * overlay. */
    ng_put(&k, "\n--- %s ---\n", ru ? "Что делать сейчас" : "What to do now");
    if (s->guidance.primary >= 0 && s->guidance.primary < s->guidance.count) {
        const ng_guid_item_t *g = &s->guidance.item[s->guidance.primary];
        int k2;
        ng_put(&k, "%s\n", NG_GuidMsgText(g->msg, ru));
        for (k2 = 0; k2 < g->step_count; k2++)
            ng_put(&k, "  %d. %s: %s\n", k2 + 1,
                   g->steps[k2].actor == NG_ACTOR_PLAYER
                       ? (ru ? "ТЫ" : "YOU")
                       : (ru ? "БОГ СЕТИ" : "NETWORK GOD"),
                   NG_GuidMsgText(g->steps[k2].msg, ru));
        if (g->benefit)
            ng_put(&k, ru ? "  Что это даст: %s\n" : "  What it gives: %s\n",
                   NG_GuidMsgText(g->benefit, ru));
        if (g->tradeoff)
            ng_put(&k, "  %s\n", NG_GuidMsgText(g->tradeoff, ru));
        if (g->verify)
            ng_put(&k, ru ? "  Как проверю: %s\n" : "  How it is verified: %s\n",
                   NG_GuidMsgText(g->verify, ru));
        if (g->rollback)
            ng_put(&k, ru ? "  Когда откачу: %s\n" : "  Rollback when: %s\n",
                   NG_GuidMsgText(g->rollback, ru));
    } else {
        ng_put(&k, "%s\n", ru ? "нет данных" : "no data");
    }

    ng_put(&k, "\n--- %s ---\n", ru ? "Задержки (раздельно)" : "Latency ledger");
    ng_put(&k, "%-34s %s\n", ru ? "реальный RTT (медиана)" : "real RTT median",
           ng_num(s->real.have_median ? s->real.median_ms : NG_NO_VALUE, t1, sizeof(t1)));
    ng_put(&k, "%-34s %s / %s / %s\n", ru ? "реальный min/p95/p99" : "real min/p95/p99",
           ng_num(s->real.have_min ? s->real.min_ms : NG_NO_VALUE, t1, sizeof(t1)),
           ng_num(s->real.have_p95 ? s->real.p95_ms : NG_NO_VALUE, t2, sizeof(t2)),
           ng_num(s->real.have_p99 ? s->real.p99_ms : NG_NO_VALUE, t3, sizeof(t3)));
    ng_put(&k, "%-34s %s\n", ru ? "итоговый игровой RTT" : "effective gameplay RTT",
           ng_num(s->effective.have_median ? s->effective.median_ms : NG_NO_VALUE,
                  t1, sizeof(t1)));
    ng_put(&k, "%-34s %d ms\n", ru ? "задержка Ping Adaptation" : "Ping Adaptation delay",
           s->ping_adapt_effective_ms);
    ng_put(&k, "%-34s %d ms / %d ms\n",
           ru ? "синтетика Lab (исх./вх.)" : "Lab synthetic (out/in)",
           s->lab_out_delay_ms, s->lab_in_delay_ms);
    ng_put(&k, "%-34s %d ms\n", ru ? "буфер Jitter Shield" : "Jitter Shield presentation",
           s->jitter_presentation_ms);
    ng_put(&k, "%-34s %u (%s %u ms)\n", ru ? "локальные подвисания" : "local stalls",
           s->local_stall_count, ru ? "худшее" : "worst", s->local_stall_worst_ms);

    ng_put(&k, "\n--- %s ---\n", ru ? "Приём" : "Receive health");
    ng_put(&k, "%-34s %llu / %llu / %llu / %llu\n",
           ru ? "принято/потеряно/дубли/переупор." : "accepted/missing/rejected/reordered",
           (unsigned long long)s->recv_accepted,
           (unsigned long long)s->recv_missing,
           (unsigned long long)s->recv_rejected,
           (unsigned long long)s->recv_reordered);
    if (s->loss_permille == NG_NO_VALUE)
        ng_put(&k, "%-34s %s (%llu/%u)\n", ru ? "потери" : "loss",
               ru ? "сбор данных" : "collecting",
               (unsigned long long)s->recv_opportunities,
               (unsigned)NG_MIN_LOSS_OPPORTUNITY);
    else
        ng_put(&k, "%-34s %d.%d %%\n", ru ? "потери" : "loss",
               s->loss_permille / 10, s->loss_permille % 10);
    ng_put(&k, "%-34s %u\n", ru ? "самая длинная серия потерь" : "longest loss burst",
           s->longest_burst);
    ng_put(&k, "%-34s %s ms\n", ru ? "шаг серверного кадра" : "server frame unit",
           ng_num(s->frame_unit_ms, t1, sizeof(t1)));
    ng_put(&k, "%-34s %s ms\n", ru ? "разброс прихода кадров" : "receive variation",
           ng_num(s->receive_variation_ms, t1, sizeof(t1)));
    ng_put(&k, "%-34s %u / %u / %u\n",
           ru ? "FF_CLIENTDROP/PRED/SUPPRESSED" : "FF_CLIENTDROP/PRED/SUPPRESSED",
           s->client_drop_events, s->client_pred_events, s->suppressed_events);

    ng_put(&k, "\n--- %s ---\n", ru ? "Передача" : "Send health");
    ng_put(&k, "%-34s %u B/s (%u %s)\n", ru ? "исходящий трафик" : "outgoing",
           s->out_bytes_per_sec, s->out_packets_per_sec, ru ? "пак/с" : "pps");
    ng_put(&k, "%-34s %u B/s\n", ru ? "полезная часть команд" : "command payload",
           s->out_cmd_payload_per_sec);
    ng_put(&k, "%-34s %d\n", "rate", s->requested_rate);
    ng_put(&k, "%-34s %d\n", "cl_updaterate", s->requested_updaterate);
    if (s->maxpackets_bypassed)
        ng_put(&k, "%-34s %d (%s: %s)\n", "cl_maxpackets", s->requested_maxpackets,
               ru ? "не действует" : "no effective sink",
               s->maxpackets_bypass_reason);
    else
        ng_put(&k, "%-34s %d\n", "cl_maxpackets", s->requested_maxpackets);
    ng_put(&k, "%-34s %d -> %d\n", "cl_packetdup",
           s->requested_packetdup, s->effective_packetdup);

    ng_put(&k, "\n--- %s ---\n", ru ? "Компьютер и домашняя сеть"
                                          : "PC and home network");
    ng_put(&k, "%-34s %s\n", ru ? "постоянный контроль" : "continuous monitor",
           s->host_traffic_monitor ? (ru ? "включён" : "on")
                                   : (ru ? "выключен" : "off"));
    ng_put(&k, "%-34s %s\n", ru ? "анализ приложений" : "application analysis",
           s->host_source_scan_enabled ? (ru ? "включён" : "on")
                                       : (ru ? "выключен" : "off"));
    if (s->host_source_scan_enabled)
        ng_put(&k, "%-34s %s\n", ru ? "состояние анализа" : "analysis state",
               ng_source_status_text(s->host_source_status, ru));
    if (s->host_have_link)
        ng_put(&k, "%-34s %s, %d Mbit/s\n",
               s->host_traffic_physical_carriers
                   ? (ru ? "физический носитель" : "physical traffic carrier")
                   : (ru ? "интерфейс игры" : "game interface"),
               s->host_game_route_virtual && !s->host_traffic_physical_carriers
                   ? "virtual/VPN" : s->host_wireless ? "Wi-Fi" : "Ethernet",
               s->host_link_mbps);
    if (s->host_game_route_local)
        ng_put(&k, "%-34s %s\n", ru ? "игровой маршрут" : "game route",
               ru ? "локальный сервер" : "local server");
    else if (s->host_game_route_virtual)
        ng_put(&k, "%-34s %s\n", ru ? "игровой маршрут" : "game route",
               "virtual/VPN");
    if (s->host_traffic_physical_carriers)
        ng_put(&k, "%-34s %u\n",
               ru ? "физических носителей" : "physical carrier count",
               s->host_traffic_carrier_count);
    if (s->host_have_gateway)
        ng_put(&k, "%-34s %d ms (n=%u)\n",
               ru ? "до роутера" : "gateway RTT",
               s->host_gateway_rtt_ms, s->host_gateway_samples);
    if (s->host_traffic_monitor) {
        ng_put(&k, "%-34s %s\n", ru ? "оценка" : "assessment",
               ng_traffic_text(s->host_traffic_state, ru));
        ng_put(&k, "%-34s %s\n", ru ? "уровень нагрузки" : "traffic load level",
               ng_traffic_load_text(s->host_traffic_load, ru));
        ng_put(&k, "%-34s %u / %u %s\n",
               ru ? "пороги загрузка / отдача" : "receive / transmit thresholds",
               s->host_traffic_rx_threshold / 1024u,
               s->host_traffic_tx_threshold / 1024u,
               ru ? "КиБ/с" : "KiB/s");
        if (s->host_have_bytes)
            ng_put(&k, "%-34s %u / %u %s\n",
                   ru ? "фон загрузка / отдача" : "background receive / transmit",
                   s->host_other_rx_bytes_per_sec / 1024u,
                   s->host_other_tx_bytes_per_sec / 1024u,
                   ru ? "КиБ/с" : "KiB/s");
        if (s->host_source_scanned)
            ng_put(&k, "%-34s 0x%X (%s)\n",
                   ru ? "возможные источники" : "possible-source mask",
                   s->host_source_mask,
                   ru ? "возможные источники с открытым сетевым каналом"
                      : "possible sources with an open network endpoint");
        ng_put(&k, "%-34s %s\n", ru ? "влияние на игру" : "measured game impact",
               ng_impact_text(s->host_traffic_impact, ru));
        ng_put(&k, "%-34s %s\n", ru ? "проверка после паузы" : "pause verification",
               ng_check_text(s->host_traffic_check_state, ru));
        if (s->host_traffic_episode.valid)
            ng_put(&k, "%-34s %u / %u %s, %u samples, source=0x%X\n",
                   ru ? "текущий/последний эпизод" : "current/latest episode",
                   s->host_traffic_episode.peak_rx_bytes_per_sec / 1024u,
                   s->host_traffic_episode.peak_tx_bytes_per_sec / 1024u,
                   ru ? "КиБ/с" : "KiB/s",
                   s->host_traffic_episode.evidence_samples,
                   s->host_traffic_episode.source_mask);
        for (i = 0; i < s->host_traffic_history_count; i++) {
            const ng_traffic_episode_t *e = &s->host_traffic_history[i];
            ng_put(&k, ru
                   ? "  эпизод #%u: %u-%u ms, пик %u/%u КиБ/с, влияние=%s, источник=0x%X\n"
                   : "  episode #%u: %u-%u ms, peak %u/%u KiB/s, impact=%s, source=0x%X\n",
                   i + 1u, e->began_at, e->ended_at,
                   e->peak_rx_bytes_per_sec / 1024u,
                   e->peak_tx_bytes_per_sec / 1024u,
                   ng_impact_text(e->impact, ru), e->source_mask);
        }
    }

    ng_put(&k, "\n--- %s ---\n", ru ? "Предсказание" : "Prediction");
    ng_put(&k, "%-34s %d -> %d\n", "cl_laghax", s->requested_laghax, s->effective_laghax);
    ng_put(&k, "%-34s %d / %d\n", ru ? "коррекции / долг" : "corrections / debt",
           s->laghax_corrections, s->laghax_debt);
    ng_put(&k, "%-34s feel=%d fixedmove=%d predict_mode=%d predict=%s\n",
           ru ? "движение (только чтение)" : "movement (read-only)",
           s->movement_feel_mode, s->fixedmove, s->predict_move_mode,
           ng_yes(s->predict_enabled));

    ng_put(&k, "\n--- %s ---\n", ru ? "Диагнозы" : "Diagnoses");
    if (!s->diag_count)
        ng_put(&k, "%s\n", ru ? "нет активных проблем" : "no active problem");
    for (i = 0; i < s->diag_count; i++) {
        char rb[160];
        ng_put(&k, "%-24s %-11s %s%s\n", ng_diag_name(s->diag[i].id),
               ng_confidence_name(s->diag[i].confidence),
               s->diag[i].synthetic ? (ru ? "[синтетика] " : "[synthetic] ") : "",
               NG_ReasonDisp(s->diag[i].evidence, ru, rb, sizeof(rb)));
    }

    ng_put(&k, "\n--- %s ---\n", ru ? "Рекомендации" : "Recommendations");
    if (!s->plan_count)
        ng_put(&k, "%s\n", ru ? "нет" : "none");
    for (i = 0; i < s->plan_count; i++) {
        const ng_recommendation_t *r = &s->plan[i];
        char rb[160];
        ng_put(&k, "#%u %s %d -> %d  guided=%s automatic=%s%s%s\n",
               r->id, ng_control_cvar(r->control), r->requested_value,
               r->proposed_value, ng_yes(r->may_guided), ng_yes(r->may_automatic),
               r->eligible ? "" : (ru ? "  недоступно: " : "  ineligible: "),
               r->eligible ? "" : NG_ReasonDisp(r->why_ineligible, ru,
                                                rb, sizeof(rb)));
    }

    ng_put(&k, "\n--- %s ---\n", ru ? "Управление" : "Governor");
    ng_put(&k, "%-34s %s\n", ru ? "состояние" : "state",
           NG_GovStateDisp(s->gov_state, ru));
    ng_put(&k, "%-34s %s", ru ? "аренда" : "lease", ng_yes(s->lease_held));
    if (s->lease_held)
        ng_put(&k, " (%s %d -> %d)", ng_control_cvar(s->lease_control),
               s->lease_baseline, s->lease_effective);
    ng_put(&k, "\n%-34s %u / %u\n", ru ? "применено / откачено" : "applied / rolled back",
           s->actions_applied, s->actions_rolled_back);
    {
        char rb[160];
        ng_put(&k, "%-34s %s\n", ru ? "причина" : "reason",
               NG_ReasonDisp(s->gov_reason, ru, rb, sizeof(rb)));
    }

    ng_put(&k, "\n--- %s ---\n", ru ? "Модули" : "Modules");
    ng_put(&k, "%-34s %s\n", "Ping Adaptation",
           s->ping_adapt_present ? s->ping_adapt.compact_label : "n/a");
    {
        char rb[160];
        ng_put(&k, "%-34s %s (%d%%)%s%s\n", "NetAutoPort",
               s->autoport_scanning ? (ru ? "скан" : "scanning")
             : Cvar_VariableInteger("cl_net_clientport_autoprobe")
                                    ? (ru ? "включён, ожидает" : "on, waiting")
                                    : (ru ? "отключён" : "off"),
               s->autoport_percent < 0 ? 0 : s->autoport_percent,
               s->autoport_reason[0] ? ", " : "",
               NG_ReasonDisp(s->autoport_reason, ru, rb, sizeof(rb)));
    }
    ng_put(&k, "%-34s %s, %d ms, %s=%u\n", "Jitter Shield",
           ng_yes(s->jitter_enabled), s->jitter_buffer_ms,
           ru ? "дорожек" : "lanes", s->jitter_lanes_active);
    ng_put(&k, "%-34s state=%d attempts=%u verdict=%s\n", "Connection Guardian",
           s->guardian_state, s->guardian_attempts,
           NG_GuardVerdictDisp(s->guardian_verdict, ru));
    ng_put(&k, "%-34s %s seed=%u dropped=%llu delayed=%llu\n", "Network Lab",
           s->lab_armed ? (ru ? "ВКЛЮЧЁН (СИНТЕТИКА)" : "ARMED (SYNTHETIC)")
                        : (ru ? "выкл" : "stopped"),
           s->lab_seed_used, (unsigned long long)s->lab_dropped,
           (unsigned long long)s->lab_delayed);

    ng_put(&k, "\n--- %s ---\n", ru ? "Структурные счётчики" : "Structural counters");
    ng_put(&k, "transport=%llu wire=%llu ack=%llu recv=%llu analyze=%llu publish=%llu\n",
           (unsigned long long)s->off_transport_calls,
           (unsigned long long)s->off_wire_stamps,
           (unsigned long long)s->off_ack_samples,
           (unsigned long long)s->off_recv_events,
           (unsigned long long)s->off_analyze_ticks,
           (unsigned long long)s->off_publish_ticks);
    ng_put(&k, "queue=%llu alloc=%llu file=%llu override=%llu presdelay=%llu reconnect=%llu\n",
           (unsigned long long)s->off_queue_copies,
           (unsigned long long)s->off_allocations,
           (unsigned long long)s->off_file_writes,
           (unsigned long long)s->off_overrides,
           (unsigned long long)s->off_presentation_delay,
           (unsigned long long)s->off_reconnects);

    if (k.truncated)
        ng_put(&k, "\n[%s]\n", ru ? "отчёт обрезан по границе буфера"
                                  : "report truncated at the buffer bound");
    return k.len;
}

/* ======================================================================
 * JSON — versioned schema, stable field names
 * ====================================================================== */

/* Schema 2 adds the `guidance` object (corrective TZ 6.8): machine ids,
 * enums and numbers ONLY — an older reader must notice the version, and
 * translated text is never machine authority. */
#define NG_REPORT_SCHEMA    2

size_t NG_Report_BuildJson(char *buf, size_t size,
                           const network_god_snapshot_t *s)
{
    ng_sink_t k = { buf, size, 0, false };
    unsigned i;

    if (!buf || !size)
        return 0;
    buf[0] = 0;
    if (!s)
        return 0;

    ng_put(&k, "{\n  \"schema\": %d,\n  \"product\": \"q2prox-network-god\",\n",
           NG_REPORT_SCHEMA);
    ng_put(&k, "  \"build\": ");
    ng_json_string(&k, com_version->string);
    ng_put(&k, ",\n  \"guidance\": {\n    \"primary_id\": %d,\n    \"items\": [",
           s->guidance.primary >= 0 && s->guidance.primary < s->guidance.count
               ? (int)s->guidance.item[s->guidance.primary].id : 0);
    {
        int gi;
        for (gi = 0; gi < s->guidance.count; gi++) {
            const ng_guid_item_t *g = &s->guidance.item[gi];
            ng_put(&k, "%s\n      {\"id\": %d, \"state\": %d, \"role\": %d, "
                       "\"actor\": %d, \"diag\": %d, \"action\": %d, "
                       "\"page\": %d, \"msg\": %d, \"blocked\": %d, "
                       "\"verify_target\": %d, \"verify_window_ms\": %u, "
                       "\"args\": [%d, %d, %d, %d]}",
                   gi ? "," : "",
                   (int)g->id, (int)g->state, (int)g->role, (int)g->actor,
                   (int)g->diag, (int)g->action, (int)g->page, (int)g->msg,
                   (int)g->blocked_reason, g->verify_target,
                   g->verify_window_ms,
                   g->args[0], g->args[1], g->args[2], g->args[3]);
        }
    }
    ng_put(&k, "\n    ]\n  }");
    ng_put(&k, ",\n  \"identity\": {\n");
    ng_put(&k, "    \"generation\": %u,\n", s->generation);
    ng_put(&k, "    \"endpoint\": ");
    ng_json_string(&k, s->endpoint_redacted);
    ng_put(&k, ",\n    \"endpoint_literal\": ");
    if (s->endpoint_literal[0])
        ng_json_string(&k, s->endpoint_literal);
    else
        ng_put(&k, "null");
    ng_put(&k, ",\n    \"protocol\": %d,\n    \"mod\": ", s->protocol);
    ng_json_string(&k, s->mod);
    ng_put(&k, ",\n    \"demo\": %s,\n    \"loopback\": %s\n  },\n",
           ng_jbool(s->demo), ng_jbool(s->loopback));

    ng_put(&k, "  \"latency_ledger\": {\n");
    ng_put(&k, "    \"real_rtt\": { \"count\": %u, \"median_ms\": %d, \"min_ms\": %d, "
               "\"p95_ms\": %d, \"p99_ms\": %d, \"published\": %s },\n",
           s->real.count, s->real.median_ms, s->real.min_ms, s->real.p95_ms,
           s->real.p99_ms, ng_jbool(s->real.have_median));
    ng_put(&k, "    \"effective_rtt\": { \"count\": %u, \"median_ms\": %d, "
               "\"current_ms\": %d, \"published\": %s },\n",
           s->effective.count, s->effective.median_ms, s->effective_current_ms,
           ng_jbool(s->effective.have_median));
    ng_put(&k, "    \"ping_adaptation_delay_ms\": %d,\n", s->ping_adapt_effective_ms);
    ng_put(&k, "    \"lab_synthetic_out_ms\": %d,\n", s->lab_out_delay_ms);
    ng_put(&k, "    \"lab_synthetic_in_ms\": %d,\n", s->lab_in_delay_ms);
    ng_put(&k, "    \"jitter_presentation_ms\": %d,\n", s->jitter_presentation_ms);
    ng_put(&k, "    \"local_stalls\": %u,\n", s->local_stall_count);
    ng_put(&k, "    \"local_stall_worst_ms\": %u\n  },\n", s->local_stall_worst_ms);

    ng_put(&k, "  \"receive\": { \"accepted\": %llu, \"missing\": %llu, "
               "\"rejected\": %llu, \"reordered\": %llu, \"duplicates\": %llu, "
               "\"opportunities\": %llu, \"loss_permille\": %d, \"longest_burst\": %u, "
               "\"inter_burst_ms\": %d, \"frame_unit_ms\": %d, \"variation_ms\": %d },\n",
           (unsigned long long)s->recv_accepted,
           (unsigned long long)s->recv_missing,
           (unsigned long long)s->recv_rejected,
           (unsigned long long)s->recv_reordered,
           (unsigned long long)s->recv_duplicates,
           (unsigned long long)s->recv_opportunities,
           s->loss_permille, s->longest_burst, s->inter_burst_ms,
           s->frame_unit_ms, s->receive_variation_ms);

    ng_put(&k, "  \"send\": { \"bytes_per_sec\": %u, \"packets_per_sec\": %u, "
               "\"cmd_payload_per_sec\": %u, \"rate\": %d, \"updaterate\": %d, "
               "\"maxpackets_requested\": %d, \"maxpackets_effective\": %d, "
               "\"maxpackets_bypassed\": %s, \"packetdup_requested\": %d, "
               "\"packetdup_effective\": %d },\n",
           s->out_bytes_per_sec, s->out_packets_per_sec, s->out_cmd_payload_per_sec,
           s->requested_rate, s->requested_updaterate, s->requested_maxpackets,
           s->effective_maxpackets, ng_jbool(s->maxpackets_bypassed),
           s->requested_packetdup, s->effective_packetdup);

    ng_put(&k, "  \"host_network\": { \"continuous_monitor\": %s, "
               "\"application_source_scan\": %s, \"traffic_state\": ",
           ng_jbool(s->host_traffic_monitor),
           ng_jbool(s->host_source_scan_enabled));
    ng_json_string(&k, ng_traffic_state_name(s->host_traffic_state));
    ng_put(&k, ", \"traffic_load_level\": ");
    ng_json_string(&k, ng_traffic_load_name(s->host_traffic_load));
    ng_put(&k, ", \"receive_threshold_bytes_per_sec\": %u, "
               "\"transmit_threshold_bytes_per_sec\": %u, "
               "\"physical_carriers\": %s, \"carrier_count\": %u, "
               "\"game_route_local\": %s, \"game_route_virtual\": %s, "
               "\"have_link\": %s, \"wireless\": %s, \"link_mbps\": %d, "
               "\"have_gateway\": %s, \"gateway_rtt_ms\": %d, "
               "\"gateway_samples\": %u, "
               "\"have_bytes\": %s, \"other_rx_bytes_per_sec\": %u, "
               "\"other_tx_bytes_per_sec\": %u, \"source_scan_status\": ",
           s->host_traffic_rx_threshold, s->host_traffic_tx_threshold,
           ng_jbool(s->host_traffic_physical_carriers),
           s->host_traffic_carrier_count,
           ng_jbool(s->host_game_route_local),
           ng_jbool(s->host_game_route_virtual),
           ng_jbool(s->host_have_link), ng_jbool(s->host_wireless),
           s->host_link_mbps, ng_jbool(s->host_have_gateway),
           s->host_gateway_rtt_ms, s->host_gateway_samples,
           ng_jbool(s->host_have_bytes),
           s->host_other_rx_bytes_per_sec, s->host_other_tx_bytes_per_sec);
    ng_json_string(&k, ng_host_scan_status_name(s->host_source_status));
    ng_put(&k, ", \"source_scanned\": %s, \"possible_source_mask\": %u, "
               "\"traffic_impact\": ",
           ng_jbool(s->host_source_scanned), s->host_source_mask);
    ng_json_string(&k, ng_traffic_impact_name(s->host_traffic_impact));
    ng_put(&k, ", \"traffic_check_state\": ");
    ng_json_string(&k, ng_traffic_check_state_name(s->host_traffic_check_state));
    ng_put(&k, " },\n  \"host_traffic_episodes\": [");
    for (i = 0; i < s->host_traffic_history_count; i++) {
        const ng_traffic_episode_t *e = &s->host_traffic_history[i];
        ng_put(&k, "%s{\"began_at_ms\":%u,\"ended_at_ms\":%u,"
                   "\"peak_rx_bytes_per_sec\":%u,\"peak_tx_bytes_per_sec\":%u,"
                   "\"source_mask\":%u,\"evidence_samples\":%u,"
                   "\"degraded_samples\":%u,\"impact\":",
               i ? "," : "", e->began_at, e->ended_at,
               e->peak_rx_bytes_per_sec, e->peak_tx_bytes_per_sec,
               e->source_mask, e->evidence_samples, e->degraded_samples);
        ng_json_string(&k, ng_traffic_impact_name(e->impact));
        ng_put(&k, "}");
    }
    ng_put(&k, "],\n");

    ng_put(&k, "  \"health\": { \"grade\": ");
    ng_json_string(&k, ng_health_name(s->health));
    ng_put(&k, ", \"confidence\": ");
    ng_json_string(&k, ng_confidence_name(s->health_confidence));
    ng_put(&k, ", \"synthetic\": %s },\n", ng_jbool(s->synthetic));

    ng_put(&k, "  \"diagnoses\": [");
    for (i = 0; i < s->diag_count; i++) {
        ng_put(&k, "%s\n    { \"id\": ", i ? "," : "");
        ng_json_string(&k, ng_diag_name(s->diag[i].id));
        ng_put(&k, ", \"confidence\": ");
        ng_json_string(&k, ng_confidence_name(s->diag[i].confidence));
        ng_put(&k, ", \"synthetic\": %s, \"value\": %d, \"evidence\": ",
               ng_jbool(s->diag[i].synthetic), s->diag[i].value);
        ng_json_string(&k, s->diag[i].evidence);
        ng_put(&k, " }");
    }
    ng_put(&k, "%s],\n", s->diag_count ? "\n  " : "");

    ng_put(&k, "  \"recommendations\": [");
    for (i = 0; i < s->plan_count; i++) {
        const ng_recommendation_t *r = &s->plan[i];
        ng_put(&k, "%s\n    { \"id\": %u, \"control\": ", i ? "," : "", r->id);
        ng_json_string(&k, ng_control_cvar(r->control));
        ng_put(&k, ", \"requested\": %d, \"proposed\": %d, \"guided\": %s, "
                   "\"automatic\": %s, \"persistable\": %s, \"eligible\": %s, "
                   "\"why_ineligible\": ",
               r->requested_value, r->proposed_value, ng_jbool(r->may_guided),
               ng_jbool(r->may_automatic), ng_jbool(r->may_persist),
               ng_jbool(r->eligible));
        ng_json_string(&k, r->why_ineligible);
        ng_put(&k, " }");
    }
    ng_put(&k, "%s],\n", s->plan_count ? "\n  " : "");

    ng_put(&k, "  \"governor\": { \"state\": ");
    ng_json_string(&k, ng_gov_state_name(s->gov_state));
    ng_put(&k, ", \"lease_held\": %s, \"control\": ", ng_jbool(s->lease_held));
    ng_json_string(&k, ng_control_cvar(s->lease_control));
    ng_put(&k, ", \"baseline\": %d, \"effective\": %d, \"applied\": %u, "
               "\"rolled_back\": %u, \"reason\": ",
           s->lease_baseline, s->lease_effective, s->actions_applied,
           s->actions_rolled_back);
    ng_json_string(&k, s->gov_reason);
    ng_put(&k, " },\n");

    ng_put(&k, "  \"modules\": {\n");
    ng_put(&k, "    \"ping_adaptation\": { \"present\": %s, \"status\": ",
           ng_jbool(s->ping_adapt_present));
    ng_json_string(&k, s->ping_adapt_present && s->ping_adapt.compact_label
                       ? s->ping_adapt.compact_label : "n/a");
    ng_put(&k, ", \"target_ms\": %d, \"delay_ms\": %d },\n",
           s->ping_adapt_configured_ms, s->ping_adapt_effective_ms);
    ng_put(&k, "    \"autoport\": { \"scanning\": %s, \"percent\": %d, "
               "\"winner_port\": %d, \"winner_rtt_ms\": %d, \"reason\": ",
           ng_jbool(s->autoport_scanning), s->autoport_percent,
           s->autoport_winner_port, s->autoport_winner_rtt_ms);
    ng_json_string(&k, s->autoport_reason);
    ng_put(&k, " },\n");
    ng_put(&k, "    \"jitter_shield\": { \"enabled\": %s, \"auto\": %s, "
               "\"buffer_ms\": %d, \"lanes\": %u, \"flushes\": %u },\n",
           ng_jbool(s->jitter_enabled), ng_jbool(s->jitter_auto),
           s->jitter_buffer_ms, s->jitter_lanes_active, s->jitter_flushes);
    ng_put(&k, "    \"guardian\": { \"state\": %d, \"attempts\": %u, \"verdict\": ",
           s->guardian_state, s->guardian_attempts);
    ng_json_string(&k, ng_guard_verdict_name(s->guardian_verdict));
    ng_put(&k, " },\n");
    ng_put(&k, "    \"lab\": { \"armed\": %s, \"seed\": %u, \"decided\": %llu, "
               "\"dropped\": %llu, \"delayed\": %llu, \"reordered\": %llu, "
               "\"queue_datagrams\": %u, \"queue_bytes\": %u, \"failed_open\": %s }\n  },\n",
           ng_jbool(s->lab_armed), s->lab_seed_used,
           (unsigned long long)s->lab_decided,
           (unsigned long long)s->lab_dropped,
           (unsigned long long)s->lab_delayed,
           (unsigned long long)s->lab_reordered,
           s->lab_queue_count, s->lab_queue_bytes, ng_jbool(s->lab_failed_open));

    ng_put(&k, "  \"structural\": { \"transport_calls\": %llu, \"wire_stamps\": %llu, "
               "\"ack_samples\": %llu, \"recv_events\": %llu, \"analyze_ticks\": %llu, "
               "\"publish_ticks\": %llu, \"queue_copies\": %llu, \"allocations\": %llu, "
               "\"file_writes\": %llu, \"console_lines\": %llu, \"overrides\": %llu, "
               "\"presentation_delay\": %llu, \"reconnects\": %llu, "
               "\"layout_builds\": %llu, \"draw_calls\": %llu },\n",
           (unsigned long long)s->off_transport_calls,
           (unsigned long long)s->off_wire_stamps,
           (unsigned long long)s->off_ack_samples,
           (unsigned long long)s->off_recv_events,
           (unsigned long long)s->off_analyze_ticks,
           (unsigned long long)s->off_publish_ticks,
           (unsigned long long)s->off_queue_copies,
           (unsigned long long)s->off_allocations,
           (unsigned long long)s->off_file_writes,
           (unsigned long long)s->off_console_lines,
           (unsigned long long)s->off_overrides,
           (unsigned long long)s->off_presentation_delay,
           (unsigned long long)s->off_reconnects,
           (unsigned long long)s->off_layout_builds,
           (unsigned long long)s->off_draw_calls);

    ng_put(&k, "  \"truncated\": %s\n}\n", ng_jbool(k.truncated));
    return k.len;
}
