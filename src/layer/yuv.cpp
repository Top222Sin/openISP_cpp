#include "layer.h"
#include "parallel.h"
#include <cmath>
#include <stdexcept>

namespace isp::layer {
namespace {
double patch_distance(const int32_t* a, const int32_t* b, int stride) {
    double terms[9];
    for (int y=0; y<3; ++y) {
        for (int x=0; x<3; ++x) {
            const int d=a[x]-b[x];
            // A uint16 subtraction and square of uint8 operands yields d*d modulo 65536.
            terms[3*y+x]=(d*d)*(1.0/9);
        }
        a+=stride;
        b+=stride;
    }
    // NumPy's reduction on nine contiguous doubles.
    return ((terms[0]+terms[1])+(terms[2]+terms[3]))+
           ((terms[4]+terms[5])+(terms[6]+terms[7]))+terms[8];
}
}

void nlm(const Config& c, Workspace& ws) {
    constexpr int radius=4, patch=1, steps=2*(radius-patch);
    const Mat pad=pad_reflect(ws[CSC],radius,radius);
    const int stride=pad.w;
    auto& out=ws[NLM];
    out.create(c.w,c.h);
    const double sigma2=double(c.nlm_h)*c.nlm_h;
    isp::run_rows(ws, c.h, [&](int y0, int y1) {
    for (int y=y0; y<y1; ++y) for (int x=0; x<c.w; ++x) {
        const int center_y=y+radius, center_x=x+radius;
        const auto* center=&pad.at(center_y-patch,center_x-patch);
        double sum=0, weighted=0, max_weight=0;
        for (int j=0; j<steps; ++j) for (int i=0; i<steps; ++i) {
            // Keep the original search range and its padded-coordinate exclusion.
            if (j==center_y && i==center_x) continue;
            const auto* neighbor=&pad.at(y+j,x+i);
            const double distance=patch_distance(neighbor,center,stride);
            const double weight=std::exp(-distance/sigma2);
            max_weight=std::max(weight,max_weight);
            sum+=weight;
            weighted+=weight*neighbor[stride+1];
        }
        weighted+=max_weight*pad.at(center_y,center_x);
        sum+=max_weight;
        out.at(y,x)=saturate(static_cast<int>(weighted/sum),c.nlm_clip);
    }
    });
}

void bnf(const Config& c, Workspace& ws) {
    const Mat pad=pad_reflect(ws[NLM],2,2);
    auto& out=ws[BNF];
    out.create(c.w,c.h);
    isp::run_rows(ws, c.h, [&](int y0, int y1) {
    for (int y=y0; y<y1; ++y) for (int x=0; x<c.w; ++x) {
        const int center=pad.at(y+2,x+2);
        double sum=0, weighted=0;
        for (int dy=0; dy<5; ++dy) for (int dx=0; dx<5; ++dx) {
            const int sample=pad.at(y+dy,x+dx), diff=std::abs(sample-center);
            int bucket=3;
            if (diff>=c.range_threshold[0]) bucket=0;
            else if (diff>=c.range_threshold[1]) bucket=1;
            else if (diff>=c.range_threshold[2]) bucket=2;
            const double weight=c.distance[dy*5+dx]*c.range[bucket];
            sum+=weight;
            weighted+=weight*sample;
        }
        out.at(y,x)=saturate(static_cast<int>(weighted/sum),c.bnf_clip);
    }
    });
}

void ee(const Config& c, Workspace& ws) {
    const Mat pad=pad_reflect(ws[BNF],1,2);
    auto& out=ws[EE];
    auto& edges=ws[EDGE];
    out.create(c.w,c.h);
    edges.create(c.w,c.h);
    // 同时写 out 与 edges，二者都按 (y,x) 索引，按行切分互不交叉。
    isp::run_rows(ws, c.h, [&](int y0, int y1) {
    for (int y=y0; y<y1; ++y) for (int x=0; x<c.w; ++x) {
        double sum=0;
        for (int dy=0; dy<3; ++dy) for (int dx=0; dx<5; ++dx)
            sum+=pad.at(y+dy,x+dx)*c.edge[dy*5+dx];
        const int e=wrap_s16(static_cast<int64_t>(sum/8)%65536);
        edges.at(y,x)=e;
        const int low=c.edge_threshold[0], high=c.edge_threshold[1];
        int gain=0;
        if (e < -high) gain=c.edge_gain[1];
        else if (e < -low && e > -high) gain=0;
        else if (e < low && e > -high) gain=c.edge_gain[0];
        else if (e > low && e < high) gain=0;
        else if (e > high) gain=c.edge_gain[1];
        const double boost=std::clamp(wrap_s16(int64_t(gain)*e)/256.0,
                                      double(c.edge_clip[0]),double(c.edge_clip[1]));
        out.at(y,x)=saturate(wrap_s16(static_cast<int>(pad.at(y+1,x+2)+boost)),255);
    }
    });
}

void fcs(const Config& c, Workspace& ws) {
    auto& out=ws[FCS];
    out.create(c.w,c.h,2);
    isp::run_rows(ws, c.h, [&](int y0, int y1) {
    for (int y=y0; y<y1; ++y) for (int x=0; x<c.w; ++x) {
        const int edge=ws[EDGE].at(y,x), magnitude=wrap_s16(std::abs(edge));
        for (int channel=0; channel<2; ++channel) {
            const int uv=ws[CSC].at(y,x,channel+1);
            int product=0;
            if (magnitude<=c.fcs_edge[0]) {
                // NumPy 2 Python int times a uint8 array stays in uint8 for this gain.
                product=static_cast<uint8_t>(c.fcs_gain*uv);
            } else if (magnitude<c.fcs_edge[1]) {
                const int gain=wrap_s16(int64_t(c.fcs_intercept)-int64_t(c.fcs_slope)*edge);
                product=wrap_s16(gain*uv);
            }
            out.at(y,x,channel)=saturate(static_cast<int>(128+product/256.0),255);
        }
    }
    });
}

void hsc(const Config& c, Workspace& ws) {
    auto& out=ws[HSC];
    const auto& in=ws[FCS];
    out.create(c.w,c.h,2);
    // model/hsc.py writes both rotated channels before replacing them
    // with saturation of the original FCS samples.
    std::array<int,360> sine{}, cosine{};
    for (int degree=0; degree<360; ++degree) {
        const double angle=degree*std::acos(-1.0)/180;
        sine[degree]=static_cast<int>(std::nearbyint(std::sin(angle)*256));
        cosine[degree]=static_cast<int>(std::nearbyint(std::cos(angle)*256));
    }
    for (std::size_t i=0; i<in.data.size(); i+=2) {
        const int u=in.data[i]-128, v=in.data[i+1]-128;
        out.data[i]=wrap_s16(u*cosine[c.hue]+v*sine[c.hue]+128);
        out.data[i+1]=wrap_s16(v*cosine[c.hue]-u*sine[c.hue]+128);
    }
    isp::run_elements(ws, in.data.size(), 1, [&](std::size_t i0, std::size_t i1) {
    for (std::size_t i=i0; i<i1; ++i) {
        const int scaled=wrap_s16(c.saturation*(in.data[i]-128));
        out.data[i]=saturate(static_cast<int>(128+scaled/256.0),c.hsc_clip);
    }
    });
}
void bcc(const Config& c, Workspace& ws) {
    const Mat& src=ws[EE];
    ws.luma.resize(src.data.size());
    isp::run_elements(ws, src.data.size(), 1, [&](std::size_t i0, std::size_t i1) {
    for (std::size_t i=i0; i<i1; ++i) {
        const int v=src.data[i];
        const double result=wrap_s16(v+c.brightness)+(v-127)*c.contrast;
        ws.luma[i]=std::clamp(result,0.0,double(c.bcc_clip));
    }
    });
}
}
