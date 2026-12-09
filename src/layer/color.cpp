#include "layer.h"
#include "parallel.h"
#include <cmath>
namespace isp::layer {
namespace {
void matrix(const Mat& in, Mat& out, const std::array<double,12>& coeff) {
    out.create(in.w,in.h,3);
    // 3 通道一组，align=3 保证不会把像素从中间切开
    isp::run_elements(in.data.size(), 3, [&](std::size_t i0, std::size_t i1) {
    for (std::size_t i=i0; i<i1; i+=3) {
        const int r=in.data[i], g=in.data[i+1], b=in.data[i+2];
        for (int channel=0; channel<3; ++channel) {
            const auto* m=coeff.data()+4*channel;
            const auto sum=static_cast<int64_t>(r*m[0]+g*m[1]+b*m[2]+m[3]);
            // NumPy stores into uint32 before dividing and converting to uint8.
            out.data[i+channel]=static_cast<uint8_t>(static_cast<uint32_t>(sum)/1024);
        }
    }
    });
}
}
void ccm(const Config& c, Workspace& ws) { matrix(ws[CFA],ws[CCM],c.ccm); }
void csc(const Config& c, Workspace& ws) { matrix(ws[CCM],ws[CSC],c.csc); }
void gc(const Config& c, Workspace& ws) {
    auto& out=ws[GC];
    out.create(c.w,c.h,3);
    const auto& in=ws[CCM].data;
    isp::run_elements(in.size(), 1, [&](std::size_t i0, std::size_t i1) {
    for (std::size_t i=i0; i<i1; ++i) out.data[i]=c.gamma[in[i]];
    });
}
}
