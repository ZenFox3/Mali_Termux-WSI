/* multiviewGeometryShader / multiviewTessellationShader emulation.
 * VK_EMU_MVGT=0 turns it off, VK_EMU_MVGT_DUMP=<prefix> writes the new shaders.
 * Active only when the app enables one of the two features and the driver lacks it.
 * Every multiview render pass then becomes a layered one. A pipeline for N views
 * becomes N pipelines: gl_ViewIndex is a constant and a geometry shader (the app's,
 * or a generated pass-through) writes gl_Layer. Every draw runs once per view.
 * Limits: queries inside multiview passes return one sum in the first index only
 * (do not wait on the others), no pipeline libraries, load-op clears cover all
 * layers up to the highest view, draws are ordered per view. */
#ifndef WSI_VK_MULTIVIEW_GEOM_TESS_H
#define WSI_VK_MULTIVIEW_GEOM_TESS_H
#include "vk_mvg_spirv.h"

#define MVG_VIEWS 32

static int wsi_mvg_on;

typedef struct mvg_mod { VkShaderModule h; uint32_t* code; size_t len; struct mvg_mod* next; } mvg_mod;
typedef struct mvg_rp { VkRenderPass h; uint32_t n, *mask; struct mvg_rp* next; } mvg_rp;
typedef struct mvg_pipe { VkPipeline var[MVG_VIEWS]; uint32_t n; struct mvg_pipe* next; } mvg_pipe;
typedef struct mvg_cmd { VkCommandBuffer cb; const mvg_pipe* p; VkRenderPass rp; uint32_t sub, mask;
                         struct mvg_cmd* next; } mvg_cmd;
static mvg_mod* mvg_mods;
static mvg_rp* mvg_rps;
static mvg_pipe* mvg_pipes;
static mvg_cmd* mvg_cmds;
static pthread_mutex_t mvg_mu = PTHREAD_MUTEX_INITIALIZER;

static VkResult VKAPI_CALL wsi_track_CreateRenderPass(VkDevice, const VkRenderPassCreateInfo*,
        const VkAllocationCallbacks*, VkRenderPass*);

static int wsi_mvg_can(VkPhysicalDevice pd) {
    const char* e = getenv("VK_EMU_MVGT");
    if (e && e[0] == '0') return 0;
    PFN_vkGetPhysicalDeviceFeatures2 get2 = (PFN_vkGetPhysicalDeviceFeatures2)
        g_real_gipa(g_c->inst, "vkGetPhysicalDeviceFeatures2");
    if (!get2) get2 = (PFN_vkGetPhysicalDeviceFeatures2)
        g_real_gipa(g_c->inst, "vkGetPhysicalDeviceFeatures2KHR");
    if (!get2) return 0;
    VkPhysicalDeviceMultiviewFeatures mv = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES };
    VkPhysicalDeviceFeatures2 f = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &mv };
    get2(pd, &f);
    return mv.multiview && f.features.geometryShader &&
           (!mv.multiviewGeometryShader || !mv.multiviewTessellationShader);
}

static void wsi_mvg_features(VkPhysicalDevice pd, void* pNext) {
    if (!wsi_mvg_can(pd)) return;
    for (VkBaseOutStructure* p = (VkBaseOutStructure*)pNext; p; p = p->pNext) {
        if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES) {
            VkPhysicalDeviceMultiviewFeatures* m = (VkPhysicalDeviceMultiviewFeatures*)p;
            m->multiviewGeometryShader = m->multiviewTessellationShader = VK_TRUE;
        } else if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES) {
            VkPhysicalDeviceVulkan11Features* m = (VkPhysicalDeviceVulkan11Features*)p;
            m->multiviewGeometryShader = m->multiviewTessellationShader = VK_TRUE;
        }
    }
}

/* did the app ask for one of the two features? */
static int wsi_mvg_wanted(const void* pNext) {
    for (const VkBaseInStructure* p = (const VkBaseInStructure*)pNext; p; p = p->pNext) {
        if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES) {
            const VkPhysicalDeviceMultiviewFeatures* m = (const void*)p;
            if (m->multiviewGeometryShader || m->multiviewTessellationShader) return 1;
        } else if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES) {
            const VkPhysicalDeviceVulkan11Features* m = (const void*)p;
            if (m->multiviewGeometryShader || m->multiviewTessellationShader) return 1;
        }
    }
    return 0;
}

static PFN_vkVoidFunction mvg_next(const char* n) {
    PFN_vkVoidFunction f = wsi_dr_own_lookup(n);
    if (!f) f = wsi_bc_lookup(n);
    return f ? f : g_real_gipa(g_c->inst, n);
}
#define MVG_NEXT(fn, name) static PFN_##fn next; if (!next) next = (PFN_##fn)mvg_next(name)

static uint32_t mvg_layers(uint32_t mask) { return mask ? 32u - (uint32_t)__builtin_clz(mask) : 0; }

/* Puts `repl` (or the following struct when NULL) in place of the first struct of
   type `t` in a chain. Returns the patched link, which the caller restores. */
static const void** mvg_relink(const void** link, VkStructureType t, const void* repl,
                               const void** saved) {
    while (*link) {
        const VkBaseInStructure* p = (const VkBaseInStructure*)*link;
        if (p->sType == t) {
            *saved = p;
            *link = repl ? repl : (const void*)p->pNext;
            return link;
        }
        link = (const void**)(uintptr_t)&p->pNext;
    }
    return NULL;
}
static const void* mvg_find(const void* chain, VkStructureType t) {
    const VkBaseInStructure* p = (const VkBaseInStructure*)chain;
    while (p && p->sType != t) p = p->pNext;
    return p;
}

/* ---------------- shader modules ---------------- */
static void mvg_forget_mod(VkShaderModule h) {      /* mvg_mu held */
    for (mvg_mod** p = &mvg_mods; *p; p = &(*p)->next)
        if ((*p)->h == h) { mvg_mod* m = *p; *p = m->next; free(m->code); free(m); return; }
}
static VkResult VKAPI_CALL wsi_mvg_CreateShaderModule(VkDevice d, const VkShaderModuleCreateInfo* ci,
        const VkAllocationCallbacks* a, VkShaderModule* out) {
    MVG_NEXT(vkCreateShaderModule, "vkCreateShaderModule");
    VkResult r = next(d, ci, a, out);
    if (r) return r;
    mvg_mod* m = calloc(1, sizeof *m);
    uint32_t* code = malloc(ci->codeSize);
    if (!m || !code) { free(m); free(code); return r; }
    memcpy(code, ci->pCode, ci->codeSize);
    m->h = *out; m->code = code; m->len = ci->codeSize / 4;
    pthread_mutex_lock(&mvg_mu);
    mvg_forget_mod(*out);
    m->next = mvg_mods; mvg_mods = m;
    pthread_mutex_unlock(&mvg_mu);
    return r;
}
static void VKAPI_CALL wsi_mvg_DestroyShaderModule(VkDevice d, VkShaderModule h,
        const VkAllocationCallbacks* a) {
    MVG_NEXT(vkDestroyShaderModule, "vkDestroyShaderModule");
    pthread_mutex_lock(&mvg_mu);
    mvg_forget_mod(h);
    pthread_mutex_unlock(&mvg_mu);
    next(d, h, a);
}

/* ---------------- render passes and framebuffers ---------------- */
static void mvg_add_rp(VkRenderPass h, uint32_t n, const uint32_t* mask) {
    mvg_rp* r = calloc(1, sizeof *r);
    if (!r || !(r->mask = malloc(n * sizeof *mask))) { free(r); return; }
    memcpy(r->mask, mask, n * sizeof *mask);
    r->h = h; r->n = n;
    pthread_mutex_lock(&mvg_mu); r->next = mvg_rps; mvg_rps = r;
    pthread_mutex_unlock(&mvg_mu);
}
/* view mask of a subpass; sub == UINT32_MAX: union of all subpasses */
static uint32_t mvg_rp_mask(VkRenderPass h, uint32_t sub) {
    uint32_t m = 0;
    pthread_mutex_lock(&mvg_mu);
    for (mvg_rp* r = mvg_rps; r; r = r->next)
        if (r->h == h) {
            for (uint32_t i = 0; i < r->n; i++)
                if (sub == UINT32_MAX || sub == i) m |= r->mask[i];
            break;
        }
    pthread_mutex_unlock(&mvg_mu);
    return m;
}

static VkResult VKAPI_CALL wsi_mvg_CreateRenderPass(VkDevice d, const VkRenderPassCreateInfo* ci,
        const VkAllocationCallbacks* a, VkRenderPass* out) {
    MVG_NEXT(vkCreateRenderPass, "vkCreateRenderPass");
    const VkRenderPassMultiviewCreateInfo* mv =
        mvg_find(ci->pNext, VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO);
    if (!mv || !mv->subpassCount) return wsi_track_CreateRenderPass(d, ci, a, out);
    VkRenderPassCreateInfo c = *ci;
    VkSubpassDependency* dep = malloc((ci->dependencyCount + 1) * sizeof *dep);
    if (!dep) return VK_ERROR_OUT_OF_HOST_MEMORY;
    for (uint32_t i = 0; i < ci->dependencyCount; i++) {
        dep[i] = ci->pDependencies[i];
        dep[i].dependencyFlags &= ~(VkDependencyFlags)VK_DEPENDENCY_VIEW_LOCAL_BIT;
    }
    c.pDependencies = dep;
    const void* saved = NULL;
    const void** link = mvg_relink(&c.pNext, VK_STRUCTURE_TYPE_RENDER_PASS_MULTIVIEW_CREATE_INFO,
                                   NULL, &saved);
    VkResult r = next(d, &c, a, out);
    if (link) *link = saved;
    if (!r) mvg_add_rp(*out, mv->subpassCount, mv->pViewMasks);
    free(dep);
    return r;
}

#define MVG_RP2(fn)                                                                       \
static VkResult VKAPI_CALL wsi_mvg_##fn(VkDevice d, const VkRenderPassCreateInfo2* ci,    \
        const VkAllocationCallbacks* a, VkRenderPass* out) {                              \
    MVG_NEXT(vk##fn, "vk" #fn);                                                           \
    return mvg_rp2(next, d, ci, a, out);                                                  \
}
static VkResult mvg_rp2(PFN_vkCreateRenderPass2 next, VkDevice d, const VkRenderPassCreateInfo2* ci,
        const VkAllocationCallbacks* a, VkRenderPass* out) {
    VkRenderPassCreateInfo2 c = *ci;
    VkSubpassDescription2* sp = malloc((ci->subpassCount + 1) * sizeof *sp);
    VkSubpassDependency2* dep = malloc((ci->dependencyCount + 1) * sizeof *dep);
    uint32_t* mask = calloc(ci->subpassCount + 1, sizeof *mask);
    VkResult r = VK_ERROR_OUT_OF_HOST_MEMORY;
    if (sp && dep && mask) {
        uint32_t any = 0;
        for (uint32_t i = 0; i < ci->subpassCount; i++) {
            sp[i] = ci->pSubpasses[i];
            any |= mask[i] = sp[i].viewMask;
            sp[i].viewMask = 0;
        }
        for (uint32_t i = 0; i < ci->dependencyCount; i++) {
            dep[i] = ci->pDependencies[i];
            if (any) {
                dep[i].viewOffset = 0;
                dep[i].dependencyFlags &= ~(VkDependencyFlags)VK_DEPENDENCY_VIEW_LOCAL_BIT;
            }
        }
        c.pSubpasses = sp;
        c.pDependencies = dep;
        c.correlatedViewMaskCount = 0;
        r = next(d, any ? &c : ci, a, out);
        if (!r && any) mvg_add_rp(*out, ci->subpassCount, mask);
    }
    free(sp); free(dep); free(mask);
    return r;
}
MVG_RP2(CreateRenderPass2)
MVG_RP2(CreateRenderPass2KHR)

static void VKAPI_CALL wsi_mvg_DestroyRenderPass(VkDevice d, VkRenderPass h,
        const VkAllocationCallbacks* a) {
    MVG_NEXT(vkDestroyRenderPass, "vkDestroyRenderPass");
    pthread_mutex_lock(&mvg_mu);
    for (mvg_rp** p = &mvg_rps; *p; p = &(*p)->next)
        if ((*p)->h == h) { mvg_rp* r = *p; *p = r->next; free(r->mask); free(r); break; }
    pthread_mutex_unlock(&mvg_mu);
    next(d, h, a);
}

static VkResult VKAPI_CALL wsi_mvg_CreateFramebuffer(VkDevice d, const VkFramebufferCreateInfo* ci,
        const VkAllocationCallbacks* a, VkFramebuffer* out) {
    MVG_NEXT(vkCreateFramebuffer, "vkCreateFramebuffer");
    VkFramebufferCreateInfo c = *ci;
    uint32_t m = mvg_rp_mask(ci->renderPass, UINT32_MAX);
    if (m) c.layers = mvg_layers(m);
    return next(d, &c, a, out);
}

/* ---------------- pipelines ---------------- */
typedef struct {
    VkPipelineShaderStageCreateInfo st[6];
    VkShaderModule made[6];
    uint32_t ns, nmade;
} mvg_stages;

static VkShaderModule mvg_module(VkDevice d, uint32_t* code, size_t len, uint32_t stage, uint32_t view) {
    const char* dump = getenv("VK_EMU_MVGT_DUMP");
    if (dump && *dump) {
        char path[512];
        snprintf(path, sizeof path, "%s.%u.view%u.spv", dump, stage, view);
        FILE* f = fopen(path, "wb");
        if (f) { fwrite(code, 4, len, f); fclose(f); }
    }
    VkShaderModuleCreateInfo ci = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    ci.codeSize = len * 4;
    ci.pCode = code;
    PFN_vkCreateShaderModule mk = (PFN_vkCreateShaderModule)mvg_next("vkCreateShaderModule");
    VkShaderModule out = VK_NULL_HANDLE;
    if (mk(d, &ci, NULL, &out)) out = VK_NULL_HANDLE;
    return out;
}

/* private copy of a stage's SPIR-V (tracked module or inline create info) */
static uint32_t* mvg_code(const VkPipelineShaderStageCreateInfo* s, size_t* len) {
    const uint32_t* src = NULL;
    size_t n = 0;
    uint32_t* code = NULL;
    pthread_mutex_lock(&mvg_mu);
    if (s->module) {
        for (mvg_mod* m = mvg_mods; m; m = m->next)
            if (m->h == s->module) { src = m->code; n = m->len; break; }
    } else {
        const VkShaderModuleCreateInfo* mi =
            mvg_find(s->pNext, VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
        if (mi) { src = mi->pCode; n = mi->codeSize / 4; }
    }
    if (src && (code = malloc(n * 4))) { memcpy(code, src, n * 4); *len = n; }
    pthread_mutex_unlock(&mvg_mu);
    return code;
}

static int mvg_prim(const VkGraphicsPipelineCreateInfo* ci, const uint32_t* tcs, size_t ntcs,
                    const uint32_t* tes, size_t ntes) {
    if (tes) {          /* the tessellator's output; the modes may be in either shader */
        int lines = 0, points = 0;
        const uint32_t* codes[2] = { tes, tcs };
        size_t lens[2] = { ntes, ntcs };
        for (int k = 0; k < 2; k++) {
            const uint32_t* code = codes[k];
            size_t len = lens[k];
            if (!code) continue;
            FS_EACH(i) {
                if ((code[i] & 0xffff) != 16 || (code[i] >> 16) < 3) continue;
                if (code[i + 2] == 25) lines = 1;               /* Isolines */
                if (code[i + 2] == 10) points = 1;              /* PointMode */
            }
        }
        return points ? MVG_POINTS : lines ? MVG_LINES : MVG_TRIANGLES;
    }
    switch (ci->pInputAssemblyState ? ci->pInputAssemblyState->topology
                                    : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST) {
    case VK_PRIMITIVE_TOPOLOGY_POINT_LIST: return MVG_POINTS;
    case VK_PRIMITIVE_TOPOLOGY_LINE_LIST:
    case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP: return MVG_LINES;
    case VK_PRIMITIVE_TOPOLOGY_LINE_LIST_WITH_ADJACENCY:
    case VK_PRIMITIVE_TOPOLOGY_LINE_STRIP_WITH_ADJACENCY: return MVG_LINES_ADJ;
    case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST_WITH_ADJACENCY:
    case VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP_WITH_ADJACENCY: return MVG_TRIANGLES_ADJ;
    default: return MVG_TRIANGLES;
    }
}

/* stages of the variant for one view; 0 on success */
static int mvg_build_stages(VkDevice d, const VkGraphicsPipelineCreateInfo* ci, uint32_t view,
                            mvg_stages* s) {
    uint32_t* code[6] = {0};
    size_t len[6] = {0};
    int vs = -1, tcs = -1, tes = -1, gs = -1, bad = 0;
    int raster = !(ci->pRasterizationState && ci->pRasterizationState->rasterizerDiscardEnable);
    memset(s, 0, sizeof *s);
    s->ns = ci->stageCount;
    for (uint32_t k = 0; k < s->ns; k++) {
        s->st[k] = ci->pStages[k];
        code[k] = mvg_code(&ci->pStages[k], &len[k]);
        switch (s->st[k].stage) {
        case VK_SHADER_STAGE_VERTEX_BIT: vs = (int)k; break;
        case VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT: tcs = (int)k; break;
        case VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT: tes = (int)k; break;
        case VK_SHADER_STAGE_GEOMETRY_BIT: gs = (int)k; break;
        default: break;
        }
        if (!code[k]) bad = 1;
    }
    for (uint32_t k = 0; !bad && k < s->ns; k++) {
        size_t n = 0;
        int changed = 0;
        uint32_t* x = mvg_view_const(code[k], len[k], view, &n);
        if (x) { free(code[k]); code[k] = x; len[k] = n; changed = 1; }
        if ((int)k == gs && raster) {
            x = mvg_gs_layer(code[k], len[k], s->st[k].pName, view, &n);
            if (x) { free(code[k]); code[k] = x; len[k] = n; changed = 1; }
            else bad = 1;
        }
        if (!changed) continue;
        VkShaderModule m = mvg_module(d, code[k], len[k], k, view);
        if (!m) { bad = 1; break; }
        s->made[s->nmade++] = m;
        s->st[k].module = m;
        /* the inline module, if any, is replaced by the new handle */
        const VkBaseInStructure* head = s->st[k].pNext;
        if (head && head->sType == VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO)
            s->st[k].pNext = head->pNext;
    }
    int last = tes >= 0 ? tes : vs;
    if (!bad && raster && gs < 0 && last >= 0 && s->ns < 6) {
        int prim = mvg_prim(ci, tcs >= 0 ? code[tcs] : NULL, tcs >= 0 ? len[tcs] : 0,
                            tes >= 0 ? code[tes] : NULL, tes >= 0 ? len[tes] : 0);
        size_t n = 0;
        uint32_t* x = mvg_build_gs(code[last], len[last], s->st[last].pName, tes >= 0 ? 2 : 0,
                                   prim, view, &n);
        VkShaderModule m = x ? mvg_module(d, x, n, 9, view) : VK_NULL_HANDLE;
        free(x);
        if (m) {
            VkPipelineShaderStageCreateInfo g = { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO };
            g.stage = VK_SHADER_STAGE_GEOMETRY_BIT;
            g.module = m;
            g.pName = "main";
            g.pSpecializationInfo = s->st[last].pSpecializationInfo;
            s->st[s->ns++] = g;
            s->made[s->nmade++] = m;
        } else bad = 1;
    } else if (raster && gs < 0) bad = 1;
    for (int k = 0; k < 6; k++) free(code[k]);
    return bad;
}

static VkResult VKAPI_CALL wsi_mvg_CreateGraphicsPipelines(VkDevice d, VkPipelineCache cache, uint32_t n,
        const VkGraphicsPipelineCreateInfo* in, const VkAllocationCallbacks* a, VkPipeline* out) {
    MVG_NEXT(vkCreateGraphicsPipelines, "vkCreateGraphicsPipelines");
    PFN_vkDestroyShaderModule drop = (PFN_vkDestroyShaderModule)mvg_next("vkDestroyShaderModule");
    PFN_vkDestroyPipeline kill = (PFN_vkDestroyPipeline)mvg_next("vkDestroyPipeline");
    VkResult result = VK_SUCCESS;
    for (uint32_t i = 0; i < n; i++) {
        VkGraphicsPipelineCreateInfo ci = in[i];
        /* a derivative may point into this batch, which is created one by one here */
        ci.flags &= ~(VkPipelineCreateFlags)VK_PIPELINE_CREATE_DERIVATIVE_BIT;
        ci.basePipelineHandle = VK_NULL_HANDLE;
        ci.basePipelineIndex = -1;
        const VkPipelineRenderingCreateInfo* ri = ci.renderPass ? NULL :
            mvg_find(ci.pNext, VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO);
        uint32_t mask = ci.renderPass ? mvg_rp_mask(ci.renderPass, ci.subpass)
                                      : (ri ? ri->viewMask : 0);
        int lib = (ci.flags & VK_PIPELINE_CREATE_LIBRARY_BIT_KHR) ||
                  mvg_find(ci.pNext, VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR);
        if (!mask || lib || !ci.stageCount || ci.stageCount > 6) {
            if (mask)
                fprintf(stderr, "vulkan_error:: multiview GS/tess: pipeline libraries are not emulated\n");
            VkResult r = next(d, cache, 1, &ci, a, &out[i]);
            if (r) result = r;
            continue;
        }
        VkPipelineRenderingCreateInfo ric;
        const void* saved = NULL;
        const void** link = NULL;
        if (ri) {
            ric = *ri;
            ric.viewMask = 0;
            link = mvg_relink(&ci.pNext, VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
                              &ric, &saved);
        }
        mvg_pipe* p = calloc(1, sizeof *p);
        VkResult r = p ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
        for (uint32_t view = 0; view < MVG_VIEWS && !r; view++) {
            if (!(mask & (1u << view))) continue;
            mvg_stages s;
            VkGraphicsPipelineCreateInfo c = ci;
            if (mvg_build_stages(d, &ci, view, &s)) {
                fprintf(stderr, "vulkan_error:: multiview GS/tess: shader rewrite failed\n");
                r = VK_ERROR_INITIALIZATION_FAILED;
            } else {
                c.pStages = s.st;
                c.stageCount = s.ns;
                r = next(d, cache, 1, &c, a, &p->var[p->n]);
                if (!r) p->n++;
            }
            for (uint32_t k = 0; k < s.nmade; k++) drop(d, s.made[k], NULL);
        }
        if (link) *link = saved;
        if (r) {
            result = r;
            out[i] = VK_NULL_HANDLE;
            if (p) for (uint32_t k = 0; k < p->n; k++) kill(d, p->var[k], a);
            free(p);
            continue;
        }
        out[i] = p->var[0];
        pthread_mutex_lock(&mvg_mu); p->next = mvg_pipes; mvg_pipes = p;
        pthread_mutex_unlock(&mvg_mu);
    }
    return result;
}

static void VKAPI_CALL wsi_mvg_DestroyPipeline(VkDevice d, VkPipeline h, const VkAllocationCallbacks* a) {
    MVG_NEXT(vkDestroyPipeline, "vkDestroyPipeline");
    mvg_pipe* x = NULL;
    pthread_mutex_lock(&mvg_mu);
    for (mvg_pipe** p = &mvg_pipes; h && *p; p = &(*p)->next)
        if ((*p)->var[0] == h) { x = *p; *p = x->next; break; }
    pthread_mutex_unlock(&mvg_mu);
    if (x) for (uint32_t i = 1; i < x->n; i++) next(d, x->var[i], a);
    free(x);
    next(d, h, a);
}

/* ---------------- command buffers ---------------- */
static mvg_cmd* mvg_state(VkCommandBuffer cb) {
    pthread_mutex_lock(&mvg_mu);
    mvg_cmd* c = mvg_cmds;
    while (c && c->cb != cb) c = c->next;
    if (!c && (c = calloc(1, sizeof *c))) { c->cb = cb; c->next = mvg_cmds; mvg_cmds = c; }
    pthread_mutex_unlock(&mvg_mu);
    return c;
}

static VkResult VKAPI_CALL wsi_mvg_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo* bi) {
    MVG_NEXT(vkBeginCommandBuffer, "vkBeginCommandBuffer");
    mvg_cmd* c = mvg_state(cb);
    if (c) { c->p = NULL; c->rp = VK_NULL_HANDLE; c->sub = c->mask = 0; }
    if (!(bi->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT) || !bi->pInheritanceInfo)
        return next(cb, bi);
    const VkCommandBufferInheritanceInfo* inh = bi->pInheritanceInfo;
    if (inh->renderPass) {
        if (c) c->mask = mvg_rp_mask(inh->renderPass, inh->subpass);
        return next(cb, bi);
    }
    const VkCommandBufferInheritanceRenderingInfo* ri =
        mvg_find(inh->pNext, VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO);
    if (!ri || !ri->viewMask) return next(cb, bi);
    if (c) c->mask = ri->viewMask;
    VkCommandBufferInheritanceRenderingInfo ric = *ri;
    ric.viewMask = 0;
    VkCommandBufferInheritanceInfo ic = *inh;
    VkCommandBufferBeginInfo b = *bi;
    b.pInheritanceInfo = &ic;
    const void* saved = NULL;
    const void** link = mvg_relink(&ic.pNext,
        VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_RENDERING_INFO, &ric, &saved);
    VkResult r = next(cb, &b);
    if (link) *link = saved;
    return r;
}

static void mvg_subpass(VkCommandBuffer cb, VkRenderPass rp, uint32_t sub) {
    mvg_cmd* c = mvg_state(cb);
    if (!c) return;
    c->rp = rp; c->sub = sub;
    c->mask = rp ? mvg_rp_mask(rp, sub) : 0;
}
static void VKAPI_CALL wsi_mvg_CmdBeginRenderPass(VkCommandBuffer cb, const VkRenderPassBeginInfo* bi,
        VkSubpassContents sc) {
    MVG_NEXT(vkCmdBeginRenderPass, "vkCmdBeginRenderPass");
    mvg_subpass(cb, bi->renderPass, 0);
    next(cb, bi, sc);
}
static void VKAPI_CALL wsi_mvg_CmdNextSubpass(VkCommandBuffer cb, VkSubpassContents sc) {
    MVG_NEXT(vkCmdNextSubpass, "vkCmdNextSubpass");
    mvg_cmd* c = mvg_state(cb);
    if (c) mvg_subpass(cb, c->rp, c->sub + 1);
    next(cb, sc);
}
static void VKAPI_CALL wsi_mvg_CmdEndRenderPass(VkCommandBuffer cb) {
    MVG_NEXT(vkCmdEndRenderPass, "vkCmdEndRenderPass");
    mvg_subpass(cb, VK_NULL_HANDLE, 0);
    next(cb);
}
#define MVG_PASS2(s)                                                                        \
static void VKAPI_CALL wsi_mvg_CmdBeginRenderPass2##s(VkCommandBuffer cb,                   \
        const VkRenderPassBeginInfo* bi, const VkSubpassBeginInfo* sb) {                    \
    MVG_NEXT(vkCmdBeginRenderPass2##s, "vkCmdBeginRenderPass2" #s);                         \
    mvg_subpass(cb, bi->renderPass, 0);                                                     \
    next(cb, bi, sb);                                                                       \
}                                                                                           \
static void VKAPI_CALL wsi_mvg_CmdNextSubpass2##s(VkCommandBuffer cb,                       \
        const VkSubpassBeginInfo* sb, const VkSubpassEndInfo* se) {                         \
    MVG_NEXT(vkCmdNextSubpass2##s, "vkCmdNextSubpass2" #s);                                 \
    mvg_cmd* c = mvg_state(cb);                                                             \
    if (c) mvg_subpass(cb, c->rp, c->sub + 1);                                              \
    next(cb, sb, se);                                                                       \
}                                                                                           \
static void VKAPI_CALL wsi_mvg_CmdEndRenderPass2##s(VkCommandBuffer cb,                     \
        const VkSubpassEndInfo* se) {                                                       \
    MVG_NEXT(vkCmdEndRenderPass2##s, "vkCmdEndRenderPass2" #s);                             \
    mvg_subpass(cb, VK_NULL_HANDLE, 0);                                                     \
    next(cb, se);                                                                           \
}
MVG_PASS2()
MVG_PASS2(KHR)

#define MVG_RENDERING(s)                                                                    \
static void VKAPI_CALL wsi_mvg_CmdBeginRendering##s(VkCommandBuffer cb,                     \
        const VkRenderingInfo* ri) {                                                        \
    MVG_NEXT(vkCmdBeginRendering##s, "vkCmdBeginRendering" #s);                             \
    mvg_cmd* c = mvg_state(cb);                                                             \
    if (c) { c->rp = VK_NULL_HANDLE; c->mask = ri->viewMask; }                              \
    VkRenderingInfo r = *ri;                                                                \
    if (r.viewMask) { r.layerCount = mvg_layers(r.viewMask); r.viewMask = 0; }              \
    next(cb, &r);                                                                           \
}
MVG_RENDERING()
MVG_RENDERING(KHR)

/* in a multiview pass a clear names layer 0 and means every view */
static void VKAPI_CALL wsi_mvg_CmdClearAttachments(VkCommandBuffer cb, uint32_t na,
        const VkClearAttachment* att, uint32_t nr, const VkClearRect* rects) {
    MVG_NEXT(vkCmdClearAttachments, "vkCmdClearAttachments");
    mvg_cmd* c = mvg_state(cb);
    uint32_t mask = c ? c->mask : 0;
    VkClearRect* r = mask ? malloc((size_t)nr * __builtin_popcount(mask) * sizeof *r) : NULL;
    if (!r) { next(cb, na, att, nr, rects); return; }
    uint32_t o = 0;
    for (uint32_t view = 0; view < MVG_VIEWS; view++) {
        if (!(mask & (1u << view))) continue;
        for (uint32_t i = 0; i < nr; i++) {
            r[o] = rects[i];
            r[o].baseArrayLayer = view;
            r[o++].layerCount = 1;
        }
    }
    next(cb, na, att, o, r);
    free(r);
}

static void VKAPI_CALL wsi_mvg_CmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline h) {
    MVG_NEXT(vkCmdBindPipeline, "vkCmdBindPipeline");
    if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS) {
        mvg_cmd* c = mvg_state(cb);
        pthread_mutex_lock(&mvg_mu);
        const mvg_pipe* p = mvg_pipes;
        while (p && p->var[0] != h) p = p->next;
        if (c) c->p = p;
        pthread_mutex_unlock(&mvg_mu);
    }
    next(cb, bp, h);
}

#define MVG_DRAW(fn, params, args)                                                  \
static void VKAPI_CALL wsi_mvg_##fn params {                                        \
    MVG_NEXT(vk##fn, "vk" #fn);                                                     \
    static PFN_vkCmdBindPipeline bind;                                              \
    if (!bind) bind = (PFN_vkCmdBindPipeline)mvg_next("vkCmdBindPipeline");         \
    mvg_cmd* c = mvg_state(cb);                                                     \
    if (!c || !c->p || c->p->n < 2) { next args; return; }                          \
    for (uint32_t v = 0; v < c->p->n; v++) {                                        \
        bind(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, c->p->var[v]);                    \
        next args;                                                                  \
    }                                                                               \
    bind(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, c->p->var[0]);                        \
}
MVG_DRAW(CmdDraw, (VkCommandBuffer cb, uint32_t vc, uint32_t ic, uint32_t fv, uint32_t fi),
         (cb, vc, ic, fv, fi))
MVG_DRAW(CmdDrawIndexed, (VkCommandBuffer cb, uint32_t n, uint32_t ic, uint32_t first, int32_t vo, uint32_t fi),
         (cb, n, ic, first, vo, fi))
MVG_DRAW(CmdDrawIndirect, (VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off, uint32_t n, uint32_t stride),
         (cb, buf, off, n, stride))
MVG_DRAW(CmdDrawIndexedIndirect, (VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off, uint32_t n, uint32_t stride),
         (cb, buf, off, n, stride))
MVG_DRAW(CmdDrawIndirectCount, (VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off, VkBuffer cnt,
         VkDeviceSize coff, uint32_t n, uint32_t stride), (cb, buf, off, cnt, coff, n, stride))
MVG_DRAW(CmdDrawIndexedIndirectCount, (VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off, VkBuffer cnt,
         VkDeviceSize coff, uint32_t n, uint32_t stride), (cb, buf, off, cnt, coff, n, stride))
MVG_DRAW(CmdDrawIndirectCountKHR, (VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off, VkBuffer cnt,
         VkDeviceSize coff, uint32_t n, uint32_t stride), (cb, buf, off, cnt, coff, n, stride))
MVG_DRAW(CmdDrawIndexedIndirectCountKHR, (VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off, VkBuffer cnt,
         VkDeviceSize coff, uint32_t n, uint32_t stride), (cb, buf, off, cnt, coff, n, stride))

static PFN_vkVoidFunction wsi_mvg_lookup(const char* n) {
    if (!wsi_mvg_on) return NULL;
    PFN_vkVoidFunction f = NULL;
#define MVG(x) if (!f && !strcmp(n, "vk" #x)) f = (PFN_vkVoidFunction)wsi_mvg_##x
    MVG(CreateShaderModule); MVG(DestroyShaderModule);
    MVG(CreateRenderPass); MVG(CreateRenderPass2); MVG(CreateRenderPass2KHR); MVG(DestroyRenderPass);
    MVG(CreateFramebuffer); MVG(CreateGraphicsPipelines); MVG(DestroyPipeline);
    MVG(BeginCommandBuffer);
    MVG(CmdBeginRenderPass); MVG(CmdNextSubpass); MVG(CmdEndRenderPass);
    MVG(CmdBeginRenderPass2); MVG(CmdNextSubpass2); MVG(CmdEndRenderPass2);
    MVG(CmdBeginRenderPass2KHR); MVG(CmdNextSubpass2KHR); MVG(CmdEndRenderPass2KHR);
    MVG(CmdBeginRendering); MVG(CmdBeginRenderingKHR);
    MVG(CmdClearAttachments); MVG(CmdBindPipeline);
    MVG(CmdDraw); MVG(CmdDrawIndexed); MVG(CmdDrawIndirect); MVG(CmdDrawIndexedIndirect);
    MVG(CmdDrawIndirectCount); MVG(CmdDrawIndexedIndirectCount);
    MVG(CmdDrawIndirectCountKHR); MVG(CmdDrawIndexedIndirectCountKHR);
#undef MVG
    /* never offer an entry point that nothing below implements */
    return f && mvg_next(n) ? f : NULL;
}
#endif
