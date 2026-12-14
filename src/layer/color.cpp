#include "layer.h"
#include "parallel.h"
#include <cmath>

namespace isp::layer {
namespace {
using Lut = std::array<int,1024>;

Lut gamma_lut() {
    Lut lut{};
    for (int i=0; i<1024; ++i)
        lut[i]=static_cast<int>(std::nearbyint(std::pow(i/1024.0,0.5)*1024));
    return lut;
}

void matrix_pixel(const int32_t* in, int32_t* out, const std::array<double,12>& coeff) {
    for (int channel=0; channel<3; ++channel) {
        const auto* m=coeff.data()+4*channel;
        const auto sum=static_cast<int64_t>(in[0]*m[0]+in[1]*m[1]+in[2]*m[2]+m[3]);
        // NumPy stores into uint32 before dividing and converting to uint8.
        out[channel]=static_cast<uint8_t>(static_cast<uint32_t>(sum)/1024);
    }
}

void matrix(Workspace& ws, const Mat& in, Mat& out, const std::array<double,12>& coeff) {
    out.create(in.w,in.h,3);
    run_elements(ws, in.data.size(), 3, [&](std::size_t begin, std::size_t end) {
        for (std::size_t i=begin; i<end; i+=3)
            matrix_pixel(&in.data[i], &out.data[i], coeff);
    });
}
}

void ccm(const Config& c, Workspace& ws) { matrix(ws,ws[CFA],ws[CCM],c.ccm); }
void csc(const Config& c, Workspace& ws) { matrix(ws,ws[CCM],ws[CSC],c.csc); }
void gc(const Config& c, Workspace& ws) {
    auto& out=ws[GC];
    out.create(c.w,c.h,3);
    const auto& in=ws[CCM].data;
    const auto lut=gamma_lut();
    run_elements(ws, in.size(), 1, [&](std::size_t begin, std::size_t end) {
        for (std::size_t i=begin; i<end; ++i) out.data[i]=lut[in[i]]/4;
    });
}

#ifdef ISP_STAGE2_COLOR_FUSION
void fused_color(const Config& c, Workspace& ws, bool trace) {
    const auto& input=ws[CFA].data;
    auto& out=ws[CSC];
    out.create(c.w,c.h,3);
    // GC is only observed by IspTrace. CSC consumes the rounded CCM directly.
    Lut lut{};
    if (trace) {
        lut=gamma_lut();
        ws[CCM].create(c.w,c.h,3);
        ws[GC].create(c.w,c.h,3);
    }
    run_elements(ws, input.size(), 3, [&](std::size_t begin, std::size_t end) {
        for (std::size_t i=begin; i<end; i+=3) {
            int32_t rgb[3];
            matrix_pixel(&input[i],rgb,c.ccm);
            if (trace) {
                for (int k=0; k<3; ++k) {
                    ws[CCM].data[i+k]=rgb[k];
                    ws[GC].data[i+k]=lut[rgb[k]]/4;
                }
            }
            matrix_pixel(rgb,&out.data[i],c.csc);
        }
    });
}
#endif
}
