/* VK_EXT_image_2d_view_of_3d (on by default, VK_EMU_2D_VIEW_3D=0 disables).
   The GPU reads/writes the slice directly: 2D_VIEW_COMPATIBLE is turned into the
   core 2D_ARRAY_COMPATIBLE flag and the app's 2D views go to the driver unchanged.
   Core Vulkan only promises this for attachments: sampled/storage access relies
   on the driver (checked on Mali with R32_UINT in compute). */
#pragma once

#define V3D_EXT "VK_EXT_image_2d_view_of_3d"

static int wsi_v3d_on;

static int wsi_v3d_can(VkPhysicalDevice pd) {
    const char* e = getenv("VK_EMU_2D_VIEW_3D");
    if (e && e[0] == '0') return 0;
    PFN_vkEnumerateDeviceExtensionProperties real = (PFN_vkEnumerateDeviceExtensionProperties)
        g_real_gipa(g_c->inst, "vkEnumerateDeviceExtensionProperties");
    uint32_t n = 0;
    if (!real || real(pd, NULL, &n, NULL)) return 0;
    VkExtensionProperties* x = malloc((n + 1) * sizeof *x);
    if (!x) return 0;
    int native = 0;
    real(pd, NULL, &n, x);
    for (uint32_t i = 0; i < n; i++)
        if (!strcmp(x[i].extensionName, V3D_EXT)) native = 1;
    free(x);
    return !native;
}

static VkImageCreateFlags wsi_v3d_flags(VkImageType type, VkImageCreateFlags f) {
    if (type == VK_IMAGE_TYPE_3D && (f & VK_IMAGE_CREATE_2D_VIEW_COMPATIBLE_BIT_EXT)) {
        f &= ~VK_IMAGE_CREATE_2D_VIEW_COMPATIBLE_BIT_EXT;
        f |= VK_IMAGE_CREATE_2D_ARRAY_COMPATIBLE_BIT;
    }
    return f;
}

static void wsi_v3d_features(VkPhysicalDevice pd, void* pNext) {
    if (!wsi_v3d_can(pd)) return;
    for (VkBaseOutStructure* p = (VkBaseOutStructure*)pNext; p; p = p->pNext)
        if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_2D_VIEW_OF_3D_FEATURES_EXT) {
            VkPhysicalDeviceImage2DViewOf3DFeaturesEXT* f = (void*)p;
            f->image2DViewOf3D = VK_TRUE;
            f->sampler2DViewOf3D = VK_TRUE;
        }
}

static PFN_vkCreateImage v3d_next_create;
static PFN_vkGetDeviceImageMemoryRequirements v3d_next_reqs;

static VkResult VKAPI_CALL wsi_v3d_CreateImage(VkDevice d, const VkImageCreateInfo* ci,
        const VkAllocationCallbacks* a, VkImage* out) {
    VkImageCreateInfo c = *ci;
    c.flags = wsi_v3d_flags(c.imageType, c.flags);
    return v3d_next_create(d, &c, a, out);
}

static void VKAPI_CALL wsi_v3d_GetDeviceImageMemoryRequirements(VkDevice d,
        const VkDeviceImageMemoryRequirements* info, VkMemoryRequirements2* out) {
    VkImageCreateInfo c = *info->pCreateInfo;
    c.flags = wsi_v3d_flags(c.imageType, c.flags);
    VkDeviceImageMemoryRequirements i = *info;
    i.pCreateInfo = &c;
    v3d_next_reqs(d, &i, out);
}

/* Puts the hooks on top of whatever the rest of the chain returned */
static PFN_vkVoidFunction wsi_v3d_wrap(const char* n, PFN_vkVoidFunction f) {
    if (!wsi_v3d_on || !f) return f;
    if (!strcmp(n, "vkCreateImage")) {
        if (f != (PFN_vkVoidFunction)wsi_v3d_CreateImage) v3d_next_create = (PFN_vkCreateImage)f;
        return (PFN_vkVoidFunction)wsi_v3d_CreateImage;
    }
    if (!strcmp(n, "vkGetDeviceImageMemoryRequirements") ||
        !strcmp(n, "vkGetDeviceImageMemoryRequirementsKHR")) {
        if (f != (PFN_vkVoidFunction)wsi_v3d_GetDeviceImageMemoryRequirements)
            v3d_next_reqs = (PFN_vkGetDeviceImageMemoryRequirements)f;
        return (PFN_vkVoidFunction)wsi_v3d_GetDeviceImageMemoryRequirements;
    }
    return f;
}
