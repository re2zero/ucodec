// SPDX-License-Identifier: LGPL-3.0-or-later
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Public format-helper contract: plane counts for every exposed
 * UCODEC_FMT_* value. The old AVPixelFormat mapping retired with the
 * libavcodec wrappers; the public enum is now the only format
 * vocabulary the library speaks. */
#include "ucodec/ucodec.h"

#include <gtest/gtest.h>

TEST(FormatMap, PlaneCountsAreStable) {
    EXPECT_EQ(3, ucodec_format_plane_count(UCODEC_FMT_YUV420P));
    EXPECT_EQ(2, ucodec_format_plane_count(UCODEC_FMT_NV12));
    EXPECT_EQ(3, ucodec_format_plane_count(UCODEC_FMT_YUV422P));
    EXPECT_EQ(2, ucodec_format_plane_count(UCODEC_FMT_NV16));
    EXPECT_EQ(1, ucodec_format_plane_count(UCODEC_FMT_BGRA));
    EXPECT_EQ(2, ucodec_format_plane_count(UCODEC_FMT_P010));
    EXPECT_EQ(3, ucodec_format_plane_count(UCODEC_FMT_YUV420P10));
}

TEST(FormatMap, UnknownFormatHasNoPlanes) {
    EXPECT_EQ(0, ucodec_format_plane_count(UCODEC_FMT_NONE));
    EXPECT_EQ(0, ucodec_format_plane_count(9999));
}
