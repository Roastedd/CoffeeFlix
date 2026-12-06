// Rows consumed by the Wii U YUV shaders: sample offsets, then the Y/U/V
// contributions to RGB. Values are for normalized 8-bit texture samples.
#pragma once

#include <array>

namespace player {

using YuvMatrix = std::array<float, 16>;

constexpr YuvMatrix yuv_matrix(bool full_range, bool bt709) {
    if (full_range && bt709) return {
        0.0f, -128.0f / 255.0f, -128.0f / 255.0f, 0.0f,
        1.0f, 1.0f, 1.0f, 0.0f,
        0.0f, -0.187324273f, 1.8556f, 0.0f,
        1.5748f, -0.468124273f, 0.0f, 0.0f,
    };
    if (full_range) return {
        0.0f, -128.0f / 255.0f, -128.0f / 255.0f, 0.0f,
        1.0f, 1.0f, 1.0f, 0.0f,
        0.0f, -0.344136286f, 1.772f, 0.0f,
        1.402f, -0.714136286f, 0.0f, 0.0f,
    };
    if (bt709) return {
        -16.0f / 255.0f, -128.0f / 255.0f, -128.0f / 255.0f, 0.0f,
        255.0f / 219.0f, 255.0f / 219.0f, 255.0f / 219.0f, 0.0f,
        0.0f, -0.213248614f, 2.112401786f, 0.0f,
        1.792741071f, -0.532909329f, 0.0f, 0.0f,
    };
    return {
        -16.0f / 255.0f, -128.0f / 255.0f, -128.0f / 255.0f, 0.0f,
        255.0f / 219.0f, 255.0f / 219.0f, 255.0f / 219.0f, 0.0f,
        0.0f, -0.39176229f, 2.017232143f, 0.0f,
        1.596026786f, -0.812967647f, 0.0f, 0.0f,
    };
}

}  // namespace player
