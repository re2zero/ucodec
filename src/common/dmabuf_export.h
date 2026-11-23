// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* VA surface -> dma-buf export used by the direct decoders. Kept
 * separate from the VA engines so the flattening rules and the fd
 * lifetime contract live in one place. */
#ifndef UCODEC_SRC_COMMON_DMABUF_EXPORT_H
#define UCODEC_SRC_COMMON_DMABUF_EXPORT_H

#include "ucodec/ucodec.h"

#include <va/va.h>

#include <memory>
#include <string>

namespace ucodec {

/* The exported fds must outlive the consumer's callback: the hold
 * keeps them open until the decoder's callback scope ends. */
struct DmabufHold {
    virtual ~DmabufHold() = default;
};
using DmabufHoldPtr = std::unique_ptr<DmabufHold>;

/* Flatten vaExportSurfaceHandle's layers into the public NV12/P010/
 * YUV420 descriptor. The hold owns the exported fds. */
bool export_dmabuf_surface(VADisplay dpy, VASurfaceID surface, int width,
                           int height, ucodec_dmabuf_frame* out,
                           DmabufHoldPtr* hold, std::string* err);

} // namespace ucodec

#endif /* UCODEC_SRC_COMMON_DMABUF_EXPORT_H */
