/*
 * Q2PRO-X visibility-highlight semantic resolver.
 *
 * This module deliberately has no renderer or OpenGL dependencies.  The
 * client submits semantic intent; renderer adapters ask this resolver for an
 * immutable operation plan before they choose flags, shaders or batching.
 */
#ifndef Q2PROX_VIS_HIGHLIGHT_COMPOSER_H
#define Q2PROX_VIS_HIGHLIGHT_COMPOSER_H

#include <stdbool.h>
#include <stdint.h>

#define VHC_MAX_OPERATIONS 4

typedef enum {
    VHC_STYLE_OUTLINE = 1,
    VHC_STYLE_FILL = 2,
    VHC_STYLE_OUTLINE_FILL = 3
} vhc_style_t;

typedef enum {
    VHC_OP_NONE = 0,
    VHC_OP_OUTLINE,
    VHC_OP_FILL,
    VHC_OP_EMIT_OUTLINE,
    VHC_OP_EMIT_FILL
} vhc_operation_kind_t;

typedef enum {
    VHC_GEOMETRY_MD2 = 1,
    VHC_GEOMETRY_MD3,
    VHC_GEOMETRY_MD5
} vhc_geometry_t;

typedef enum {
    VHC_ADAPTER_LEGACY = 0,
    VHC_ADAPTER_BATCH
} vhc_adapter_t;

typedef enum {
    VHC_FALLBACK_NONE = 0,
    VHC_FALLBACK_BATCH_UNSUPPORTED_GEOMETRY,
    VHC_FALLBACK_NON_OPAQUE_FUSION,
    VHC_FALLBACK_ALPHA_SUM
} vhc_fallback_t;

typedef enum {
    VHC_RGB_CONSTANT_OUTLINE = 0,
    VHC_RGB_TEXTURED_MATERIAL
} vhc_rgb_policy_t;

typedef enum {
    VHC_BLEND_SRC_ALPHA_OVER = 0,
    VHC_BLEND_ADDITIVE,
    VHC_BLEND_PREMULTIPLIED_OVER
} vhc_blend_t;

typedef struct {
    vhc_style_t style;
    float fill_alpha;
    float outline_alpha;
    float emit_fill_alpha;
    float emit_outline_alpha;
    float outline_scale;
    vhc_geometry_t physical_geometry;
    uint64_t geometry_identity;
    uint64_t pose_identity;
    bool batch_requested;
    bool batch_supports_physical_geometry;
    bool fusion_requested;
    bool material_alpha_known_opaque;
} vhc_intent_t;

typedef struct {
    vhc_operation_kind_t kind;
    vhc_geometry_t geometry;
    uint64_t geometry_identity;
    uint64_t pose_identity;
    vhc_rgb_policy_t rgb_policy;
    vhc_blend_t blend;
    float source_alpha;
    float additive_alpha;
    float outline_scale;
    unsigned order;
    bool alpha_is_explicit;
    bool texture_and_material;
    bool fog;
    bool bloom;
    bool hdr_scene_domain;
    bool depth_test;
    bool depth_write;
    bool fused_emit;
} vhc_operation_t;

typedef struct {
    vhc_operation_t operations[VHC_MAX_OPERATIONS];
    unsigned operation_count;
    unsigned semantic_fill_count;
    unsigned semantic_outline_count;
    unsigned requested_mask;
    vhc_adapter_t adapter;
    vhc_fallback_t fallback;
    bool valid;
} vhc_plan_t;

enum {
    VHC_COMPLETION_OUTLINE = 1u << 0,
    VHC_COMPLETION_FILL = 1u << 1,
    VHC_COMPLETION_EMIT_OUTLINE = 1u << 2,
    VHC_COMPLETION_EMIT_FILL = 1u << 3
};

typedef struct {
    uint64_t frame_id;
    uint64_t view_id;
    uint64_t entity_id;
    unsigned requested_mask;
    unsigned completed_mask;
    unsigned duplicate_mask;
} vhc_completion_t;

vhc_plan_t VHC_Resolve(const vhc_intent_t *intent);
unsigned VHC_CompletionBit(vhc_operation_kind_t kind);
void VHC_CompletionBegin(vhc_completion_t *completion,
                         uint64_t frame_id, uint64_t view_id,
                         uint64_t entity_id, unsigned requested_mask);
bool VHC_CompletionRecord(vhc_completion_t *completion,
                          vhc_operation_kind_t kind);
bool VHC_CompletionValid(const vhc_completion_t *completion);
const char *VHC_AdapterName(vhc_adapter_t adapter);
const char *VHC_FallbackName(vhc_fallback_t fallback);

#endif
