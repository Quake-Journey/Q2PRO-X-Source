/* Engine-local print metadata. No protocol/game-DLL or log-text encoding. */
#pragma once
#include <stddef.h>

typedef enum {
    PRINT_CATEGORY_NONE,
    PRINT_CATEGORY_ENGINE,
    PRINT_CATEGORY_STATUS
} print_category_t;

typedef enum {
    PRINT_SUBSYSTEM_NONE,
    PRINT_SUBSYSTEM_SHADER_PREWARM,
    PRINT_SUBSYSTEM_AVFX_SURFACE_VOLUMES,
    PRINT_SUBSYSTEM_AVFX_JOBS,
    PRINT_SUBSYSTEM_VOICE,
    PRINT_SUBSYSTEM_ITEM_TIMER_AUTH
} print_subsystem_t;

typedef struct {
    print_category_t category;
    size_t prefix_bytes;
    /* Engine-local severity, orthogonal to subsystem styling. */
    enum { PRINT_SEVERITY_NORMAL, PRINT_SEVERITY_WARNING,
           PRINT_SEVERITY_ERROR, PRINT_SEVERITY_DEBUG } severity;
} print_metadata_t;
