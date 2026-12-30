/* multiViewport emulation, step 1. On by default, VK_EMU_MULTIVIEWPORT=0 turns it off.
 * The driver has one viewport, so a pipeline with N viewports becomes N pipelines.
 * Variant i keeps only the vertices whose gl_ViewportIndex is i, and every draw
 * runs once per variant with viewport and scissor i.
 * Covered: index written by the vertex shader, static or dynamic viewport/scissor.
 * Not covered: index written by a geometry shader, gl_ViewportIndex in the fragment
 * shader, gl_Layer from the vertex shader, *WithCount dynamic state, pipeline
 * libraries. Draws are ordered per viewport; VS side effects and queries repeat. */
#ifndef WSI_VK_MULTI_VIEWPORT_H
#define WSI_VK_MULTI_VIEWPORT_H
#include "vk_mv_spirv.h"
#define MV_MAX 16
#define MV_EXT "VK_EXT_shader_viewport_index_layer"

static int wsi_mv_on;
typedef struct mv_mod { VkShaderModule h; uint32_t* code; size_t len; struct mv_mod* next; } mv_mod;
typedef struct mv_pipe { VkPipeline var[MV_MAX]; uint32_t n; int dvp, dsc; struct mv_pipe* next; } mv_pipe;
typedef struct mv_cmd { VkCommandBuffer cb; const mv_pipe* p; VkViewport vp[MV_MAX]; VkRect2D sc[MV_MAX];
                        struct mv_cmd* next; } mv_cmd;
static mv_mod* mv_mods;
static mv_pipe* mv_pipes;
static mv_cmd* mv_cmds;
static pthread_mutex_t mv_mu = PTHREAD_MUTEX_INITIALIZER;

static int wsi_mv_can(VkPhysicalDevice pd) {
    const char* e = getenv("VK_EMU_MULTIVIEWPORT");
    if (e && e[0] == '0') return 0;
    PFN_vkGetPhysicalDeviceFeatures get = (PFN_vkGetPhysicalDeviceFeatures)
        g_real_gipa(g_c->inst, "vkGetPhysicalDeviceFeatures");
    VkPhysicalDeviceFeatures f = {0};
    if (get) get(pd, &f);
    return !f.multiViewport;
}
static void wsi_mv_limits(VkPhysicalDevice pd, VkPhysicalDeviceLimits* l) {
    if (wsi_mv_can(pd)) l->maxViewports = MV_MAX;
}

static PFN_vkVoidFunction mv_next(const char* n) {
    PFN_vkVoidFunction f = wsi_dr_lookup(n);
    if (!f) f = wsi_bc_lookup(n);
    return f ? f : g_real_gipa(g_c->inst, n);
}
#define MV_NEXT(fn, name) static PFN_##fn next; if (!next) next = (PFN_##fn)mv_next(name)

static VkResult VKAPI_CALL wsi_mv_CreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo* ci,
        const VkAllocationCallbacks* a, VkShaderModule* out) {
    MV_NEXT(vkCreateShaderModule, "vkCreateShaderModule");
    /* the driver must not see the viewport index; the original is kept for the rewrite */
    size_t len = 0;
    uint32_t* plain = wsi_mv_rewrite(ci->pCode, ci->codeSize / 4, "main", 0, &len);
    VkShaderModuleCreateInfo c = *ci;
    if (plain) { c.pCode = plain; c.codeSize = len * 4; }
    VkResult r = next(d, &c, a, out);
    free(plain);
    if (!r) {
        mv_mod* m = calloc(1, sizeof *m);
        uint32_t* code = malloc(ci->codeSize);
        if (m && code) {
            memcpy(code, ci->pCode, ci->codeSize);
            m->h = *out; m->code = code; m->len = ci->codeSize / 4;
            pthread_mutex_lock(&mv_mu); m->next = mv_mods; mv_mods = m;
            pthread_mutex_unlock(&mv_mu);
        } else { free(m); free(code); }
    }
    return r;
}
static void VKAPI_CALL wsi_mv_DestroyShaderModule(VkDevice d, VkShaderModule h,
        const VkAllocationCallbacks* a) {
    MV_NEXT(vkDestroyShaderModule, "vkDestroyShaderModule");
    pthread_mutex_lock(&mv_mu);
    for (mv_mod** p = &mv_mods; *p; p = &(*p)->next)
        if ((*p)->h == h) {
            mv_mod* m = *p;
            *p = m->next; free(m->code); free(m);
            break;
        }
    pthread_mutex_unlock(&mv_mu);
    next(d, h, a);
}

static VkShaderModule mv_make(VkDevice d, VkShaderModule vs, const char* entry, uint32_t i) {
    uint32_t* code = NULL;
    size_t len = 0;
    pthread_mutex_lock(&mv_mu);
    for (mv_mod* m = mv_mods; m; m = m->next)
        if (m->h == vs) { code = wsi_mv_rewrite(m->code, m->len, entry, i, &len); break; }
    pthread_mutex_unlock(&mv_mu);
    if (!code) return VK_NULL_HANDLE;
    VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    ci.codeSize = len * 4;
    ci.pCode = code;
    PFN_vkCreateShaderModule mk = (PFN_vkCreateShaderModule)mv_next("vkCreateShaderModule");
    VkShaderModule out = VK_NULL_HANDLE;
    if (mk(d, &ci, NULL, &out)) out = VK_NULL_HANDLE;
    free(code);
    return out;
}

static VkResult VKAPI_CALL wsi_mv_CreateGraphicsPipelines(VkDevice d, VkPipelineCache cache, uint32_t n,
        const VkGraphicsPipelineCreateInfo* in, const VkAllocationCallbacks* a, VkPipeline* out) {
    MV_NEXT(vkCreateGraphicsPipelines, "vkCreateGraphicsPipelines");
    VkResult result = VK_SUCCESS;
    PFN_vkDestroyShaderModule drop = (PFN_vkDestroyShaderModule)mv_next("vkDestroyShaderModule");
    for (uint32_t i = 0; i < n; i++) {
        VkGraphicsPipelineCreateInfo ci = in[i];
        /* a derivative may point into this batch, which is created one by one here */
        ci.flags &= ~(VkPipelineCreateFlags)VK_PIPELINE_CREATE_DERIVATIVE_BIT;
        ci.basePipelineHandle = VK_NULL_HANDLE;
        ci.basePipelineIndex = -1;
        const VkPipelineViewportStateCreateInfo* vps = ci.pViewportState;
        if ((ci.flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) || !vps || ci.stageCount > 6 ||
            (ci.pRasterizationState && ci.pRasterizationState->rasterizerDiscardEnable)) {
            VkResult r = next(d, cache, 1, &ci, a, &out[i]);
            if (r) result = r;
            continue;
        }
        uint32_t nv = vps->viewportCount > MV_MAX ? MV_MAX : vps->viewportCount;
        int dvp = 0, dsc = 0, vi = -1, gs = 0;
        if (ci.pDynamicState)
            for (uint32_t k = 0; k < ci.pDynamicState->dynamicStateCount; k++) {
                if (ci.pDynamicState->pDynamicStates[k] == VK_DYNAMIC_STATE_VIEWPORT) dvp = 1;
                if (ci.pDynamicState->pDynamicStates[k] == VK_DYNAMIC_STATE_SCISSOR) dsc = 1;
            }
        for (uint32_t k = 0; k < ci.stageCount; k++) {
            if (ci.pStages[k].stage == VK_SHADER_STAGE_VERTEX_BIT) vi = (int)k;
            if (ci.pStages[k].stage == VK_SHADER_STAGE_GEOMETRY_BIT) gs = 1;
        }
        VkPipelineShaderStageCreateInfo st[6];
        memcpy(st, ci.pStages, ci.stageCount * sizeof st[0]);
        VkPipelineViewportStateCreateInfo one = *vps;
        if (nv > 1) one.viewportCount = one.scissorCount = 1;
        ci.pViewportState = &one;
        ci.pStages = st;
        mv_pipe* p = calloc(1, sizeof *p);
        uint32_t made = 0;
        for (uint32_t v = 0; v < (nv ? nv : 1) && p; v++) {
            VkShaderModule mod = VK_NULL_HANDLE;
            if (vi >= 0 && !gs) mod = mv_make(d, in[i].pStages[vi].module, in[i].pStages[vi].pName, v);
            if (!mod && v) break;                       /* index not written: viewport 0 only */
            if (mod) st[vi].module = mod;
            if (vps->pViewports && !dvp) one.pViewports = &vps->pViewports[v];
            if (vps->pScissors && !dsc) one.pScissors = &vps->pScissors[v];
            VkPipeline h = VK_NULL_HANDLE;
            VkResult r = next(d, cache, 1, &ci, a, &h);
            if (mod) drop(d, mod, NULL);
            if (r) { if (!v) result = r; break; }
            p->var[v] = h;
            made = v + 1;
        }
        if (gs && nv > 1)
            fprintf(stderr, "vulkan_error:: multiViewport: geometry shader pipelines are not emulated yet\n");
        out[i] = made ? p->var[0] : VK_NULL_HANDLE;
        if (!p) result = VK_ERROR_OUT_OF_HOST_MEMORY;
        if (made > 1) {
            p->n = made; p->dvp = dvp; p->dsc = dsc;
            pthread_mutex_lock(&mv_mu); p->next = mv_pipes; mv_pipes = p;
            pthread_mutex_unlock(&mv_mu);
        } else free(p);
    }
    return result;
}

static void VKAPI_CALL wsi_mv_DestroyPipeline(VkDevice d, VkPipeline h, const VkAllocationCallbacks* a) {
    MV_NEXT(vkDestroyPipeline, "vkDestroyPipeline");
    mv_pipe* x = NULL;
    pthread_mutex_lock(&mv_mu);
    for (mv_pipe** p = &mv_pipes; *p; p = &(*p)->next)
        if ((*p)->var[0] == h) { x = *p; *p = x->next; break; }
    pthread_mutex_unlock(&mv_mu);
    if (x) for (uint32_t i = 1; i < x->n; i++) next(d, x->var[i], a);
    free(x);
    next(d, h, a);
}

static mv_cmd* mv_state(VkCommandBuffer cb) {
    pthread_mutex_lock(&mv_mu);
    mv_cmd* c = mv_cmds;
    while (c && c->cb != cb) c = c->next;
    if (!c && (c = calloc(1, sizeof *c))) { c->cb = cb; c->next = mv_cmds; mv_cmds = c; }
    pthread_mutex_unlock(&mv_mu);
    return c;
}
static VkResult VKAPI_CALL wsi_mv_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo* bi) {
    MV_NEXT(vkBeginCommandBuffer, "vkBeginCommandBuffer");
    mv_cmd* c = mv_state(cb);
    if (c) c->p = NULL;
    return next(cb, bi);
}
static void VKAPI_CALL wsi_mv_CmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline h) {
    MV_NEXT(vkCmdBindPipeline, "vkCmdBindPipeline");
    if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS) {
        mv_cmd* c = mv_state(cb);
        pthread_mutex_lock(&mv_mu);
        const mv_pipe* p = mv_pipes;
        while (p && p->var[0] != h) p = p->next;
        if (c) c->p = p;
        pthread_mutex_unlock(&mv_mu);
    }
    next(cb, bp, h);
}
static void VKAPI_CALL wsi_mv_CmdSetViewport(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkViewport* v) {
    MV_NEXT(vkCmdSetViewport, "vkCmdSetViewport");
    mv_cmd* c = mv_state(cb);
    for (uint32_t i = 0; c && i < n && first + i < MV_MAX; i++) c->vp[first + i] = v[i];
    if (!first && n) next(cb, 0, 1, v);
}
static void VKAPI_CALL wsi_mv_CmdSetScissor(VkCommandBuffer cb, uint32_t first, uint32_t n, const VkRect2D* r) {
    MV_NEXT(vkCmdSetScissor, "vkCmdSetScissor");
    mv_cmd* c = mv_state(cb);
    for (uint32_t i = 0; c && i < n && first + i < MV_MAX; i++) c->sc[first + i] = r[i];
    if (!first && n) next(cb, 0, 1, r);
}

static void mv_select(VkCommandBuffer cb, const mv_cmd* c, uint32_t i) {
    MV_NEXT(vkCmdBindPipeline, "vkCmdBindPipeline");
    next(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, c->p->var[i]);
    if (c->p->dvp) ((PFN_vkCmdSetViewport)mv_next("vkCmdSetViewport"))(cb, 0, 1, &c->vp[i]);
    if (c->p->dsc) ((PFN_vkCmdSetScissor)mv_next("vkCmdSetScissor"))(cb, 0, 1, &c->sc[i]);
}
#define MV_DRAW(fn, params, args)                                                  \
static void VKAPI_CALL wsi_mv_##fn params {                                        \
    MV_NEXT(vk##fn, "vk" #fn);                                                     \
    mv_cmd* c = mv_state(cb);                                                      \
    if (!c || !c->p) { next args; return; }                                        \
    for (uint32_t v = 0; v < c->p->n; v++) { mv_select(cb, c, v); next args; }     \
    mv_select(cb, c, 0);                                                           \
}
MV_DRAW(CmdDraw, (VkCommandBuffer cb, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi),
        (cb, vc, ic, fv, fi))
MV_DRAW(CmdDrawIndexed, (VkCommandBuffer cb, uint32_t n, uint32_t ic, uint32_t first, int32_t vo, uint32_t fi),
        (cb, n, ic, first, vo, fi))
MV_DRAW(CmdDrawIndirect, (VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off, uint32_t n, uint32_t stride),
        (cb, buf, off, n, stride))
MV_DRAW(CmdDrawIndexedIndirect, (VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off, uint32_t n, uint32_t stride),
        (cb, buf, off, n, stride))
MV_DRAW(CmdDrawIndirectCountKHR, (VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off, VkBuffer cnt,
        VkDeviceSize coff, uint32_t n, uint32_t stride), (cb, buf, off, cnt, coff, n, stride))
MV_DRAW(CmdDrawIndexedIndirectCountKHR, (VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off, VkBuffer cnt,
        VkDeviceSize coff, uint32_t n, uint32_t stride), (cb, buf, off, cnt, coff, n, stride))

static PFN_vkVoidFunction wsi_mv_lookup(const char* n) {
    if (!wsi_mv_on) return NULL;
#define MV(f) if (!strcmp(n, "vk" #f)) return (PFN_vkVoidFunction)wsi_mv_##f
    MV(CreateShaderModule); MV(DestroyShaderModule); MV(CreateGraphicsPipelines); MV(DestroyPipeline);
    MV(BeginCommandBuffer); MV(CmdBindPipeline); MV(CmdSetViewport); MV(CmdSetScissor);
    MV(CmdDraw); MV(CmdDrawIndexed); MV(CmdDrawIndirect); MV(CmdDrawIndexedIndirect);
    MV(CmdDrawIndirectCountKHR); MV(CmdDrawIndexedIndirectCountKHR);
#undef MV
    if (!strcmp(n, "vkCmdDrawIndirectCount")) return (PFN_vkVoidFunction)wsi_mv_CmdDrawIndirectCountKHR;
    if (!strcmp(n, "vkCmdDrawIndexedIndirectCount"))
        return (PFN_vkVoidFunction)wsi_mv_CmdDrawIndexedIndirectCountKHR;
    return NULL;
}
#endif
