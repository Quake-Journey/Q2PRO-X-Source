/* Q2PRO-X adaptive health/armor music. Client-owned policy, local audio. */
#pragma once

void HealthAmbient_Init(void);
void HealthAmbient_Shutdown(void);
void HealthAmbient_Frame(void);
void HealthAmbient_OnServerStatus(const netadr_t *from, const char *info);
bool HealthAmbient_InhibitOnline(void);
bool HealthAmbient_Requested(void);
void HealthAmbient_SoundShutdown(void);
void HealthAmbient_Pump(void);

/* Independent producer queues, used only while adaptive music owns the mixer. */
enum { HA_BUS_OGG, HA_BUS_ONLINE, HA_BUS_COUNT };
int HA_MusicNeed(int bus);
int HA_MusicHave(int bus);
bool HA_MusicRaw(int bus, int samples, int rate, int width, int channels,
                 const void *data, float volume);
void HA_MusicDrop(int bus);

void HA_AudioTarget(int target, float gain, float seconds);

bool HA_OnlineSilent(void);

bool HA_MusicMixing(void);

void HA_MusicPause(int bus, bool paused);
