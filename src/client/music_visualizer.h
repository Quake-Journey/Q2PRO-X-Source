#pragma once
#include <stdbool.h>

void MusicViz_Init(void);
void MusicViz_Reset(void);
void MusicViz_Shutdown(void);
bool MusicViz_Enabled(void);
/* Only accepted output-queue frames, containing the ONLINE bus contribution.
 * Called on the client thread; never the download/decoder worker. */
void MusicViz_Submit(int count, int rate, int width, int channels,
                     const void *pcm, float gain);
void MusicViz_Draw(int width, int height);
