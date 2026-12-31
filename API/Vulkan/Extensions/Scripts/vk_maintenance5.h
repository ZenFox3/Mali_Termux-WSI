/* VK_KHR_maintenance5 for drivers without it. VK_EMU_MAINT5=0 turns it off.
 * These hooks sit above every other hook (see wsi_gipa/wsi_gdpa) and only translate the new
 * input into the old form, so the other emulations see ordinary Vulkan 1.1 calls.
 * Not emulated: VK_FORMAT_A8_UNORM_KHR, VK_FORMAT_A1B5G5R5_UNORM_PACK16_KHR and the
 * default PointSize of 1.0. All maintenance5 properties are reported as VK_FALSE. */
#ifndef WSI_VK_MAINTENANCE5_H
#define WSI_VK_MAINTENANCE5_H

static int wsi_m5_on;
static int wsi_dr_probe(VkPhysicalDevice pd);
static PFN_vkVoidFunction VKAPI_CALL wsi_gipa(VkInstance i, const char* n);
static PFN_vkVoidFunction VKAPI_CALL wsi_gdpa(VkDevice d, const char* n);
static PFN_vkVoidFunction VKAPI_CALL wsi_gdpa_base(VkDevice d, const char* n);

static int wsi_m5_can(VkPhysicalDevice pd) {
    const char* off = getenv("VK_EMU_MAINT5");
    if (off && off[0] == '0') return 0;
    PFN_vkEnumerateDeviceExtensionProperties real = (PFN_vkEnumerateDeviceExtensionProperties)
        g_real_gipa(g_c->inst, "vkEnumerateDeviceExtensionProperties");
    uint32_t n = 0;
    if (!real || real(pd, NULL, &n, NULL)) return 0;
    VkExtensionProperties* x = malloc((n + 1) * sizeof *x);
    if (!x) return 0;
    int have = 0, dr = 0;
    real(pd, NULL, &n, x);
    for (uint32_t i = 0; i < n; i++) {
        if (!strcmp(x[i].extensionName, "VK_KHR_maintenance5")) have = 1;
        if (!strcmp(x[i].extensionName, "VK_KHR_dynamic_rendering")) dr = 1;
    }
    free(x);
    /* maintenance5 depends on dynamic_rendering, native or emulated */
    return !have && (dr || wsi_dr_probe(pd));
}

#define M5_NEXT(n) PFN_##n next = (PFN_##n)wsi_gdpa_base(g_c->dev, #n)

/* ---- image layer counts and buffer sizes, for VK_REMAINING_ARRAY_LAYERS / VK_WHOLE_SIZE ---- */
typedef struct m5_obj { uint64_t h, val; struct m5_obj* next; } m5_obj;
static m5_obj* m5_tab[1024];
static pthread_mutex_t m5_mu = PTHREAD_MUTEX_INITIALIZER;
#define M5_SLOT(h) (((h) >> 4 ^ (h) >> 14) & 1023)

static void m5_put(uint64_t h, uint64_t val) {
    m5_obj* o = malloc(sizeof *o);
    if (!o) return;
    o->h = h; o->val = val;
    pthread_mutex_lock(&m5_mu);
    o->next = m5_tab[M5_SLOT(h)];
    m5_tab[M5_SLOT(h)] = o;
    pthread_mutex_unlock(&m5_mu);
}
static void m5_del(uint64_t h) {
    pthread_mutex_lock(&m5_mu);
    for (m5_obj** p = &m5_tab[M5_SLOT(h)]; *p; p = &(*p)->next)
        if ((*p)->h == h) { m5_obj* o = *p; *p = o->next; free(o); break; }
    pthread_mutex_unlock(&m5_mu);
}
static uint64_t m5_get(uint64_t h, uint64_t def) {
    pthread_mutex_lock(&m5_mu);
    for (m5_obj* o = m5_tab[M5_SLOT(h)]; o; o = o->next)
        if (o->h == h) { def = o->val; break; }
    pthread_mutex_unlock(&m5_mu);
    return def;
}

static const void* m5_find(const void* chain, VkStructureType t) {
    for (const VkBaseInStructure* p = chain; p; p = p->pNext)
        if (p->sType == t) return p;
    return NULL;
}

/* ---- VkBufferUsageFlags2 ---- */
static VkBufferCreateInfo m5_buffer_info(const VkBufferCreateInfo* ci) {
    VkBufferCreateInfo c = *ci;
    const VkBufferUsageFlags2CreateInfoKHR* u =
        m5_find(ci->pNext, VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO_KHR);
    if (u) c.usage = (VkBufferUsageFlags)u->usage;
    return c;
}

static VkResult VKAPI_CALL wsi_m5_CreateBuffer(VkDevice d, const VkBufferCreateInfo* ci,
        const VkAllocationCallbacks* a, VkBuffer* out) {
    M5_NEXT(vkCreateBuffer);
    VkBufferCreateInfo c = m5_buffer_info(ci);
    VkResult r = next(d, &c, a, out);
    if (!r) m5_put((uint64_t)*out, c.size);
    return r;
}
static void VKAPI_CALL wsi_m5_DestroyBuffer(VkDevice d, VkBuffer b, const VkAllocationCallbacks* a) {
    M5_NEXT(vkDestroyBuffer);
    if (b) m5_del((uint64_t)b);
    next(d, b, a);
}
static VkResult VKAPI_CALL wsi_m5_CreateImage(VkDevice d, const VkImageCreateInfo* ci,
        const VkAllocationCallbacks* a, VkImage* out) {
    M5_NEXT(vkCreateImage);
    VkResult r = next(d, ci, a, out);
    if (!r) m5_put((uint64_t)*out, ci->arrayLayers);
    return r;
}
static void VKAPI_CALL wsi_m5_DestroyImage(VkDevice d, VkImage img, const VkAllocationCallbacks* a) {
    M5_NEXT(vkDestroyImage);
    if (img) m5_del((uint64_t)img);
    next(d, img, a);
}

static void m5_buf_reqs(const char* name, VkDevice d,
        const VkDeviceBufferMemoryRequirementsKHR* info, VkMemoryRequirements2* out) {
    PFN_vkGetDeviceBufferMemoryRequirementsKHR next =
        (PFN_vkGetDeviceBufferMemoryRequirementsKHR)wsi_gdpa_base(d, name);
    VkBufferCreateInfo c = m5_buffer_info(info->pCreateInfo);
    VkDeviceBufferMemoryRequirementsKHR i = *info;
    i.pCreateInfo = &c;
    next(d, &i, out);
}
static void VKAPI_CALL wsi_m5_GetDeviceBufferMemoryRequirements(VkDevice d,
        const VkDeviceBufferMemoryRequirementsKHR* info, VkMemoryRequirements2* out) {
    m5_buf_reqs("vkGetDeviceBufferMemoryRequirements", d, info, out);
}
static void VKAPI_CALL wsi_m5_GetDeviceBufferMemoryRequirementsKHR(VkDevice d,
        const VkDeviceBufferMemoryRequirementsKHR* info, VkMemoryRequirements2* out) {
    m5_buf_reqs("vkGetDeviceBufferMemoryRequirementsKHR", d, info, out);
}

/* ---- pipelines: VkPipelineCreateFlags2 and inline SPIR-V ---- */
static VkResult m5_module(VkDevice d, VkPipelineShaderStageCreateInfo* st, VkShaderModule* tmp) {
    if (st->module) return VK_SUCCESS;
    const VkShaderModuleCreateInfo* smci =
        m5_find(st->pNext, VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
    if (!smci) return VK_SUCCESS;
    M5_NEXT(vkCreateShaderModule);
    VkResult r = next(d, smci, NULL, tmp);
    if (!r) st->module = *tmp;
    return r;
}
static void m5_free_modules(VkDevice d, VkShaderModule* m, uint32_t n) {
    M5_NEXT(vkDestroyShaderModule);
    for (uint32_t i = 0; i < n; i++) if (m[i]) next(d, m[i], NULL);
}
static VkPipelineCreateFlags m5_pipe_flags(const void* chain, VkPipelineCreateFlags old) {
    const VkPipelineCreateFlags2CreateInfoKHR* f =
        m5_find(chain, VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO_KHR);
    return f ? (VkPipelineCreateFlags)f->flags : old;
}

static VkResult VKAPI_CALL wsi_m5_CreateGraphicsPipelines(VkDevice d, VkPipelineCache pc, uint32_t n,
        const VkGraphicsPipelineCreateInfo* ci, const VkAllocationCallbacks* a, VkPipeline* out) {
    M5_NEXT(vkCreateGraphicsPipelines);
    uint32_t ns = 0, k = 0;
    for (uint32_t i = 0; i < n; i++) ns += ci[i].stageCount;
    VkGraphicsPipelineCreateInfo* c = malloc((n + 1) * sizeof *c);
    VkPipelineShaderStageCreateInfo* st = malloc((ns + 1) * sizeof *st);
    VkShaderModule* tmp = calloc(ns + 1, sizeof *tmp);
    VkResult r = c && st && tmp ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
    for (uint32_t i = 0; !r && i < n; i++) {
        c[i] = ci[i];
        c[i].flags = m5_pipe_flags(ci[i].pNext, ci[i].flags);
        if (!ci[i].stageCount) continue;
        c[i].pStages = &st[k];
        for (uint32_t s = 0; !r && s < ci[i].stageCount; s++, k++) {
            st[k] = ci[i].pStages[s];
            r = m5_module(d, &st[k], &tmp[k]);
        }
    }
    if (!r) r = next(d, pc, n, c, a, out);
    else for (uint32_t i = 0; i < n; i++) out[i] = VK_NULL_HANDLE;
    if (tmp) m5_free_modules(d, tmp, ns);
    free(c); free(st); free(tmp);
    return r;
}

static VkResult VKAPI_CALL wsi_m5_CreateComputePipelines(VkDevice d, VkPipelineCache pc, uint32_t n,
        const VkComputePipelineCreateInfo* ci, const VkAllocationCallbacks* a, VkPipeline* out) {
    M5_NEXT(vkCreateComputePipelines);
    VkComputePipelineCreateInfo* c = malloc((n + 1) * sizeof *c);
    VkShaderModule* tmp = calloc(n + 1, sizeof *tmp);
    VkResult r = c && tmp ? VK_SUCCESS : VK_ERROR_OUT_OF_HOST_MEMORY;
    for (uint32_t i = 0; !r && i < n; i++) {
        c[i] = ci[i];
        c[i].flags = m5_pipe_flags(ci[i].pNext, ci[i].flags);
        r = m5_module(d, &c[i].stage, &tmp[i]);
    }
    if (!r) r = next(d, pc, n, c, a, out);
    else for (uint32_t i = 0; i < n; i++) out[i] = VK_NULL_HANDLE;
    if (tmp) m5_free_modules(d, tmp, n);
    free(c); free(tmp);
    return r;
}

/* ---- new commands ---- */
static void VKAPI_CALL wsi_m5_CmdBindIndexBuffer2(VkCommandBuffer cb, VkBuffer buf,
        VkDeviceSize offset, VkDeviceSize size, VkIndexType type) {
    (void)size;   /* the 1.1 call binds to the end of the buffer */
    M5_NEXT(vkCmdBindIndexBuffer);
    next(cb, buf, offset, type);
}

static void VKAPI_CALL wsi_m5_GetRenderingAreaGranularity(VkDevice d,
        const VkRenderingAreaInfoKHR* info, VkExtent2D* granularity) {
    (void)d; (void)info;
    granularity->width = granularity->height = 1;
}

static void VKAPI_CALL wsi_m5_GetImageSubresourceLayout2(VkDevice d, VkImage img,
        const VkImageSubresource2KHR* sub, VkSubresourceLayout2KHR* out) {
    M5_NEXT(vkGetImageSubresourceLayout);
    next(d, img, &sub->imageSubresource, &out->subresourceLayout);
}

static void VKAPI_CALL wsi_m5_GetDeviceImageSubresourceLayout(VkDevice d,
        const VkDeviceImageSubresourceInfoKHR* info, VkSubresourceLayout2KHR* out) {
    PFN_vkCreateImage create = (PFN_vkCreateImage)wsi_gdpa_base(d, "vkCreateImage");
    PFN_vkDestroyImage destroy = (PFN_vkDestroyImage)wsi_gdpa_base(d, "vkDestroyImage");
    VkImage img = VK_NULL_HANDLE;
    memset(&out->subresourceLayout, 0, sizeof out->subresourceLayout);
    if (create(d, info->pCreateInfo, NULL, &img)) return;
    wsi_m5_GetImageSubresourceLayout2(d, img, info->pSubresource, out);
    destroy(d, img, NULL);
}

/* ---- VK_REMAINING_ARRAY_LAYERS in copy, blit and resolve ---- */
static void m5_fix_layers(VkImage img, VkImageSubresourceLayers* s) {
    if (s->layerCount == VK_REMAINING_ARRAY_LAYERS)
        s->layerCount = (uint32_t)m5_get((uint64_t)img, 1) - s->baseArrayLayer;
}

/* copies the region array, fixes it, calls CALL, frees */
#define M5_REGIONS(T, in, count, FIX, CALL) do {                          \
    T stack[16];                                                          \
    T* r = (count) <= 16 ? stack : malloc((count) * sizeof *r);           \
    if (!r) return;                                                       \
    for (uint32_t i = 0; i < (count); i++) { r[i] = (in)[i]; FIX; }       \
    CALL;                                                                 \
    if (r != stack) free(r);                                              \
} while (0)

#define M5_IMG_IMG(fn, T, FILTER_DECL, FILTER_ARG)                                        \
static void VKAPI_CALL wsi_m5_##fn(VkCommandBuffer cb, VkImage src, VkImageLayout sl,     \
        VkImage dst, VkImageLayout dl, uint32_t n, const T* in FILTER_DECL) {             \
    M5_NEXT(vk##fn);                                                                      \
    M5_REGIONS(T, in, n,                                                                  \
        (m5_fix_layers(src, &r[i].srcSubresource), m5_fix_layers(dst, &r[i].dstSubresource)), \
        next(cb, src, sl, dst, dl, n, r FILTER_ARG));                                     \
}
#define M5_NONE
#define M5_COMMA_F , VkFilter filter
#define M5_COMMA_A , filter
M5_IMG_IMG(CmdCopyImage, VkImageCopy, M5_NONE, M5_NONE)
M5_IMG_IMG(CmdResolveImage, VkImageResolve, M5_NONE, M5_NONE)
M5_IMG_IMG(CmdBlitImage, VkImageBlit, M5_COMMA_F, M5_COMMA_A)

static void VKAPI_CALL wsi_m5_CmdCopyBufferToImage(VkCommandBuffer cb, VkBuffer src, VkImage dst,
        VkImageLayout layout, uint32_t n, const VkBufferImageCopy* in) {
    M5_NEXT(vkCmdCopyBufferToImage);
    M5_REGIONS(VkBufferImageCopy, in, n, m5_fix_layers(dst, &r[i].imageSubresource),
               next(cb, src, dst, layout, n, r));
}
static void VKAPI_CALL wsi_m5_CmdCopyImageToBuffer(VkCommandBuffer cb, VkImage src,
        VkImageLayout layout, VkBuffer dst, uint32_t n, const VkBufferImageCopy* in) {
    M5_NEXT(vkCmdCopyImageToBuffer);
    M5_REGIONS(VkBufferImageCopy, in, n, m5_fix_layers(src, &r[i].imageSubresource),
               next(cb, src, layout, dst, n, r));
}

/* copy_commands2: core and KHR names, one wrapper each */
#define M5_COPY2(fn, sfx, INFO, T, FIX)                                                   \
static void VKAPI_CALL wsi_m5_##fn##sfx(VkCommandBuffer cb, const INFO* info) {           \
    M5_NEXT(vk##fn##sfx);                                                                 \
    INFO c = *info;                                                                       \
    M5_REGIONS(T, info->pRegions, info->regionCount, FIX, (c.pRegions = r, next(cb, &c)));\
}
#define M5_BOTH (m5_fix_layers(info->srcImage, &r[i].srcSubresource), \
                 m5_fix_layers(info->dstImage, &r[i].dstSubresource))
#define M5_PAIR(fn, INFO, T, FIX) M5_COPY2(fn, , INFO, T, FIX) M5_COPY2(fn, KHR, INFO, T, FIX)
M5_PAIR(CmdCopyImage2, VkCopyImageInfo2KHR, VkImageCopy2KHR, M5_BOTH)
M5_PAIR(CmdBlitImage2, VkBlitImageInfo2KHR, VkImageBlit2KHR, M5_BOTH)
M5_PAIR(CmdResolveImage2, VkResolveImageInfo2KHR, VkImageResolve2KHR, M5_BOTH)
M5_PAIR(CmdCopyBufferToImage2, VkCopyBufferToImageInfo2KHR, VkBufferImageCopy2KHR,
        m5_fix_layers(info->dstImage, &r[i].imageSubresource))
M5_PAIR(CmdCopyImageToBuffer2, VkCopyImageToBufferInfo2KHR, VkBufferImageCopy2KHR,
        m5_fix_layers(info->srcImage, &r[i].imageSubresource))

/* ---- VK_WHOLE_SIZE in vkCmdBindVertexBuffers2 ---- */
#define M5_BVB(sfx)                                                                        \
static void VKAPI_CALL wsi_m5_CmdBindVertexBuffers2##sfx(VkCommandBuffer cb,              \
        uint32_t first, uint32_t n, const VkBuffer* b, const VkDeviceSize* off,           \
        const VkDeviceSize* size, const VkDeviceSize* stride) {                           \
    M5_NEXT(vkCmdBindVertexBuffers2##sfx);                                                \
    if (!size) { next(cb, first, n, b, off, size, stride); return; }                      \
    M5_REGIONS(VkDeviceSize, size, n,                                                     \
        if (r[i] == VK_WHOLE_SIZE) r[i] = m5_get((uint64_t)b[i], off[i]) - off[i],        \
        next(cb, first, n, b, off, r, stride));                                           \
}
M5_BVB()
M5_BVB(EXT)

static PFN_vkVoidFunction wsi_m5_lookup(VkDevice d, const char* n) {
    if (!wsi_m5_on) return NULL;
    /* commands that do not exist below us */
#define M5_NEW(name, fn) if (!strcmp(n, name)) return (PFN_vkVoidFunction)fn
    M5_NEW("vkCmdBindIndexBuffer2KHR", wsi_m5_CmdBindIndexBuffer2);
    M5_NEW("vkGetRenderingAreaGranularityKHR", wsi_m5_GetRenderingAreaGranularity);
    M5_NEW("vkGetImageSubresourceLayout2KHR", wsi_m5_GetImageSubresourceLayout2);
    M5_NEW("vkGetDeviceImageSubresourceLayoutKHR", wsi_m5_GetDeviceImageSubresourceLayout);
#undef M5_NEW
    /* wrappers: only when the function exists below us */
#define M5(f) if (!strcmp(n, "vk" #f)) \
        return wsi_gdpa_base(d ? d : g_c->dev, n) ? (PFN_vkVoidFunction)wsi_m5_##f : NULL
    M5(CreateBuffer); M5(DestroyBuffer); M5(CreateImage); M5(DestroyImage);
    M5(CreateGraphicsPipelines); M5(CreateComputePipelines);
    M5(GetDeviceBufferMemoryRequirements); M5(GetDeviceBufferMemoryRequirementsKHR);
    M5(CmdCopyImage); M5(CmdBlitImage); M5(CmdResolveImage);
    M5(CmdCopyBufferToImage); M5(CmdCopyImageToBuffer);
    M5(CmdCopyImage2); M5(CmdCopyImage2KHR); M5(CmdBlitImage2); M5(CmdBlitImage2KHR);
    M5(CmdResolveImage2); M5(CmdResolveImage2KHR);
    M5(CmdCopyBufferToImage2); M5(CmdCopyBufferToImage2KHR);
    M5(CmdCopyImageToBuffer2); M5(CmdCopyImageToBuffer2KHR);
    M5(CmdBindVertexBuffers2); M5(CmdBindVertexBuffers2EXT);
#undef M5
    return NULL;
}
#undef M5_NEXT
#endif
