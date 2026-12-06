/* Shim-specific API (not part of Khronos OpenVG). */
#ifndef VGSHIM_H
#define VGSHIM_H
#include <VG/openvg.h>

#ifndef SHVG_VERSION
#define SHVG_VERSION "0.3.0"
#endif

#ifdef __cplusplus
extern "C" {
#endif
/* Call with a current GLES 3.0 context. */
VGboolean   vgCreateContextSH(VGint width, VGint height);
void        vgDestroyContextSH(void);
void        vgResizeSurfaceSH(VGint width, VGint height);
/* Shim build version, e.g. "0.1.0". */
const char *vgShimVersionSH(void);
/* Internal: path datatype/scale/bias without touching the VG error state (used by VGU). */
VGboolean   vgGetPathInfoSH(VGPath path, VGint *datatype, VGfloat *scale, VGfloat *bias);
/* For the EGL side (EGL_KHR_vg_parent_image): the GL texture behind a VGImage.
 * Returns 0 on success, -1 for an invalid handle, -2 for a child image. */
int         vg_shim_image_export(VGImage image, unsigned *tex);
#ifdef __cplusplus
}
#endif
#endif
