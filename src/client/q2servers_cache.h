#pragma once
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#define Q2SC_MAX 1024
typedef struct { uint8_t ip[4]; uint16_t port; } q2sc_address_t;
bool Q2SC_Binary(const unsigned char *data, size_t size, q2sc_address_t *out, int *count);
bool Q2SC_JSON(const char *text, size_t size, q2sc_address_t *out, int *count);
bool Q2SC_Source(const char *url);
void Q2SC_Start(const char *url);
void Q2SC_Cancel(void);
bool Q2SC_Pending(void);
/* -1 pending, 0 failed, positive validated address count. */
int Q2SC_Poll(const q2sc_address_t **addresses);
bool Q2SC_UsingCache(void);
