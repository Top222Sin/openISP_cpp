#include "openisp.h"
#include "layer.h"
#include "parallel.h"
#include <cstdio>
#include <exception>
#include <memory>

struct IspHandle {
    isp::Config config;
    isp::Workspace workspace;
};

namespace {
constexpr isp::Layer pipeline[] = {
    {"dpc",isp::DPC,isp::layer::dpc},{"blc",isp::BLC,isp::layer::blc},
    {"aaf",isp::AAF,isp::layer::aaf},{"awb",isp::AWB,isp::layer::awb},
    {"cnf",isp::CNF,isp::layer::cnf},{"cfa",isp::CFA,isp::layer::cfa},
    {"ccm",isp::CCM,isp::layer::ccm},{"gc",isp::GC,isp::layer::gc},
    {"csc",isp::CSC,isp::layer::csc},{"nlm",isp::NLM,isp::layer::nlm},
    {"bnf",isp::BNF,isp::layer::bnf},{"ee",isp::EE,isp::layer::ee},
    {"fcs",isp::FCS,isp::layer::fcs},{"hsc",isp::HSC,isp::layer::hsc},
    {"bcc",isp::BCC,isp::layer::bcc}
};
IspStatus report(IspStatus status, const char* message, char* error, size_t n) noexcept {
    if (error && n) std::snprintf(error,n,"%s",message);
    return status;
}
}

IspStatus isp_init(IspHandle** out, const char* path, int w, int h, char* error, size_t n) {
    if (!out) return report(ISP_INVALID_ARGUMENT,"missing output handle",error,n);
    *out = nullptr;
    if (!path) return report(ISP_INVALID_ARGUMENT,"missing CSV path",error,n);
    try {
        auto ptr = std::make_unique<IspHandle>();
        ptr->config = isp::load_config(path,w,h);
        *out = ptr.release();
        return report(ISP_OK,"",error,n);
    } catch (const std::bad_alloc&) {
        return report(ISP_OUT_OF_MEMORY,"allocation failed",error,n);
    } catch (const std::exception& e) {
        return report(ISP_CONFIG_ERROR,e.what(),error,n);
    }
}

IspStatus isp_process(IspHandle* handle, const uint16_t* raw, size_t raw_count,
                      uint8_t* yuv, size_t yuv_count, IspTrace trace, void* user,
                      char* error, size_t n) {
    if (!handle || !raw || !yuv)
        return report(ISP_INVALID_ARGUMENT,"missing handle or image buffer",error,n);
    const auto& cfg = handle->config;
    const std::size_t pixels = std::size_t(cfg.w)*cfg.h;
    if (raw_count != pixels || yuv_count < 3*pixels)
        return report(ISP_INVALID_ARGUMENT,"incorrect image buffer size",error,n);
    try {
        auto& ws = handle->workspace;
        ws[isp::RAW].create(cfg.w,cfg.h);
        std::copy_n(raw,pixels,ws[isp::RAW].data.begin());
        for (const auto& layer : pipeline) {
            layer.forward(cfg,ws);
            if (!trace) continue;
            if (layer.output == isp::BCC)
                trace(user,layer.name,ISP_F64,ws.luma.data(),cfg.w,cfg.h,1);
            else {
                const auto& mat = ws[layer.output];
                trace(user,layer.name,ISP_I32,mat.data.data(),mat.w,mat.h,mat.channels);
            }
            if (layer.output == isp::EE)
                trace(user,"edge",ISP_I32,ws[isp::EDGE].data.data(),cfg.w,cfg.h,1);
        }
        const auto& chroma = ws[isp::HSC].data;
        // YUV 打包是逐像素读 luma/HSC、写 yuv，三路都按像素索引，可按行切分。
        isp::run_rows(cfg.h, [&](int y0, int y1) {
        for (int y = y0; y < y1; ++y) {
            const std::size_t base = std::size_t(y) * std::size_t(cfg.w);
            for (int x = 0; x < cfg.w; ++x) {
                const std::size_t i = base + std::size_t(x);
                yuv[3*i] = static_cast<uint8_t>(ws.luma[i]);
                yuv[3*i+1] = static_cast<uint8_t>(chroma[2*i]);
                yuv[3*i+2] = static_cast<uint8_t>(chroma[2*i+1]);
            }
        }
        });
        if (trace) trace(user,"out",ISP_U8,yuv,cfg.w,cfg.h,3);
        return report(ISP_OK,"",error,n);
    } catch (const std::bad_alloc&) {
        return report(ISP_OUT_OF_MEMORY,"allocation failed",error,n);
    } catch (const std::exception& e) {
        return report(ISP_PROCESS_ERROR,e.what(),error,n);
    } catch (...) {
        return report(ISP_PROCESS_ERROR,"unknown processing error",error,n);
    }
}

void isp_release(IspHandle* handle) { delete handle; }
