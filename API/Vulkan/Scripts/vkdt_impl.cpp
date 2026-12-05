// vkdt_impl.cpp - build this file into the libvulkan shim (compile as C++17).
// Shader directory default; override at runtime with VKDT_SHADER_DIR.
#ifndef VKDT_DEFAULT_SHADER_DIR
#define VKDT_DEFAULT_SHADER_DIR "/data/data/com.termux/files/home/Mali_Termux-WSI/API/Vulkan/bc_shaders"
#endif
#define VKDT_C_API_IMPL
#include "vk_desktop_texture.h"
