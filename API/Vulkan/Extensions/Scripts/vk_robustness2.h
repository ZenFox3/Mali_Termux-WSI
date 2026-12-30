/* VK_EXT_robustness2 / VK_KHR_robustness2, nullDescriptor only, for drivers with neither.
 * VK_NULL_HANDLE descriptors and vertex buffers are replaced with zero filled dummies.
 * robustBufferAccess2 and robustImageAccess2 are NOT provided. VK_EMU_ROBUSTNESS2=0 turns it off.
 *
 * Limits of this approach (no shader rewriting):
 *  - image dummies are 1x1 2D RGBA8: other view types / integer formats are not covered;
 *  - size queries report the dummy size instead of 0;
 *  - writes through a null storage descriptor land in the dummy and are not discarded. */
#ifndef WSI_VK_ROBUSTNESS2_H
#define WSI_VK_ROBUSTNESS2_H

#define RB2_BYTES 65536u
#define RB2_TMPLS 1024
#define RB2_KHR "VK_KHR_robustness2"
#define RB2_EXT "VK_EXT_robustness2"

static int wsi_rb2_on;   /* the app asked for nullDescriptor on the device being created */
static PFN_vkVoidFunction wsi_rb2_next(VkDevice d, const char* n);

static struct {
    VkDevice dev;                 /* set only when every dummy below exists */
    VkBuffer buf[2];              /* [0] read only, [1] storage */
    VkDeviceMemory bmem[2];
    VkBufferView bview[2];
    VkImage img[2];
    VkDeviceMemory imem[2];
    VkImageView iview[2];
} rb2;

typedef struct {
    VkDescriptorUpdateTemplate tmpl;
    uint32_t n;
    VkDescriptorUpdateTemplateEntry* e;
    size_t size;                  /* bytes of pData the template reads */
} rb2_tmpl;
static rb2_tmpl rb2_t[RB2_TMPLS];
static pthread_mutex_t rb2_mu = PTHREAD_MUTEX_INITIALIZER;

static int wsi_rb2_can(VkPhysicalDevice pd) {
    const char* off = getenv("VK_EMU_ROBUSTNESS2");
    if (off && off[0] == '0') return 0;
    PFN_vkEnumerateDeviceExtensionProperties real = (PFN_vkEnumerateDeviceExtensionProperties)
        g_real_gipa(g_c->inst, "vkEnumerateDeviceExtensionProperties");
    uint32_t n = 0;
    if (!real || real(pd, NULL, &n, NULL)) return 0;
    VkExtensionProperties* x = malloc((n + 1) * sizeof *x);
    if (!x) return 0;
    int have = 0;
    real(pd, NULL, &n, x);
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(x[i].extensionName, RB2_EXT) || !strcmp(x[i].extensionName, RB2_KHR)) have = 1;
    free(x);
    return !have;
}

static void wsi_rb2_features(VkPhysicalDevice pd, void* pNext) {
    if (!wsi_rb2_can(pd)) return;
    for (VkBaseOutStructure* p = pNext; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT) {
            VkPhysicalDeviceRobustness2FeaturesEXT* f = (void*)p;
            f->robustBufferAccess2 = VK_FALSE;
            f->robustImageAccess2 = VK_FALSE;
            f->nullDescriptor = VK_TRUE;
        }
}

static void wsi_rb2_properties(VkPhysicalDevice pd, void* pNext) {
    if (!wsi_rb2_can(pd)) return;
    for (VkBaseOutStructure* p = pNext; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_PROPERTIES_EXT) {
            VkPhysicalDeviceRobustness2PropertiesEXT* r = (void*)p;
            r->robustStorageBufferAccessSizeAlignment = 4;
            r->robustUniformBufferAccessSizeAlignment = 256;
        }
}

static int wsi_rb2_wants_null(const VkDeviceCreateInfo* ci) {
    for (const VkBaseInStructure* p = ci->pNext; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT)
            return ((const VkPhysicalDeviceRobustness2FeaturesEXT*)p)->nullDescriptor;
    return 0;
}

/* ---- dummy resources ---- */

#define RB2_FN(name) PFN_vk##name name = (PFN_vk##name)gd(dev, "vk" #name)
#define RB2_TRY(x) do { if ((x) != VK_SUCCESS) goto fail; } while (0)

static uint32_t rb2_memtype(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < g_mp.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (g_mp.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

static void wsi_rb2_device_created(VkDevice dev) {
    PFN_vkGetDeviceProcAddr gd = wsi_real_gdpa_get();
    if (!wsi_rb2_on || !gd) return;
    RB2_FN(CreateBuffer); RB2_FN(GetBufferMemoryRequirements); RB2_FN(AllocateMemory);
    RB2_FN(BindBufferMemory); RB2_FN(MapMemory); RB2_FN(UnmapMemory); RB2_FN(CreateBufferView);
    RB2_FN(CreateImage); RB2_FN(GetImageMemoryRequirements); RB2_FN(BindImageMemory);
    RB2_FN(CreateImageView); RB2_FN(CreateCommandPool); RB2_FN(DestroyCommandPool);
    RB2_FN(AllocateCommandBuffers); RB2_FN(BeginCommandBuffer); RB2_FN(EndCommandBuffer);
    RB2_FN(CmdPipelineBarrier); RB2_FN(CmdClearColorImage); RB2_FN(QueueSubmit);
    RB2_FN(QueueWaitIdle);
    VkCommandPool pool = VK_NULL_HANDLE;
    memset(&rb2, 0, sizeof rb2);

    for (int i = 0; i < 2; i++) {
        VkBufferCreateInfo bc = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
        bc.size = RB2_BYTES;
        bc.usage = i ? VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT
                     : VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT |
                       VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
        RB2_TRY(CreateBuffer(dev, &bc, NULL, &rb2.buf[i]));
        VkMemoryRequirements mr;
        GetBufferMemoryRequirements(dev, rb2.buf[i], &mr);
        VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, NULL, mr.size,
            rb2_memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                           VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) };
        RB2_TRY(AllocateMemory(dev, &ai, NULL, &rb2.bmem[i]));
        RB2_TRY(BindBufferMemory(dev, rb2.buf[i], rb2.bmem[i], 0));
        void* map;
        RB2_TRY(MapMemory(dev, rb2.bmem[i], 0, VK_WHOLE_SIZE, 0, &map));
        memset(map, 0, RB2_BYTES);
        UnmapMemory(dev, rb2.bmem[i]);
        VkBufferViewCreateInfo vc = { VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO, NULL, 0,
            rb2.buf[i], VK_FORMAT_R8G8B8A8_UNORM, 0, VK_WHOLE_SIZE };
        RB2_TRY(CreateBufferView(dev, &vc, NULL, &rb2.bview[i]));

        VkImageCreateInfo ic = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
        ic.imageType = VK_IMAGE_TYPE_2D;
        ic.format = VK_FORMAT_R8G8B8A8_UNORM;
        ic.extent = (VkExtent3D){ 1, 1, 1 };
        ic.mipLevels = ic.arrayLayers = 1;
        ic.samples = VK_SAMPLE_COUNT_1_BIT;
        ic.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                   (i ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_SAMPLED_BIT);
        RB2_TRY(CreateImage(dev, &ic, NULL, &rb2.img[i]));
        GetImageMemoryRequirements(dev, rb2.img[i], &mr);
        ai.allocationSize = mr.size;
        ai.memoryTypeIndex = rb2_memtype(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        RB2_TRY(AllocateMemory(dev, &ai, NULL, &rb2.imem[i]));
        RB2_TRY(BindImageMemory(dev, rb2.img[i], rb2.imem[i], 0));
        VkImageViewCreateInfo iv = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
        iv.image = rb2.img[i];
        iv.viewType = VK_IMAGE_VIEW_TYPE_2D;
        iv.format = ic.format;
        iv.subresourceRange = (VkImageSubresourceRange){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        RB2_TRY(CreateImageView(dev, &iv, NULL, &rb2.iview[i]));
    }

    /* clear both images to zero and leave them in GENERAL */
    VkCommandPoolCreateInfo pc = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    pc.queueFamilyIndex = g_c->qfi;
    RB2_TRY(CreateCommandPool(dev, &pc, NULL, &pool));
    VkCommandBufferAllocateInfo ca = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL,
        pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1 };
    VkCommandBuffer cb;
    RB2_TRY(AllocateCommandBuffers(dev, &ca, &cb));
    VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
    RB2_TRY(BeginCommandBuffer(cb, &bi));
    for (int i = 0; i < 2; i++) {
        VkImageSubresourceRange r = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
        b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = rb2.img[i];
        b.subresourceRange = r;
        CmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           0, 0, NULL, 0, NULL, 1, &b);
        VkClearColorValue zero = { { 0 } };
        CmdClearColorImage(cb, rb2.img[i], VK_IMAGE_LAYOUT_GENERAL, &zero, 1, &r);
    }
    RB2_TRY(EndCommandBuffer(cb));
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cb;
    RB2_TRY(QueueSubmit(g_c->queue, 1, &si, VK_NULL_HANDLE));
    RB2_TRY(QueueWaitIdle(g_c->queue));
    DestroyCommandPool(dev, pool, NULL);
    rb2.dev = dev;
    return;
fail:
    if (pool) DestroyCommandPool(dev, pool, NULL);
    fprintf(stderr, "vulkan_error:: nullDescriptor emulation: dummy setup failed\n");
    wsi_rb2_on = 0;
}

/* ---- patching ---- */

static int rb2_kind(VkDescriptorType t) {   /* 1 image, 2 buffer, 3 texel view, 0 other */
    switch (t) {
    case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
    case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:
    case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:          return 1;
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:
    case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC:
    case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC: return 2;
    case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
    case VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:   return 3;
    default:                                        return 0;
    }
}

static size_t rb2_elem(VkDescriptorType t) {
    switch (rb2_kind(t)) {
    case 1:  return sizeof(VkDescriptorImageInfo);
    case 2:  return sizeof(VkDescriptorBufferInfo);
    case 3:  return sizeof(VkBufferView);
    default: return t == VK_DESCRIPTOR_TYPE_SAMPLER ? sizeof(VkDescriptorImageInfo) : 8;
    }
}

/* replace one descriptor in place if it is null */
static void rb2_fix(VkDescriptorType t, void* p) {
    switch (rb2_kind(t)) {
    case 1: {
        VkDescriptorImageInfo* i = p;
        if (i->imageView) return;
        i->imageView = rb2.iview[t == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE];
        i->imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        break;
    }
    case 2: {
        VkDescriptorBufferInfo* b = p;
        if (b->buffer) return;
        int dyn = t == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ||
                  t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
        b->buffer = rb2.buf[t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER ||
                            t == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC];
        b->offset = 0;
        b->range = dyn ? 4096 : VK_WHOLE_SIZE;   /* leave room for dynamic offsets */
        break;
    }
    case 3: {
        VkBufferView* v = p;
        if (!*v) *v = rb2.bview[t == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER];
        break;
    }
    default: break;
    }
}

/* copy of the writes with patched info arrays; one allocation, NULL on OOM */
static VkWriteDescriptorSet* rb2_writes(uint32_t n, const VkWriteDescriptorSet* w) {
    size_t total = n * sizeof *w;
    for (uint32_t i = 0; i < n; i++)
        if (rb2_kind(w[i].descriptorType))
            total += w[i].descriptorCount * rb2_elem(w[i].descriptorType);
    VkWriteDescriptorSet* out = malloc(total ? total : 1);
    if (!out) return NULL;
    memcpy(out, w, n * sizeof *w);
    char* at = (char*)(out + n);
    for (uint32_t i = 0; i < n; i++) {
        VkDescriptorType t = w[i].descriptorType;
        int k = rb2_kind(t);
        if (!k) continue;
        const void* src = k == 1 ? (const void*)w[i].pImageInfo :
                          k == 2 ? (const void*)w[i].pBufferInfo : (const void*)w[i].pTexelBufferView;
        if (!src) continue;
        size_t es = rb2_elem(t), len = es * w[i].descriptorCount;
        memcpy(at, src, len);
        for (uint32_t j = 0; j < w[i].descriptorCount; j++) rb2_fix(t, at + j * es);
        if (k == 1) out[i].pImageInfo = (const void*)at;
        else if (k == 2) out[i].pBufferInfo = (const void*)at;
        else out[i].pTexelBufferView = (const void*)at;
        at += len;
    }
    return out;
}

/* patched copy of a template's pData, or NULL if the template is unknown */
static void* rb2_data(VkDescriptorUpdateTemplate tmpl, const void* data) {
    char* copy = NULL;
    pthread_mutex_lock(&rb2_mu);
    for (int k = 0; k < RB2_TMPLS; k++) {
        if (rb2_t[k].tmpl != tmpl) continue;
        copy = malloc(rb2_t[k].size ? rb2_t[k].size : 1);
        if (!copy) break;
        memcpy(copy, data, rb2_t[k].size);
        for (uint32_t i = 0; i < rb2_t[k].n; i++) {
            const VkDescriptorUpdateTemplateEntry* e = &rb2_t[k].e[i];
            if (!rb2_kind(e->descriptorType)) continue;
            for (uint32_t j = 0; j < e->descriptorCount; j++)
                rb2_fix(e->descriptorType, copy + e->offset + j * e->stride);
        }
        break;
    }
    pthread_mutex_unlock(&rb2_mu);
    return copy;
}

/* ---- hooks ---- */

#define RB2_NEXT(d, name) PFN_##name next = (PFN_##name)wsi_rb2_next(d, #name)

static void VKAPI_CALL wsi_rb2_UpdateDescriptorSets(VkDevice d, uint32_t nw,
        const VkWriteDescriptorSet* w, uint32_t nc, const VkCopyDescriptorSet* c) {
    RB2_NEXT(d, vkUpdateDescriptorSets);
    VkWriteDescriptorSet* fixed = d == rb2.dev ? rb2_writes(nw, w) : NULL;
    next(d, nw, fixed ? fixed : w, nc, c);
    free(fixed);
}

static VkResult VKAPI_CALL wsi_rb2_CreateDescriptorUpdateTemplate(VkDevice d,
        const VkDescriptorUpdateTemplateCreateInfo* ci, const VkAllocationCallbacks* a,
        VkDescriptorUpdateTemplate* out) {
    RB2_NEXT(d, vkCreateDescriptorUpdateTemplate);
    VkResult r = next(d, ci, a, out);
    if (r != VK_SUCCESS) return r;
    uint32_t n = ci->descriptorUpdateEntryCount;
    VkDescriptorUpdateTemplateEntry* e = malloc((n + 1) * sizeof *e);
    if (!e) return r;
    memcpy(e, ci->pDescriptorUpdateEntries, n * sizeof *e);
    size_t size = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (!e[i].descriptorCount) continue;
        size_t end = e[i].descriptorType == VK_DESCRIPTOR_TYPE_INLINE_UNIFORM_BLOCK_EXT
            ? e[i].offset + e[i].descriptorCount
            : e[i].offset + (e[i].descriptorCount - 1) * e[i].stride + rb2_elem(e[i].descriptorType);
        if (end > size) size = end;
    }
    pthread_mutex_lock(&rb2_mu);
    int k = 0;
    while (k < RB2_TMPLS && rb2_t[k].tmpl) k++;
    if (k < RB2_TMPLS) rb2_t[k] = (rb2_tmpl){ *out, n, e, size };
    else free(e);
    pthread_mutex_unlock(&rb2_mu);
    return r;
}

static void VKAPI_CALL wsi_rb2_DestroyDescriptorUpdateTemplate(VkDevice d,
        VkDescriptorUpdateTemplate t, const VkAllocationCallbacks* a) {
    RB2_NEXT(d, vkDestroyDescriptorUpdateTemplate);
    pthread_mutex_lock(&rb2_mu);
    for (int k = 0; t && k < RB2_TMPLS; k++)
        if (rb2_t[k].tmpl == t) { free(rb2_t[k].e); memset(&rb2_t[k], 0, sizeof rb2_t[k]); }
    pthread_mutex_unlock(&rb2_mu);
    next(d, t, a);
}

static void VKAPI_CALL wsi_rb2_UpdateDescriptorSetWithTemplate(VkDevice d, VkDescriptorSet set,
        VkDescriptorUpdateTemplate t, const void* data) {
    RB2_NEXT(d, vkUpdateDescriptorSetWithTemplate);
    void* fixed = d == rb2.dev ? rb2_data(t, data) : NULL;
    next(d, set, t, fixed ? fixed : data);
    free(fixed);
}

static void VKAPI_CALL wsi_rb2_CmdPushDescriptorSetKHR(VkCommandBuffer cb, VkPipelineBindPoint bp,
        VkPipelineLayout layout, uint32_t set, uint32_t n, const VkWriteDescriptorSet* w) {
    RB2_NEXT(rb2.dev, vkCmdPushDescriptorSetKHR);
    VkWriteDescriptorSet* fixed = rb2.dev ? rb2_writes(n, w) : NULL;
    next(cb, bp, layout, set, n, fixed ? fixed : w);
    free(fixed);
}

static void VKAPI_CALL wsi_rb2_CmdPushDescriptorSetWithTemplateKHR(VkCommandBuffer cb,
        VkDescriptorUpdateTemplate t, VkPipelineLayout layout, uint32_t set, const void* data) {
    RB2_NEXT(rb2.dev, vkCmdPushDescriptorSetWithTemplateKHR);
    void* fixed = rb2.dev ? rb2_data(t, data) : NULL;
    next(cb, t, layout, set, fixed ? fixed : data);
    free(fixed);
}

/* vertex bindings are passed one by one, so no array copy is needed */
static void VKAPI_CALL wsi_rb2_CmdBindVertexBuffers(VkCommandBuffer cb, uint32_t first, uint32_t n,
        const VkBuffer* b, const VkDeviceSize* off) {
    RB2_NEXT(rb2.dev, vkCmdBindVertexBuffers);
    for (uint32_t i = 0; i < n; i++) {
        VkBuffer one = b[i] ? b[i] : rb2.buf[0];
        VkDeviceSize o = b[i] ? off[i] : 0;
        next(cb, first + i, 1, &one, &o);
    }
}

static void VKAPI_CALL wsi_rb2_CmdBindVertexBuffers2(VkCommandBuffer cb, uint32_t first, uint32_t n,
        const VkBuffer* b, const VkDeviceSize* off, const VkDeviceSize* size,
        const VkDeviceSize* stride) {
    PFN_vkCmdBindVertexBuffers2EXT next = (PFN_vkCmdBindVertexBuffers2EXT)
        wsi_rb2_next(rb2.dev, "vkCmdBindVertexBuffers2");
    if (!next) next = (PFN_vkCmdBindVertexBuffers2EXT)
        wsi_rb2_next(rb2.dev, "vkCmdBindVertexBuffers2EXT");
    for (uint32_t i = 0; i < n; i++) {
        VkBuffer one = b && b[i] ? b[i] : rb2.buf[0];
        VkDeviceSize o = b && b[i] ? off[i] : 0;
        VkDeviceSize s = b && b[i] && size ? size[i] : VK_WHOLE_SIZE;
        next(cb, first + i, 1, &one, &o, size ? &s : NULL, stride ? &stride[i] : NULL);
    }
}

static void VKAPI_CALL wsi_rb2_DestroyDevice(VkDevice d, const VkAllocationCallbacks* a) {
    RB2_NEXT(d, vkDestroyDevice);
    PFN_vkGetDeviceProcAddr gd = wsi_real_gdpa_get();
    if (d && d == rb2.dev && gd) {
        VkDevice dev = d;
        RB2_FN(DestroyBuffer); RB2_FN(DestroyBufferView); RB2_FN(DestroyImage);
        RB2_FN(DestroyImageView); RB2_FN(FreeMemory);
        for (int i = 0; i < 2; i++) {
            DestroyBufferView(d, rb2.bview[i], NULL);
            DestroyBuffer(d, rb2.buf[i], NULL);
            DestroyImageView(d, rb2.iview[i], NULL);
            DestroyImage(d, rb2.img[i], NULL);
            FreeMemory(d, rb2.bmem[i], NULL);
            FreeMemory(d, rb2.imem[i], NULL);
        }
        memset(&rb2, 0, sizeof rb2);
        pthread_mutex_lock(&rb2_mu);
        for (int k = 0; k < RB2_TMPLS; k++) free(rb2_t[k].e);
        memset(rb2_t, 0, sizeof rb2_t);
        pthread_mutex_unlock(&rb2_mu);
        wsi_rb2_on = 0;
    }
    next(d, a);
}
#undef RB2_FN
#undef RB2_TRY
#undef RB2_NEXT

static PFN_vkVoidFunction wsi_rb2_lookup(VkDevice d, const char* n) {
    if (!wsi_rb2_on) return NULL;
    PFN_vkVoidFunction f = NULL;
#define RB2(name, fn) if (!strcmp(n, "vk" name)) f = (PFN_vkVoidFunction)wsi_rb2_##fn
    RB2("UpdateDescriptorSets", UpdateDescriptorSets);
    RB2("CreateDescriptorUpdateTemplate", CreateDescriptorUpdateTemplate);
    RB2("CreateDescriptorUpdateTemplateKHR", CreateDescriptorUpdateTemplate);
    RB2("DestroyDescriptorUpdateTemplate", DestroyDescriptorUpdateTemplate);
    RB2("DestroyDescriptorUpdateTemplateKHR", DestroyDescriptorUpdateTemplate);
    RB2("UpdateDescriptorSetWithTemplate", UpdateDescriptorSetWithTemplate);
    RB2("UpdateDescriptorSetWithTemplateKHR", UpdateDescriptorSetWithTemplate);
    RB2("CmdPushDescriptorSet", CmdPushDescriptorSetKHR);
    RB2("CmdPushDescriptorSetKHR", CmdPushDescriptorSetKHR);
    RB2("CmdPushDescriptorSetWithTemplate", CmdPushDescriptorSetWithTemplateKHR);
    RB2("CmdPushDescriptorSetWithTemplateKHR", CmdPushDescriptorSetWithTemplateKHR);
    RB2("CmdBindVertexBuffers", CmdBindVertexBuffers);
    RB2("CmdBindVertexBuffers2", CmdBindVertexBuffers2);
    RB2("CmdBindVertexBuffers2EXT", CmdBindVertexBuffers2);
    RB2("DestroyDevice", DestroyDevice);
#undef RB2
    /* only replace functions that exist underneath (d is NULL for instance level lookups) */
    if (f && d && !wsi_rb2_next(d, n)) return NULL;
    return f;
}
#endif
