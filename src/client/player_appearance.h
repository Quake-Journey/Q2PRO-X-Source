#pragma once
#include "client.h"

#define PA_SLOTS 8
#define PA_NAMES_SIZE 256
#define PA_LABEL_SIZE 64

typedef struct {
    bool enabled;
    char label[PA_LABEL_SIZE];
    char names[PA_NAMES_SIZE];
    char skin[MAX_QPATH];
    char color[16];  /* empty = inherited; otherwise #RRGGBB */
} player_appearance_t;

void PA_Init(void);
void PA_RefreshAssets(void);
void PA_Read(int slot, player_appearance_t *out);
bool PA_Save(int slot, const player_appearance_t *value, char *error, size_t size);
void PA_Clear(int slot);
int PA_Match(int client_slot);
const clientinfo_t *PA_Clientinfo(int client_slot);
bool PA_Color(int client_slot, color_t *out);

/* Existing explicit-skin asset loader; shared by both override domains. */
void MSO_BuildClientinfo(clientinfo_t *out, const char *skin, bool *valid, const char *label);
