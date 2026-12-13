#pragma once
#include "client.h"

void Trail_Init(void);
void Trail_Clear(void);
bool Trail_Rail(const vec3_t start, const vec3_t end, bool wall_allowed);
bool Trail_Rocket(centity_t *ent, const vec3_t end);
void Trail_Blast(const vec3_t pos);
void Trail_Render(refdef_t *fd, bool entities, bool particles);
bool Trail_Preview(bool rocket, unsigned realtime, int x, int y, int w, int h);
