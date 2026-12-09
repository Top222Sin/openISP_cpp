#pragma once
#include <algorithm>
#include <cstdint>
#include <vector>

namespace isp {
struct Mat {
    int w = 0, h = 0, channels = 0;
    std::vector<int32_t> data;
    void create(int width, int height, int c = 1) {
        w = width;
        h = height;
        channels = c;
        data.resize(std::size_t(w) * h * c);
    }
    int32_t& at(int y, int x, int c = 0) { return data[(std::size_t(y)*w+x)*channels+c]; }
    const int32_t& at(int y, int x, int c = 0) const { return data[(std::size_t(y)*w+x)*channels+c]; }
};

inline int reflect(int p, int size, bool repeat_edge = false) {
    // NumPy pad reflect excludes the edge; SciPy ndimage reflect repeats it.
    while (p < 0 || p >= size) {
        p = p < 0 ? -p - int(repeat_edge) : 2*size - p - 2 + int(repeat_edge);
    }
    return p;
}
inline Mat pad_reflect(const Mat& src, int py, int px, bool repeat_edge = false) {
    Mat pad;
    pad.create(src.w+2*px,src.h+2*py);
    std::vector<int> cols(pad.w);
    for (int x=0; x<pad.w; ++x) cols[x]=reflect(x-px,src.w,repeat_edge);
    for (int y=0; y<pad.h; ++y) {
        const int row=reflect(y-py,src.h,repeat_edge);
        for (int x=0; x<pad.w; ++x) pad.at(y,x)=src.at(row,cols[x]);
    }
    return pad;
}
inline int saturate(int v, int limit) { return std::clamp(v, 0, limit); }
inline int wrap_s16(int64_t v) {
    unsigned u = static_cast<uint16_t>(v);
    return u < 32768 ? int(u) : int(u) - 65536;
}
}
