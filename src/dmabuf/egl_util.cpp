// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* ucodec EGL helper: import decoder-produced dma-buf frames as GL textures.
 *
 * One EGLImage covers all planes (EGL_EXT_image_dma_buf_import); it binds
 * to a GL_TEXTURE_EXTERNAL_OES texture via glEGLImageTargetTexture2DOES,
 * so consumers sample with samplerExternalOES and the driver performs the
 * YUV->RGB conversion. Tiled layouts travel through the modifier
 * (EGL_EXT_image_dma_buf_import_modifiers): when the display lacks the
 * modifier extension a non-linear frame is refused rather than imported
 * as garbage "linear" (honest failure, no fake support). GPU detiling in
 * a shader is not implemented - see docs/DESIGN.md S3 notes.
 *
 * The caller must hold a current EGL display + GLES2 context. */
#include "ucodec/ucodec_egl.h"

#include <drm/drm_fourcc.h>

#include <cstring>
#include <string>
#include <vector>

namespace {

using CreateImageFn = PFNEGLCREATEIMAGEKHRPROC;
using DestroyImageFn = PFNEGLDESTROYIMAGEKHRPROC;
using ImageTargetFn = PFNGLEGLIMAGETARGETTEXTURE2DOESPROC;

bool ext_supported(EGLDisplay dpy, const char* name) {
    const char* exts = eglQueryString(dpy, EGL_EXTENSIONS);
    if (!exts) return false;
    const size_t len = std::strlen(name);
    const char* p = exts;
    while ((p = std::strstr(p, name)) != nullptr) {
        const bool left_ok = p == exts || p[-1] == ' ';
        const bool right_ok = p[len] == '\0' || p[len] == ' ';
        if (left_ok && right_ok) return true;
        p += len;
    }
    return false;
}

} // namespace

extern "C" int ucodec_egl_create_texture_from_dmabuf(
    EGLDisplay dpy, const ucodec_dmabuf_frame* frame, GLuint* texture,
    EGLImageKHR* image) {
    if (dpy == EGL_NO_DISPLAY || !frame || !texture || !image) return 0;
    if (frame->width <= 0 || frame->height <= 0) return 0;
    if (frame->drm_format == 0) return 0;
    if (frame->plane_count < 1 || frame->plane_count > 3) return 0;
    for (int i = 0; i < frame->plane_count; ++i)
        if (frame->fd[i] < 0) return 0;
    if (!ext_supported(dpy, "EGL_EXT_image_dma_buf_import")) return 0;

    const bool have_modifiers =
        ext_supported(dpy, "EGL_EXT_image_dma_buf_import_modifiers");
    const uint64_t mod = frame->modifier;
    if (!have_modifiers && mod != DRM_FORMAT_MOD_INVALID &&
        mod != DRM_FORMAT_MOD_LINEAR) {
        /* no modifier channel: a tiled import would be read as linear */
        return 0;
    }

    auto create_image =
        reinterpret_cast<CreateImageFn>(eglGetProcAddress("eglCreateImageKHR"));
    auto destroy_image =
        reinterpret_cast<DestroyImageFn>(eglGetProcAddress("eglDestroyImageKHR"));
    auto target_texture =
        reinterpret_cast<ImageTargetFn>(eglGetProcAddress(
            "glEGLImageTargetTexture2DOES"));
    if (!create_image || !destroy_image || !target_texture) return 0;

    std::vector<EGLint> attrs;
    attrs.push_back(EGL_WIDTH);
    attrs.push_back(frame->width);
    attrs.push_back(EGL_HEIGHT);
    attrs.push_back(frame->height);
    attrs.push_back(EGL_LINUX_DRM_FOURCC_EXT);
    attrs.push_back(static_cast<EGLint>(frame->drm_format));
    static const EGLint plane_fd[] = {EGL_DMA_BUF_PLANE0_FD_EXT,
                                      EGL_DMA_BUF_PLANE1_FD_EXT,
                                      EGL_DMA_BUF_PLANE2_FD_EXT};
    static const EGLint plane_off[] = {EGL_DMA_BUF_PLANE0_OFFSET_EXT,
                                       EGL_DMA_BUF_PLANE1_OFFSET_EXT,
                                       EGL_DMA_BUF_PLANE2_OFFSET_EXT};
    static const EGLint plane_pitch[] = {EGL_DMA_BUF_PLANE0_PITCH_EXT,
                                         EGL_DMA_BUF_PLANE1_PITCH_EXT,
                                         EGL_DMA_BUF_PLANE2_PITCH_EXT};
    static const EGLint plane_mod_lo[] = {EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT,
                                          EGL_DMA_BUF_PLANE1_MODIFIER_LO_EXT,
                                          EGL_DMA_BUF_PLANE2_MODIFIER_LO_EXT};
    static const EGLint plane_mod_hi[] = {EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT,
                                          EGL_DMA_BUF_PLANE1_MODIFIER_HI_EXT,
                                          EGL_DMA_BUF_PLANE2_MODIFIER_HI_EXT};
    for (int i = 0; i < frame->plane_count; ++i) {
        attrs.push_back(plane_fd[i]);
        attrs.push_back(frame->fd[i]); /* distinct objects ride per plane */
        attrs.push_back(plane_off[i]);
        attrs.push_back(static_cast<EGLint>(frame->offset[i]));
        attrs.push_back(plane_pitch[i]);
        attrs.push_back(static_cast<EGLint>(frame->stride[i]));
        if (have_modifiers && mod != DRM_FORMAT_MOD_INVALID) {
            attrs.push_back(plane_mod_lo[i]);
            attrs.push_back(static_cast<EGLint>(mod & 0xffffffffu));
            attrs.push_back(plane_mod_hi[i]);
            attrs.push_back(static_cast<EGLint>(mod >> 32));
        }
    }
    attrs.push_back(EGL_NONE);

    EGLImageKHR img =
        create_image(dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, nullptr,
                     attrs.data());
    if (img == EGL_NO_IMAGE_KHR) return 0;

    GLuint tex = 0;
    glGenTextures(1, &tex);
    if (tex == 0) {
        destroy_image(dpy, img);
        return 0;
    }
    glBindTexture(GL_TEXTURE_EXTERNAL_OES, tex);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER,
                    GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER,
                    GL_LINEAR);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S,
                    GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T,
                    GL_CLAMP_TO_EDGE);
    while (glGetError() != GL_NO_ERROR) { /* clear stale errors */ }
    target_texture(GL_TEXTURE_EXTERNAL_OES, img);
    if (glGetError() != GL_NO_ERROR) {
        glDeleteTextures(1, &tex);
        destroy_image(dpy, img);
        return 0;
    }

    *texture = tex;
    *image = img;
    return 1;
}

extern "C" void ucodec_egl_destroy(EGLDisplay dpy, GLuint texture,
                                   EGLImageKHR image) {
    if (texture != 0) glDeleteTextures(1, &texture);
    if (image != EGL_NO_IMAGE_KHR) {
        if (auto destroy_image = reinterpret_cast<DestroyImageFn>(
                eglGetProcAddress("eglDestroyImageKHR")))
            destroy_image(dpy, image);
    }
}
