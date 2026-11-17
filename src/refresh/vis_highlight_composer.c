#include "vis_highlight_composer.h"

#include <string.h>

static float vhc_clamp_alpha(float value)
{
    if (value < 0.0f)
        return 0.0f;
    if (value > 1.0f)
        return 1.0f;
    return value;
}

static vhc_operation_t *vhc_add(vhc_plan_t *plan,
                                const vhc_intent_t *intent,
                                vhc_operation_kind_t kind,
                                float source_alpha,
                                float additive_alpha,
                                unsigned order)
{
    if (plan->operation_count >= VHC_MAX_OPERATIONS) {
        plan->valid = false;
        return NULL;
    }

    vhc_operation_t *op = &plan->operations[plan->operation_count++];
    memset(op, 0, sizeof(*op));
    op->kind = kind;
    op->geometry = intent->physical_geometry;
    op->geometry_identity = intent->geometry_identity;
    op->pose_identity = intent->pose_identity;
    op->source_alpha = vhc_clamp_alpha(source_alpha);
    op->additive_alpha = vhc_clamp_alpha(additive_alpha);
    op->outline_scale = intent->outline_scale;
    op->order = order;
    op->alpha_is_explicit = true;
    op->depth_test = true;
    op->depth_write = false;
    op->fog = true;
    op->bloom = true;
    op->hdr_scene_domain = true;

    if (kind == VHC_OP_FILL || kind == VHC_OP_EMIT_FILL) {
        op->rgb_policy = VHC_RGB_TEXTURED_MATERIAL;
        op->texture_and_material = true;
    } else {
        op->rgb_policy = VHC_RGB_CONSTANT_OUTLINE;
        op->texture_and_material = false;
    }

    op->blend = (kind == VHC_OP_EMIT_FILL || kind == VHC_OP_EMIT_OUTLINE)
              ? VHC_BLEND_ADDITIVE : VHC_BLEND_SRC_ALPHA_OVER;
    return op;
}

vhc_plan_t VHC_Resolve(const vhc_intent_t *intent)
{
    vhc_plan_t plan;
    memset(&plan, 0, sizeof(plan));
    if (!intent || intent->style < VHC_STYLE_OUTLINE ||
        intent->style > VHC_STYLE_OUTLINE_FILL)
        return plan;

    plan.valid = true;
    plan.adapter = VHC_ADAPTER_LEGACY;
    if (intent->batch_requested) {
        if (intent->batch_supports_physical_geometry)
            plan.adapter = VHC_ADAPTER_BATCH;
        else
            plan.fallback = VHC_FALLBACK_BATCH_UNSUPPORTED_GEOMETRY;
    }

    const bool want_outline = intent->style == VHC_STYLE_OUTLINE ||
                              intent->style == VHC_STYLE_OUTLINE_FILL;
    const bool want_fill = intent->style == VHC_STYLE_FILL ||
                           intent->style == VHC_STYLE_OUTLINE_FILL;
    const float outline_alpha = vhc_clamp_alpha(intent->outline_alpha);
    const float fill_alpha = vhc_clamp_alpha(intent->fill_alpha);
    const float emit_outline = vhc_clamp_alpha(intent->emit_outline_alpha);
    const float emit_fill = vhc_clamp_alpha(intent->emit_fill_alpha);
    bool outline_fusable = intent->fusion_requested && emit_outline > 0.0f &&
                            outline_alpha + emit_outline <= 1.0f;
    bool fill_fusable = intent->fusion_requested && emit_fill > 0.0f &&
                         intent->material_alpha_known_opaque &&
                         fill_alpha + emit_fill <= 1.0f;

    /* The current combined renderer adapter fuses the outline/fill pair as
     * one transaction.  Never return a half-fused style-3 plan: that would
     * make completion ownership depend on adapter-specific implicit work. */
    if (want_outline && want_fill && (!outline_fusable || !fill_fusable))
        outline_fusable = fill_fusable = false;

    if (intent->fusion_requested && emit_fill > 0.0f &&
        !intent->material_alpha_known_opaque)
        plan.fallback = VHC_FALLBACK_NON_OPAQUE_FUSION;
    else if (intent->fusion_requested &&
             ((emit_outline > 0.0f && outline_alpha + emit_outline > 1.0f) ||
              (emit_fill > 0.0f && fill_alpha + emit_fill > 1.0f)))
        plan.fallback = VHC_FALLBACK_ALPHA_SUM;

    /* Preserve the accepted order: physical base -> outline -> fill ->
     * additive outline -> additive fill.  Style 3 reuses the exact same
     * outline/fill operations that styles 1 and 2 receive. */
    if (want_outline) {
        vhc_operation_t *op = vhc_add(&plan, intent, VHC_OP_OUTLINE,
                                      outline_alpha, emit_outline, 10);
        if (op && outline_fusable) {
            op->fused_emit = true;
            op->blend = VHC_BLEND_PREMULTIPLIED_OVER;
        }
        plan.semantic_outline_count = 1;
        plan.requested_mask |= VHC_COMPLETION_OUTLINE;
    }
    if (want_fill) {
        vhc_operation_t *op = vhc_add(&plan, intent, VHC_OP_FILL,
                                      fill_alpha, emit_fill, 20);
        if (op && fill_fusable) {
            op->fused_emit = true;
            op->blend = VHC_BLEND_PREMULTIPLIED_OVER;
        }
        plan.semantic_fill_count = 1;
        plan.requested_mask |= VHC_COMPLETION_FILL;
    }
    if (want_outline && emit_outline > 0.0f && !outline_fusable) {
        vhc_add(&plan, intent, VHC_OP_EMIT_OUTLINE, emit_outline, 0.0f, 30);
        plan.requested_mask |= VHC_COMPLETION_EMIT_OUTLINE;
    }
    if (want_fill && emit_fill > 0.0f && !fill_fusable) {
        vhc_add(&plan, intent, VHC_OP_EMIT_FILL, emit_fill, 0.0f, 40);
        plan.requested_mask |= VHC_COMPLETION_EMIT_FILL;
    }

    return plan;
}

unsigned VHC_CompletionBit(vhc_operation_kind_t kind)
{
    switch (kind) {
    case VHC_OP_OUTLINE:      return VHC_COMPLETION_OUTLINE;
    case VHC_OP_FILL:         return VHC_COMPLETION_FILL;
    case VHC_OP_EMIT_OUTLINE: return VHC_COMPLETION_EMIT_OUTLINE;
    case VHC_OP_EMIT_FILL:    return VHC_COMPLETION_EMIT_FILL;
    default:                  return 0;
    }
}

void VHC_CompletionBegin(vhc_completion_t *completion,
                         uint64_t frame_id, uint64_t view_id,
                         uint64_t entity_id, unsigned requested_mask)
{
    if (!completion)
        return;
    memset(completion, 0, sizeof(*completion));
    completion->frame_id = frame_id;
    completion->view_id = view_id;
    completion->entity_id = entity_id;
    completion->requested_mask = requested_mask;
}

bool VHC_CompletionRecord(vhc_completion_t *completion,
                          vhc_operation_kind_t kind)
{
    if (!completion)
        return false;
    const unsigned bit = VHC_CompletionBit(kind);
    if (!bit || !(completion->requested_mask & bit))
        return false;
    if (completion->completed_mask & bit) {
        completion->duplicate_mask |= bit;
        return false;
    }
    completion->completed_mask |= bit;
    return true;
}

bool VHC_CompletionValid(const vhc_completion_t *completion)
{
    return completion && completion->duplicate_mask == 0 &&
           completion->completed_mask == completion->requested_mask;
}

const char *VHC_AdapterName(vhc_adapter_t adapter)
{
    return adapter == VHC_ADAPTER_BATCH ? "batch" : "legacy";
}

const char *VHC_FallbackName(vhc_fallback_t fallback)
{
    switch (fallback) {
    case VHC_FALLBACK_NONE:                       return "none";
    case VHC_FALLBACK_BATCH_UNSUPPORTED_GEOMETRY: return "batch_unsupported_geometry";
    case VHC_FALLBACK_NON_OPAQUE_FUSION:          return "non_opaque_fusion";
    case VHC_FALLBACK_ALPHA_SUM:                  return "alpha_sum";
    default:                                      return "invalid";
    }
}
