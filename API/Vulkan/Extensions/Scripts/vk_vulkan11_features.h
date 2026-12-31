/* VkPhysicalDeviceVulkan11Features on a Vulkan 1.1 instance.
   The aggregate struct only exists from Vulkan 1.2, so it is translated to/from
   the six core 1.1 feature structs that the driver understands. */
#pragma once

typedef struct {
    VkPhysicalDevice16BitStorageFeatures           s16;
    VkPhysicalDeviceMultiviewFeatures              mv;
    VkPhysicalDeviceVariablePointersFeatures       vp;
    VkPhysicalDeviceProtectedMemoryFeatures        pm;
    VkPhysicalDeviceSamplerYcbcrConversionFeatures yc;
    VkPhysicalDeviceShaderDrawParametersFeatures   dp;
} wsi_v11_parts;

/* Links the six structs together, followed by next */
static void wsi_v11_chain(wsi_v11_parts* s, void* next) {
    memset(s, 0, sizeof *s);
    s->s16.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES;
    s->mv.sType  = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MULTIVIEW_FEATURES;
    s->vp.sType  = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VARIABLE_POINTERS_FEATURES;
    s->pm.sType  = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROTECTED_MEMORY_FEATURES;
    s->yc.sType  = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES;
    s->dp.sType  = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES;
    s->s16.pNext = &s->mv;
    s->mv.pNext  = &s->vp;
    s->vp.pNext  = &s->pm;
    s->pm.pNext  = &s->yc;
    s->yc.pNext  = &s->dp;
    s->dp.pNext  = next;
}

/* vkGetPhysicalDeviceFeatures2: fill the app's aggregate struct, if present */
static void wsi_v11_features(PFN_vkGetPhysicalDeviceFeatures2 get2, VkPhysicalDevice pd,
                             void* pNext) {
    if (!get2) return;
    for (VkBaseOutStructure* p = (VkBaseOutStructure*)pNext; p; p = p->pNext) {
        if (p->sType != VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES) continue;
        VkPhysicalDeviceVulkan11Features* v = (VkPhysicalDeviceVulkan11Features*)p;
        wsi_v11_parts s;
        wsi_v11_chain(&s, NULL);
        VkPhysicalDeviceFeatures2 f2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, &s.s16 };
        get2(pd, &f2);
        v->storageBuffer16BitAccess           = s.s16.storageBuffer16BitAccess;
        v->uniformAndStorageBuffer16BitAccess = s.s16.uniformAndStorageBuffer16BitAccess;
        v->storagePushConstant16              = s.s16.storagePushConstant16;
        v->storageInputOutput16               = s.s16.storageInputOutput16;
        v->multiview                          = s.mv.multiview;
        v->multiviewGeometryShader            = s.mv.multiviewGeometryShader;
        v->multiviewTessellationShader        = s.mv.multiviewTessellationShader;
        v->variablePointersStorageBuffer      = s.vp.variablePointersStorageBuffer;
        v->variablePointers                   = s.vp.variablePointers;
        v->protectedMemory                    = s.pm.protectedMemory;
        v->samplerYcbcrConversion             = s.yc.samplerYcbcrConversion;
        v->shaderDrawParameters               = s.dp.shaderDrawParameters;
    }
}

/* vkCreateDevice: replace the aggregate struct in the chain with the six structs.
   Returns the patched link (NULL if nothing changed); *saved is its old value,
   which the caller must write back after the driver call. */
static const void** wsi_v11_lower(VkDeviceCreateInfo* ci, wsi_v11_parts* s,
                                  const void** saved) {
    const void** link = &ci->pNext;
    while (*link) {
        VkBaseOutStructure* p = (VkBaseOutStructure*)*link;
        if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES) {
            const VkPhysicalDeviceVulkan11Features* v = (const VkPhysicalDeviceVulkan11Features*)p;
            wsi_v11_chain(s, p->pNext);
            s->s16.storageBuffer16BitAccess           = v->storageBuffer16BitAccess;
            s->s16.uniformAndStorageBuffer16BitAccess = v->uniformAndStorageBuffer16BitAccess;
            s->s16.storagePushConstant16              = v->storagePushConstant16;
            s->s16.storageInputOutput16               = v->storageInputOutput16;
            s->mv.multiview                           = v->multiview;
            s->mv.multiviewGeometryShader             = v->multiviewGeometryShader;
            s->mv.multiviewTessellationShader         = v->multiviewTessellationShader;
            s->vp.variablePointersStorageBuffer       = v->variablePointersStorageBuffer;
            s->vp.variablePointers                    = v->variablePointers;
            s->pm.protectedMemory                     = v->protectedMemory;
            s->yc.samplerYcbcrConversion              = v->samplerYcbcrConversion;
            s->dp.shaderDrawParameters                = v->shaderDrawParameters;
            *saved = *link;
            *link = &s->s16;
            return link;
        }
        link = (const void**)&p->pNext;
    }
    return NULL;
}
