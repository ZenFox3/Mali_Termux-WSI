/* VK_KHR/EXT_vertex_attribute_divisor.
 * Driver has KHR: untouched. Driver has only EXT: KHR is an alias for it.
 * Driver has neither: emulated without shader changes. A binding with divisor != 1
 * gets stride 0, and each direct draw is split where the element changes, with the
 * binding offset moved to (firstInstance + i / divisor) * stride. Cost: about
 * instanceCount / divisor draws (one draw for divisor 0, divisor 1 is untouched).
 * Not covered: indirect draws, vkCmdSetVertexInputEXT, pipeline libraries.
 * gl_BaseInstance differs between the split draws. VK_EMU_DIVISOR=0 turns it off. */
#ifndef WSI_VK_ATTR_DIVISOR_H
#define WSI_VK_ATTR_DIVISOR_H

#define VD_EXT "VK_EXT_vertex_attribute_divisor"
#define VD_KHR "VK_KHR_vertex_attribute_divisor"
#define VD_MAXB 32
enum { VD_NONE, VD_ALIAS, VD_EMU };

static PFN_vkVoidFunction wsi_below_vd(VkDevice d, const char* n);
static int wsi_vd_on;
static VkDevice vd_dev;

typedef struct vd_pipe {
    VkPipeline h; int dyn_stride; uint32_t n;
    struct { uint32_t binding, divisor, stride; } b[VD_MAXB];
    struct vd_pipe* next;
} vd_pipe;
typedef struct vd_cb {
    VkCommandBuffer h; vd_pipe pipe;               /* copy of the bound pipeline, n = 0: none */
    struct { VkBuffer buf; VkDeviceSize off, size, stride; int via2, has_size; } vb[VD_MAXB];
    struct vd_cb* next;
} vd_cb;
static vd_pipe* vd_pipes;
static vd_cb* vd_cbs;
static pthread_mutex_t vd_mu = PTHREAD_MUTEX_INITIALIZER;

#define VD_NEXT(n) PFN_##n next = (PFN_##n)wsi_below_vd(vd_dev, #n)

/* hot path: resolved once per device, not by name on every draw */
static struct {
    PFN_vkCmdDraw draw; PFN_vkCmdDrawIndexed drawi; PFN_vkCmdBindPipeline pipe;
    PFN_vkCmdBindVertexBuffers bvb; PFN_vkCmdBindVertexBuffers2EXT bvb2;
} vd_fn;

static void wsi_vd_device(VkDevice d) {
    vd_dev = d;
    vd_fn.draw = (PFN_vkCmdDraw)wsi_below_vd(d, "vkCmdDraw");
    vd_fn.drawi = (PFN_vkCmdDrawIndexed)wsi_below_vd(d, "vkCmdDrawIndexed");
    vd_fn.pipe = (PFN_vkCmdBindPipeline)wsi_below_vd(d, "vkCmdBindPipeline");
    vd_fn.bvb = (PFN_vkCmdBindVertexBuffers)wsi_below_vd(d, "vkCmdBindVertexBuffers");
    vd_fn.bvb2 = (PFN_vkCmdBindVertexBuffers2EXT)wsi_below_vd(d, "vkCmdBindVertexBuffers2");
    if (!vd_fn.bvb2)
        vd_fn.bvb2 = (PFN_vkCmdBindVertexBuffers2EXT)wsi_below_vd(d, "vkCmdBindVertexBuffers2EXT");
}

static int wsi_vd_mode(VkPhysicalDevice pd) {
    const char* off = getenv("VK_EMU_DIVISOR");
    if (off && off[0] == '0') return VD_NONE;
    PFN_vkEnumerateDeviceExtensionProperties real = (PFN_vkEnumerateDeviceExtensionProperties)
        g_real_gipa(g_c->inst, "vkEnumerateDeviceExtensionProperties");
    uint32_t n = 0;
    if (!real || real(pd, NULL, &n, NULL)) return VD_NONE;
    VkExtensionProperties* x = malloc((n + 1) * sizeof *x);
    if (!x) return VD_NONE;
    int ext = 0, khr = 0;
    real(pd, NULL, &n, x);
    for (uint32_t i = 0; i < n; i++) {
        if (!strcmp(x[i].extensionName, VD_EXT)) ext = 1;
        if (!strcmp(x[i].extensionName, VD_KHR)) khr = 1;
    }
    free(x);
    return khr ? VD_NONE : ext ? VD_ALIAS : VD_EMU;
}

static vd_cb* vd_state(VkCommandBuffer h) {
    pthread_mutex_lock(&vd_mu);
    vd_cb* c = vd_cbs;
    while (c && c->h != h) c = c->next;
    if (!c && (c = calloc(1, sizeof *c))) { c->h = h; c->next = vd_cbs; vd_cbs = c; }
    pthread_mutex_unlock(&vd_mu);
    return c;
}

/* ---- pipelines ---- */
typedef struct {
    VkPipelineVertexInputStateCreateInfo vi;
    VkVertexInputBindingDescription b[VD_MAXB];
    vd_pipe info;
} vd_tmp;

static void vd_patch(const VkGraphicsPipelineCreateInfo* in, VkGraphicsPipelineCreateInfo* ci, vd_tmp* t) {
    const VkPipelineVertexInputStateCreateInfo* vi = in->pVertexInputState;
    if (!vi || vi->vertexBindingDescriptionCount > VD_MAXB) return;
    const VkPipelineVertexInputDivisorStateCreateInfoEXT* ds = NULL;
    for (const VkBaseInStructure* p = (const void*)vi->pNext; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_EXT)
            ds = (const void*)p;
    if (!ds) return;
    if (in->pDynamicState)
        for (uint32_t i = 0; i < in->pDynamicState->dynamicStateCount; i++) {
            VkDynamicState s = in->pDynamicState->pDynamicStates[i];
            if (s == VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE_EXT) t->info.dyn_stride = 1;
            if (s == VK_DYNAMIC_STATE_VERTEX_INPUT_EXT) return;
        }
    memcpy(t->b, vi->pVertexBindingDescriptions,
           vi->vertexBindingDescriptionCount * sizeof t->b[0]);
    for (uint32_t i = 0; i < ds->vertexBindingDivisorCount; i++) {
        uint32_t binding = ds->pVertexBindingDivisors[i].binding;
        uint32_t divisor = ds->pVertexBindingDivisors[i].divisor;
        for (uint32_t k = 0; divisor != 1 && k < vi->vertexBindingDescriptionCount; k++)
            if (t->b[k].binding == binding && t->info.n < VD_MAXB) {
                uint32_t j = t->info.n++;
                t->info.b[j].binding = binding;
                t->info.b[j].divisor = divisor;
                t->info.b[j].stride = t->b[k].stride;
                t->b[k].stride = 0;
            }
    }
    t->vi = *vi;
    t->vi.pVertexBindingDescriptions = t->b;
    if (t->vi.pNext == ds) t->vi.pNext = ds->pNext;
    ci->pVertexInputState = &t->vi;
}

static VkResult VKAPI_CALL wsi_vd_CreateGraphicsPipelines(VkDevice d, VkPipelineCache cache, uint32_t n,
        const VkGraphicsPipelineCreateInfo* in, const VkAllocationCallbacks* a, VkPipeline* out) {
    VD_NEXT(vkCreateGraphicsPipelines);
    VkGraphicsPipelineCreateInfo* ci = malloc((n + 1) * sizeof *ci);
    vd_tmp* t = calloc(n + 1, sizeof *t);
    if (!ci || !t) { free(ci); free(t); return VK_ERROR_OUT_OF_HOST_MEMORY; }
    memcpy(ci, in, n * sizeof *ci);
    for (uint32_t i = 0; i < n; i++) vd_patch(&in[i], &ci[i], &t[i]);
    VkResult r = next(d, cache, n, ci, a, out);
    for (uint32_t i = 0; i < n; i++) {
        if (!t[i].info.n || !out[i]) continue;
        vd_pipe* p = malloc(sizeof *p);
        if (!p) continue;
        *p = t[i].info;
        p->h = out[i];
        pthread_mutex_lock(&vd_mu);
        p->next = vd_pipes; vd_pipes = p;
        pthread_mutex_unlock(&vd_mu);
    }
    free(t);
    free(ci);
    return r;
}

static void VKAPI_CALL wsi_vd_DestroyPipeline(VkDevice d, VkPipeline h, const VkAllocationCallbacks* a) {
    VD_NEXT(vkDestroyPipeline);
    pthread_mutex_lock(&vd_mu);
    for (vd_pipe** p = &vd_pipes; h && *p; p = &(*p)->next)
        if ((*p)->h == h) { vd_pipe* x = *p; *p = x->next; free(x); break; }
    pthread_mutex_unlock(&vd_mu);
    next(d, h, a);
}

/* ---- command buffer state ---- */
static VkResult VKAPI_CALL wsi_vd_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo* bi) {
    VD_NEXT(vkBeginCommandBuffer);
    vd_cb* c = vd_state(cb);
    if (c) { c->pipe.n = 0; memset(c->vb, 0, sizeof c->vb); }
    return next(cb, bi);
}

static void VKAPI_CALL wsi_vd_CmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline h) {
    vd_cb* c = bp == VK_PIPELINE_BIND_POINT_GRAPHICS ? vd_state(cb) : NULL;
    if (c) {
        c->pipe.n = 0;
        pthread_mutex_lock(&vd_mu);
        for (vd_pipe* p = vd_pipes; p; p = p->next)
            if (p->h == h) { c->pipe = *p; break; }
        pthread_mutex_unlock(&vd_mu);
    }
    vd_fn.pipe(cb, bp, h);
}

static void VKAPI_CALL wsi_vd_CmdBindVertexBuffers(VkCommandBuffer cb, uint32_t first, uint32_t n,
        const VkBuffer* b, const VkDeviceSize* off) {
    vd_cb* c = vd_state(cb);
    for (uint32_t i = 0; c && i < n && first + i < VD_MAXB; i++) {
        c->vb[first + i].buf = b[i];
        c->vb[first + i].off = off[i];
        c->vb[first + i].via2 = 0;
    }
    vd_fn.bvb(cb, first, n, b, off);
}

static void VKAPI_CALL wsi_vd_CmdBindVertexBuffers2(VkCommandBuffer cb, uint32_t first, uint32_t n,
        const VkBuffer* b, const VkDeviceSize* off, const VkDeviceSize* size, const VkDeviceSize* stride) {
    vd_cb* c = vd_state(cb);
    for (uint32_t i = 0; c && i < n && first + i < VD_MAXB; i++) {
        c->vb[first + i].buf = b ? b[i] : VK_NULL_HANDLE;
        c->vb[first + i].off = off ? off[i] : 0;
        c->vb[first + i].via2 = 1;
        c->vb[first + i].has_size = size != NULL;
        if (size) c->vb[first + i].size = size[i];
        if (stride) c->vb[first + i].stride = stride[i];
    }
    vd_fn.bvb2(cb, first, n, b, off, size, stride);
}

/* bind binding j of the pipeline moved to element idx; idx < 0 restores the app's binding */
static void vd_bind(vd_cb* c, uint32_t j, int64_t idx) {
    uint32_t s = c->pipe.b[j].binding;
    if (s >= VD_MAXB || !c->vb[s].buf) return;
    int dyn = c->pipe.dyn_stride;
    VkDeviceSize delta = idx < 0 ? 0 :
        (VkDeviceSize)idx * (dyn ? c->vb[s].stride : c->pipe.b[j].stride);
    VkDeviceSize off = c->vb[s].off + delta;
    if (!c->vb[s].via2) {
        vd_fn.bvb(c->h, s, 1, &c->vb[s].buf, &off);
        return;
    }
    VkDeviceSize size = c->vb[s].size == VK_WHOLE_SIZE ? VK_WHOLE_SIZE : c->vb[s].size - delta;
    VkDeviceSize stride = idx < 0 ? c->vb[s].stride : 0;
    vd_fn.bvb2(c->h, s, 1, &c->vb[s].buf, &off, c->vb[s].has_size ? &size : NULL, dyn ? &stride : NULL);
}

static void VKAPI_CALL wsi_vd_FreeCommandBuffers(VkDevice d, VkCommandPool pool, uint32_t n,
        const VkCommandBuffer* cbs) {
    VD_NEXT(vkFreeCommandBuffers);
    pthread_mutex_lock(&vd_mu);
    for (uint32_t i = 0; i < n; i++)
        for (vd_cb** p = &vd_cbs; cbs[i] && *p; p = &(*p)->next)
            if ((*p)->h == cbs[i]) { vd_cb* x = *p; *p = x->next; free(x); break; }
    pthread_mutex_unlock(&vd_mu);
    next(d, pool, n, cbs);
}

/* ---- draws ---- */
static void vd_draw(VkCommandBuffer cb, int indexed, uint32_t count, uint32_t instances,
                    uint32_t first, int32_t voff, uint32_t first_instance) {
    PFN_vkCmdDraw draw = vd_fn.draw;
    PFN_vkCmdDrawIndexed drawi = vd_fn.drawi;
    vd_cb* c = vd_state(cb);
    if (!c || !c->pipe.n) {
        if (indexed) drawi(cb, count, instances, first, voff, first_instance);
        else draw(cb, count, instances, first, first_instance);
        return;
    }
    for (uint64_t i = 0; i < instances;) {
        uint64_t end = instances;
        for (uint32_t j = 0; j < c->pipe.n; j++) {
            uint64_t d = c->pipe.b[j].divisor;
            if (d && (i / d + 1) * d < end) end = (i / d + 1) * d;
            vd_bind(c, j, (int64_t)(first_instance + (d ? i / d : 0)));
        }
        uint32_t n = (uint32_t)(end - i), fi = first_instance + (uint32_t)i;
        if (indexed) drawi(cb, count, n, first, voff, fi);
        else draw(cb, count, n, first, fi);
        i = end;
    }
    for (uint32_t j = 0; j < c->pipe.n; j++) vd_bind(c, j, -1);
}

static void VKAPI_CALL wsi_vd_CmdDraw(VkCommandBuffer cb, uint32_t vc, uint32_t ic,
        uint32_t fv, uint32_t fi) {
    vd_draw(cb, 0, vc, ic, fv, 0, fi);
}
static void VKAPI_CALL wsi_vd_CmdDrawIndexed(VkCommandBuffer cb, uint32_t xc, uint32_t ic,
        uint32_t fx, int32_t voff, uint32_t fi) {
    vd_draw(cb, 1, xc, ic, fx, voff, fi);
}

static void vd_warn_indirect(VkCommandBuffer cb) {
    vd_cb* c = vd_state(cb);
    static int warned;
    if (c && c->pipe.n && !warned) {
        warned = 1;
        fprintf(stderr, "vulkan_error:: vertex_attribute_divisor: indirect draws are not emulated\n");
    }
}
#define VD_INDIRECT(name) \
    static void VKAPI_CALL wsi_vd_##name(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, \
            uint32_t n, uint32_t s) { \
        VD_NEXT(vk##name); vd_warn_indirect(cb); next(cb, b, o, n, s); }
VD_INDIRECT(CmdDrawIndirect)
VD_INDIRECT(CmdDrawIndexedIndirect)

static PFN_vkVoidFunction wsi_vd_lookup(VkDevice d, const char* n) {
    if (!wsi_vd_on) return NULL;
    PFN_vkVoidFunction hook = NULL;
#define VD(name, f) if (!strcmp(n, "vk" name)) hook = (PFN_vkVoidFunction)wsi_vd_##f
    VD("CreateGraphicsPipelines", CreateGraphicsPipelines);
    VD("DestroyPipeline", DestroyPipeline);
    VD("BeginCommandBuffer", BeginCommandBuffer);
    VD("FreeCommandBuffers", FreeCommandBuffers);
    VD("CmdBindPipeline", CmdBindPipeline);
    VD("CmdBindVertexBuffers", CmdBindVertexBuffers);
    VD("CmdBindVertexBuffers2", CmdBindVertexBuffers2);
    VD("CmdBindVertexBuffers2EXT", CmdBindVertexBuffers2);
    VD("CmdDraw", CmdDraw);
    VD("CmdDrawIndexed", CmdDrawIndexed);
    VD("CmdDrawIndirect", CmdDrawIndirect);
    VD("CmdDrawIndexedIndirect", CmdDrawIndexedIndirect);
#undef VD
    /* only hand out a hook when the function exists below */
    return hook && wsi_below_vd(d ? d : vd_dev, n) ? hook : NULL;
}

/* ---- feature and property queries ---- */
static void wsi_vd_features(VkPhysicalDevice pd, void* chain) {
    if (wsi_vd_mode(pd) != VD_EMU) return;
    for (VkBaseOutStructure* p = chain; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_EXT) {
            VkPhysicalDeviceVertexAttributeDivisorFeaturesEXT* f = (void*)p;
            f->vertexAttributeInstanceRateDivisor = VK_TRUE;
            f->vertexAttributeInstanceRateZeroDivisor = VK_TRUE;
        }
}

static void wsi_vd_properties(VkPhysicalDevice pd, void* chain) {
    int mode = wsi_vd_mode(pd);
    if (mode == VD_NONE) return;
    for (VkBaseOutStructure* p = chain; p; p = p->pNext) {
        if (mode == VD_EMU &&
            p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_EXT)
            ((VkPhysicalDeviceVertexAttributeDivisorPropertiesEXT*)p)->maxVertexAttribDivisor = UINT32_MAX;
#ifdef VK_KHR_vertex_attribute_divisor
        if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_KHR) {
            VkPhysicalDeviceVertexAttributeDivisorPropertiesKHR* k = (void*)p;
            uint32_t max = UINT32_MAX;
            if (mode == VD_ALIAS) {
                VkPhysicalDeviceVertexAttributeDivisorPropertiesEXT e = {
                    VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_EXT };
                VkPhysicalDeviceProperties2 q = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &e };
                PFN_vkGetPhysicalDeviceProperties2 get = (PFN_vkGetPhysicalDeviceProperties2)
                    g_real_gipa(g_c->inst, "vkGetPhysicalDeviceProperties2");
                if (get) get(pd, &q);
                max = e.maxVertexAttribDivisor;
            }
            k->maxVertexAttribDivisor = max;
            k->supportsNonZeroFirstInstance = VK_TRUE;
        }
#endif
    }
}
#endif
