// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* ucodec_status name table (P2-3). Pure data: no state, safe from any
 * thread, never allocates. */
#include "ucodec/ucodec.h"

extern "C" const char* ucodec_status_str(ucodec_status status) {
    switch (status) {
        case UCODEC_OK: return "ok";
        case UCODEC_ERR_INVALID_ARG: return "invalid-arg";
        case UCODEC_ERR_NO_DEVICE: return "no-device";
        case UCODEC_ERR_UNSUPPORTED: return "unsupported";
        case UCODEC_ERR_HW_FAILED: return "hw-failed";
        case UCODEC_ERR_SW_FAILED: return "sw-failed";
        case UCODEC_ERR_DMABUF: return "dmabuf-failed";
        case UCODEC_ERR_INTERNAL: return "internal";
    }
    return "unknown";
}
