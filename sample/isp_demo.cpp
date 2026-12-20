#include "openisp.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

const char* scalar_name(IspScalar s) {
    switch (s) {
        case ISP_I32: return "i32";
        case ISP_F64: return "f64";
        case ISP_U8:  return "u8";
    }
    return "unknown";
}

void trace_callback(void* /*user*/, const char* stage, IspScalar scalar,
                    const void* /*data*/, int width, int height, int channels) {
    std::printf("  [stage] %-6s %dx%dx%d (%s)\n",
                stage, width, height, channels, scalar_name(scalar));
}

bool read_raw16_le(const std::string& path, size_t pixels, std::vector<uint16_t>& out) {
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs) return false;
    std::vector<uint8_t> bytes(pixels * 2);
    if (!ifs.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size())))
        return false;
    out.resize(pixels);
    for (size_t i = 0; i < pixels; ++i) {
        out[i] = static_cast<uint16_t>(bytes[2 * i]) |
                 (static_cast<uint16_t>(bytes[2 * i + 1]) << 8);
    }
    return true;
}

uint8_t clamp_u8(double v) {
    return static_cast<uint8_t>(std::clamp(v, 0.0, 255.0));
}

// Write a viewable RGB PPM image converted from interleaved YUV444 (BT.601).
bool write_ppm_from_yuv444(const std::string& path, const std::vector<uint8_t>& yuv,
                           int width, int height) {
    std::ofstream ofs(path, std::ios::binary);
    if (!ofs) return false;
    ofs << "P6\n" << width << " " << height << "\n255\n";
    const size_t pixels = static_cast<size_t>(width) * static_cast<size_t>(height);
    std::vector<uint8_t> rgb(pixels * 3);
    for (size_t i = 0; i < pixels; ++i) {
        const double y = static_cast<double>(yuv[3 * i]);
        const double cb = static_cast<double>(yuv[3 * i + 1]) - 128.0;
        const double cr = static_cast<double>(yuv[3 * i + 2]) - 128.0;
        rgb[3 * i]     = clamp_u8(y + 1.402 * cr);
        rgb[3 * i + 1] = clamp_u8(y - 0.344136 * cb - 0.714136 * cr);
        rgb[3 * i + 2] = clamp_u8(y + 1.772 * cb);
    }
    ofs.write(reinterpret_cast<const char*>(rgb.data()), static_cast<std::streamsize>(rgb.size()));
    return static_cast<bool>(ofs);
}

void print_usage(const char* prog) {
    std::cout
        << "Usage: " << prog << " [options]\n"
        << "  --config <path>   CSV config path (default: sample/data/config.csv)\n"
        << "  --raw <path>      RAW16 input path (default: sample/data/test.RAW)\n"
        << "  --width <int>     Image width (default: 1920)\n"
        << "  --height <int>    Image height (default: 1080)\n"
        << "  --output <path>   YUV444 output path (default: tmp/sample_out.yuv)\n"
        << "  --ppm <path>      Optional RGB PPM preview path (default: tmp/sample_out.ppm)\n"
        << "  --trace           Print per-stage dimensions via IspTrace callback\n";
}

}  // namespace

int main(int argc, char** argv) {
    std::string config_path = "sample/data/config.csv";
    std::string raw_path = "sample/data/test.RAW";
    std::string yuv_path = "tmp/sample_out.yuv";
    std::string ppm_path = "tmp/sample_out.ppm";
    int width = 1920;
    int height = 1080;
    bool enable_trace = false;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            return 0;
        } else if (arg == "--config" && i + 1 < argc) {
            config_path = argv[++i];
        } else if (arg == "--raw" && i + 1 < argc) {
            raw_path = argv[++i];
        } else if (arg == "--width" && i + 1 < argc) {
            width = std::stoi(argv[++i]);
        } else if (arg == "--height" && i + 1 < argc) {
            height = std::stoi(argv[++i]);
        } else if (arg == "--output" && i + 1 < argc) {
            yuv_path = argv[++i];
        } else if (arg == "--ppm" && i + 1 < argc) {
            ppm_path = argv[++i];
        } else if (arg == "--trace") {
            enable_trace = true;
        } else {
            std::cerr << "Unknown argument: " << arg << "\n";
            print_usage(argv[0]);
            return 2;
        }
    }

    if (width <= 0 || height <= 0 || (width % 2) != 0 || (height % 2) != 0) {
        std::cerr << "Invalid dimensions: width and height must be positive even integers.\n";
        return 1;
    }

    const size_t pixels = static_cast<size_t>(width) * static_cast<size_t>(height);
    std::vector<uint16_t> raw;
    if (!read_raw16_le(raw_path, pixels, raw)) {
        std::cerr << "Failed to read RAW file: " << raw_path << "\n";
        return 1;
    }

    IspHandle* isp = nullptr;
    char error[256] = {};
    if (isp_init(&isp, config_path.c_str(), width, height, error, sizeof(error)) != ISP_OK) {
        std::cerr << "isp_init failed: " << error << "\n";
        return 1;
    }

    std::vector<uint8_t> yuv(pixels * 3);
    const auto t0 = std::chrono::steady_clock::now();
    const IspStatus status = isp_process(
        isp, raw.data(), raw.size(), yuv.data(), yuv.size(),
        enable_trace ? trace_callback : nullptr, nullptr, error, sizeof(error));
    const auto t1 = std::chrono::steady_clock::now();
    isp_release(isp);

    if (status != ISP_OK) {
        std::cerr << "isp_process failed: " << error << "\n";
        return 1;
    }

    const double elapsed_ms =
        std::chrono::duration<double, std::milli>(t1 - t0).count();

    std::filesystem::path yuv_p(yuv_path);
    if (yuv_p.has_parent_path()) std::filesystem::create_directories(yuv_p.parent_path());
    {
        std::ofstream ofs(yuv_path, std::ios::binary);
        if (!ofs) {
            std::cerr << "Failed to open output YUV: " << yuv_path << "\n";
            return 1;
        }
        ofs.write(reinterpret_cast<const char*>(yuv.data()),
                  static_cast<std::streamsize>(yuv.size()));
    }

    if (!ppm_path.empty()) {
        std::filesystem::path ppm_p(ppm_path);
        if (ppm_p.has_parent_path()) std::filesystem::create_directories(ppm_p.parent_path());
        if (!write_ppm_from_yuv444(ppm_path, yuv, width, height)) {
            std::cerr << "Failed to write PPM preview: " << ppm_path << "\n";
            return 1;
        }
    }

    std::printf("Done: %dx%d processed in %.2f ms\n", width, height, elapsed_ms);
    std::printf("YUV444: %s (%zu bytes)\n", yuv_path.c_str(), yuv.size());
    if (!ppm_path.empty()) {
        std::printf("PPM:    %s\n", ppm_path.c_str());
    }
    return 0;
}
