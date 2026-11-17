/*
Copyright (C) 2007-2008 Andrey Nazarov

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program; if not, write to the Free Software Foundation, Inc.,
51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
*/

//
// snd_sdl.c
//

#include "shared/shared.h"
#include "common/zone.h"
#include "client/sound/dma.h"
#include <SDL.h>

static void Filler(void *userdata, Uint8 *stream, int len)
{
    int bps = dma.samplebits / 8;  // bytes per sample (2 for s16, 4 for float32)
    int size = dma.samples * bps;
    int pos = dma.samplepos * bps;
    int wrapped = pos + len - size;

    if (wrapped < 0) {
        memcpy(stream, dma.buffer + pos, len);
        dma.samplepos += len / bps;
    } else {
        int remaining = size - pos;
        memcpy(stream, dma.buffer + pos, remaining);
        memcpy(stream + remaining, dma.buffer, wrapped);
        dma.samplepos = wrapped / bps;
    }
}

static void Shutdown(void)
{
    Com_Printf("Shutting down SDL audio.\n");

    SDL_CloseAudio();
    SDL_QuitSubSystem(SDL_INIT_AUDIO);

    Z_Freep(&dma.buffer);
}

static sndinitstat_t Init(void)
{
    SDL_AudioSpec desired, obtained;
    int ret;

    ret = SDL_InitSubSystem(SDL_INIT_AUDIO);
    if (ret == -1) {
        Com_EPrintf("Couldn't initialize SDL audio: %s\n", SDL_GetError());
        return SIS_FAILURE;
    }

    memset(&desired, 0, sizeof(desired));
    switch (s_khz->integer) {
    case 96:
        desired.freq = 96000;
        break;
    case 48:
        desired.freq = 48000;
        break;
    case 44:
        desired.freq = 44100;
        break;
    case 22:
        desired.freq = 22050;
        break;
    default:
        desired.freq = 11025;
        break;
    }

    // Prefer float32 output when s_sampleformat is "float32".
    cvar_t *sfmt = Cvar_Get("s_sampleformat", "auto", CVAR_ARCHIVE);
    bool want_float = sfmt && !Q_stricmp(sfmt->string, "float32");

    desired.format = want_float ? AUDIO_F32LSB : AUDIO_S16LSB;
    desired.samples = 512;
    desired.channels = 2;
    desired.callback = Filler;
    ret = SDL_OpenAudio(&desired, &obtained);

    // If float32 was requested but failed, retry with s16.
    if (ret == -1 && want_float) {
        desired.format = AUDIO_S16LSB;
        ret = SDL_OpenAudio(&desired, &obtained);
        want_float = false;
    }

    if (ret == -1) {
        Com_EPrintf("Couldn't open SDL audio: %s\n", SDL_GetError());
        goto fail1;
    }

    if (obtained.format != AUDIO_S16LSB && obtained.format != AUDIO_F32LSB) {
        Com_EPrintf("SDL audio format %d unsupported.\n", obtained.format);
        goto fail2;
    }

    // Float output only supported for stereo. Reject mono float and retry as s16.
    if (obtained.format == AUDIO_F32LSB && obtained.channels == 1) {
        SDL_CloseAudio();
        desired.format = AUDIO_S16LSB;
        ret = SDL_OpenAudio(&desired, &obtained);
        if (ret == -1) {
            Com_EPrintf("Couldn't reopen SDL audio as s16: %s\n", SDL_GetError());
            goto fail1;
        }
    }

    if (obtained.channels != 1 && obtained.channels != 2) {
        Com_EPrintf("SDL audio channels %d unsupported.\n", obtained.channels);
        goto fail2;
    }

    dma.speed = obtained.freq;
    dma.channels = obtained.channels;
    dma.samples = 0x8000 * obtained.channels;
    dma.submission_chunk = 1;
    dma.samplebits = (obtained.format == AUDIO_F32LSB) ? 32 : 16;
    dma.buffer = Z_Mallocz(dma.samples * (dma.samplebits / 8));
    dma.samplepos = 0;

    Com_Printf("Using SDL audio driver: %s\n", SDL_GetCurrentAudioDriver());

    SDL_PauseAudio(0);

    return SIS_SUCCESS;

fail2:
    SDL_CloseAudio();
fail1:
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    return SIS_FAILURE;
}

static void BeginPainting(void)
{
    SDL_LockAudio();
}

static void Submit(void)
{
    SDL_UnlockAudio();
}

static void Activate(bool active)
{
    if (active) {
        SDL_PauseAudio(0);
    } else {
        SDL_PauseAudio(1);
    }
}

const snddma_driver_t snddma_sdl = {
    .name = "sdl",
    .init = Init,
    .shutdown = Shutdown,
    .begin_painting = BeginPainting,
    .submit = Submit,
    .activate = Activate,
};
