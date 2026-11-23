// SPDX-License-Identifier: MIT OR Apache-2.0
// SPDX-FileCopyrightText: 2026 ucodec project contributors
/* Pixel-format mapping regression: the native FFmpeg h264 decoder emits
 * the full-range YUVJ* aliases for streams flagged full-range (the MP4
 * yuvj420p form used by screen recordings). Those aliases are layout-
 * identical to the planar formats and must map onto them instead of
 * NONE - otherwise a player receives frames with no declared format and
 * drops them (black picture). */
#include "common/ffmpeg_util.h"

#include <gtest/gtest.h>

extern "C" {
#include <libavutil/pixfmt.h>
}

using namespace ucodec;

TEST(FormatMap, FullRangePlanarAliases) {
    EXPECT_EQ(UCODEC_FMT_YUV420P, ucodec_fmt_from_avpixfmt(AV_PIX_FMT_YUVJ420P));
    EXPECT_EQ(UCODEC_FMT_YUV422P, ucodec_fmt_from_avpixfmt(AV_PIX_FMT_YUVJ422P));
}

TEST(FormatMap, BasePlanarLayoutsStayMapped) {
    EXPECT_EQ(UCODEC_FMT_YUV420P, ucodec_fmt_from_avpixfmt(AV_PIX_FMT_YUV420P));
    EXPECT_EQ(UCODEC_FMT_YUV422P, ucodec_fmt_from_avpixfmt(AV_PIX_FMT_YUV422P));
    EXPECT_EQ(AV_PIX_FMT_YUV420P, avpixfmt_from_ucodec_fmt(UCODEC_FMT_YUV420P));
}
