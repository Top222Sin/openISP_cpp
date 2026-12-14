#include "layer.h"
#include "parallel.h"
#include <cmath>

namespace isp::layer {
namespace {
struct Padded {
    explicit Padded(const Mat& src, int pad, bool repeat_edge = false)
        : values(pad_reflect(src,pad,pad,repeat_edge)), radius(pad) {}
    int at(int y, int x) const { return values.at(y+radius,x+radius); }
    Mat values;
    int radius;
};
double fade(double value, const std::array<double,8>& factors) {
    constexpr std::array<int,7> thresholds{30,50,70,100,150,200,250};
    return factors[std::lower_bound(thresholds.begin(),thresholds.end(),value)-thresholds.begin()];
}
}

static int dpc_pixel(const Config& c, const int32_t* top, const int32_t* mid,
                     const int32_t* bottom) {
    int value=mid[0];
    const std::array<int,4> a{top[0],mid[-2],top[-2],top[2]};
    const std::array<int,4> b{bottom[0],mid[2],bottom[2],bottom[-2]};
    bool bad=true;
    for (int i=0; i<4; ++i)
        bad=bad && std::abs(a[i]-value)>c.dpc_threshold && std::abs(b[i]-value)>c.dpc_threshold;
    if (bad) {
        if (c.dpc_mean) value=(a[0]+b[0]+a[1]+b[1])/4;
        else {
            int best=0;
            for (int i=1; i<4; ++i)
                if (std::abs(2*value-a[i]-b[i]) < std::abs(2*value-a[best]-b[best])) best=i;
            value=(a[best]+b[best]+1)/2;
        }
    }
    return saturate(value,c.dpc_clip);
}

void dpc(const Config& c, Workspace& ws) {
    auto& out=ws[DPC];
    out.create(c.w,c.h);
#ifdef ISP_STAGE3_BAYER_WINDOW
    constexpr int tw=128, th=32;
    const auto& raw=ws[RAW];
    run_rows(ws,(c.h+th-1)/th,[&](int first,int last) {
        for (int band=first; band<last; ++band) {
            const int y0=band*th, y1=std::min(c.h,y0+th);
            for (int x0=0; x0<c.w; x0+=tw) {
                const int width=std::min(tw,c.w-x0);
                int32_t rows[5][tw+4];
                auto load=[&](int y) {
                    const int sy=reflect(y,c.h);
                    auto* row=rows[(y+2)%5];
                    for (int i=0; i<width+4; ++i)
                        row[i]=raw.at(sy,reflect(x0+i-2,c.w));
                };
                // Slots hold raw rows y-2 .. y+2. Only one new row per step.
                for (int y=y0-2; y<y0+2; ++y) load(y);
                for (int y=y0; y<y1; ++y) {
                    load(y+2);
                    for (int i=0; i<width; ++i)
                        out.at(y,x0+i)=dpc_pixel(c,rows[y%5]+i+2,
                            rows[(y+2)%5]+i+2,rows[(y+4)%5]+i+2);
                }
            }
        }
    });
#else
    const Padded p(ws[RAW],2);
    run_rows(ws,c.h,[&](int y0,int y1) {
        for (int y=y0; y<y1; ++y) for (int x=0; x<c.w; ++x) {
            out.at(y,x)=dpc_pixel(c,&p.values.at(y,x+2),&p.values.at(y+2,x+2),
                                  &p.values.at(y+4,x+2));
        }
    });
#endif
}

void blc(const Config& c, Workspace& ws) {
    auto& out=ws[BLC];
    out.create(c.w,c.h);
    // 行步长为 2：以「行对」为并行单位，切点自然落在偶数行，
    // 不会把一个 2x2 Bayer 单元拆到两个线程。
    isp::run_rows(ws, c.h/2, [&](int r0, int r1) {
    for (int y=r0*2; y<r1*2; y+=2) for (int x=0; x<c.w; x+=2) {
        std::array<int,4> values{};
        for (int k=0; k<4; ++k) {
            const Color color=c.bayer[k];
            values[color]=static_cast<uint16_t>(ws[DPC].at(y+k/2,x+k%2)+c.black[color]);
        }
        const auto gr=values[GR]+static_cast<uint16_t>(uint32_t(c.alpha)*values[R])/256.0;
        const auto gb=values[GB]+static_cast<uint16_t>(uint32_t(c.beta)*values[B])/256.0;
        values[GR]=static_cast<int>(gr);
        values[GB]=static_cast<int>(gb);
        for (int k=0; k<4; ++k) out.at(y+k/2,x+k%2)=saturate(wrap_s16(values[c.bayer[k]]),c.blc_clip);
    }
    });
}

#if defined(ISP_STAGE6_HALIDE) || defined(ISP_STAGE7_AUTOSCHEDULE)
void aaf_halide(const Config&, Workspace&);
#endif
void aaf(const Config& c, Workspace& ws) {
#if defined(ISP_STAGE6_HALIDE) || defined(ISP_STAGE7_AUTOSCHEDULE)
    aaf_halide(c,ws);
#else
    const Padded p(ws[BLC],2,true);
    auto& out=ws[AAF];
    out.create(c.w,c.h);
    isp::run_rows(ws, c.h, [&](int y0, int y1) {
    for (int y=y0; y<y1; ++y) for (int x=0; x<c.w; ++x) {
        int sum=7*p.at(y,x);
        for (int dy=-2; dy<=2; dy+=2)
            for (int dx=-2; dx<=2; dx+=2) sum+=p.at(y+dy,x+dx);
        out.at(y,x)=sum/16;
    }
    });
#endif
}

void awb(const Config& c, Workspace& ws) {
    auto& out=ws[AWB];
    out.create(c.w,c.h);
    isp::run_rows(ws, c.h, [&](int y0, int y1) {
    for (int y=y0; y<y1; ++y) for (int x=0; x<c.w; ++x) {
        const double gain=c.awb[c.bayer[(y%2)*2+x%2]];
        int scaled=static_cast<int>(ws[AAF].at(y,x)*gain);
        out.at(y,x)=saturate(wrap_s16(scaled),c.awb_clip);
    }
    });
}

void cnf(const Config& c, Workspace& ws) {
    const Padded p(ws[AWB],4);
    auto& out=ws[CNF];
    out.create(c.w,c.h);
    isp::run_rows(ws, c.h, [&](int y0, int y1) {
    for (int y=y0; y<y1; ++y) for (int x=0; x<c.w; ++x) {
        const Color color=c.bayer[(y%2)*2+x%2];
        double value=p.at(y,x);
        if (color==R || color==B) {
            int green=0, even=0, odd=0;
            // The Python reference classifies samples by padded-coordinate parity.
            for (int dy=-4; dy<4; ++dy) for (int dx=-4; dx<4; ++dx) {
                int v=p.at(y+dy,x+dx);
                bool row_odd=(y+dy+4)%2 != 0, col_odd=(x+dx+4)%2 != 0;
                if (row_odd!=col_odd) green+=v;
                else if (row_odd) odd+=v;
                else even+=v;
            }
            const double g=green/40.0, c1=even/25.0, c2=odd/16.0;
            const double anchor=std::max(g,c2), gain=c.awb[color];
            if (value>anchor && c1>anchor) {
                const double damp=gain<=1 ? 1 : gain<=1.2 ? 0.5 : 0.3;
                const double corrected=anchor+damp*(value-anchor);
                const double meter=(color==R ? 0.299*c1 : 0.299*c2)+0.587*g+
                                   (color==R ? 0.114*c2 : 0.114*c1);
                const double f1=fade(meter,{1,0.9,0.8,0.7,0.6,0.3,0.1,0});
                const double f2=fade(c1,{1,0.9,0.8,0.6,0.5,0.3,0,0});
                const double f=f1*f2;
                value=(1-f)*value+f*corrected;
            }
        }
        out.at(y,x)=saturate(static_cast<int>(value),1023);
    }
    });
}

void cfa(const Config& c, Workspace& ws) {
    const Padded p(ws[CNF],2);
    auto& out=ws[CFA];
    out.create(c.w,c.h,3);
    isp::run_rows(ws, c.h, [&](int y0, int y1) {
    for (int y=y0; y<y1; ++y) for (int x=0; x<c.w; ++x) {
        const int center=p.at(y,x);
        const int vertical2=p.at(y-2,x)+p.at(y+2,x), horizontal2=p.at(y,x-2)+p.at(y,x+2);
        const int vertical=p.at(y-1,x)+p.at(y+1,x), horizontal=p.at(y,x-1)+p.at(y,x+1);
        const int diagonal=p.at(y-1,x-1)+p.at(y-1,x+1)+p.at(y+1,x-1)+p.at(y+1,x+1);
        const Color color=c.bayer[(y%2)*2+x%2];
        int r,g,b;
        if (color==R || color==B) {
            g=(4*center-vertical2-horizontal2+2*(vertical+horizontal))/8;
            const int other=(12*center-3*(vertical2+horizontal2)+4*diagonal)/16;
            r=color==R ? center : other;
            b=color==B ? center : other;
        } else {
            g=center;
            const int hor=(10*center-2*(horizontal2+diagonal)+vertical2+8*horizontal)/16;
            const int ver=(10*center-2*(vertical2+diagonal)+horizontal2+8*vertical)/16;
            r=color==GR ? hor : ver;
            b=color==GR ? ver : hor;
        }
        out.at(y,x,0)=saturate(r,c.cfa_clip);
        out.at(y,x,1)=saturate(g,c.cfa_clip);
        out.at(y,x,2)=saturate(b,c.cfa_clip);
    }
    });
}
}
