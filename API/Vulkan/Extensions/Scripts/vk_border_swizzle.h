/* VK_EXT_border_color_swizzle on top of the driver's VK_EXT_custom_border_color.
 * Advertise only: Mali already swizzles the border color like the texels (tested with float
 * UNORM, custom and opaque black), so the driver can ignore the component mapping struct.
 * VK_EMU_BORDER_SWIZZLE=0 turns it off. */
#ifndef WSI_VK_BORDER_SWIZZLE_H
#define WSI_VK_BORDER_SWIZZLE_H

static int wsi_bs_can(VkPhysicalDevice pd) {
    const char* off = getenv("VK_EMU_BORDER_SWIZZLE");
    if (off && off[0] == '0') return 0;
    PFN_vkEnumerateDeviceExtensionProperties real = (PFN_vkEnumerateDeviceExtensionProperties)
        g_real_gipa(g_c->inst, "vkEnumerateDeviceExtensionProperties");
    uint32_t n = 0;
    if (!real || real(pd, NULL, &n, NULL)) return 0;
    VkExtensionProperties* x = malloc((n + 1) * sizeof *x);
    if (!x) return 0;
    int have = 0, custom = 0;
    real(pd, NULL, &n, x);
    for (uint32_t i = 0; i < n; i++) {
        if (!strcmp(x[i].extensionName, "VK_EXT_border_color_swizzle")) have = 1;
        if (!strcmp(x[i].extensionName, "VK_EXT_custom_border_color")) custom = 1;
    }
    free(x);
    return !have && custom;
}
#endif
