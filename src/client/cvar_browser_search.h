#pragma once

typedef struct {
    char *query;
    char **alternates;
    int count;
} cb_query_t;

void CBQ_Build(cb_query_t *q, const char *text);
void CBQ_Clear(cb_query_t *q);
void CBQ_AddRussian(cb_query_t *q);
bool CBQ_ContainsCI(const char *text, const char *needle);
bool CBQ_ContainsWordStartCI(const char *text, const char *needle);
bool CBQ_ContainsFAQ(const char *text, const char *needle);
