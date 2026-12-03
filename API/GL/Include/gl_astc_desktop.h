// gl_astc_desktop.h
// ASTC -> BCn (BC1..BC7, BC6H) conversion on the GPU, on-the-fly.
//
// Companion of gl_desktop_texture.h (include order does not matter, this header includes it).
// Same philosophy: no direct GL calls (everything goes through the loader of DesktopTexCodec),
// GLES 3.1+ / desktop GL 4.3+, compute shaders only.
//
// How it works:
//   1. ASTC blocks are uploaded to a normal hardware ASTC texture (the Mali driver decodes it).
//   2. A small compute shader samples that texture with texelFetch() and writes the decoded
//      pixels to an immutable RGBA8 (BC1-5, BC7) or RGBA16F (BC6H) image.
//      (ASTC textures cannot be bound as images, hence the sampler.)
//   3. DesktopTexCodec::encode() compresses the image into the BCn buffer (SSBO).
//   4. The result is read back with readbackBuffer(), or uploaded with
//      uploadToCompressedTexture() if the driver exposes S3TC / RGTC / BPTC.
//
// sRGB: ASTC sRGB formats are sampled as linear; the shader converts them back to sRGB so the
//       BCn blocks hold the same encoded values (use the *_SRGB BCn format when sampling them).
//
// Usage:
//   DesktopTexCodec codec;
//   codec.init(getProc);
//   AstcToDesktop conv(codec);                       // declare AFTER codec (destroyed before it)
//
//   // from a .astc file (astcenc output):
//   AstcImage img;
//   if (astcParseFile(fileData, fileSize, img)) {
//       std::vector<uint8_t> bc7;
//       conv.convertData(img, /*srgb=*/false, DT_BC7, bc7);   // CPU-side BC7 blocks
//   }
//
//   // or from a texture the application already has:
//   AstcFormat af; astcFormatFromBlock(6, 6, false, af);
//   GLuint buf = codec.createCompressedBuffer(DT_BC7, w, h);
//   conv.convert(astcTex, w, h, af, DT_BC7, buf);
//
// Notes:
//   - 2D only (3D ASTC blocks / 3D textures are not handled).
//   - Output type follows the destination: BC6H -> RGBA16F (HDR ASTC survives),
//     everything else -> RGBA8 (HDR values are clamped to 0..1).
//   - ASTC and BCn blocks are different codecs: this is decode + re-encode (double lossy
//     compression). Prefer converting from the original source when you have it.

#pragma once

#include "gl_desktop_texture.h"

#define DT_GL_COMPRESSED_RGBA_ASTC_4x4           0x93B0   // ... up to 12x12 = 0x93BD
#define DT_GL_COMPRESSED_SRGB8_ALPHA8_ASTC_4x4   0x93D0   // ... up to 12x12 = 0x93DD
#define DT_GL_TEXTURE_ASTC_DECODE_PRECISION      0x8F69   // GL_EXT_texture_compression_astc_decode_mode
#define DT_GL_EXTENSIONS                         0x1F03

// ----------------------------------------------------------------------------
// ASTC formats / .astc file
// ----------------------------------------------------------------------------
struct AstcFormat {
    GLenum glFormat = 0;   // GL_COMPRESSED_RGBA_ASTC_* or GL_COMPRESSED_SRGB8_ALPHA8_ASTC_*
    int    bw = 0, bh = 0; // block footprint
    bool   srgb = false;
};

namespace astc_detail {
// Valid 2D footprints, in GL enum order.
static const uint8_t kFootprints[14][2] = {
    {4, 4}, {5, 4}, {5, 5}, {6, 5}, {6, 6}, {8, 5}, {8, 6},
    {8, 8}, {10, 5}, {10, 6}, {10, 8}, {10, 10}, {12, 10}, {12, 12}
};
} // namespace astc_detail

inline bool astcFormatFromBlock(int bw, int bh, bool srgb, AstcFormat& out) {
    for (int i = 0; i < 14; i++) {
        if (astc_detail::kFootprints[i][0] == bw && astc_detail::kFootprints[i][1] == bh) {
            out.glFormat = GLenum((srgb ? DT_GL_COMPRESSED_SRGB8_ALPHA8_ASTC_4x4
                                        : DT_GL_COMPRESSED_RGBA_ASTC_4x4) + i);
            out.bw = bw; out.bh = bh; out.srgb = srgb;
            return true;
        }
    }
    return false;
}

// Size in bytes of the ASTC data (every block is 16 bytes).
inline size_t astcDataSize(const AstcFormat& f, int w, int h) {
    return size_t((w + f.bw - 1) / f.bw) * size_t((h + f.bh - 1) / f.bh) * 16u;
}

// View over a parsed .astc file (points into the caller's memory).
struct AstcImage {
    int w = 0, h = 0, bw = 0, bh = 0;
    const uint8_t* blocks = nullptr;
    size_t size = 0;
};

// .astc header: magic 13 AB A1 5C, block dims x/y/z (1 byte each), image dims x/y/z (3 bytes LE each).
inline bool astcParseFile(const uint8_t* d, size_t n, AstcImage& o) {
    if (!d || n < 16 || d[0] != 0x13 || d[1] != 0xAB || d[2] != 0xA1 || d[3] != 0x5C) return false;
    auto u24 = [&](int i) { return int(d[i]) | (int(d[i + 1]) << 8) | (int(d[i + 2]) << 16); };
    o.bw = d[4]; o.bh = d[5];
    o.w = u24(7); o.h = u24(10);
    if (d[6] != 1 || u24(13) != 1) return false;        // 3D not supported
    AstcFormat f;
    if (o.w <= 0 || o.h <= 0 || !astcFormatFromBlock(o.bw, o.bh, false, f)) return false;
    o.size = astcDataSize(f, o.w, o.h);
    if (n - 16 < o.size) return false;
    o.blocks = d + 16;
    return true;
}

namespace astc_detail {

// ----------------------------------------------------------------------------
// ASTC (sampler) -> RGBA8 / RGBA16F (image)
// ----------------------------------------------------------------------------
static const char* kAstcDecoder = R"GLSL(
precision highp float;
precision highp int;
precision highp sampler2D;
layout(local_size_x = 8, local_size_y = 8) in;
layout(location = 0) uniform ivec2 u_size;
layout(binding = 0) uniform highp sampler2D u_astc;
#if defined(ASTC_FLOAT)
layout(rgba16f, binding = 0) writeonly uniform highp image2D u_out;
#else
layout(rgba8, binding = 0) writeonly uniform highp image2D u_out;
#endif

vec3 linearToSrgb(vec3 c) {
    c = max(c, vec3(0.0));
    vec3 lo = c * 12.92;
    vec3 hi = 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055;
    return mix(lo, hi, step(vec3(0.0031308), c));
}

void main() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (p.x >= u_size.x || p.y >= u_size.y) return;

    vec4 c = texelFetch(u_astc, p, 0);
#if defined(ASTC_SRGB)
    c.rgb = linearToSrgb(c.rgb);
#endif
#if defined(ASTC_FLOAT)
    c = clamp(c, vec4(0.0), vec4(65504.0));
    if (any(isnan(c))) c = vec4(0.0);
#else
    c = clamp(c, vec4(0.0), vec4(1.0));
#endif
    imageStore(u_out, p, c);
}
)GLSL";

} // namespace astc_detail

// ----------------------------------------------------------------------------
// Converter
// ----------------------------------------------------------------------------
class AstcToDesktop {
public:
    // Ask the driver for RGBA8 decode precision when the target is 8 bit and the
    // extension GL_EXT_texture_compression_astc_decode_mode is available (less bandwidth).
    bool lowPrecisionDecode = true;

    // The codec must outlive this object.
    explicit AstcToDesktop(DesktopTexCodec& codec) : m_c(codec) {
        std::memset(m_prog, 0, sizeof(m_prog));
    }
    ~AstcToDesktop() { shutdown(); }
    AstcToDesktop(const AstcToDesktop&) = delete;
    AstcToDesktop& operator=(const AstcToDesktop&) = delete;

    void shutdown() {
        for (int i = 0; i < 4; i++)
            if (m_prog[i]) { m_c.gl.DeleteProgram(m_prog[i]); m_prog[i] = 0; }
        releaseTemp();
    }

    // Hardware ASTC texture from raw blocks. Returns 0 on failure (e.g. driver without ASTC).
    GLuint createAstcTexture(const AstcFormat& f, int w, int h, const void* blocks, size_t size) {
        const size_t need = astcDataSize(f, w, h);
        if (!blocks || size < need) return 0;
        drainErrors();
        GLuint t = m_c.createTexture2D(w, h, f.glFormat);
        m_c.gl.BindTexture(GL_TEXTURE_2D, t);
        m_c.gl.CompressedTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, f.glFormat, GLsizei(need), blocks);
        if (m_c.gl.GetError() != GL_NO_ERROR) {
            std::fprintf(stderr, "[astc] ASTC upload failed (format 0x%X)\n", unsigned(f.glFormat));
            m_c.gl.DeleteTextures(1, &t);
            return 0;
        }
        return t;
    }

    // Decode an ASTC texture into dstTex (immutable RGBA8, or RGBA16F when floatOut).
    bool decodeToImage(GLuint astcTex, int w, int h, const AstcFormat& f, GLuint dstTex, bool floatOut) {
        GLuint prog = program(floatOut, f.srgb);
        if (!prog) return false;
        DtGL& gl = m_c.gl;

        gl.ActiveTexture(GL_TEXTURE0);
        gl.BindTexture(GL_TEXTURE_2D, astcTex);
        if (lowPrecisionDecode && !floatOut && !f.srgb && hasDecodeMode()) {
            gl.TexParameteri(GL_TEXTURE_2D, DT_GL_TEXTURE_ASTC_DECODE_PRECISION, GL_RGBA8);
            drainErrors();
        }

        gl.UseProgram(prog);
        gl.Uniform2i(0, w, h);
        gl.BindImageTexture(0, dstTex, 0, GL_FALSE, 0, GL_WRITE_ONLY, floatOut ? GL_RGBA16F : GL_RGBA8);
        gl.DispatchCompute(GLuint((w + 7) / 8), GLuint((h + 7) / 8), 1);
        gl.MemoryBarrier(GL_SHADER_IMAGE_ACCESS_BARRIER_BIT | GL_TEXTURE_FETCH_BARRIER_BIT);
        return true;
    }

    // ASTC texture -> BCn blocks in outBuf (from codec.createCompressedBuffer(dst, w, h)).
    bool convert(GLuint astcTex, int w, int h, const AstcFormat& f, DtFormat dst, GLuint outBuf) {
        if (!m_c.ensure(dst)) return false;
        const bool fl = dtIsFloatFormat(dst);
        GLuint tmp = acquireTemp(w, h, fl);
        if (!tmp) return false;
        if (!decodeToImage(astcTex, w, h, f, tmp, fl)) return false;
        m_c.encode(dst, tmp, w, h, outBuf);
        return true;
    }

    // Raw ASTC blocks -> BCn blocks on the CPU side (upload, decode, encode, readback).
    bool convertData(const AstcFormat& f, int w, int h, const void* blocks, size_t size,
                     DtFormat dst, std::vector<uint8_t>& out) {
        GLuint astc = createAstcTexture(f, w, h, blocks, size);
        if (!astc) return false;
        GLuint buf = m_c.createCompressedBuffer(dst, w, h);
        bool ok = convert(astc, w, h, f, dst, buf);
        if (ok) out = m_c.readbackBuffer(dst, buf, w, h);
        m_c.gl.DeleteBuffers(1, &buf);
        m_c.gl.DeleteTextures(1, &astc);
        return ok;
    }

    bool convertData(const AstcImage& img, bool srgb, DtFormat dst, std::vector<uint8_t>& out) {
        AstcFormat f;
        if (!astcFormatFromBlock(img.bw, img.bh, srgb, f)) return false;
        return convertData(f, img.w, img.h, img.blocks, img.size, dst, out);
    }

private:
    DesktopTexCodec& m_c;
    GLuint m_prog[4];                       // index: (float ? 2 : 0) | (srgb ? 1 : 0)
    GLuint m_tmp = 0;
    int    m_tmpW = 0, m_tmpH = 0;
    bool   m_tmpFloat = false;
    int    m_decodeMode = -1;               // -1 unknown, 0 no, 1 yes

    void drainErrors() const { for (int i = 0; i < 8 && m_c.gl.GetError() != GL_NO_ERROR; i++) {} }

    bool hasDecodeMode() {
        if (m_decodeMode < 0) {
            const char* e = reinterpret_cast<const char*>(m_c.gl.GetString(DT_GL_EXTENSIONS));
            m_decodeMode = (e && std::strstr(e, "GL_EXT_texture_compression_astc_decode_mode")) ? 1 : 0;
            drainErrors();
        }
        return m_decodeMode == 1;
    }

    GLuint program(bool floatOut, bool srgb) {
        const int i = (floatOut ? 2 : 0) | (srgb ? 1 : 0);
        if (!m_prog[i]) {
            std::string defs;
            if (floatOut) defs += "#define ASTC_FLOAT 1\n";
            if (srgb)     defs += "#define ASTC_SRGB 1\n";
            const char* srcs[3] = { DXT1_GLSL_VERSION, defs.c_str(), astc_detail::kAstcDecoder };
            m_prog[i] = m_c.buildComputeProgram(srcs, 3, "astc_decode");
        }
        return m_prog[i];
    }

    // Reused scratch image (same size/type across calls avoids reallocating).
    GLuint acquireTemp(int w, int h, bool fl) {
        if (m_tmp && m_tmpW == w && m_tmpH == h && m_tmpFloat == fl) return m_tmp;
        releaseTemp();
        m_tmp = m_c.createTexture2D(w, h, fl ? GL_RGBA16F : GL_RGBA8);
        m_tmpW = w; m_tmpH = h; m_tmpFloat = fl;
        return m_tmp;
    }
    void releaseTemp() {
        if (m_tmp) { m_c.gl.DeleteTextures(1, &m_tmp); m_tmp = 0; }
    }
};
