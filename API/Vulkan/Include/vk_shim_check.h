/*
 * vk_shim_check.h - "checked" entry points for debugging the Mali Vulkan shim.
 *
 * Copyright (c) 2026 ZenFox (MIT License, see LICENSE)
 *
 * Debugging idea taken from AOSP, frameworks/native/vulkan/libvulkan/driver_gen.cpp
 * (the checked* wrappers and hook_extensions test),
 * Copyright 2016 The Android Open Source Project, Apache License 2.0.
 * This is an independent C implementation; AOSP is credited for the idea.
 *
 * VK_SHIM_CHECK=1       log misuse and failed results, then call the driver
 * VK_SHIM_CHECK=strict  as AOSP: a function whose extension is not enabled is
 *                       NOT executed (VkResult functions return VK_SUCCESS)
 * unset or 0            off; no wrapper is installed
 */
#ifndef VK_SHIM_CHECK_H
#define VK_SHIM_CHECK_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    CHK_SWAPCHAIN   = 1u << 0,
    CHK_BIND_MEM2   = 1u << 1,
    CHK_SHARED_PRES = 1u << 2,
    CHK_TIMING      = 1u << 3,
    CHK_HDR         = 1u << 4,
    CHK_MAINT1      = 1u << 5,
    CHK_CORE_1_1    = 1u << 6,
};

static int      chk_mode; /* 0 off, 1 log, 2 strict */
static unsigned chk_enabled;
static uint32_t chk_api = VK_API_VERSION_1_0;

static void chk_init(void) {
    const char* e = getenv("VK_SHIM_CHECK");
    if (!e || !*e || !strcmp(e, "0")) return;
    chk_mode = !strcmp(e, "strict") ? 2 : 1;
    fprintf(stderr, "vk-check: on (%s)\n", chk_mode == 2 ? "strict" : "log only");
}

/* The first 10 reports of each kind, then one in 1000 (present runs every frame) */
static int chk_rate(unsigned* n) {
    unsigned k = __atomic_add_fetch(n, 1, __ATOMIC_RELAXED);
    return k <= 10 || k % 1000 == 0;
}

/* Record what the APPLICATION asked for, not what the WSI layer adds */
static void chk_instance(const VkInstanceCreateInfo* ci) {
    if (!chk_mode || !ci) return;
    chk_api = ci->pApplicationInfo && ci->pApplicationInfo->apiVersion
            ? ci->pApplicationInfo->apiVersion : VK_API_VERSION_1_0;
}

static void chk_device(const VkDeviceCreateInfo* ci) {
    static const struct { const char* name; unsigned bit; } t[] = {
        { "VK_KHR_swapchain",                 CHK_SWAPCHAIN },
        { "VK_KHR_bind_memory2",              CHK_BIND_MEM2 },
        { "VK_KHR_shared_presentable_image",  CHK_SHARED_PRES },
        { "VK_GOOGLE_display_timing",         CHK_TIMING },
        { "VK_EXT_hdr_metadata",              CHK_HDR },
        { "VK_EXT_swapchain_maintenance1",    CHK_MAINT1 },
    };
    if (!chk_mode || !ci) return;
    unsigned m = chk_api >= VK_API_VERSION_1_1 ? CHK_CORE_1_1 : 0;
    for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) {
        const char* n = ci->ppEnabledExtensionNames[i];
        fprintf(stderr, "vk-check: app enabled %s\n", n);
        for (size_t k = 0; k < sizeof t / sizeof t[0]; k++)
            if (!strcmp(n, t[k].name)) m |= t[k].bit;
    }
    chk_enabled = m;
}

/* Returns 0 if the call must be skipped (strict mode only) */
static int chk_gate(unsigned bit, const char* ext, const char* fn, unsigned* n) {
    if (chk_enabled & bit) return 1;
    if (chk_rate(n))
        fprintf(stderr, "vk-check: %s not enabled. %s %s.\n", ext, fn,
                chk_mode == 2 ? "not executed" : "called anyway");
    return chk_mode != 2;
}

static VkResult chk_result(VkResult r, const char* fn, unsigned* n) {
    if ((r < 0 || r == VK_SUBOPTIMAL_KHR) && chk_rate(n))
        fprintf(stderr, "vk-check: %s returned %d\n", fn, (int)r);
    return r;
}

/* X(name, bit, extension, parameters, arguments) */
#define CHK_RESULT_FUNCS(X) \
  X(CreateSwapchainKHR, CHK_SWAPCHAIN, "VK_KHR_swapchain", \
    (VkDevice d, const VkSwapchainCreateInfoKHR* ci, const VkAllocationCallbacks* a, VkSwapchainKHR* out), (d, ci, a, out)) \
  X(GetSwapchainImagesKHR, CHK_SWAPCHAIN, "VK_KHR_swapchain", \
    (VkDevice d, VkSwapchainKHR s, uint32_t* n, VkImage* img), (d, s, n, img)) \
  X(AcquireNextImageKHR, CHK_SWAPCHAIN, "VK_KHR_swapchain", \
    (VkDevice d, VkSwapchainKHR s, uint64_t t, VkSemaphore sem, VkFence f, uint32_t* idx), (d, s, t, sem, f, idx)) \
  X(AcquireNextImage2KHR, CHK_SWAPCHAIN, "VK_KHR_swapchain", \
    (VkDevice d, const VkAcquireNextImageInfoKHR* info, uint32_t* idx), (d, info, idx)) \
  X(QueuePresentKHR, CHK_SWAPCHAIN, "VK_KHR_swapchain", \
    (VkQueue q, const VkPresentInfoKHR* info), (q, info)) \
  X(GetDeviceGroupPresentCapabilitiesKHR, CHK_SWAPCHAIN, "VK_KHR_swapchain", \
    (VkDevice d, VkDeviceGroupPresentCapabilitiesKHR* caps), (d, caps)) \
  X(GetDeviceGroupSurfacePresentModesKHR, CHK_SWAPCHAIN, "VK_KHR_swapchain", \
    (VkDevice d, VkSurfaceKHR s, VkDeviceGroupPresentModeFlagsKHR* m), (d, s, m)) \
  X(BindImageMemory2, CHK_CORE_1_1, "VK_VERSION_1_1", \
    (VkDevice d, uint32_t n, const VkBindImageMemoryInfo* info), (d, n, info)) \
  X(BindImageMemory2KHR, CHK_BIND_MEM2, "VK_KHR_bind_memory2", \
    (VkDevice d, uint32_t n, const VkBindImageMemoryInfo* info), (d, n, info)) \
  X(GetSwapchainStatusKHR, CHK_SHARED_PRES, "VK_KHR_shared_presentable_image", \
    (VkDevice d, VkSwapchainKHR s), (d, s)) \
  X(GetRefreshCycleDurationGOOGLE, CHK_TIMING, "VK_GOOGLE_display_timing", \
    (VkDevice d, VkSwapchainKHR s, VkRefreshCycleDurationGOOGLE* p), (d, s, p)) \
  X(GetPastPresentationTimingGOOGLE, CHK_TIMING, "VK_GOOGLE_display_timing", \
    (VkDevice d, VkSwapchainKHR s, uint32_t* n, VkPastPresentationTimingGOOGLE* p), (d, s, n, p)) \
  X(ReleaseSwapchainImagesEXT, CHK_MAINT1, "VK_EXT_swapchain_maintenance1", \
    (VkDevice d, const VkReleaseSwapchainImagesInfoEXT* info), (d, info))

#define CHK_VOID_FUNCS(X) \
  X(DestroySwapchainKHR, CHK_SWAPCHAIN, "VK_KHR_swapchain", \
    (VkDevice d, VkSwapchainKHR s, const VkAllocationCallbacks* a), (d, s, a)) \
  X(SetHdrMetadataEXT, CHK_HDR, "VK_EXT_hdr_metadata", \
    (VkDevice d, uint32_t n, const VkSwapchainKHR* s, const VkHdrMetadataEXT* m), (d, n, s, m)) \
  X(GetDeviceQueue2, CHK_CORE_1_1, "VK_VERSION_1_1", \
    (VkDevice d, const VkDeviceQueueInfo2* info, VkQueue* q), (d, info, q))

#define CHK_DEF_RESULT(name, bit, ext, params, args)                        \
    static PFN_vk##name chk_real_##name;                                    \
    static VKAPI_ATTR VkResult VKAPI_CALL chk_##name params {               \
        static unsigned gated, failed;                                      \
        if (!chk_gate(bit, ext, "vk" #name, &gated)) return VK_SUCCESS;     \
        return chk_result(chk_real_##name args, "vk" #name, &failed);       \
    }
#define CHK_DEF_VOID(name, bit, ext, params, args)                          \
    static PFN_vk##name chk_real_##name;                                    \
    static VKAPI_ATTR void VKAPI_CALL chk_##name params {                   \
        static unsigned gated;                                              \
        if (chk_gate(bit, ext, "vk" #name, &gated)) chk_real_##name args;   \
    }
CHK_RESULT_FUNCS(CHK_DEF_RESULT)
CHK_VOID_FUNCS(CHK_DEF_VOID)

/* Swap a driver/WSI pointer for its checked version. NULL stays NULL. */
static PFN_vkVoidFunction chk_wrap(const char* n, PFN_vkVoidFunction f) {
    if (!chk_mode || !f) return f;
#define CHK_MATCH(name, bit, ext, params, args)                             \
    if (!strcmp(n, "vk" #name)) {                                           \
        if (f != (PFN_vkVoidFunction)chk_##name)                            \
            chk_real_##name = (PFN_vk##name)f;                              \
        return (PFN_vkVoidFunction)chk_##name;                              \
    }
    CHK_RESULT_FUNCS(CHK_MATCH)
    CHK_VOID_FUNCS(CHK_MATCH)
#undef CHK_MATCH
    return f;
}
#endif
