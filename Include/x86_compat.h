/* x86_compat.h - SSE -> NEON mapping and stub helpers for x86_64 & aarch64 */
#ifndef X86_COMPAT_H
#define X86_COMPAT_H

#ifndef X86C_STR_
#define X86C_STR_(x) #x
#define X86C_STR(x)  X86C_STR_(x)
#endif

#if defined(__x86_64__) || defined(_M_X64)
  #include <immintrin.h>

#elif defined(__aarch64__) || defined(_M_ARM64)
  #include <arm_neon.h>
  #include <stdint.h>

  typedef float32x4_t __m128;
  typedef int32x4_t   __m128i;
  typedef float64x2_t __m128d;

  #if defined(_MSC_VER) && !defined(__clang__)
    #define X86C_INL static __forceinline
  #else
    #define X86C_INL static inline __attribute__((always_inline))
  #endif

  /* Aligned loads/stores on AArch64 do not fault on unaligned pointers like x86 (#GP).
   * Define X86C_DEBUG_ALIGN to catch unaligned accesses with an assertion. */
  #ifdef X86C_DEBUG_ALIGN
    #include <assert.h>
    #define X86C_ALIGN16(p) assert(((uintptr_t)(p) & 15u) == 0)
  #else
    #define X86C_ALIGN16(p) ((void)0)
  #endif

  /* ---------- set / load / store (float) ---------- */
  X86C_INL __m128 _mm_setzero_ps(void)        { return vdupq_n_f32(0.0f); }
  X86C_INL __m128 _mm_set1_ps(float x)        { return vdupq_n_f32(x); }
  #define _mm_set_ps1 _mm_set1_ps
  X86C_INL __m128 _mm_set_ps(float e3, float e2, float e1, float e0) {
      float t[4] = {e0, e1, e2, e3};
      return vld1q_f32(t);
  }
  X86C_INL __m128 _mm_load_ps(const float *p)     { X86C_ALIGN16(p); return vld1q_f32(p); }
  X86C_INL __m128 _mm_loadu_ps(const float *p)    { return vld1q_f32(p); }
  X86C_INL void _mm_store_ps(float *p, __m128 a)  { X86C_ALIGN16(p); vst1q_f32(p, a); }
  X86C_INL void _mm_storeu_ps(float *p, __m128 a) { vst1q_f32(p, a); }
  X86C_INL float _mm_cvtss_f32(__m128 a)          { return vgetq_lane_f32(a, 0); }

  /* ---------- float arithmetic ---------- */
  X86C_INL __m128 _mm_add_ps(__m128 a, __m128 b) { return vaddq_f32(a, b); }
  X86C_INL __m128 _mm_sub_ps(__m128 a, __m128 b) { return vsubq_f32(a, b); }
  X86C_INL __m128 _mm_mul_ps(__m128 a, __m128 b) { return vmulq_f32(a, b); }
  X86C_INL __m128 _mm_div_ps(__m128 a, __m128 b) { return vdivq_f32(a, b); }

  /* x86 semantics: min = (a < b) ? a : b ; max = (a > b) ? a : b
   * (returns second operand on NaN or -0.0 vs +0.0) */
  X86C_INL __m128 _mm_min_ps(__m128 a, __m128 b) { return vbslq_f32(vcltq_f32(a, b), a, b); }
  X86C_INL __m128 _mm_max_ps(__m128 a, __m128 b) { return vbslq_f32(vcgtq_f32(a, b), a, b); }
  X86C_INL __m128 _mm_sqrt_ps(__m128 a)          { return vsqrtq_f32(a); }

  /* ---------- comparisons (bitmasks like x86) ---------- */
  X86C_INL __m128 _mm_cmpeq_ps(__m128 a, __m128 b) { return vreinterpretq_f32_u32(vceqq_f32(a, b)); }
  X86C_INL __m128 _mm_cmplt_ps(__m128 a, __m128 b) { return vreinterpretq_f32_u32(vcltq_f32(a, b)); }
  X86C_INL __m128 _mm_cmpgt_ps(__m128 a, __m128 b) { return vreinterpretq_f32_u32(vcgtq_f32(a, b)); }

  X86C_INL int _mm_movemask_ps(__m128 a) {
      static const int32_t sh[4] = {0, 1, 2, 3};
      uint32x4_t m = vshrq_n_u32(vreinterpretq_u32_f32(a), 31);
      return (int)vaddvq_u32(vshlq_u32(m, vld1q_s32(sh)));
  }

  /* ---------- bitwise logic ---------- */
  X86C_INL __m128 _mm_and_ps(__m128 a, __m128 b) {
      return vreinterpretq_f32_u32(vandq_u32(vreinterpretq_u32_f32(a), vreinterpretq_u32_f32(b)));
  }
  X86C_INL __m128 _mm_or_ps(__m128 a, __m128 b) {
      return vreinterpretq_f32_u32(vorrq_u32(vreinterpretq_u32_f32(a), vreinterpretq_u32_f32(b)));
  }
  X86C_INL __m128 _mm_xor_ps(__m128 a, __m128 b) {
      return vreinterpretq_f32_u32(veorq_u32(vreinterpretq_u32_f32(a), vreinterpretq_u32_f32(b)));
  }
  X86C_INL __m128 _mm_andnot_ps(__m128 a, __m128 b) { /* (~a) & b */
      return vreinterpretq_f32_u32(vbicq_u32(vreinterpretq_u32_f32(b), vreinterpretq_u32_f32(a)));
  }

  /* ---------- integer (epi32) ---------- */
  X86C_INL __m128i _mm_cvtsi32_si128(int a) {
      return vsetq_lane_s32(a, vdupq_n_s32(0), 0);
  }
  X86C_INL __m128i _mm_setzero_si128(void)   { return vdupq_n_s32(0); }
  X86C_INL __m128i _mm_set1_epi32(int x)     { return vdupq_n_s32(x); }
  X86C_INL __m128i _mm_set_epi32(int e3, int e2, int e1, int e0) {
      int32_t t[4] = {e0, e1, e2, e3};
      return vld1q_s32(t);
  }
  X86C_INL __m128i _mm_loadu_si128(const __m128i *p)    { return vld1q_s32((const int32_t *)p); }
  X86C_INL __m128i _mm_load_si128(const __m128i *p)     { X86C_ALIGN16(p); return vld1q_s32((const int32_t *)p); }
  X86C_INL void _mm_storeu_si128(__m128i *p, __m128i a) { vst1q_s32((int32_t *)p, a); }
  X86C_INL void _mm_store_si128(__m128i *p, __m128i a)  { X86C_ALIGN16(p); vst1q_s32((int32_t *)p, a); }
  X86C_INL int _mm_cvtsi128_si32(__m128i a)             { return vgetq_lane_s32(a, 0); }

  X86C_INL __m128i _mm_add_epi32(__m128i a, __m128i b)   { return vaddq_s32(a, b); }
  X86C_INL __m128i _mm_sub_epi32(__m128i a, __m128i b)   { return vsubq_s32(a, b); }
  X86C_INL __m128i _mm_mullo_epi32(__m128i a, __m128i b) { return vmulq_s32(a, b); }
  X86C_INL __m128i _mm_and_si128(__m128i a, __m128i b)   { return vandq_s32(a, b); }
  X86C_INL __m128i _mm_or_si128(__m128i a, __m128i b)    { return vorrq_s32(a, b); }
  X86C_INL __m128i _mm_xor_si128(__m128i a, __m128i b)   { return veorq_s32(a, b); }
  X86C_INL __m128i _mm_cmpeq_epi32(__m128i a, __m128i b) { return vreinterpretq_s32_u32(vceqq_s32(a, b)); }
  X86C_INL __m128i _mm_cmpgt_epi32(__m128i a, __m128i b) { return vreinterpretq_s32_u32(vcgtq_s32(a, b)); }

  /* Variable shift count matching x86 semantics: shift > 31 -> 0 (logical) or sign bit (arithmetic) */
  X86C_INL __m128i _mm_slli_epi32(__m128i a, int n) {
      int c = (unsigned)n > 31 ? 32 : n;
      return vshlq_s32(a, vdupq_n_s32(c));
  }
  X86C_INL __m128i _mm_srli_epi32(__m128i a, int n) {
      int c = (unsigned)n > 31 ? 32 : n;
      return vreinterpretq_s32_u32(vshlq_u32(vreinterpretq_u32_s32(a), vdupq_n_s32(-c)));
  }
  X86C_INL __m128i _mm_srai_epi32(__m128i a, int n) {
      int c = (unsigned)n > 31 ? 31 : n;
      return vshlq_s32(a, vdupq_n_s32(-c));
  }

  /* ---------- cast / convert ---------- */
  X86C_INL __m128i _mm_castps_si128(__m128 a)  { return vreinterpretq_s32_f32(a); }
  X86C_INL __m128  _mm_castsi128_ps(__m128i a) { return vreinterpretq_f32_s32(a); }
  X86C_INL __m128  _mm_cvtepi32_ps(__m128i a)  { return vcvtq_f32_s32(a); }

  /* x86: NaN / out-of-range -> 0x80000000 (INT32_MIN); NEON saturates, so mask out-of-range */
  X86C_INL __m128i _mm_cvttps_epi32(__m128 a) {
      uint32x4_t ok = vandq_u32(vcgeq_f32(a, vdupq_n_f32(-2147483648.0f)),
                                vcltq_f32(a, vdupq_n_f32(2147483648.0f)));
      return vbslq_s32(ok, vcvtq_s32_f32(a), vdupq_n_s32(INT32_MIN));
  }

  /* ---------- misc / hints / barriers ---------- */
  #define _MM_HINT_NTA 0
  #define _MM_HINT_T2  1
  #define _MM_HINT_T1  2
  #define _MM_HINT_T0  3

  #if defined(_MSC_VER) && !defined(__clang__)
    #include <intrin.h>
    #define _mm_prefetch(p, hint) __prefetch((const void *)(p))
    #define _mm_pause()           __yield()
    #define _mm_sfence()          __dmb(_ARM64_BARRIER_ST)
    #define _mm_lfence()          __dmb(_ARM64_BARRIER_LD)
    #define _mm_mfence()          __dmb(_ARM64_BARRIER_ISH)
  #else
    #define _mm_prefetch(p, hint) __builtin_prefetch((const void *)(p), 0, (hint))
    #define _mm_pause()           __asm__ __volatile__("yield")
    #define _mm_sfence()          __asm__ __volatile__("dmb ishst" ::: "memory")
    #define _mm_lfence()          __asm__ __volatile__("dmb ishld" ::: "memory")
    #define _mm_mfence()          __asm__ __volatile__("dmb ish"   ::: "memory")
  #endif

#else
  #error "Unsupported architecture (only x86_64 and aarch64 are supported)"
#endif

/* ---------- Optional stub generator (define X86C_ENABLE_STUBS in one TU) ---------- */
#ifdef X86C_ENABLE_STUBS

  #if defined(_WIN32) || defined(__MINGW32__) || defined(_MSC_VER)
    #define X86C_SYM_DECL(name, elf_type) \
      ".globl " #name "\n"
    #define X86C_SYM_END(name) ""
  #else
    #define X86C_SYM_DECL(name, elf_type) \
      ".globl " #name "\n" \
      ".type " #name ", " elf_type "\n"
    #define X86C_SYM_END(name) \
      ".size " #name ", .-" #name "\n"
  #endif

  #if defined(__aarch64__) || defined(_M_ARM64)
    /* x16/x17 are scratch registers; pass integer index literal `idx` (0..4095 for imm12). */
    #define STUB(name, idx)                                                     \
        __asm__(".text\n"                                                       \
                X86C_SYM_DECL(name, "%function")                                \
                ".p2align 2\n"                                                  \
                #name ":\n"                                                     \
                "  adrp x16, g_last\n"                                          \
                "  mov  w17, #" X86C_STR(idx) "\n"                              \
                "  str  w17, [x16, :lo12:g_last]\n"                             \
                "  adrp x16, g_tab\n"                                           \
                "  add  x16, x16, :lo12:g_tab\n"                                \
                "  ldr  x16, [x16, #" X86C_STR(idx) "*8]\n"                      \
                "  cbz  x16, 1f\n"                                              \
                "  br   x16\n"                                                  \
                "1:\n"                                                          \
                "  mov  w17, #" X86C_STR(idx) "\n"                              \
                "  b    shim_unresolved\n"                                      \
                X86C_SYM_END(name));

  #elif defined(__x86_64__) || defined(_M_X64)
    /* r11 is scratch on SysV and Win64; pass integer index literal `idx`. */
    #define STUB(name, idx)                                                     \
        __asm__(".text\n"                                                       \
                X86C_SYM_DECL(name, "@function")                                \
                ".p2align 4\n"                                                  \
                #name ":\n"                                                     \
                "  endbr64\n"                                                   \
                "  movl $" X86C_STR(idx) ", g_last(%rip)\n"                     \
                "  leaq g_tab(%rip), %r11\n"                                    \
                "  movq (" X86C_STR(idx) "*8)(%r11), %r11\n"                    \
                "  testq %r11, %r11\n"                                          \
                "  jz 1f\n"                                                     \
                "  jmp *%r11\n"                                                 \
                "1:\n"                                                          \
                "  movl $" X86C_STR(idx) ", %r11d\n"                            \
                "  jmp shim_unresolved\n"                                       \
                X86C_SYM_END(name));
  #endif

#endif /* X86C_ENABLE_STUBS */

#endif /* X86_COMPAT_H */
