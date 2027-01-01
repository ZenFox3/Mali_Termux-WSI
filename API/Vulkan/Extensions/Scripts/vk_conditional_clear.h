/* Conditional vkCmdClearAttachments: each rect becomes a conditional indirect draw.
 * Color comes from the blend constants and depth from the viewport range, so only the graphics
 * pipeline, viewport 0, scissor 0, blend constants and stencil state have to be restored.
 * Stays unconditional: resumed dynamic rendering, layers other than 0, formats without blending
 * (integer, some 32-bit float), more than 4 color attachments, secondary command buffers. */
#ifndef WSI_VK_CONDITIONAL_CLEAR_H
#define WSI_VK_CONDITIONAL_CLEAR_H

static const uint32_t cr_vs_spv[] =
#include "cr_vs.inc"
;
static const uint32_t cr_fs_spv[] =
#include "cr_fs.inc"
;

#define CR_SUB 8
typedef struct cr_rp { VkRenderPass rp; uint32_t nsub; cr_sub sub[CR_SUB]; struct cr_rp* next; } cr_rp;
typedef struct cr_clp { VkRenderPass rp; uint32_t sub; int color; VkImageAspectFlags aspects;
                        cr_sub key; VkPipeline pipe; struct cr_clp* next; } cr_clp;
/* image -> samples, view -> format and samples */
typedef struct cr_obj { uint64_t h; VkFormat format; VkSampleCountFlagBits samples; struct cr_obj* next; } cr_obj;
static cr_obj* cr_objs[256];
#define CR_SLOT(h) (((h) >> 4 ^ (h) >> 12) & 255)
static cr_rp* cr_rps;
static cr_clp* cr_clps;
static VkPipelineLayout cr_cl_layout;

static void cr_obj_put(uint64_t h, VkFormat format, VkSampleCountFlagBits samples) {
    cr_obj* o = malloc(sizeof *o);
    if (!o) return;
    o->h = h; o->format = format; o->samples = samples;
    pthread_mutex_lock(&cr_mu);
    o->next = cr_objs[CR_SLOT(h)]; cr_objs[CR_SLOT(h)] = o;
    pthread_mutex_unlock(&cr_mu);
}
/* unknown handles (swapchain images) are single sampled */
static cr_obj cr_obj_get(uint64_t h) {
    cr_obj out = { h, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT, NULL };
    pthread_mutex_lock(&cr_mu);
    for (cr_obj* o = cr_objs[CR_SLOT(h)]; o; o = o->next)
        if (o->h == h) { out = *o; break; }
    pthread_mutex_unlock(&cr_mu);
    return out;
}
static void cr_obj_del(uint64_t h) {
    pthread_mutex_lock(&cr_mu);
    for (cr_obj** p = &cr_objs[CR_SLOT(h)]; *p; p = &(*p)->next)
        if ((*p)->h == h) { cr_obj* o = *p; *p = o->next; free(o); break; }
    pthread_mutex_unlock(&cr_mu);
}
static VkResult VKAPI_CALL wsi_cr_CreateImage(VkDevice d, const VkImageCreateInfo* ci,
        const VkAllocationCallbacks* a, VkImage* out) {
    CR_FN(vkCreateImage);
    VkResult r = vkCreateImage_(d, ci, a, out);
    if (!r) cr_obj_put((uint64_t)*out, ci->format, ci->samples);
    return r;
}
static void VKAPI_CALL wsi_cr_DestroyImage(VkDevice d, VkImage img, const VkAllocationCallbacks* a) {
    CR_FN(vkDestroyImage);
    if (img) cr_obj_del((uint64_t)img);
    vkDestroyImage_(d, img, a);
}
static VkResult VKAPI_CALL wsi_cr_CreateImageView(VkDevice d, const VkImageViewCreateInfo* ci,
        const VkAllocationCallbacks* a, VkImageView* out) {
    CR_FN(vkCreateImageView);
    VkResult r = vkCreateImageView_(d, ci, a, out);
    if (!r) cr_obj_put((uint64_t)*out, ci->format, cr_obj_get((uint64_t)ci->image).samples);
    return r;
}
static void VKAPI_CALL wsi_cr_DestroyImageView(VkDevice d, VkImageView v, const VkAllocationCallbacks* a) {
    CR_FN(vkDestroyImageView);
    if (v) cr_obj_del((uint64_t)v);
    vkDestroyImageView_(d, v, a);
}

static VkFormat cr_view(const VkRenderingAttachmentInfoKHR* at, cr_sub* k) {
    if (!at || !at->imageView) return VK_FORMAT_UNDEFINED;
    cr_obj o = cr_obj_get((uint64_t)at->imageView);
    if (o.format) k->samples = o.samples;
    return o.format;
}
static void cr_dynamic_begin(void* cb_state, const VkRenderingInfoKHR* ri) {
    cr_cb* s = cb_state;
    if (!s) return;
    memset(&s->dyn, 0, sizeof s->dyn);
    s->dyn.samples = VK_SAMPLE_COUNT_1_BIT;
    s->dyn.ncolor = ri->colorAttachmentCount;
    s->dyn.view_mask = ri->viewMask;
    for (uint32_t i = 0; i < ri->colorAttachmentCount && i < 4; i++)
        s->dyn.color[i] = cr_view(&ri->pColorAttachments[i], &s->dyn);
    s->dyn.ds = cr_view(ri->pDepthAttachment, &s->dyn);
    s->dyn.stencil = cr_view(ri->pStencilAttachment, &s->dyn);
    s->dynamic = 1;
}

static void cr_rp_add(cr_rp* r) {
    pthread_mutex_lock(&cr_mu);
    r->next = cr_rps; cr_rps = r;
    pthread_mutex_unlock(&cr_mu);
}
static const cr_sub* cr_rp_sub(VkRenderPass rp, uint32_t sub) {
    const cr_sub* out = NULL;
    pthread_mutex_lock(&cr_mu);
    for (cr_rp* r = cr_rps; r; r = r->next)
        if (r->rp == rp) { if (sub < r->nsub) out = &r->sub[sub]; break; }
    pthread_mutex_unlock(&cr_mu);
    return out;
}

/* VkRenderPassCreateInfo and ..Info2 use the same member names */
#define CR_RECORD(ci, out) do {                                                        \
    cr_rp* r = calloc(1, sizeof *r);                                                   \
    if (!r) break;                                                                     \
    r->rp = *(out);                                                                    \
    r->nsub = (ci)->subpassCount < CR_SUB ? (ci)->subpassCount : CR_SUB;               \
    for (uint32_t i = 0; i < r->nsub; i++) {                                           \
        cr_sub* d_ = &r->sub[i];                                                       \
        uint32_t n = (ci)->pSubpasses[i].colorAttachmentCount;                         \
        d_->ncolor = n;                                                                \
        d_->samples = VK_SAMPLE_COUNT_1_BIT;                                           \
        for (uint32_t k = 0; k < n && k < 4; k++) {                                    \
            uint32_t at = (ci)->pSubpasses[i].pColorAttachments[k].attachment;         \
            if (at == VK_ATTACHMENT_UNUSED) continue;                                  \
            d_->color[k] = (ci)->pAttachments[at].format;                              \
            d_->samples = (ci)->pAttachments[at].samples;                              \
        }                                                                              \
        if ((ci)->pSubpasses[i].pDepthStencilAttachment) {                             \
            uint32_t at = (ci)->pSubpasses[i].pDepthStencilAttachment->attachment;     \
            if (at != VK_ATTACHMENT_UNUSED) {                                          \
                d_->ds = (ci)->pAttachments[at].format;                                \
                d_->samples = (ci)->pAttachments[at].samples;                          \
            }                                                                          \
        }                                                                              \
    }                                                                                  \
    cr_rp_add(r);                                                                      \
} while (0)

#define CR_CREATE_RP(f, INFO)                                                          \
static VkResult VKAPI_CALL wsi_cr_##f(VkDevice d, const INFO* ci,                      \
        const VkAllocationCallbacks* a, VkRenderPass* out) {                           \
    CR_FN(vk##f);                                                                      \
    VkResult res = vk##f##_(d, ci, a, out);                                            \
    if (!res) CR_RECORD(ci, out);                                                      \
    return res;                                                                        \
}
CR_CREATE_RP(CreateRenderPass, VkRenderPassCreateInfo)
CR_CREATE_RP(CreateRenderPass2, VkRenderPassCreateInfo2)
CR_CREATE_RP(CreateRenderPass2KHR, VkRenderPassCreateInfo2)

/* rp = 0 drops everything */
static void cr_rp_drop(VkRenderPass rp) {
    CR_FN(vkDestroyPipeline);
    pthread_mutex_lock(&cr_mu);
    for (cr_rp** p = &cr_rps; *p;) {
        cr_rp* r = *p;
        if (!rp || r->rp == rp) { *p = r->next; free(r); } else p = &r->next;
    }
    for (cr_clp** p = &cr_clps; *p;) {
        cr_clp* c = *p;
        if (!rp || c->rp == rp) { *p = c->next; vkDestroyPipeline_(cr_dev, c->pipe, NULL); free(c); }
        else p = &c->next;
    }
    pthread_mutex_unlock(&cr_mu);
}
static void VKAPI_CALL wsi_cr_DestroyRenderPass(VkDevice d, VkRenderPass rp, const VkAllocationCallbacks* a) {
    CR_FN(vkDestroyRenderPass);
    if (rp) cr_rp_drop(rp);
    vkDestroyRenderPass_(d, rp, a);
}
static void cr_clear_destroy(VkDevice d) {
    CR_FN(vkDestroyPipelineLayout);
    cr_rp_drop(VK_NULL_HANDLE);
    if (cr_cl_layout) vkDestroyPipelineLayout_(d, cr_cl_layout, NULL);
    cr_cl_layout = VK_NULL_HANDLE;
}

/* color < 0: depth/stencil pipeline */
static VkPipeline cr_clear_pipe(VkRenderPass rp, uint32_t sub, const cr_sub* s, int color,
        VkImageAspectFlags aspects) {
    VkPipeline out = VK_NULL_HANDLE;
    pthread_mutex_lock(&cr_mu);
    for (cr_clp* c = cr_clps; c; c = c->next)
        if (c->rp == rp && c->sub == sub && c->color == color && c->aspects == aspects &&
            !memcmp(&c->key, s, sizeof *s)) { out = c->pipe; break; }
    pthread_mutex_unlock(&cr_mu);
    if (out) return out;

    CR_FN(vkCreateShaderModule); CR_FN(vkDestroyShaderModule); CR_FN(vkCreatePipelineLayout);
    CR_FN(vkCreateGraphicsPipelines);
    VkPipelineLayoutCreateInfo li = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    if (!cr_cl_layout && vkCreatePipelineLayout_(cr_dev, &li, NULL, &cr_cl_layout)) return out;
    VkShaderModuleCreateInfo mi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    mi.codeSize = sizeof cr_vs_spv; mi.pCode = cr_vs_spv;
    if (vkCreateShaderModule_(cr_dev, &mi, NULL, &vs)) return out;
    mi.codeSize = sizeof cr_fs_spv; mi.pCode = cr_fs_spv;
    if (vkCreateShaderModule_(cr_dev, &mi, NULL, &fs)) { vkDestroyShaderModule_(cr_dev, vs, NULL); return out; }

    VkPipelineShaderStageCreateInfo st[2];
    memset(st, 0, sizeof st);
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vs; st[0].pName = "main";
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = fs; st[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    ms.rasterizationSamples = s->samples;
    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    if (color < 0 && (aspects & VK_IMAGE_ASPECT_DEPTH_BIT)) {
        ds.depthTestEnable = ds.depthWriteEnable = VK_TRUE;
        ds.depthCompareOp = VK_COMPARE_OP_ALWAYS;
    }
    if (color < 0 && (aspects & VK_IMAGE_ASPECT_STENCIL_BIT)) {
        ds.stencilTestEnable = VK_TRUE;
        ds.front.compareOp = VK_COMPARE_OP_ALWAYS;
        ds.front.passOp = ds.front.failOp = ds.front.depthFailOp = VK_STENCIL_OP_REPLACE;
        ds.back = ds.front;
    }
    VkPipelineColorBlendAttachmentState ba[4];
    memset(ba, 0, sizeof ba);
    if (color >= 0) {
        VkPipelineColorBlendAttachmentState* b = &ba[color];
        b->blendEnable = VK_TRUE;
        b->srcColorBlendFactor = VK_BLEND_FACTOR_CONSTANT_COLOR;
        b->srcAlphaBlendFactor = VK_BLEND_FACTOR_CONSTANT_ALPHA;
        b->colorWriteMask = 0xf;   /* dst factors are 0 = ZERO, ops are 0 = ADD */
    }
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    cb.attachmentCount = s->ncolor; cb.pAttachments = ba;
    /* states left dynamic and never set keep the app's values */
    static const VkDynamicState dyn[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR,
        VK_DYNAMIC_STATE_LINE_WIDTH, VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
        VK_DYNAMIC_STATE_DEPTH_BOUNDS, VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
        VK_DYNAMIC_STATE_STENCIL_WRITE_MASK, VK_DYNAMIC_STATE_STENCIL_REFERENCE };
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    dy.dynamicStateCount = sizeof dyn / sizeof *dyn; dy.pDynamicStates = dyn;
    VkGraphicsPipelineCreateInfo gp = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    gp.stageCount = 2; gp.pStages = st; gp.pVertexInputState = &vi; gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vp; gp.pRasterizationState = &rs; gp.pMultisampleState = &ms;
    gp.pDepthStencilState = &ds; gp.pColorBlendState = &cb; gp.pDynamicState = &dy;
    gp.layout = cr_cl_layout; gp.renderPass = rp; gp.subpass = sub;
    VkPipelineRenderingCreateInfoKHR pr = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO_KHR };
    if (!rp) {   /* dynamic rendering, native or emulated below us */
        pr.viewMask = s->view_mask;
        pr.colorAttachmentCount = s->ncolor;
        pr.pColorAttachmentFormats = s->color;
        pr.depthAttachmentFormat = s->ds;
        pr.stencilAttachmentFormat = s->stencil;
        gp.pNext = &pr;
    }
    if (vkCreateGraphicsPipelines_(cr_dev, VK_NULL_HANDLE, 1, &gp, NULL, &out)) out = VK_NULL_HANDLE;
    vkDestroyShaderModule_(cr_dev, vs, NULL);
    vkDestroyShaderModule_(cr_dev, fs, NULL);

    cr_clp* c = out ? calloc(1, sizeof *c) : NULL;
    if (c) {
        c->rp = rp; c->sub = sub; c->color = color; c->aspects = aspects; c->pipe = out;
        memcpy(&c->key, s, sizeof *s);
        pthread_mutex_lock(&cr_mu);
        c->next = cr_clps; cr_clps = c;
        pthread_mutex_unlock(&cr_mu);
    }
    return out;
}

static int cr_blendable(VkFormat f) {
    PFN_vkGetPhysicalDeviceFormatProperties get = (PFN_vkGetPhysicalDeviceFormatProperties)
        g_real_gipa(g_c->inst, "vkGetPhysicalDeviceFormatProperties");
    VkFormatProperties p = { 0, 0, 0 };
    if (get) get(g_c->pd, f, &p);
    return (p.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT) != 0;
}

/* returns 0 if the clear has to be done as the app asked */
static int cr_clear(cr_cb* s, uint32_t na, const VkClearAttachment* at, uint32_t nr, const VkClearRect* rects) {
    const cr_sub* sub = s->rp ? cr_rp_sub(s->rp, s->subpass) : s->dynamic ? &s->dyn : NULL;
    if (!sub || sub->ncolor > 4 || !s->count || na > 8 || (uint64_t)na * nr > s->cap - s->count[0]) return 0;
    VkPipeline pipe[8];
    for (uint32_t r = 0; r < nr; r++)
        if (rects[r].baseArrayLayer || rects[r].layerCount != 1) return 0;
    for (uint32_t a = 0; a < na; a++) {   /* all pipelines first: no half done clears */
        pipe[a] = VK_NULL_HANDLE;
        if (at[a].aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) {
            uint32_t k = at[a].colorAttachment;
            if (k == VK_ATTACHMENT_UNUSED || k >= sub->ncolor || !sub->color[k]) continue;
            if (!cr_blendable(sub->color[k])) return 0;
            pipe[a] = cr_clear_pipe(s->rp, s->subpass, sub, (int)k, at[a].aspectMask);
        } else {
            if (s->rp ? !sub->ds : !(((at[a].aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) && sub->ds) ||
                                    ((at[a].aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT) && sub->stencil))) continue;
            pipe[a] = cr_clear_pipe(s->rp, s->subpass, sub, -1, at[a].aspectMask);
        }
        if (!pipe[a]) return 0;
    }

    CR_FN(vkCmdBindPipeline); CR_FN(vkCmdSetViewport); CR_FN(vkCmdSetScissor);
    CR_FN(vkCmdSetBlendConstants); CR_FN(vkCmdSetStencilReference); CR_FN(vkCmdSetStencilCompareMask);
    CR_FN(vkCmdSetStencilWriteMask); CR_FN(vkCmdDrawIndirect);
    VkCommandBuffer cb = s->cb;
    for (uint32_t a = 0; a < na; a++) {
        if (!pipe[a]) continue;
        const int is_color = (at[a].aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) != 0;
        vkCmdBindPipeline_(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe[a]);
        if (is_color) vkCmdSetBlendConstants_(cb, at[a].clearValue.color.float32);
        else if (at[a].aspectMask & VK_IMAGE_ASPECT_STENCIL_BIT) {
            vkCmdSetStencilReference_(cb, 3, at[a].clearValue.depthStencil.stencil);
            vkCmdSetStencilCompareMask_(cb, 3, 0xff);
            vkCmdSetStencilWriteMask_(cb, 3, 0xff);
        }
        for (uint32_t r = 0; r < nr; r++) {
            const VkRect2D* q = &rects[r].rect;
            float z = at[a].aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT ? at[a].clearValue.depthStencil.depth : 0.0f;
            VkViewport v = { (float)q->offset.x, (float)q->offset.y,
                             (float)q->extent.width, (float)q->extent.height, z, z };
            vkCmdSetViewport_(cb, 0, 1, &v);
            vkCmdSetScissor_(cb, 0, 1, q);
            uint32_t cmd[4] = { 3, 1, 0, 0 };
            VkDeviceSize off = cr_draw_add(s, 1, 4, cmd, 0, 0, 0);
            if (off) vkCmdDrawIndirect_(cb, s->arena->buf, off, 1, CR_ENTRY);
        }
    }

    /* give the app its graphics state back */
    if (s->gpipe) vkCmdBindPipeline_(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, s->gpipe);
    if (s->has & CR_VP) vkCmdSetViewport_(cb, 0, 1, &s->vp);
    if (s->has & CR_SC) vkCmdSetScissor_(cb, 0, 1, &s->sc);
    if (s->has & CR_BC) vkCmdSetBlendConstants_(cb, s->blend);
    for (int f = 0; f < 2; f++) {
        VkStencilFaceFlags face = f ? VK_STENCIL_FACE_BACK_BIT : VK_STENCIL_FACE_FRONT_BIT;
        if (s->has & (CR_SREF << f)) vkCmdSetStencilReference_(cb, face, s->sref[f]);
        if (s->has & (CR_SCMP << f)) vkCmdSetStencilCompareMask_(cb, face, s->scmp[f]);
        if (s->has & (CR_SWR << f)) vkCmdSetStencilWriteMask_(cb, face, s->swr[f]);
    }
    return 1;
}

static void VKAPI_CALL wsi_cr_CmdClearAttachments(VkCommandBuffer cb, uint32_t na,
        const VkClearAttachment* at, uint32_t nr, const VkClearRect* rects) {
    CR_FN(vkCmdClearAttachments);
    cr_cb* s = cr_find(cb);
    if (s && s->active) {
        if (cr_clear(s, na, at, nr, rects)) return;
        static int warned;
        if (!warned++) fprintf(stderr, "vulkan_warning:: this clear is not conditional\n");
    }
    vkCmdClearAttachments_(cb, na, at, nr, rects);
}

/* ---- graphics state that cr_clear changes ---- */
static void VKAPI_CALL wsi_cr_CmdSetViewport(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkViewport* v) {
    CR_FN(vkCmdSetViewport);
    cr_cb* s = cr_find(cb);
    if (s && !first && n) { s->vp = v[0]; s->has |= CR_VP; }
    vkCmdSetViewport_(cb, first, n, v);
}
static void VKAPI_CALL wsi_cr_CmdSetScissor(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkRect2D* r) {
    CR_FN(vkCmdSetScissor);
    cr_cb* s = cr_find(cb);
    if (s && !first && n) { s->sc = r[0]; s->has |= CR_SC; }
    vkCmdSetScissor_(cb, first, n, r);
}
static void VKAPI_CALL wsi_cr_CmdSetBlendConstants(VkCommandBuffer cb, const float c[4]) {
    CR_FN(vkCmdSetBlendConstants);
    cr_cb* s = cr_find(cb);
    if (s) { memcpy(s->blend, c, sizeof s->blend); s->has |= CR_BC; }
    vkCmdSetBlendConstants_(cb, c);
}
#define CR_STENCIL(f, field, bit)                                                      \
static void VKAPI_CALL wsi_cr_##f(VkCommandBuffer cb, VkStencilFaceFlags faces, uint32_t v) { \
    CR_FN(vk##f);                                                                      \
    cr_cb* s = cr_find(cb);                                                            \
    for (int i = 0; s && i < 2; i++)                                                   \
        if (faces & (1u << i)) { s->field[i] = v; s->has |= bit << i; }                \
    vk##f##_(cb, faces, v);                                                            \
}
CR_STENCIL(CmdSetStencilReference, sref, CR_SREF)
CR_STENCIL(CmdSetStencilCompareMask, scmp, CR_SCMP)
CR_STENCIL(CmdSetStencilWriteMask, swr, CR_SWR)

#define CR_NEXT(f, params, args)                                                       \
static void VKAPI_CALL wsi_cr_##f params {                                             \
    CR_FN(vk##f);                                                                      \
    cr_cb* s = cr_find(cb);                                                            \
    if (s) s->subpass++;                                                               \
    vk##f##_ args;                                                                     \
}
CR_NEXT(CmdNextSubpass, (VkCommandBuffer cb, VkSubpassContents c), (cb, c))
CR_NEXT(CmdNextSubpass2, (VkCommandBuffer cb, const VkSubpassBeginInfo* b, const VkSubpassEndInfo* e), (cb, b, e))
CR_NEXT(CmdNextSubpass2KHR, (VkCommandBuffer cb, const VkSubpassBeginInfo* b, const VkSubpassEndInfo* e), (cb, b, e))
#endif
