/* VK_EXT_conditional_rendering, partial. On by default; VK_EMU_CONDITIONAL=0 turns it off.
 * Dispatch/DispatchIndirect: a helper compute shader zeroes the group counts.
 * Draws (direct and indirect): they become indirect draws from a list in a layer buffer. A helper
 * shader recorded before each render pass reads the condition and the app's indirect arguments by
 * buffer device address; the CPU fills the list while the pass is recorded.
 * Always run: clears, vkCmdDispatchBase, draws in secondary command buffers and in resumed
 * dynamic rendering. */
#ifndef WSI_VK_CONDITIONAL_H
#define WSI_VK_CONDITIONAL_H

static const uint32_t cr_spv[] =
#include "cr_select.inc"
;
static const uint32_t cr_draw_spv[] =
#include "cr_draw.inc"
;

#define CR_ARENA (1u << 19)   /* bytes of draw list per chunk */
#define CR_BLOCKS 256         /* conditional blocks per chunk */
#define CR_ENTRY 80u   /* struct Draw in cr_draw.comp */
#define CR_OUT 52u     /* offset of its cmd[] */
typedef struct cr_arena {
    VkBuffer buf; VkDeviceMemory mem; VkDescriptorPool pool; char* map;
    uint32_t used, blocks; struct cr_arena* next;
} cr_arena;

#define CR_SLOTS 256
#define CR_STRIDE 256
#define CR_BINDS 16
#define CR_DYN 32
enum { CR_VP = 1, CR_SC = 2, CR_BC = 4, CR_SREF = 8, CR_SCMP = 32, CR_SWR = 128 };

typedef struct cr_chunk { VkBuffer buf; VkDeviceMemory mem; VkDescriptorPool pool; struct cr_chunk* next; } cr_chunk;
typedef struct { VkPipelineLayout layout; uint32_t first, count, ndyn, dyn[CR_DYN]; VkDescriptorSet set[8]; } cr_bind;
/* what a clear pipeline has to match: a subpass, or the formats of a dynamic rendering */
typedef struct { uint32_t ncolor; VkFormat color[4]; VkFormat ds, stencil; uint32_t view_mask;
                 VkSampleCountFlagBits samples; } cr_sub;
typedef struct cr_cb {
    VkCommandBuffer cb; VkCommandPool pool;
    int active; uint32_t inverted, index; VkBuffer cond; uint64_t cond_addr;
    VkPipeline pipe; cr_bind bind[CR_BINDS]; uint32_t nbind;
    cr_chunk* chunks; cr_chunk* cur; uint32_t used;
    cr_arena* arenas; cr_arena* arena;
    uint32_t* count; uint32_t first, cap;   /* list of the open render pass */
    VkRenderPass rp; uint32_t subpass;   /* for conditional clears */
    int dynamic; cr_sub dyn;             /* inside vkCmdBeginRendering */
    VkPipeline gpipe; uint32_t has; VkViewport vp; VkRect2D sc; float blend[4];
    uint32_t sref[2], scmp[2], swr[2];
    struct cr_cb* next;
} cr_cb;

static int wsi_cr_on;
static int wsi_dic_on;   /* emulated VK_KHR_draw_indirect_count */
static cr_cb* cr_list;
static pthread_mutex_t cr_mu = PTHREAD_MUTEX_INITIALIZER;
static VkDevice cr_dev;
static VkDescriptorSetLayout cr_sl;
static VkPipelineLayout cr_pl;
static VkPipeline cr_pipe, cr_draw_pipe;

static PFN_vkVoidFunction wsi_below_cr(VkDevice d, const char* n);
static void cr_clear_destroy(VkDevice d);
static void cr_dynamic_begin(void* cb_state, const VkRenderingInfoKHR* ri);
#define CR_FN(n) PFN_##n n##_ = (PFN_##n)wsi_below_cr(cr_dev ? cr_dev : g_c->dev, #n)

static int wsi_cr_can(VkPhysicalDevice pd) {
    const char* on = getenv("VK_EMU_CONDITIONAL");
    if (on && on[0] == '0') return 0;
    PFN_vkEnumerateDeviceExtensionProperties real = (PFN_vkEnumerateDeviceExtensionProperties)
        g_real_gipa(g_c->inst, "vkEnumerateDeviceExtensionProperties");
    uint32_t n = 0;
    if (!real || real(pd, NULL, &n, NULL)) return 0;
    VkExtensionProperties* x = malloc((n + 1) * sizeof *x);
    if (!x) return 0;
    int have = 0, bda = 0;
    real(pd, NULL, &n, x);
    for (uint32_t i = 0; i < n; i++) {
        if (!strcmp(x[i].extensionName, "VK_EXT_conditional_rendering")) have = 1;
        if (!strcmp(x[i].extensionName, "VK_KHR_buffer_device_address")) bda = 1;
    }
    free(x);
    PFN_vkGetPhysicalDeviceFeatures2 feat = (PFN_vkGetPhysicalDeviceFeatures2)
        g_real_gipa(g_c->inst, "vkGetPhysicalDeviceFeatures2");
    if (have || !bda || !feat) return 0;
    VkPhysicalDeviceBufferDeviceAddressFeaturesKHR b = {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES_KHR };
    VkPhysicalDeviceFeatures2 f = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &b };
    feat(pd, &f);
    return b.bufferDeviceAddress == VK_TRUE;
}

/* VK_KHR_draw_indirect_count uses the same draw list; VK_EMU_DRAW_COUNT=0 turns it off */
static int wsi_dic_can(VkPhysicalDevice pd) {
    const char* on = getenv("VK_EMU_DRAW_COUNT");
    if ((on && on[0] == '0') || !wsi_cr_can(pd)) return 0;
    PFN_vkEnumerateDeviceExtensionProperties real = (PFN_vkEnumerateDeviceExtensionProperties)
        g_real_gipa(g_c->inst, "vkEnumerateDeviceExtensionProperties");
    uint32_t n = 0;
    if (!real || real(pd, NULL, &n, NULL)) return 0;
    VkExtensionProperties* x = malloc((n + 1) * sizeof *x);
    if (!x) return 0;
    int native = 0;
    real(pd, NULL, &n, x);
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(x[i].extensionName, "VK_KHR_draw_indirect_count")) native = 1;
    free(x);
    return !native;
}

static cr_cb* cr_find(VkCommandBuffer cb) {
    pthread_mutex_lock(&cr_mu);
    cr_cb* s = cr_list;
    while (s && s->cb != cb) s = s->next;
    pthread_mutex_unlock(&cr_mu);
    return s;
}

static VkPipeline cr_pipeline(const uint32_t* code, size_t size) {
    CR_FN(vkCreateShaderModule); CR_FN(vkDestroyShaderModule); CR_FN(vkCreateDescriptorSetLayout);
    CR_FN(vkCreatePipelineLayout); CR_FN(vkCreateComputePipelines);
    VkPipeline out = VK_NULL_HANDLE;
    VkDescriptorSetLayoutBinding b[2] = {
        { 0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL },
        { 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL } };
    VkDescriptorSetLayoutCreateInfo sli = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    sli.bindingCount = 2; sli.pBindings = b;
    if (!cr_sl && vkCreateDescriptorSetLayout_(cr_dev, &sli, NULL, &cr_sl)) return out;
    VkPipelineLayoutCreateInfo pli = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    pli.setLayoutCount = 1; pli.pSetLayouts = &cr_sl;
    if (!cr_pl && vkCreatePipelineLayout_(cr_dev, &pli, NULL, &cr_pl)) return out;
    VkShaderModuleCreateInfo smi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    smi.codeSize = size; smi.pCode = code;
    VkShaderModule m = VK_NULL_HANDLE;
    if (vkCreateShaderModule_(cr_dev, &smi, NULL, &m)) return out;
    VkComputePipelineCreateInfo ci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = m; ci.stage.pName = "main";
    ci.layout = cr_pl;
    if (vkCreateComputePipelines_(cr_dev, VK_NULL_HANDLE, 1, &ci, NULL, &out)) out = VK_NULL_HANDLE;
    vkDestroyShaderModule_(cr_dev, m, NULL);
    return out;
}
static int cr_setup(void) {
    if (!cr_pipe) cr_pipe = cr_pipeline(cr_spv, sizeof cr_spv);
    if (!cr_draw_pipe) cr_draw_pipe = cr_pipeline(cr_draw_spv, sizeof cr_draw_spv);
    return cr_pipe && cr_draw_pipe;
}

static void cr_chunk_free(cr_chunk* c) {
    CR_FN(vkDestroyBuffer); CR_FN(vkFreeMemory); CR_FN(vkDestroyDescriptorPool);
    if (c->pool) vkDestroyDescriptorPool_(cr_dev, c->pool, NULL);
    if (c->buf) vkDestroyBuffer_(cr_dev, c->buf, NULL);
    if (c->mem) vkFreeMemory_(cr_dev, c->mem, NULL);
    free(c);
}

static cr_chunk* cr_chunk_new(void) {
    CR_FN(vkCreateBuffer); CR_FN(vkGetBufferMemoryRequirements); CR_FN(vkAllocateMemory);
    CR_FN(vkBindBufferMemory); CR_FN(vkCreateDescriptorPool);
    cr_chunk* c = calloc(1, sizeof *c);
    if (!c) return NULL;
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bi.size = CR_SLOTS * CR_STRIDE;
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT |
               VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * CR_SLOTS };
    VkDescriptorPoolCreateInfo pi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    pi.maxSets = CR_SLOTS; pi.poolSizeCount = 1; pi.pPoolSizes = &ps;
    VkMemoryRequirements mr;
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    if (vkCreateBuffer_(cr_dev, &bi, NULL, &c->buf)) goto fail;
    vkGetBufferMemoryRequirements_(cr_dev, c->buf, &mr);
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = (uint32_t)__builtin_ctz(mr.memoryTypeBits);
    if (vkAllocateMemory_(cr_dev, &ai, NULL, &c->mem)) goto fail;
    if (vkBindBufferMemory_(cr_dev, c->buf, c->mem, 0)) goto fail;
    if (vkCreateDescriptorPool_(cr_dev, &pi, NULL, &c->pool)) goto fail;
    return c;
fail:
    cr_chunk_free(c);
    return NULL;
}

static void cr_arena_free(cr_arena* a) {
    CR_FN(vkDestroyBuffer); CR_FN(vkFreeMemory); CR_FN(vkDestroyDescriptorPool);
    if (a->pool) vkDestroyDescriptorPool_(cr_dev, a->pool, NULL);
    if (a->buf) vkDestroyBuffer_(cr_dev, a->buf, NULL);
    if (a->mem) vkFreeMemory_(cr_dev, a->mem, NULL);   /* also unmaps */
    free(a);
}
static cr_arena* cr_arena_new(void) {
    CR_FN(vkCreateBuffer); CR_FN(vkGetBufferMemoryRequirements); CR_FN(vkAllocateMemory);
    CR_FN(vkBindBufferMemory); CR_FN(vkCreateDescriptorPool); CR_FN(vkMapMemory);
    cr_arena* a = calloc(1, sizeof *a);
    if (!a) return NULL;
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bi.size = CR_ARENA;
    bi.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 * CR_BLOCKS };
    VkDescriptorPoolCreateInfo pi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    pi.maxSets = CR_BLOCKS; pi.poolSizeCount = 1; pi.pPoolSizes = &ps;
    VkMemoryRequirements mr;
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    if (vkCreateBuffer_(cr_dev, &bi, NULL, &a->buf)) goto fail;
    vkGetBufferMemoryRequirements_(cr_dev, a->buf, &mr);
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = UINT32_MAX;
    for (uint32_t i = 0; i < g_mp.memoryTypeCount; i++)
        if ((mr.memoryTypeBits >> i & 1) && (g_mp.memoryTypes[i].propertyFlags & want) == want) {
            ai.memoryTypeIndex = i;
            break;
        }
    if (ai.memoryTypeIndex == UINT32_MAX) goto fail;
    if (vkAllocateMemory_(cr_dev, &ai, NULL, &a->mem)) goto fail;
    if (vkBindBufferMemory_(cr_dev, a->buf, a->mem, 0)) goto fail;
    if (vkMapMemory_(cr_dev, a->mem, 0, VK_WHOLE_SIZE, 0, (void**)&a->map)) goto fail;
    if (vkCreateDescriptorPool_(cr_dev, &pi, NULL, &a->pool)) goto fail;
    return a;
fail:
    cr_arena_free(a);
    return NULL;
}

/* forget what was recorded; chunks are kept for the next recording */
static void cr_rewind(cr_cb* s) {
    CR_FN(vkResetDescriptorPool);
    for (cr_chunk* c = s->chunks; c; c = c->next) vkResetDescriptorPool_(cr_dev, c->pool, 0);
    s->cur = s->chunks; s->used = 0;
    for (cr_arena* a = s->arenas; a; a = a->next) {
        vkResetDescriptorPool_(cr_dev, a->pool, 0);
        a->used = a->blocks = 0;
    }
    s->arena = s->arenas; s->count = NULL;
    s->active = 0; s->pipe = VK_NULL_HANDLE; s->nbind = 0;
    s->rp = VK_NULL_HANDLE; s->gpipe = VK_NULL_HANDLE; s->has = 0; s->dynamic = 0;
}

static void cr_drop(VkCommandBuffer cb, VkCommandPool pool, int all) {
    pthread_mutex_lock(&cr_mu);
    for (cr_cb** p = &cr_list; *p;) {
        cr_cb* s = *p;
        if (all || (cb && s->cb == cb) || (pool && s->pool == pool)) {
            *p = s->next;
            while (s->chunks) { cr_chunk* c = s->chunks; s->chunks = c->next; cr_chunk_free(c); }
            while (s->arenas) { cr_arena* a = s->arenas; s->arenas = a->next; cr_arena_free(a); }
            free(s);
        } else p = &s->next;
    }
    pthread_mutex_unlock(&cr_mu);
}

/* ---- tracking ---- */
static VkResult VKAPI_CALL wsi_cr_AllocateCommandBuffers(VkDevice d,
        const VkCommandBufferAllocateInfo* ai, VkCommandBuffer* out) {
    CR_FN(vkAllocateCommandBuffers);
    VkResult r = vkAllocateCommandBuffers_(d, ai, out);
    for (uint32_t i = 0; !r && i < ai->commandBufferCount; i++) {
        cr_cb* s = calloc(1, sizeof *s);
        if (!s) continue;
        s->cb = out[i]; s->pool = ai->commandPool;
        pthread_mutex_lock(&cr_mu);
        s->next = cr_list; cr_list = s;
        pthread_mutex_unlock(&cr_mu);
    }
    return r;
}
static void VKAPI_CALL wsi_cr_FreeCommandBuffers(VkDevice d, VkCommandPool pool, uint32_t n,
        const VkCommandBuffer* cbs) {
    CR_FN(vkFreeCommandBuffers);
    for (uint32_t i = 0; i < n; i++) if (cbs[i]) cr_drop(cbs[i], VK_NULL_HANDLE, 0);
    vkFreeCommandBuffers_(d, pool, n, cbs);
}
static void VKAPI_CALL wsi_cr_DestroyCommandPool(VkDevice d, VkCommandPool pool,
        const VkAllocationCallbacks* a) {
    CR_FN(vkDestroyCommandPool);
    if (pool) cr_drop(VK_NULL_HANDLE, pool, 0);
    vkDestroyCommandPool_(d, pool, a);
}
static VkResult VKAPI_CALL wsi_cr_BeginCommandBuffer(VkCommandBuffer cb, const VkCommandBufferBeginInfo* bi) {
    CR_FN(vkBeginCommandBuffer);
    cr_cb* s = cr_find(cb);
    if (s) cr_rewind(s);
    return vkBeginCommandBuffer_(cb, bi);
}
static void VKAPI_CALL wsi_cr_DestroyDevice(VkDevice d, const VkAllocationCallbacks* a) {
    CR_FN(vkDestroyDevice); CR_FN(vkDestroyPipeline); CR_FN(vkDestroyPipelineLayout);
    CR_FN(vkDestroyDescriptorSetLayout);
    cr_drop(VK_NULL_HANDLE, VK_NULL_HANDLE, 1);
    cr_clear_destroy(d);
    if (cr_pipe) vkDestroyPipeline_(d, cr_pipe, NULL);
    if (cr_draw_pipe) vkDestroyPipeline_(d, cr_draw_pipe, NULL);
    cr_draw_pipe = VK_NULL_HANDLE;
    if (cr_pl) vkDestroyPipelineLayout_(d, cr_pl, NULL);
    if (cr_sl) vkDestroyDescriptorSetLayout_(d, cr_sl, NULL);
    cr_pipe = VK_NULL_HANDLE; cr_pl = VK_NULL_HANDLE; cr_sl = VK_NULL_HANDLE;
    vkDestroyDevice_(d, a);
    cr_dev = VK_NULL_HANDLE;
}

static VkResult VKAPI_CALL wsi_cr_CreateBuffer(VkDevice d, const VkBufferCreateInfo* ci,
        const VkAllocationCallbacks* a, VkBuffer* out) {
    CR_FN(vkCreateBuffer);
    VkBufferCreateInfo c = *ci;
    VkBufferUsageFlags2CreateInfoKHR u2;
    const VkBufferUsageFlags2CreateInfoKHR* in =
        m5_find(ci->pNext, VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO_KHR);
    VkBufferUsageFlags usage = in ? (VkBufferUsageFlags)in->usage : ci->usage;
    if (usage & VK_BUFFER_USAGE_CONDITIONAL_RENDERING_BIT_EXT) {
        usage &= ~(VkBufferUsageFlags)VK_BUFFER_USAGE_CONDITIONAL_RENDERING_BIT_EXT;
        usage |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    }
    if (usage & VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT) usage |= VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if ((ci->usage | usage) & (VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_CONDITIONAL_RENDERING_BIT_EXT))
        usage |= VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT_KHR;
    c.usage = usage;
    if (in) { u2 = *in; u2.usage = usage; u2.pNext = c.pNext; c.pNext = &u2; }
    return vkCreateBuffer_(d, &c, a, out);
}

/* any buffer may be bound to any allocation, so all of them need the device address flag */
static VkResult VKAPI_CALL wsi_cr_AllocateMemory(VkDevice d, const VkMemoryAllocateInfo* ai,
        const VkAllocationCallbacks* a, VkDeviceMemory* out) {
    CR_FN(vkAllocateMemory);
    VkMemoryAllocateFlagsInfo* old = NULL;
    for (const VkBaseInStructure* p = ai->pNext; p; p = p->pNext) {
        if (p->sType == VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO) old = (void*)(uintptr_t)p;
        /* imported memory is left as the app described it */
        if (p->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR ||
            p->sType == (VkStructureType)1000129000 /* import AHardwareBuffer */)
            return vkAllocateMemory_(d, ai, a, out);
    }
    if (old) {
        VkMemoryAllocateFlags keep = old->flags;
        old->flags |= VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT_KHR;
        VkResult r = vkAllocateMemory_(d, ai, a, out);
        old->flags = keep;
        return r;
    }
    VkMemoryAllocateFlagsInfo fi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO };
    fi.pNext = ai->pNext;
    fi.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT_KHR;
    VkMemoryAllocateInfo c = *ai;
    c.pNext = &fi;
    return vkAllocateMemory_(d, &c, a, out);
}

static uint64_t cr_address(VkBuffer buf) {
    CR_FN(vkGetBufferDeviceAddressKHR);
    VkBufferDeviceAddressInfoKHR i = { VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO_KHR };
    i.buffer = buf;
    return vkGetBufferDeviceAddressKHR_(cr_dev, &i);
}

/* synchronization2 names the same two bits */
static void VKAPI_CALL wsi_cr_CmdPipelineBarrier2KHR(VkCommandBuffer cb, const VkDependencyInfoKHR* dep) {
    CR_FN(vkCmdPipelineBarrier2KHR);
    VkDependencyInfoKHR c = *dep;
    VkMemoryBarrier2KHR* m = malloc((dep->memoryBarrierCount + 1) * sizeof *m);
    VkBufferMemoryBarrier2KHR* b = malloc((dep->bufferMemoryBarrierCount + 1) * sizeof *b);
#define CR_FIX(x)                                                                              \
    if ((x).srcStageMask & 0x40000ull) (x).srcStageMask = ((x).srcStageMask & ~0x40000ull) | 0x10000ull; \
    if ((x).dstStageMask & 0x40000ull) (x).dstStageMask = ((x).dstStageMask & ~0x40000ull) | 0x10000ull; \
    if ((x).dstAccessMask & 0x100000ull) (x).dstAccessMask = ((x).dstAccessMask & ~0x100000ull) | 0x8000ull
    if (m && b) {
        for (uint32_t i = 0; i < dep->memoryBarrierCount; i++) { m[i] = dep->pMemoryBarriers[i]; CR_FIX(m[i]); }
        for (uint32_t i = 0; i < dep->bufferMemoryBarrierCount; i++) { b[i] = dep->pBufferMemoryBarriers[i]; CR_FIX(b[i]); }
        c.pMemoryBarriers = m; c.pBufferMemoryBarriers = b;
    }
#undef CR_FIX
    vkCmdPipelineBarrier2KHR_(cb, &c);
    free(m); free(b);
}

static void VKAPI_CALL wsi_cr_CmdBindPipeline(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p) {
    CR_FN(vkCmdBindPipeline);
    cr_cb* s = cr_find(cb);
    if (s && bp == VK_PIPELINE_BIND_POINT_COMPUTE) s->pipe = p;
    if (s && bp == VK_PIPELINE_BIND_POINT_GRAPHICS) s->gpipe = p;
    vkCmdBindPipeline_(cb, bp, p);
}

static void VKAPI_CALL wsi_cr_CmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bp,
        VkPipelineLayout layout, uint32_t first, uint32_t count, const VkDescriptorSet* sets,
        uint32_t ndyn, const uint32_t* dyn) {
    CR_FN(vkCmdBindDescriptorSets);
    cr_cb* s = cr_find(cb);
    if (s && bp == VK_PIPELINE_BIND_POINT_COMPUTE && count <= 8 && ndyn <= CR_DYN) {
        uint32_t k = 0;   /* drop older binds that this one replaces completely */
        for (uint32_t i = 0; i < s->nbind; i++) {
            cr_bind* o = &s->bind[i];
            if (o->first >= first && o->first + o->count <= first + count) continue;
            s->bind[k++] = *o;
        }
        s->nbind = k;
        if (k < CR_BINDS) {
            cr_bind* b = &s->bind[s->nbind++];
            b->layout = layout; b->first = first; b->count = count; b->ndyn = ndyn;
            memcpy(b->set, sets, count * sizeof *sets);
            if (ndyn) memcpy(b->dyn, dyn, ndyn * sizeof *dyn);
        }
    }
    vkCmdBindDescriptorSets_(cb, bp, layout, first, count, sets, ndyn, dyn);
}

/* the driver does not know the conditional rendering stage and access bits */
static void VKAPI_CALL wsi_cr_CmdPipelineBarrier(VkCommandBuffer cb, VkPipelineStageFlags src,
        VkPipelineStageFlags dst, VkDependencyFlags dep, uint32_t nm, const VkMemoryBarrier* m,
        uint32_t nb, const VkBufferMemoryBarrier* b, uint32_t ni, const VkImageMemoryBarrier* im) {
    CR_FN(vkCmdPipelineBarrier);
    VkBufferMemoryBarrier* bb = nb ? malloc(nb * sizeof *bb) : NULL;
    for (uint32_t i = 0; bb && i < nb; i++) {
        bb[i] = b[i];
        if (bb[i].dstAccessMask & VK_ACCESS_CONDITIONAL_RENDERING_READ_BIT_EXT)
            bb[i].dstAccessMask = (bb[i].dstAccessMask &
                ~(VkAccessFlags)VK_ACCESS_CONDITIONAL_RENDERING_READ_BIT_EXT) | VK_ACCESS_MEMORY_READ_BIT;
    }
    VkMemoryBarrier* mm = nm ? malloc(nm * sizeof *mm) : NULL;
    for (uint32_t i = 0; mm && i < nm; i++) {
        mm[i] = m[i];
        if (mm[i].dstAccessMask & VK_ACCESS_CONDITIONAL_RENDERING_READ_BIT_EXT)
            mm[i].dstAccessMask = (mm[i].dstAccessMask &
                ~(VkAccessFlags)VK_ACCESS_CONDITIONAL_RENDERING_READ_BIT_EXT) | VK_ACCESS_MEMORY_READ_BIT;
    }
    const VkPipelineStageFlags cr = VK_PIPELINE_STAGE_CONDITIONAL_RENDERING_BIT_EXT;
    if (src & cr) src = (src & ~cr) | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    if (dst & cr) dst = (dst & ~cr) | VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    vkCmdPipelineBarrier_(cb, src, dst, dep, nm, mm ? mm : m, nb, bb ? bb : b, ni, im);
    free(mm); free(bb);
}

/* ---- conditional state ---- */
static void VKAPI_CALL wsi_cr_CmdBeginConditionalRendering(VkCommandBuffer cb,
        const VkConditionalRenderingBeginInfoEXT* bi) {
    cr_cb* s = cr_find(cb);
    if (!s) return;
    s->active = 1;
    s->cond = bi->buffer;
    s->index = (uint32_t)(bi->offset / 4);
    s->inverted = (bi->flags & VK_CONDITIONAL_RENDERING_INVERTED_BIT_EXT) != 0;
    s->cond_addr = cr_address(bi->buffer) + bi->offset;
}
static void VKAPI_CALL wsi_cr_CmdEndConditionalRendering(VkCommandBuffer cb) {
    cr_cb* s = cr_find(cb);
    if (s) s->active = 0;
}

static void cr_barrier(VkCommandBuffer cb, VkPipelineStageFlags ss, VkAccessFlags sa,
        VkPipelineStageFlags ds, VkAccessFlags da) {
    CR_FN(vkCmdPipelineBarrier);
    VkMemoryBarrier m = { VK_STRUCTURE_TYPE_MEMORY_BARRIER, NULL, sa, da };
    vkCmdPipelineBarrier_(cb, ss, ds, 0, 1, &m, 0, NULL, 0, NULL);
}

/* give the app its compute state back */
static void cr_restore(cr_cb* s) {
    CR_FN(vkCmdBindPipeline); CR_FN(vkCmdBindDescriptorSets);
    if (s->pipe) vkCmdBindPipeline_(s->cb, VK_PIPELINE_BIND_POINT_COMPUTE, s->pipe);
    for (uint32_t i = 0; i < s->nbind; i++) {
        cr_bind* b = &s->bind[i];
        vkCmdBindDescriptorSets_(s->cb, VK_PIPELINE_BIND_POINT_COMPUTE, b->layout, b->first, b->count,
                                 b->set, b->ndyn, b->dyn);
    }
}

/* record the draw helper before a render pass; its count grows as draws are recorded */
static void cr_draw_block(cr_cb* s) {
    s->count = NULL;
    CR_FN(vkCmdBindPipeline); CR_FN(vkCmdBindDescriptorSets); CR_FN(vkCmdDispatch);
    CR_FN(vkAllocateDescriptorSets); CR_FN(vkUpdateDescriptorSets);
    if (!cr_setup()) goto fail;
    cr_arena* a = s->arena;
    if (!a || a->used + CR_ARENA / 4 > CR_ARENA || a->blocks == CR_BLOCKS) {
        cr_arena* next = a ? a->next : NULL;
        if (!next) {
            next = cr_arena_new();
            if (!next) goto fail;
            if (a) a->next = next; else s->arenas = next;
        }
        s->arena = a = next;
    }
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    ai.descriptorPool = a->pool; ai.descriptorSetCount = 1; ai.pSetLayouts = &cr_sl;
    VkDescriptorSet set;
    if (vkAllocateDescriptorSets_(cr_dev, &ai, &set)) goto fail;
    a->blocks++;
    VkDescriptorBufferInfo bi[2] = { { a->buf, a->used, VK_WHOLE_SIZE }, { a->buf, 0, VK_WHOLE_SIZE } };
    VkWriteDescriptorSet w[2];
    memset(w, 0, sizeof w);
    for (uint32_t i = 0; i < 2; i++) {
        w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[i].dstSet = set; w[i].dstBinding = i; w[i].descriptorCount = 1;
        w[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w[i].pBufferInfo = &bi[i];
    }
    vkUpdateDescriptorSets_(cr_dev, 2, w, 0, NULL);
    uint32_t* head = (uint32_t*)(a->map + a->used);
    head[0] = head[1] = head[2] = head[3] = 0;
    s->count = head;
    s->first = a->used + 16;
    s->cap = (CR_ARENA - s->first) / CR_ENTRY;
    a->used = (s->first + 255) & ~255u;   /* an empty block keeps its header */

    cr_barrier(s->cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    vkCmdBindPipeline_(s->cb, VK_PIPELINE_BIND_POINT_COMPUTE, cr_draw_pipe);
    vkCmdBindDescriptorSets_(s->cb, VK_PIPELINE_BIND_POINT_COMPUTE, cr_pl, 0, 1, &set, 0, NULL);
    vkCmdDispatch_(s->cb, 1, 1, 1);
    cr_barrier(s->cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
               VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, VK_ACCESS_INDIRECT_COMMAND_READ_BIT);
    cr_restore(s);
    return;
fail:
    fprintf(stderr, "vulkan_error:: conditional rendering: draws of this block stay unconditional\n");
}

/* add n draws to the list; args for a direct draw, else they are read from src. Returns the
 * arena offset of the first command, or 0 if they have to stay unconditional */
static VkDeviceSize cr_draw_add(cr_cb* s, uint32_t n, uint32_t words, const uint32_t* args,
        uint64_t src, uint32_t stride, uint64_t cnt) {
    if (!s->count || n > s->cap - s->count[0]) {
        static int warned;
        if (!warned++) fprintf(stderr, "vulkan_warning:: draw not conditional (no list for this pass, or full)\n");
        return 0;
    }
    uint32_t off = s->first + s->count[0] * CR_ENTRY;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t* e = (uint32_t*)(s->arena->map + off + i * CR_ENTRY);
        uint64_t from = src ? src + (uint64_t)i * stride : 0;
        memset(e, 0, CR_ENTRY);
        if (s->active) { e[0] = (uint32_t)s->cond_addr; e[1] = (uint32_t)(s->cond_addr >> 32); }
        e[2] = (uint32_t)from; e[3] = (uint32_t)(from >> 32);
        e[4] = s->inverted; e[5] = words;
        e[6] = (uint32_t)cnt; e[7] = (uint32_t)(cnt >> 32); e[18] = i;
        if (args) memcpy(e + 8, args, words * 4);
    }
    s->count[0] += n;
    s->arena->used = (off + n * CR_ENTRY + 255) & ~255u;
    return off + CR_OUT;
}

/* args: direct group counts, or NULL to take them from ibuf at ioff */
static void cr_dispatch(cr_cb* s, const uint32_t* args, VkBuffer ibuf, VkDeviceSize ioff) {
    CR_FN(vkCmdUpdateBuffer); CR_FN(vkCmdCopyBuffer); CR_FN(vkCmdBindPipeline);
    CR_FN(vkCmdBindDescriptorSets); CR_FN(vkCmdDispatch); CR_FN(vkCmdDispatchIndirect);
    CR_FN(vkAllocateDescriptorSets); CR_FN(vkUpdateDescriptorSets);
    VkCommandBuffer cb = s->cb;
    if (!cr_setup()) goto fail;
    if (!s->cur || s->used == CR_SLOTS) {
        cr_chunk* c = s->cur ? s->cur->next : NULL;
        if (!c) {
            c = cr_chunk_new();
            if (!c) goto fail;
            if (s->cur) s->cur->next = c; else s->chunks = c;
        }
        s->cur = c; s->used = 0;
    }
    VkDeviceSize off = (VkDeviceSize)s->used++ * CR_STRIDE;
    VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
    ai.descriptorPool = s->cur->pool; ai.descriptorSetCount = 1; ai.pSetLayouts = &cr_sl;
    VkDescriptorSet set;
    if (vkAllocateDescriptorSets_(cr_dev, &ai, &set)) goto fail;
    VkDescriptorBufferInfo bi[2] = { { s->cur->buf, off, 20 }, { s->cond, 0, VK_WHOLE_SIZE } };
    VkWriteDescriptorSet w[2];
    memset(w, 0, sizeof w);
    for (uint32_t i = 0; i < 2; i++) {
        w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[i].dstSet = set; w[i].dstBinding = i; w[i].descriptorCount = 1;
        w[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w[i].pBufferInfo = &bi[i];
    }
    vkUpdateDescriptorSets_(cr_dev, 2, w, 0, NULL);

    cr_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_ACCESS_MEMORY_WRITE_BIT,
               VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
               VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT);
    uint32_t data[5] = { 0, 0, 0, s->inverted, s->index };
    if (args) {
        memcpy(data, args, 12);
        vkCmdUpdateBuffer_(cb, s->cur->buf, off, 20, data);
    } else {
        VkBufferCopy copy = { ioff, off, 12 };
        vkCmdCopyBuffer_(cb, ibuf, s->cur->buf, 1, &copy);
        vkCmdUpdateBuffer_(cb, s->cur->buf, off + 12, 8, data + 3);
    }
    cr_barrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
               VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    vkCmdBindPipeline_(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cr_pipe);
    vkCmdBindDescriptorSets_(cb, VK_PIPELINE_BIND_POINT_COMPUTE, cr_pl, 0, 1, &set, 0, NULL);
    vkCmdDispatch_(cb, 1, 1, 1);
    cr_barrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
               VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT, VK_ACCESS_INDIRECT_COMMAND_READ_BIT);

    cr_restore(s);
    vkCmdDispatchIndirect_(cb, s->cur->buf, off);
    return;
fail:
    fprintf(stderr, "vulkan_error:: conditional dispatch dropped: helper resources failed\n");
}

static void VKAPI_CALL wsi_cr_CmdDispatch(VkCommandBuffer cb, uint32_t x, uint32_t y, uint32_t z) {
    CR_FN(vkCmdDispatch);
    cr_cb* s = cr_find(cb);
    if (!s || !s->active) { vkCmdDispatch_(cb, x, y, z); return; }
    uint32_t args[3] = { x, y, z };
    cr_dispatch(s, args, VK_NULL_HANDLE, 0);
}
static void VKAPI_CALL wsi_cr_CmdDispatchIndirect(VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off) {
    CR_FN(vkCmdDispatchIndirect);
    cr_cb* s = cr_find(cb);
    if (!s || !s->active) { vkCmdDispatchIndirect_(cb, buf, off); return; }
    cr_dispatch(s, NULL, buf, off);
}

static void VKAPI_CALL wsi_cr_CmdDraw(VkCommandBuffer cb, uint32_t nv, uint32_t ni,
        uint32_t fv, uint32_t fi) {
    cr_cb* s = cr_find(cb);
    uint32_t cmd[4] = { nv, ni, fv, fi };
    VkDeviceSize off = s && s->active ? cr_draw_add(s, 1, 4, cmd, 0, 0, 0) : 0;
    if (off) { CR_FN(vkCmdDrawIndirect); vkCmdDrawIndirect_(cb, s->arena->buf, off, 1, CR_ENTRY); }
    else { CR_FN(vkCmdDraw); vkCmdDraw_(cb, nv, ni, fv, fi); }
}
static void VKAPI_CALL wsi_cr_CmdDrawIndexed(VkCommandBuffer cb, uint32_t nx, uint32_t ni,
        uint32_t fx, int32_t vo, uint32_t fi) {
    cr_cb* s = cr_find(cb);
    uint32_t cmd[5] = { nx, ni, fx, (uint32_t)vo, fi };
    VkDeviceSize off = s && s->active ? cr_draw_add(s, 1, 5, cmd, 0, 0, 0) : 0;
    if (off) { CR_FN(vkCmdDrawIndexedIndirect); vkCmdDrawIndexedIndirect_(cb, s->arena->buf, off, 1, CR_ENTRY); }
    else { CR_FN(vkCmdDrawIndexed); vkCmdDrawIndexed_(cb, nx, ni, fx, vo, fi); }
}
#define CR_INDIRECT(f, words)                                                              \
static void VKAPI_CALL wsi_cr_##f(VkCommandBuffer cb, VkBuffer buf, VkDeviceSize at,      \
        uint32_t n, uint32_t stride) {                                                     \
    CR_FN(vk##f);                                                                          \
    cr_cb* s = cr_find(cb);                                                                \
    VkDeviceSize off = s && s->active && n                                                 \
        ? cr_draw_add(s, n, words, NULL, cr_address(buf) + at, stride, 0) : 0;             \
    if (off) vk##f##_(cb, s->arena->buf, off, n, CR_ENTRY);                                \
    else vk##f##_(cb, buf, at, n, stride);                                                 \
}
CR_INDIRECT(CmdDrawIndirect, 4)
CR_INDIRECT(CmdDrawIndexedIndirect, 5)

/* The count is only known on the GPU: record maxn single draws (no multiDrawIndirect on
 * Mali) and let the helper give the ones past the count zero instances. */
static void cr_count_draw(VkCommandBuffer cb, VkBuffer buf, VkDeviceSize at, VkBuffer cnt,
        VkDeviceSize cnt_at, uint32_t maxn, uint32_t stride, int indexed) {
    CR_FN(vkCmdDrawIndirect); CR_FN(vkCmdDrawIndexedIndirect);
    cr_cb* s = cr_find(cb);
    if (!maxn) return;
    VkDeviceSize off = s ? cr_draw_add(s, maxn, indexed ? 5 : 4, NULL, cr_address(buf) + at,
                                       stride, cr_address(cnt) + cnt_at) : 0;
    if (!off) {   /* drawing all maxn would be wrong */
        static int warned;
        if (!warned++) fprintf(stderr, "vulkan_error:: draw indirect count dropped (no list, or %u draws do not fit)\n", maxn);
        return;
    }
    for (uint32_t i = 0; i < maxn; i++) {
        VkDeviceSize o = off + (VkDeviceSize)i * CR_ENTRY;
        if (indexed) vkCmdDrawIndexedIndirect_(cb, s->arena->buf, o, 1, CR_ENTRY);
        else vkCmdDrawIndirect_(cb, s->arena->buf, o, 1, CR_ENTRY);
    }
}
static void VKAPI_CALL wsi_cr_CmdDrawIndirectCount(VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off,
        VkBuffer cnt, VkDeviceSize cnt_off, uint32_t maxn, uint32_t stride) {
    cr_count_draw(cb, buf, off, cnt, cnt_off, maxn, stride, 0);
}
static void VKAPI_CALL wsi_cr_CmdDrawIndexedIndirectCount(VkCommandBuffer cb, VkBuffer buf, VkDeviceSize off,
        VkBuffer cnt, VkDeviceSize cnt_off, uint32_t maxn, uint32_t stride) {
    cr_count_draw(cb, buf, off, cnt, cnt_off, maxn, stride, 1);
}

static void cr_pass_begin(VkCommandBuffer cb, VkRenderPass rp) {
    cr_cb* s = cr_find(cb);
    if (s) { s->rp = rp; s->subpass = 0; cr_draw_block(s); }
}
static void cr_pass_end(VkCommandBuffer cb) {
    cr_cb* s = cr_find(cb);
    if (s) { s->count = NULL; s->rp = VK_NULL_HANDLE; s->dynamic = 0; }
}

/* the helper goes in front of the pass */
#define CR_BEGIN(f, params, args)                                  \
static void VKAPI_CALL wsi_cr_##f params {                        \
    CR_FN(vk##f); cr_pass_begin(cb, i->renderPass); vk##f##_ args;               \
}
#define CR_END(f, params, args)                                    \
static void VKAPI_CALL wsi_cr_##f params {                        \
    CR_FN(vk##f); vk##f##_ args; cr_pass_end(cb);                 \
}
CR_BEGIN(CmdBeginRenderPass, (VkCommandBuffer cb, const VkRenderPassBeginInfo* i, VkSubpassContents c), (cb, i, c))
CR_BEGIN(CmdBeginRenderPass2, (VkCommandBuffer cb, const VkRenderPassBeginInfo* i, const VkSubpassBeginInfo* c), (cb, i, c))
CR_BEGIN(CmdBeginRenderPass2KHR, (VkCommandBuffer cb, const VkRenderPassBeginInfo* i, const VkSubpassBeginInfo* c), (cb, i, c))
CR_END(CmdEndRenderPass, (VkCommandBuffer cb), (cb))
CR_END(CmdEndRenderPass2, (VkCommandBuffer cb, const VkSubpassEndInfo* i), (cb, i))
CR_END(CmdEndRenderPass2KHR, (VkCommandBuffer cb, const VkSubpassEndInfo* i), (cb, i))
CR_END(CmdEndRenderingKHR, (VkCommandBuffer cb), (cb))
static void VKAPI_CALL wsi_cr_CmdBeginRenderingKHR(VkCommandBuffer cb, const VkRenderingInfoKHR* i) {
    CR_FN(vkCmdBeginRenderingKHR);
    /* nothing may be recorded between a suspended pass and its resume */
    if (!(i->flags & VK_RENDERING_RESUMING_BIT_KHR)) {
        cr_pass_begin(cb, VK_NULL_HANDLE);
        cr_dynamic_begin(cr_find(cb), i);
    }
    vkCmdBeginRenderingKHR_(cb, i);
}

/* there is no indirect dispatch with a base, so only base 0 can be made conditional */
#define CR_BASE(f)                                                                         \
static void VKAPI_CALL wsi_cr_##f(VkCommandBuffer cb, uint32_t bx, uint32_t by,           \
        uint32_t bz, uint32_t x, uint32_t y, uint32_t z) {                                 \
    CR_FN(vk##f);                                                                          \
    cr_cb* s = cr_find(cb);                                                                \
    if (s && s->active) {                                                                  \
        if (!(bx | by | bz)) {                                                             \
            uint32_t args[3] = { x, y, z };                                                \
            cr_dispatch(s, args, VK_NULL_HANDLE, 0);                                       \
            return;                                                                        \
        }                                                                                  \
        static int warned;                                                                 \
        if (!warned++) fprintf(stderr, "vulkan_warning:: dispatch with a base is not conditional\n"); \
    }                                                                                      \
    vk##f##_(cb, bx, by, bz, x, y, z);                                                     \
}
CR_BASE(CmdDispatchBase)
CR_BASE(CmdDispatchBaseKHR)

#include "vk_conditional_clear.h"

static PFN_vkVoidFunction wsi_cr_lookup(VkDevice d, const char* n) {
    if (!wsi_cr_on) return NULL;
    if (d) cr_dev = d;
    if (wsi_dic_on) {
        if (!strcmp(n, "vkCmdDrawIndirectCount") || !strcmp(n, "vkCmdDrawIndirectCountKHR"))
            return (PFN_vkVoidFunction)wsi_cr_CmdDrawIndirectCount;
        if (!strcmp(n, "vkCmdDrawIndexedIndirectCount") || !strcmp(n, "vkCmdDrawIndexedIndirectCountKHR"))
            return (PFN_vkVoidFunction)wsi_cr_CmdDrawIndexedIndirectCount;
    }
    if (!strcmp(n, "vkCmdBeginConditionalRenderingEXT"))
        return (PFN_vkVoidFunction)wsi_cr_CmdBeginConditionalRendering;
    if (!strcmp(n, "vkCmdEndConditionalRenderingEXT"))
        return (PFN_vkVoidFunction)wsi_cr_CmdEndConditionalRendering;
#define CR(f) if (!strcmp(n, "vk" #f)) return (PFN_vkVoidFunction)wsi_cr_##f
    CR(AllocateCommandBuffers); CR(FreeCommandBuffers); CR(DestroyCommandPool);
    CR(BeginCommandBuffer); CR(DestroyDevice); CR(CreateBuffer); CR(CmdBindPipeline);
    CR(CmdBindDescriptorSets); CR(CmdPipelineBarrier); CR(CmdDispatch); CR(CmdDispatchIndirect);
    CR(CmdDraw); CR(CmdDrawIndexed); CR(CmdDrawIndirect); CR(CmdDrawIndexedIndirect);
    CR(AllocateMemory);
    CR(CreateImage); CR(DestroyImage); CR(CreateImageView); CR(DestroyImageView);
    CR(CreateRenderPass); CR(DestroyRenderPass); CR(CmdNextSubpass); CR(CmdClearAttachments);
    CR(CmdSetViewport); CR(CmdSetScissor); CR(CmdSetBlendConstants);
    CR(CmdSetStencilReference); CR(CmdSetStencilCompareMask); CR(CmdSetStencilWriteMask);
#undef CR
    /* only where the function exists below us */
#define CR(f) if (!strcmp(n, "vk" #f)) \
        return wsi_below_cr(d ? d : g_c->dev, n) ? (PFN_vkVoidFunction)wsi_cr_##f : NULL
    CR(CmdBeginRenderPass); CR(CmdBeginRenderPass2); CR(CmdBeginRenderPass2KHR);
    CR(CmdEndRenderPass); CR(CmdEndRenderPass2); CR(CmdEndRenderPass2KHR);
    CR(CmdBeginRenderingKHR); CR(CmdEndRenderingKHR); CR(CmdPipelineBarrier2KHR);
    CR(CmdDispatchBase); CR(CmdDispatchBaseKHR);
    CR(CreateRenderPass2); CR(CreateRenderPass2KHR);
    CR(CmdNextSubpass2); CR(CmdNextSubpass2KHR);
#undef CR
    return NULL;
}
#undef CR_FN
#endif
