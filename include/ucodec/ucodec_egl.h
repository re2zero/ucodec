// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/*
 * ucodec EGL helper (optional module, since S3): import decoder-produced
 * DMA-BUF frames as GL textures for zero-copy rendering. Independent of
 * the core library (links only EGL + GLESv2); players link it only when
 * they render.
 */
#ifndef UCODEC_EGL_H
#define UCODEC_EGL_H

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

#include "ucodec.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Create a GL texture from a ucodec dmabuf frame via EGLImage. All planes
 * are imported with one EGLImage (EGL_EXT_image_dma_buf_import); the
 * modifier rides along when the display supports
 * EGL_EXT_image_dma_buf_import_modifiers. The texture is
 * GL_TEXTURE_EXTERNAL_OES: sample it with samplerExternalOES, the driver
 * does the YUV->RGB conversion. Requires a current GLES2 context on dpy.
 *
 * Non-linear modifiers are refused on displays without modifier support
 * (importing them "linear" would render garbage); GPU detiling is not
 * implemented.
 *
 * Returns 1 on success (texture + image filled), 0 on failure - never
 * crashes on invalid display/unsupported modifier. */
UCODEC_API int ucodec_egl_create_texture_from_dmabuf(
    EGLDisplay dpy, const ucodec_dmabuf_frame* frame, GLuint* texture,
    EGLImageKHR* image);

/* Destroy texture + image previously created by the function above.
 * Idempotent: safe to call with zeroed handles. */
UCODEC_API void ucodec_egl_destroy(EGLDisplay dpy, GLuint texture,
                                   EGLImageKHR image);

#ifdef __cplusplus
}
#endif

#endif /* UCODEC_EGL_H */
