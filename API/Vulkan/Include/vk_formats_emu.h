/* vk_formats_emu.h - hooks for the formats listed in vk_formats_texture.h.
 * Included once, by libvulkan.c. A format is emulated only when the driver reports
 * no optimalTilingFeatures for it. VKT_DISABLE=1 turns everything off.
 *
 * Buffer uploads are converted by vk_formats_texture.comp inside the app's command
 * buffer (this replaces the app's compute pipeline, set 0 and push constants).
 * Multi-planar images keep a shadow buffer with all planes, so planes can be
 * uploaded by separate copy commands. */
#pragma once
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vk_formats_texture.h"

static const uint32_t vfx_spv[] =
#include "vkt.inc"
;

typedef struct { uint32_t mode, bits, comps, flags, width, height, srcOff[3], srcStride[2],
                          dstOff, dstRowTexels, shiftX, shiftY; } VfxPC;

typedef struct VfxImage {
    struct VfxImage* next;
    VkImage img;
    VkFormat fmt;
    VktFormat t;
    VkExtent3D ext;
    uint32_t layers;
    VkBuffer shadow;            /* planar only */
    VkDeviceMemory shadowMem;
    VkDeviceSize planeOff[3], layerBytes;
    uint32_t planeStride[3];
    int cleared;
} VfxImage;

typedef struct VfxScratch {
    struct VfxScratch* next;
    VkCommandBuffer cb;
    VkBuffer buf;
    VkDeviceMemory mem;
    VkDescriptorPool pool;
} VfxScratch;

#define VFX_INSTANCE_FNS(X) \
    X(GetPhysicalDeviceFormatProperties) X(GetPhysicalDeviceFormatProperties2) \
    X(GetPhysicalDeviceImageFormatProperties) X(GetPhysicalDeviceImageFormatProperties2)
#define VFX_HOOKED_DEV_FNS(X) \
    X(CreateBuffer) X(CreateImage) X(DestroyImage) X(CreateImageView) \
    X(CreateSamplerYcbcrConversion) X(CreateRenderPass) X(CreateRenderPass2) \
    X(CreateGraphicsPipelines) X(GetDeviceImageMemoryRequirements) \
    X(CmdCopyBufferToImage) X(CmdCopyImageToBuffer) X(CmdCopyBufferToImage2) X(CmdCopyImageToBuffer2) \
    X(AllocateCommandBuffers) X(BeginCommandBuffer) X(ResetCommandBuffer) X(FreeCommandBuffers) \
    X(DestroyDevice)
#define VFX_USED_DEV_FNS(X) \
    X(DestroyBuffer) X(GetBufferMemoryRequirements) X(AllocateMemory) X(FreeMemory) X(BindBufferMemory) \
    X(CreateShaderModule) X(DestroyShaderModule) X(CreateDescriptorSetLayout) X(DestroyDescriptorSetLayout) \
    X(CreatePipelineLayout) X(DestroyPipelineLayout) X(CreateComputePipelines) X(DestroyPipeline) \
    X(CreateDescriptorPool) X(DestroyDescriptorPool) X(AllocateDescriptorSets) X(UpdateDescriptorSets) \
    X(CmdBindPipeline) X(CmdBindDescriptorSets) X(CmdPushConstants) X(CmdDispatch) \
    X(CmdPipelineBarrier) X(CmdCopyBuffer) X(CmdFillBuffer)

#define VFX_DECL(n) PFN_vk##n n;
static struct {
    VFX_INSTANCE_FNS(VFX_DECL) VFX_HOOKED_DEV_FNS(VFX_DECL) VFX_USED_DEV_FNS(VFX_DECL)
    PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties;
    VkPhysicalDevice pd;
    VkDevice dev;
    VkPhysicalDeviceMemoryProperties mem;
    VkDescriptorSetLayout dsl;
    VkPipelineLayout layout;
    VkPipeline pipe;
    VfxImage* images;
    VfxScratch* scratch;
    pthread_mutex_t mu;
} vfx = { .mu = PTHREAD_MUTEX_INITIALIZER };
#undef VFX_DECL

/* ---------------- format helpers ---------------- */
static int vfx_is_422(const VktFormat* t)    { return t->mode == VKT_422; }
static int vfx_is_planar(const VktFormat* t) { return t->mode == VKT_PLANAR; }

/* 1 if fmt must be emulated on this physical device; *out gets the table entry. */
static int vfx_active(VkPhysicalDevice pd, VkFormat fmt, VktFormat* out) {
    VktFormat t = vk_formats_texture(fmt);
    if (t.dst == VK_FORMAT_UNDEFINED || !pd || !vfx.GetPhysicalDeviceFormatProperties) return 0;
    if (getenv("VKT_DISABLE")) return 0;
    VkFormatProperties nat, dst;
    vfx.GetPhysicalDeviceFormatProperties(pd, fmt, &nat);
    if (nat.optimalTilingFeatures) return 0;
    vfx.GetPhysicalDeviceFormatProperties(pd, t.dst, &dst);
    if (!dst.optimalTilingFeatures) return 0;
    if (out) *out = t;
    return 1;
}

static void vfx_patch_props(VkPhysicalDevice pd, VkFormat fmt, VkFormatProperties* p) {
    VktFormat t;
    if (!vfx_active(pd, fmt, &t)) return;
    VkFormatProperties d;
    vfx.GetPhysicalDeviceFormatProperties(pd, t.dst, &d);
    VkFormatFeatureFlags keep = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
        VK_FORMAT_FEATURE_TRANSFER_SRC_BIT | VK_FORMAT_FEATURE_TRANSFER_DST_BIT;
    if (t.mode == VKT_D16)
        keep |= VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT |
                VK_FORMAT_FEATURE_BLIT_DST_BIT;
    else if (t.mode != VKT_SCALED8 && t.mode != VKT_R64)
        keep |= VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
    if (t.mode == VKT_COPY || t.mode == VKT_XPACK || t.mode == VKT_A1BGR5)
        keep |= VK_FORMAT_FEATURE_BLIT_SRC_BIT;
    p->optimalTilingFeatures = d.optimalTilingFeatures & keep;
    p->linearTilingFeatures = 0;
    if (vfx_is_422(&t) || vfx_is_planar(&t))
        /* the conversion runs on t.dst, so offer only what the driver has for it */
        p->optimalTilingFeatures |= d.optimalTilingFeatures &
            (VK_FORMAT_FEATURE_MIDPOINT_CHROMA_SAMPLES_BIT |
             VK_FORMAT_FEATURE_COSITED_CHROMA_SAMPLES_BIT |
             VK_FORMAT_FEATURE_SAMPLED_IMAGE_YCBCR_CONVERSION_LINEAR_FILTER_BIT);
}

/* ---------------- format queries ---------------- */
static VKAPI_ATTR void VKAPI_CALL vfx_GetPhysicalDeviceFormatProperties(VkPhysicalDevice pd, VkFormat f,
        VkFormatProperties* p) {
    vfx.GetPhysicalDeviceFormatProperties(pd, f, p);
    vfx_patch_props(pd, f, p);
}

static VKAPI_ATTR void VKAPI_CALL vfx_GetPhysicalDeviceFormatProperties2(VkPhysicalDevice pd, VkFormat f,
        VkFormatProperties2* p) {
    vfx.GetPhysicalDeviceFormatProperties2(pd, f, p);
    vfx_patch_props(pd, f, &p->formatProperties);
    if (vfx_active(pd, f, NULL))
        for (VkBaseOutStructure* s = (VkBaseOutStructure*)p->pNext; s; s = s->pNext)
            if (s->sType == VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_3) {
                VkFormatProperties3* q = (VkFormatProperties3*)s;
                q->optimalTilingFeatures = p->formatProperties.optimalTilingFeatures;
                q->linearTilingFeatures = 0;
            }
}

static int vfx_image_request_ok(const VktFormat* t, VkImageType type, VkImageTiling tiling,
        VkImageUsageFlags usage, VkImageCreateFlags flags) {
    if (tiling != VK_IMAGE_TILING_OPTIMAL) return 0;
    if (usage & VK_IMAGE_USAGE_STORAGE_BIT) return 0;
    if (t->mode != VKT_D16 && (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)) return 0;
    if (flags & (VK_IMAGE_CREATE_DISJOINT_BIT | VK_IMAGE_CREATE_SPARSE_BINDING_BIT)) return 0;
    if ((vfx_is_422(t) || vfx_is_planar(t)) && type != VK_IMAGE_TYPE_2D) return 0;
    return 1;
}

static void vfx_limit_props(const VktFormat* t, VkImageFormatProperties* p) {
    if (vfx_is_422(t) || vfx_is_planar(t)) {
        p->maxMipLevels = 1;
        p->sampleCounts = VK_SAMPLE_COUNT_1_BIT;
    }
}

static VKAPI_ATTR VkResult VKAPI_CALL vfx_GetPhysicalDeviceImageFormatProperties(VkPhysicalDevice pd,
        VkFormat f, VkImageType type, VkImageTiling tiling, VkImageUsageFlags usage,
        VkImageCreateFlags flags, VkImageFormatProperties* p) {
    VktFormat t;
    if (!vfx_active(pd, f, &t))
        return vfx.GetPhysicalDeviceImageFormatProperties(pd, f, type, tiling, usage, flags, p);
    if (!vfx_image_request_ok(&t, type, tiling, usage, flags)) {
        memset(p, 0, sizeof *p);
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    VkResult r = vfx.GetPhysicalDeviceImageFormatProperties(pd, t.dst, type, tiling, usage, flags, p);
    if (!r) vfx_limit_props(&t, p);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL vfx_GetPhysicalDeviceImageFormatProperties2(VkPhysicalDevice pd,
        const VkPhysicalDeviceImageFormatInfo2* in, VkImageFormatProperties2* out) {
    VktFormat t;
    if (!vfx_active(pd, in->format, &t))
        return vfx.GetPhysicalDeviceImageFormatProperties2(pd, in, out);
    if (!vfx_image_request_ok(&t, in->type, in->tiling, in->usage, in->flags)) {
        memset(&out->imageFormatProperties, 0, sizeof out->imageFormatProperties);
        return VK_ERROR_FORMAT_NOT_SUPPORTED;
    }
    VkPhysicalDeviceImageFormatInfo2 c = *in;
    c.format = t.dst;
    VkResult r = vfx.GetPhysicalDeviceImageFormatProperties2(pd, &c, out);
    if (!r) vfx_limit_props(&t, &out->imageFormatProperties);
    return r;
}

/* ---------------- memory / buffers ---------------- */
static int vfx_buffer(VkDeviceSize size, VkBufferUsageFlags usage, VkBuffer* buf, VkDeviceMemory* mem) {
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    bi.size = size;
    bi.usage = usage;
    if (vfx.CreateBuffer(vfx.dev, &bi, NULL, buf)) return 0;
    VkMemoryRequirements mr;
    vfx.GetBufferMemoryRequirements(vfx.dev, *buf, &mr);
    uint32_t type = 0, found = 0;
    for (uint32_t i = 0; i < vfx.mem.memoryTypeCount; i++) {
        if (!(mr.memoryTypeBits & (1u << i))) continue;
        if (!found) { type = i; found = 1; }
        if (vfx.mem.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT) { type = i; break; }
    }
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    ai.allocationSize = mr.size;
    ai.memoryTypeIndex = type;
    if (!found || vfx.AllocateMemory(vfx.dev, &ai, NULL, mem)) {
        vfx.DestroyBuffer(vfx.dev, *buf, NULL);
        return 0;
    }
    if (vfx.BindBufferMemory(vfx.dev, *buf, *mem, 0)) {
        vfx.DestroyBuffer(vfx.dev, *buf, NULL);
        vfx.FreeMemory(vfx.dev, *mem, NULL);
        return 0;
    }
    return 1;
}

static VKAPI_ATTR VkResult VKAPI_CALL vfx_CreateBuffer(VkDevice d, const VkBufferCreateInfo* ci,
        const VkAllocationCallbacks* a, VkBuffer* out) {
    VkBufferCreateInfo c = *ci;
    if (c.usage & VK_BUFFER_USAGE_TRANSFER_SRC_BIT) c.usage |= VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    return vfx.CreateBuffer(d, &c, a, out);
}

/* ---------------- images ---------------- */
static VfxImage* vfx_find(VkImage img) {
    pthread_mutex_lock(&vfx.mu);
    VfxImage* i = vfx.images;
    while (i && i->img != img) i = i->next;
    pthread_mutex_unlock(&vfx.mu);
    return i;
}

static VkImageCreateInfo vfx_image_ci(const VkImageCreateInfo* in, const VktFormat* t) {
    VkImageCreateInfo c = *in;
    c.format = t->dst;
    if (t->mode != VKT_COPY) c.usage |= VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    return c;
}

static int vfx_shadow_create(VfxImage* im) {
    uint32_t bpc = im->t.bits == 8 ? 1 : 2;
    VkDeviceSize off = 0;
    for (uint32_t p = 0; p < im->t.planes; p++) {
        uint32_t w = p ? (im->ext.width + (1u << im->t.shiftX) - 1) >> im->t.shiftX : im->ext.width;
        uint32_t h = p ? (im->ext.height + (1u << im->t.shiftY) - 1) >> im->t.shiftY : im->ext.height;
        uint32_t texel = bpc * (p && (im->t.flags & VKT_2PLANE) ? 2 : 1);
        im->planeStride[p] = (w * texel + 3) & ~3u;
        im->planeOff[p] = off;
        off += (VkDeviceSize)im->planeStride[p] * h;
    }
    im->layerBytes = off;
    return vfx_buffer(off * im->layers,
                      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                      &im->shadow, &im->shadowMem);
}

static VKAPI_ATTR VkResult VKAPI_CALL vfx_CreateImage(VkDevice d, const VkImageCreateInfo* ci,
        const VkAllocationCallbacks* a, VkImage* out) {
    VktFormat t;
    if (!vfx_active(vfx.pd, ci->format, &t)) return vfx.CreateImage(d, ci, a, out);
    if (!vfx_image_request_ok(&t, ci->imageType, ci->tiling, ci->usage, ci->flags))
        return VK_ERROR_FORMAT_NOT_SUPPORTED;

    VfxImage* im = (VfxImage*)calloc(1, sizeof *im);
    if (!im) return VK_ERROR_OUT_OF_HOST_MEMORY;
    im->fmt = ci->format; im->t = t; im->ext = ci->extent; im->layers = ci->arrayLayers;
    if (vfx_is_planar(&t) && !vfx_shadow_create(im)) { free(im); return VK_ERROR_OUT_OF_DEVICE_MEMORY; }

    VkImageCreateInfo c = vfx_image_ci(ci, &t);
    /* swap emulated formats in the view format list for the duration of the call */
    VkImageFormatListCreateInfo* fl = NULL;
    for (const VkBaseInStructure* p = (const VkBaseInStructure*)ci->pNext; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) {
            fl = (VkImageFormatListCreateInfo*)(uintptr_t)p;
            break;
        }
    VkFormat list[16];
    const VkFormat* old = NULL;
    if (fl && fl->viewFormatCount && fl->viewFormatCount <= 16) {
        old = fl->pViewFormats;
        for (uint32_t i = 0; i < fl->viewFormatCount; i++)
            list[i] = old[i] == ci->format ? t.dst : old[i];
        fl->pViewFormats = list;
    }
    VkResult r = vfx.CreateImage(d, &c, a, out);
    if (old) fl->pViewFormats = old;
    if (r) {
        if (im->shadow) { vfx.DestroyBuffer(d, im->shadow, NULL); vfx.FreeMemory(d, im->shadowMem, NULL); }
        free(im);
        return r;
    }
    im->img = *out;
    pthread_mutex_lock(&vfx.mu);
    im->next = vfx.images; vfx.images = im;
    pthread_mutex_unlock(&vfx.mu);
    return r;
}

static void vfx_image_free(VfxImage* im) {
    if (im->shadow) {
        vfx.DestroyBuffer(vfx.dev, im->shadow, NULL);
        vfx.FreeMemory(vfx.dev, im->shadowMem, NULL);
    }
    free(im);
}

static VKAPI_ATTR void VKAPI_CALL vfx_DestroyImage(VkDevice d, VkImage img, const VkAllocationCallbacks* a) {
    pthread_mutex_lock(&vfx.mu);
    VfxImage** pp = &vfx.images;
    while (*pp && (*pp)->img != img) pp = &(*pp)->next;
    VfxImage* im = *pp;
    if (im) *pp = im->next;
    pthread_mutex_unlock(&vfx.mu);
    vfx.DestroyImage(d, img, a);
    if (im) vfx_image_free(im);
}

static VKAPI_ATTR void VKAPI_CALL vfx_GetDeviceImageMemoryRequirements(VkDevice d,
        const VkDeviceImageMemoryRequirements* in, VkMemoryRequirements2* out) {
    VktFormat t;
    if (!vfx_active(vfx.pd, in->pCreateInfo->format, &t)) {
        vfx.GetDeviceImageMemoryRequirements(d, in, out);
        return;
    }
    VkImageCreateInfo c = vfx_image_ci(in->pCreateInfo, &t);
    VkDeviceImageMemoryRequirements q = *in;
    q.pCreateInfo = &c;
    vfx.GetDeviceImageMemoryRequirements(d, &q, out);
}

/* A8 lives in R8: component c (0..3 = RGBA) of the A8 view, as an R8 swizzle */
static VkComponentSwizzle vfx_a8(VkComponentSwizzle s, int c) {
    if (s == VK_COMPONENT_SWIZZLE_IDENTITY) s = (VkComponentSwizzle)(VK_COMPONENT_SWIZZLE_R + c);
    if (s == VK_COMPONENT_SWIZZLE_ZERO || s == VK_COMPONENT_SWIZZLE_ONE) return s;
    return s == VK_COMPONENT_SWIZZLE_A ? VK_COMPONENT_SWIZZLE_R : VK_COMPONENT_SWIZZLE_ZERO;
}

static VKAPI_ATTR VkResult VKAPI_CALL vfx_CreateImageView(VkDevice d, const VkImageViewCreateInfo* ci,
        const VkAllocationCallbacks* a, VkImageView* out) {
    VktFormat t;
    if (!vfx_active(vfx.pd, ci->format, &t)) return vfx.CreateImageView(d, ci, a, out);
    if (ci->subresourceRange.aspectMask & (VK_IMAGE_ASPECT_PLANE_0_BIT | VK_IMAGE_ASPECT_PLANE_1_BIT |
                                           VK_IMAGE_ASPECT_PLANE_2_BIT))
        return VK_ERROR_FORMAT_NOT_SUPPORTED;  /* per-plane views are not emulated */
    VkImageViewCreateInfo c = *ci;
    c.format = t.dst;
    if (ci->format == VK_FORMAT_A8_UNORM) {
        c.components.r = vfx_a8(ci->components.r, 0);
        c.components.g = vfx_a8(ci->components.g, 1);
        c.components.b = vfx_a8(ci->components.b, 2);
        c.components.a = vfx_a8(ci->components.a, 3);
    }
    return vfx.CreateImageView(d, &c, a, out);
}

static VKAPI_ATTR VkResult VKAPI_CALL vfx_CreateSamplerYcbcrConversion(VkDevice d,
        const VkSamplerYcbcrConversionCreateInfo* ci, const VkAllocationCallbacks* a,
        VkSamplerYcbcrConversion* out) {
    VkSamplerYcbcrConversionCreateInfo c = *ci;
    VktFormat t;
    if (vfx_active(vfx.pd, c.format, &t)) c.format = t.dst;
    return vfx.CreateSamplerYcbcrConversion(d, &c, a, out);
}

/* ---------------- render passes / pipelines (D16S8 attachments) ---------------- */
static VkFormat vfx_attachment(VkFormat f) {
    VktFormat t;
    return f == VK_FORMAT_D16_UNORM_S8_UINT && vfx_active(vfx.pd, f, &t) ? t.dst : f;
}

static VKAPI_ATTR VkResult VKAPI_CALL vfx_CreateRenderPass(VkDevice d, const VkRenderPassCreateInfo* ci,
        const VkAllocationCallbacks* a, VkRenderPass* out) {
    VkRenderPassCreateInfo c = *ci;
    VkAttachmentDescription* at = (VkAttachmentDescription*)malloc((c.attachmentCount + 1) * sizeof *at);
    if (!at) return VK_ERROR_OUT_OF_HOST_MEMORY;
    for (uint32_t i = 0; i < c.attachmentCount; i++) {
        at[i] = ci->pAttachments[i];
        at[i].format = vfx_attachment(at[i].format);
    }
    c.pAttachments = at;
    VkResult r = vfx.CreateRenderPass(d, &c, a, out);
    free(at);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL vfx_CreateRenderPass2(VkDevice d, const VkRenderPassCreateInfo2* ci,
        const VkAllocationCallbacks* a, VkRenderPass* out) {
    VkRenderPassCreateInfo2 c = *ci;
    VkAttachmentDescription2* at = (VkAttachmentDescription2*)malloc((c.attachmentCount + 1) * sizeof *at);
    if (!at) return VK_ERROR_OUT_OF_HOST_MEMORY;
    for (uint32_t i = 0; i < c.attachmentCount; i++) {
        at[i] = ci->pAttachments[i];
        at[i].format = vfx_attachment(at[i].format);
    }
    c.pAttachments = at;
    VkResult r = vfx.CreateRenderPass2(d, &c, a, out);
    free(at);
    return r;
}

static VkPipelineRenderingCreateInfo* vfx_rendering_info(const VkGraphicsPipelineCreateInfo* ci) {
    for (const VkBaseInStructure* p = (const VkBaseInStructure*)ci->pNext; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO)
            return (VkPipelineRenderingCreateInfo*)(uintptr_t)p;
    return NULL;
}

static VKAPI_ATTR VkResult VKAPI_CALL vfx_CreateGraphicsPipelines(VkDevice d, VkPipelineCache cache,
        uint32_t n, const VkGraphicsPipelineCreateInfo* ci, const VkAllocationCallbacks* a, VkPipeline* out) {
    /* patch dynamic-rendering formats in place and restore them after the call */
    uint8_t* patched = (uint8_t*)calloc(n ? n : 1, 1);
    if (!patched) return VK_ERROR_OUT_OF_HOST_MEMORY;
    for (uint32_t i = 0; i < n; i++) {
        VkPipelineRenderingCreateInfo* ri = vfx_rendering_info(&ci[i]);
        if (!ri) continue;
        if (ri->depthAttachmentFormat == VK_FORMAT_D16_UNORM_S8_UINT &&
            vfx_attachment(ri->depthAttachmentFormat) != ri->depthAttachmentFormat) {
            ri->depthAttachmentFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
            patched[i] |= 1;
        }
        if (ri->stencilAttachmentFormat == VK_FORMAT_D16_UNORM_S8_UINT &&
            vfx_attachment(ri->stencilAttachmentFormat) != ri->stencilAttachmentFormat) {
            ri->stencilAttachmentFormat = VK_FORMAT_D32_SFLOAT_S8_UINT;
            patched[i] |= 2;
        }
    }
    VkResult r = vfx.CreateGraphicsPipelines(d, cache, n, ci, a, out);
    for (uint32_t i = 0; i < n; i++) {
        if (!patched[i]) continue;
        VkPipelineRenderingCreateInfo* ri = vfx_rendering_info(&ci[i]);
        if (patched[i] & 1) ri->depthAttachmentFormat = VK_FORMAT_D16_UNORM_S8_UINT;
        if (patched[i] & 2) ri->stencilAttachmentFormat = VK_FORMAT_D16_UNORM_S8_UINT;
    }
    free(patched);
    return r;
}

/* ---------------- conversion ---------------- */
static void vfx_release(VkCommandBuffer cb) {
    pthread_mutex_lock(&vfx.mu);
    VfxScratch** pp = &vfx.scratch;
    while (*pp) {
        VfxScratch* s = *pp;
        if (cb && s->cb != cb) { pp = &s->next; continue; }
        *pp = s->next;
        vfx.DestroyDescriptorPool(vfx.dev, s->pool, NULL);
        vfx.DestroyBuffer(vfx.dev, s->buf, NULL);
        vfx.FreeMemory(vfx.dev, s->mem, NULL);
        free(s);
    }
    pthread_mutex_unlock(&vfx.mu);
}

static void vfx_barrier(VkCommandBuffer cb, VkPipelineStageFlags ss, VkAccessFlags sa,
        VkPipelineStageFlags ds, VkAccessFlags da) {
    VkMemoryBarrier mb = { VK_STRUCTURE_TYPE_MEMORY_BARRIER };
    mb.srcAccessMask = sa;
    mb.dstAccessMask = da;
    vfx.CmdPipelineBarrier(cb, ss, ds, 0, 1, &mb, 0, NULL, 0, NULL);
}

static uint32_t vfx_dst_bytes(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R16_UNORM: return 2;
    case VK_FORMAT_R16G16B16A16_UNORM:
    case VK_FORMAT_R16G16B16A16_SFLOAT: return 8;
    case VK_FORMAT_R32G32B32A32_UINT:
    case VK_FORMAT_R32G32B32A32_SINT:
    case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
    default: return 4;  /* RG16, RGBA8, D32 */
    }
}

/* Runs the shader for `slices` 2D slices of src and copies the result into img.
 * pc->srcOff is the first slice; each further slice is `step` bytes later.
 * `region` describes the destination (bufferOffset/RowLength/ImageHeight are replaced). */
static void vfx_convert(VkCommandBuffer cb, VfxImage* im, VkBuffer src, VkDeviceSize srcBind,
        VfxPC pc, VkDeviceSize step, uint32_t slices, VkImageLayout layout, VkBufferImageCopy region) {
    if (!vfx.pipe) return;
    uint32_t bpp = vfx_dst_bytes(im->t.dst);
    pc.dstRowTexels = bpp == 2 ? (pc.width + 1) & ~1u : pc.width;
    VkDeviceSize slice = ((VkDeviceSize)pc.dstRowTexels * pc.height * bpp + 15) & ~(VkDeviceSize)15;

    VfxScratch* s = (VfxScratch*)calloc(1, sizeof *s);
    if (!s) return;
    s->cb = cb;
    if (!vfx_buffer(slice * slices,
                    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                    &s->buf, &s->mem)) { free(s); goto fail; }

    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 2 };
    VkDescriptorPoolCreateInfo pi = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO };
    pi.maxSets = 1; pi.poolSizeCount = 1; pi.pPoolSizes = &ps;
    VkDescriptorSet set = VK_NULL_HANDLE;
    VkResult r = vfx.CreateDescriptorPool(vfx.dev, &pi, NULL, &s->pool);
    if (!r) {
        VkDescriptorSetAllocateInfo ai = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO };
        ai.descriptorPool = s->pool; ai.descriptorSetCount = 1; ai.pSetLayouts = &vfx.dsl;
        r = vfx.AllocateDescriptorSets(vfx.dev, &ai, &set);
    }
    pthread_mutex_lock(&vfx.mu);
    s->next = vfx.scratch; vfx.scratch = s;   /* freed with the command buffer */
    pthread_mutex_unlock(&vfx.mu);
    if (r) goto fail;

    VkDescriptorBufferInfo bi[2] = { { src, srcBind, VK_WHOLE_SIZE }, { s->buf, 0, VK_WHOLE_SIZE } };
    VkWriteDescriptorSet w[2];
    memset(w, 0, sizeof w);
    for (uint32_t i = 0; i < 2; i++) {
        w[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[i].dstSet = set; w[i].dstBinding = i; w[i].descriptorCount = 1;
        w[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        w[i].pBufferInfo = &bi[i];
    }
    vfx.UpdateDescriptorSets(vfx.dev, 2, w, 0, NULL);

    vfx_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT);
    vfx.CmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, vfx.pipe);
    vfx.CmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, vfx.layout, 0, 1, &set, 0, NULL);

    /* R16 output: one invocation writes two texels */
    uint32_t gx = bpp == 2 ? (pc.width + 1) / 2 : pc.width;
    VfxPC p = pc;
    for (uint32_t k = 0; k < slices; k++) {
        for (uint32_t j = 0; j < 3; j++) p.srcOff[j] = pc.srcOff[j] + (uint32_t)(step * k);
        p.dstOff = (uint32_t)(slice * k);
        vfx.CmdPushConstants(cb, vfx.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof p, &p);
        vfx.CmdDispatch(cb, (gx + 7) / 8, (pc.height + 7) / 8, 1);
    }
    vfx_barrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);

    region.bufferRowLength = pc.dstRowTexels;
    region.bufferImageHeight = pc.height;
    uint32_t layers = region.imageSubresource.layerCount;
    if (slice == (VkDeviceSize)pc.dstRowTexels * pc.height * bpp || slices == 1) {
        region.bufferOffset = 0;
        vfx.CmdCopyBufferToImage(cb, s->buf, im->img, layout, 1, &region);
    } else {                               /* padded slices: one copy per slice */
        for (uint32_t k = 0; k < slices; k++) {
            VkBufferImageCopy c = region;
            c.bufferOffset = slice * k;
            if (layers > 1) {
                c.imageSubresource.baseArrayLayer += k;
                c.imageSubresource.layerCount = 1;
            } else {
                c.imageOffset.z += (int32_t)k;
                c.imageExtent.depth = 1;
            }
            vfx.CmdCopyBufferToImage(cb, s->buf, im->img, layout, 1, &c);
        }
    }
    return;
fail:
    fprintf(stderr, "vulkan_error:: format emulation: out of memory, upload skipped\n");
}

static VfxPC vfx_pc(const VktFormat* t, uint32_t w, uint32_t h) {
    VfxPC pc;
    memset(&pc, 0, sizeof pc);
    pc.mode = t->mode; pc.bits = t->bits; pc.comps = t->comps; pc.flags = t->flags;
    pc.width = w; pc.height = h; pc.shiftX = t->shiftX; pc.shiftY = t->shiftY;
    return pc;
}

/* non-planar: read straight from the application's buffer */
static void vfx_upload_packed(VkCommandBuffer cb, VkBuffer src, VfxImage* im, VkImageLayout layout,
        const VkBufferImageCopy* r) {
    uint32_t row = r->bufferRowLength ? r->bufferRowLength : r->imageExtent.width;
    uint32_t imh = r->bufferImageHeight ? r->bufferImageHeight : r->imageExtent.height;
    uint32_t stride;
    if (vfx_is_422(&im->t))       stride = (row + 1) / 2 * 8;
    else if (im->t.mode == VKT_D16 || im->t.mode == VKT_A1BGR5) stride = row * 2;
    else if (im->t.mode == VKT_XPACK) stride = row * im->t.comps * 2;
    else                          stride = row * im->t.comps * (im->t.bits / 8);

    VfxPC pc = vfx_pc(&im->t, r->imageExtent.width, r->imageExtent.height);
    VkDeviceSize bind = r->bufferOffset & ~(VkDeviceSize)255;  /* storage offset alignment */
    pc.srcOff[0] = (uint32_t)(r->bufferOffset - bind);
    pc.srcStride[0] = stride;
    uint32_t layers = r->imageSubresource.layerCount;
    uint32_t slices = layers > 1 ? layers : r->imageExtent.depth;
    vfx_convert(cb, im, src, bind, pc, (VkDeviceSize)stride * imh, slices, layout, *r);
}

/* planar: plane -> shadow buffer, then rebuild the whole layer from the shadow */
static void vfx_upload_plane(VkCommandBuffer cb, VkBuffer src, VfxImage* im, VkImageLayout layout,
        const VkBufferImageCopy* r) {
    VkImageAspectFlags as = r->imageSubresource.aspectMask;
    uint32_t p = as == VK_IMAGE_ASPECT_PLANE_1_BIT ? 1 : as == VK_IMAGE_ASPECT_PLANE_2_BIT ? 2 : 0;
    if (p >= im->t.planes) return;
    uint32_t texel = (im->t.bits == 8 ? 1 : 2) * (p && (im->t.flags & VKT_2PLANE) ? 2 : 1);
    uint32_t row = r->bufferRowLength ? r->bufferRowLength : r->imageExtent.width;
    uint32_t imh = r->bufferImageHeight ? r->bufferImageHeight : r->imageExtent.height;
    uint32_t h = r->imageExtent.height, layers = r->imageSubresource.layerCount;

    if (!im->cleared) {
        vfx.CmdFillBuffer(cb, im->shadow, 0, VK_WHOLE_SIZE, 0);
        im->cleared = 1;
    }
    vfx_barrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
    VkBufferCopy* c = (VkBufferCopy*)malloc((h + 1) * sizeof *c);
    if (!c) return;
    for (uint32_t l = 0; l < layers; l++) {
        uint32_t layer = r->imageSubresource.baseArrayLayer + l;
        for (uint32_t y = 0; y < h; y++) {
            c[y].srcOffset = r->bufferOffset + (VkDeviceSize)(l * imh + y) * row * texel;
            c[y].dstOffset = layer * im->layerBytes + im->planeOff[p] +
                             (VkDeviceSize)(r->imageOffset.y + y) * im->planeStride[p] +
                             (VkDeviceSize)r->imageOffset.x * texel;
            c[y].size = (VkDeviceSize)r->imageExtent.width * texel;
        }
        vfx.CmdCopyBuffer(cb, src, im->shadow, h, c);
    }
    free(c);

    for (uint32_t l = 0; l < layers; l++) {
        uint32_t layer = r->imageSubresource.baseArrayLayer + l;
        VfxPC pc = vfx_pc(&im->t, im->ext.width, im->ext.height);
        VkDeviceSize base = layer * im->layerBytes, bind = base & ~(VkDeviceSize)255;
        for (uint32_t j = 0; j < im->t.planes; j++)
            pc.srcOff[j] = (uint32_t)(base - bind + im->planeOff[j]);
        pc.srcStride[0] = im->planeStride[0];
        pc.srcStride[1] = im->planeStride[1];
        VkBufferImageCopy full;
        memset(&full, 0, sizeof full);
        full.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        full.imageSubresource.baseArrayLayer = layer;
        full.imageSubresource.layerCount = 1;
        full.imageExtent.width = im->ext.width;
        full.imageExtent.height = im->ext.height;
        full.imageExtent.depth = 1;
        vfx_convert(cb, im, im->shadow, bind, pc, 0, 1, layout, full);
    }
}

static VKAPI_ATTR void VKAPI_CALL vfx_CmdCopyBufferToImage(VkCommandBuffer cb, VkBuffer src, VkImage dst,
        VkImageLayout layout, uint32_t n, const VkBufferImageCopy* r) {
    VfxImage* im = vfx_find(dst);
    if (!im || im->t.mode == VKT_COPY) { vfx.CmdCopyBufferToImage(cb, src, dst, layout, n, r); return; }
    for (uint32_t i = 0; i < n; i++) {
        if (im->t.mode == VKT_D16 && r[i].imageSubresource.aspectMask == VK_IMAGE_ASPECT_STENCIL_BIT)
            vfx.CmdCopyBufferToImage(cb, src, dst, layout, 1, &r[i]);
        else if (vfx_is_planar(&im->t))
            vfx_upload_plane(cb, src, im, layout, &r[i]);
        else
            vfx_upload_packed(cb, src, im, layout, &r[i]);
    }
}

static VKAPI_ATTR void VKAPI_CALL vfx_CmdCopyImageToBuffer(VkCommandBuffer cb, VkImage src,
        VkImageLayout layout, VkBuffer dst, uint32_t n, const VkBufferImageCopy* r) {
    VfxImage* im = vfx_find(src);
    int same = !im || im->t.mode == VKT_COPY || im->t.mode == VKT_XPACK;
    if (!same && im->t.mode == VKT_D16) {
        same = 1;
        for (uint32_t i = 0; i < n; i++)
            if (r[i].imageSubresource.aspectMask != VK_IMAGE_ASPECT_STENCIL_BIT) same = 0;
    }
    if (same) { vfx.CmdCopyImageToBuffer(cb, src, layout, dst, n, r); return; }
    fprintf(stderr, "vulkan_warning:: format emulation: readback of format %d is not supported\n", (int)im->fmt);
}

static VKAPI_ATTR void VKAPI_CALL vfx_CmdCopyBufferToImage2(VkCommandBuffer cb,
        const VkCopyBufferToImageInfo2* in) {
    if (!vfx_find(in->dstImage)) { vfx.CmdCopyBufferToImage2(cb, in); return; }
    for (uint32_t i = 0; i < in->regionCount; i++) {
        const VkBufferImageCopy2* s = &in->pRegions[i];
        VkBufferImageCopy r = { s->bufferOffset, s->bufferRowLength, s->bufferImageHeight,
                                s->imageSubresource, s->imageOffset, s->imageExtent };
        vfx_CmdCopyBufferToImage(cb, in->srcBuffer, in->dstImage, in->dstImageLayout, 1, &r);
    }
}

static VKAPI_ATTR void VKAPI_CALL vfx_CmdCopyImageToBuffer2(VkCommandBuffer cb,
        const VkCopyImageToBufferInfo2* in) {
    if (!vfx_find(in->srcImage)) { vfx.CmdCopyImageToBuffer2(cb, in); return; }
    for (uint32_t i = 0; i < in->regionCount; i++) {
        const VkBufferImageCopy2* s = &in->pRegions[i];
        VkBufferImageCopy r = { s->bufferOffset, s->bufferRowLength, s->bufferImageHeight,
                                s->imageSubresource, s->imageOffset, s->imageExtent };
        vfx_CmdCopyImageToBuffer(cb, in->srcImage, in->srcImageLayout, in->dstBuffer, 1, &r);
    }
}

/* ---------------- command buffer / device lifetime ---------------- */
static VKAPI_ATTR VkResult VKAPI_CALL vfx_AllocateCommandBuffers(VkDevice d,
        const VkCommandBufferAllocateInfo* ai, VkCommandBuffer* cbs) {
    VkResult r = vfx.AllocateCommandBuffers(d, ai, cbs);
    if (!r)  /* a reused handle: its old pool was destroyed, drop what it left behind */
        for (uint32_t i = 0; i < ai->commandBufferCount; i++) vfx_release(cbs[i]);
    return r;
}

static VKAPI_ATTR VkResult VKAPI_CALL vfx_BeginCommandBuffer(VkCommandBuffer cb,
        const VkCommandBufferBeginInfo* bi) {
    vfx_release(cb);
    return vfx.BeginCommandBuffer(cb, bi);
}

static VKAPI_ATTR VkResult VKAPI_CALL vfx_ResetCommandBuffer(VkCommandBuffer cb, VkCommandBufferResetFlags f) {
    vfx_release(cb);
    return vfx.ResetCommandBuffer(cb, f);
}

static VKAPI_ATTR void VKAPI_CALL vfx_FreeCommandBuffers(VkDevice d, VkCommandPool pool, uint32_t n,
        const VkCommandBuffer* cbs) {
    for (uint32_t i = 0; i < n; i++) if (cbs[i]) vfx_release(cbs[i]);
    vfx.FreeCommandBuffers(d, pool, n, cbs);
}

static VKAPI_ATTR void VKAPI_CALL vfx_DestroyDevice(VkDevice d, const VkAllocationCallbacks* a) {
    if (d && d == vfx.dev) {
        vfx_release(VK_NULL_HANDLE);
        while (vfx.images) {
            VfxImage* im = vfx.images;
            vfx.images = im->next;
            vfx_image_free(im);
        }
        if (vfx.pipe) vfx.DestroyPipeline(d, vfx.pipe, NULL);
        if (vfx.layout) vfx.DestroyPipelineLayout(d, vfx.layout, NULL);
        if (vfx.dsl) vfx.DestroyDescriptorSetLayout(d, vfx.dsl, NULL);
        vfx.pipe = VK_NULL_HANDLE; vfx.layout = VK_NULL_HANDLE; vfx.dsl = VK_NULL_HANDLE;
        vfx.dev = VK_NULL_HANDLE;
    }
    vfx.DestroyDevice(d, a);
}

static int vfx_pipeline_create(VkDevice dev) {
    VkDescriptorSetLayoutBinding b[2];
    memset(b, 0, sizeof b);
    for (uint32_t i = 0; i < 2; i++) {
        b[i].binding = i; b[i].descriptorCount = 1;
        b[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        b[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    }
    VkDescriptorSetLayoutCreateInfo di = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    di.bindingCount = 2; di.pBindings = b;
    if (vfx.CreateDescriptorSetLayout(dev, &di, NULL, &vfx.dsl)) return 0;
    VkPushConstantRange pr = { VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(VfxPC) };
    VkPipelineLayoutCreateInfo li = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    li.setLayoutCount = 1; li.pSetLayouts = &vfx.dsl;
    li.pushConstantRangeCount = 1; li.pPushConstantRanges = &pr;
    if (vfx.CreatePipelineLayout(dev, &li, NULL, &vfx.layout)) return 0;
    VkShaderModuleCreateInfo mi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    mi.codeSize = sizeof vfx_spv; mi.pCode = vfx_spv;
    VkShaderModule m;
    if (vfx.CreateShaderModule(dev, &mi, NULL, &m)) return 0;
    VkComputePipelineCreateInfo ci = { VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO };
    ci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    ci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    ci.stage.module = m;
    ci.stage.pName = "main";
    ci.layout = vfx.layout;
    VkResult r = vfx.CreateComputePipelines(dev, VK_NULL_HANDLE, 1, &ci, NULL, &vfx.pipe);
    vfx.DestroyShaderModule(dev, m, NULL);
    return r == VK_SUCCESS;
}

/* ---------------- entry points used by libvulkan.c ---------------- */
static void vfx_instance(VkInstance inst, PFN_vkGetInstanceProcAddr gipa) {
#define VFX_LDI(n) vfx.n = (PFN_vk##n)gipa(inst, "vk" #n); \
    if (!vfx.n) vfx.n = (PFN_vk##n)gipa(inst, "vk" #n "KHR");
    VFX_INSTANCE_FNS(VFX_LDI)
    VFX_LDI(GetPhysicalDeviceMemoryProperties)
#undef VFX_LDI
}

static void vfx_device(VkPhysicalDevice pd, VkDevice dev, PFN_vkGetDeviceProcAddr gdpa) {
#define VFX_LDD(n) vfx.n = (PFN_vk##n)gdpa(dev, "vk" #n); \
    if (!vfx.n) vfx.n = (PFN_vk##n)gdpa(dev, "vk" #n "KHR");
    VFX_HOOKED_DEV_FNS(VFX_LDD)
    VFX_USED_DEV_FNS(VFX_LDD)
#undef VFX_LDD
    vfx.pd = pd;
    vfx.dev = dev;
    vfx.GetPhysicalDeviceMemoryProperties(pd, &vfx.mem);
    if (!vfx_pipeline_create(dev))
        fprintf(stderr, "vulkan_error:: format emulation: pipeline setup failed\n");
}

/* Replace the pointer the application receives; the next function in the chain is
 * loaded by vfx_instance() / vfx_device(). */
static PFN_vkVoidFunction vfx_wrap(const char* n, PFN_vkVoidFunction f) {
    if (!f || getenv("VKT_DISABLE")) return f;
#define VFX_HOOK(x) \
    if (!strcmp(n, "vk" #x) || !strcmp(n, "vk" #x "KHR")) return (PFN_vkVoidFunction)vfx_##x;
    VFX_INSTANCE_FNS(VFX_HOOK)
    VFX_HOOKED_DEV_FNS(VFX_HOOK)
#undef VFX_HOOK
    return f;
}
