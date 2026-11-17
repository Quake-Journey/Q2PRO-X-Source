#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#define GLPROBE_MAGIC 0x32545051u
#define GLPROBE_VERSION 2
#define GLPROBE_PROGRAMS 8
#define GLPROBE_DATA_MAX (8 * 1024 * 1024)
/* No pointers/GL handles cross the process boundary. Stage order VS,TCS,TES,FS. */
typedef struct {
    uint32_t offset[4], length[4];
} gl_probe_program_t;
typedef struct {
    uint32_t magic, version, bytes, count;
    int32_t major, minor, profile, flags;
    int32_t x, y, pixel_format;
    char identity[4][256]; /* GL vendor, renderer, version, GLSL */
    gl_probe_program_t program[GLPROBE_PROGRAMS];
    char diagnostic[1024];
    /* bytes of UTF-8 GLSL follow; offsets are relative to this header */
} gl_probe_request_t;

#ifdef _WIN32
bool Sys_GLProbeStart(const gl_probe_request_t *request);
int Sys_GLProbePixelFormat(void);
int Sys_GLProbePoll(char *reason, size_t size); /* 0 pending, 1 pass, -1 fail */
void Sys_GLProbeStop(void);
int Sys_GLProbeChildMain(const char *mapping_name);
#endif
