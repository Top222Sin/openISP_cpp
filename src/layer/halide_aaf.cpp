#include "layer.h"
#include "isp_aaf.h"
#include <stdexcept>

namespace isp::layer {
namespace {
struct View {
    halide_dimension_t dims[2];
    halide_buffer_t buffer{};
    explicit View(Mat& image)
        : dims{{0,image.w,1,0},{0,image.h,image.w,0}} {
        buffer.host=reinterpret_cast<uint8_t*>(image.data.data());
        buffer.type=halide_type_t(halide_type_int,32);
        buffer.dimensions=2;
        buffer.dim=dims;
    }
};
}

void aaf_halide(const Config& c, Workspace& ws) {
    ws[AAF].create(c.w,c.h);
    View input(ws[BLC]);
#ifdef ISP_STAGE7_AUTOSCHEDULE
    // ShiftInwards may require an output wider or taller than a small test
    // image. Query the generated code rather than hard-coding a tile size.
    View query(ws[AAF]);
    query.buffer.host=nullptr;
    if (isp_aaf(&input.buffer,&query.buffer)!=0)
        throw std::runtime_error("Halide AAF bounds query failed");
    const int width=query.dims[0].extent, height=query.dims[1].extent;
    if (width>c.w || height>c.h) {
        // The input retains its real dimensions and mirror boundary. Compute
        // extra output points to the right/bottom, then keep the original ROI.
        Mat padded;
        padded.create(width,height);
        View tmp(padded);
        if (isp_aaf(&input.buffer,&tmp.buffer)!=0)
            throw std::runtime_error("Halide AAF padded output failed");
        for (int y=0; y<c.h; ++y)
            std::copy_n(&padded.at(y,0),c.w,&ws[AAF].at(y,0));
        return;
    }
#endif
    View output(ws[AAF]);
    if (isp_aaf(&input.buffer,&output.buffer)!=0)
        throw std::runtime_error("Halide AAF failed");
}
}
