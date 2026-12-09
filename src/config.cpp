#include "config.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <map>
#include <stdexcept>

namespace isp {
namespace {
std::string trim(const std::string& s) {
    const auto first = s.find_first_not_of(" \t\r");
    return first == std::string::npos ? "" : s.substr(first, s.find_last_not_of(" \t\r") - first + 1);
}
double number(const std::string& key, const std::string& value) {
    std::size_t used = 0;
    double x = std::stod(value, &used);
    if (used != value.size() || !std::isfinite(x) || std::abs(x) > 1000000)
        throw std::runtime_error("invalid number for " + key);
    return x;
}
template<class T, std::size_t N>
void matrix(std::map<std::string, T*>& fields, const char* prefix, std::array<T,N>& dst, int cols) {
    for (int i = 0; i < int(N); ++i)
        fields[std::string(prefix) + std::to_string(i/cols) + std::to_string(i%cols)] = &dst[i];
}
}

Config load_config(const char* path, int w, int h) {
    Config c;
    std::ifstream file(path);
    if (!file) throw std::runtime_error("cannot read configuration CSV");
    std::map<std::string,int*> integers{
        {"raw_w",&c.w},{"raw_h",&c.h},{"dpc_thres",&c.dpc_threshold},{"dpc_clip",&c.dpc_clip},
        {"bl_r",&c.black[R]},{"bl_gr",&c.black[GR]},{"bl_gb",&c.black[GB]},{"bl_b",&c.black[B]},
        {"bl_alpha",&c.alpha},{"bl_beta",&c.beta},{"blc_clip",&c.blc_clip},
        {"awb_clip",&c.awb_clip},{"cfa_clip",&c.cfa_clip},{"bnf_clip",&c.bnf_clip},
        {"ee_gain_min",&c.edge_gain[0]},{"ee_gain_max",&c.edge_gain[1]},
        {"ee_thres_min",&c.edge_threshold[0]},{"ee_thres_max",&c.edge_threshold[1]},
        {"ee_emclip_min",&c.edge_clip[0]},{"ee_emclip_max",&c.edge_clip[1]},
        {"fcs_edge_min",&c.fcs_edge[0]},{"fcs_gain",&c.fcs_gain},
        {"fcs_intercept",&c.fcs_intercept},{"fcs_slope",&c.fcs_slope},
        {"nlm_h",&c.nlm_h},{"nlm_clip",&c.nlm_clip},{"hue",&c.hue},{"saturation",&c.saturation},
        {"hsc_clip",&c.hsc_clip},{"brightness",&c.brightness},{"bcc_clip",&c.bcc_clip}
    };
    for (int i = 0; i < 4; ++i) integers["bnf_rw_" + std::to_string(i)] = &c.range[i];
    for (int i = 0; i < 3; ++i) integers["bnf_rthres_" + std::to_string(i)] = &c.range_threshold[i];
    std::map<std::string,double*> decimals{
        {"awb_rgain",&c.awb[R]}, {"awb_grgain",&c.awb[GR]},
        {"awb_gbgain",&c.awb[GB]}, {"awb_bgain",&c.awb[B]}, {"contrast",&c.contrast}
    };
    matrix(decimals,"ccm_",c.ccm,4);
    matrix(decimals,"csc_",c.csc,4);
    matrix(decimals,"bnf_dw_",c.distance,5);
    // The upstream CSV parser fills rows 0..2 and leaves rows 3..4 at zero.
    for (int y=3; y<5; ++y)
        for (int x=0; x<5; ++x) decimals.erase("bnf_dw_" + std::to_string(y) + std::to_string(x));
    matrix(decimals,"edge_filter_",c.edge,5);
    std::string line;
    while (std::getline(file,line)) {
        if (line.rfind("\xef\xbb\xbf",0)==0) line.erase(0,3);
        auto split = line.find(',');
        if (split == std::string::npos) {
            if (trim(line).empty()) continue;
            throw std::runtime_error("expected key,value,description in CSV");
        }
        std::string key = trim(line.substr(0,split));
        auto next = line.find(',',split+1);
        std::string value = trim(line.substr(split+1,next == std::string::npos ? next : next-split-1));
        if (key == "bayer_pattern") {
            const std::map<std::string,std::array<Color,4>> patterns{
                {"rggb",{R,GR,GB,B}},{"bggr",{B,GB,GR,R}},
                {"gbrg",{GB,B,R,GR}},{"grbg",{GR,R,B,GB}}
            };
            auto entry = patterns.find(value);
            if (entry == patterns.end()) throw std::runtime_error("unknown Bayer pattern");
            c.bayer = entry->second;
        } else if (key == "dpc_mode") {
            if (value != "mean" && value != "gradient") throw std::runtime_error("unknown DPC mode");
            c.dpc_mean = value == "mean";
        } else if (key == "cfa_mode") {
            if (value != "malvar") throw std::runtime_error("CFA supports malvar only");
        } else if (const auto field = integers.find(key); field != integers.end()) {
            double v = number(key,value);
            if (std::trunc(v) != v) throw std::runtime_error("expected integer for " + key);
            *field->second = static_cast<int>(v);
            if (key == "fcs_edge_min") c.fcs_edge[1] = c.fcs_edge[0];
            if (key.rfind("bl_",0) == 0) c.blc_clip = c.beta; // upstream row-by-row logic
        } else if (const auto field = decimals.find(key); field != decimals.end()) {
            const double v = number(key,value);
            bool csc = key.rfind("csc_",0) == 0;
            if (!csc && std::trunc(v) != v) throw std::runtime_error("expected integer for " + key);
            *field->second = csc ? 1024*v : v;
        }
    }
    if (w != 0) c.w = w;
    if (h != 0) c.h = h;
    if (c.w < 2 || c.h < 2 || c.w % 2 || c.h % 2 ||
        static_cast<uint64_t>(c.w) * c.h > 16777216)
        throw std::runtime_error("expected even dimensions >= 2 and at most 16777216 pixels");
    auto valid_clip = [](int v, int max) { return v >= 0 && v <= max; };
    if (!valid_clip(c.dpc_clip,65535) || !valid_clip(c.blc_clip,32767) ||
        !valid_clip(c.awb_clip,32767) || !valid_clip(c.cfa_clip,32767) ||
        !valid_clip(c.bnf_clip,65535) || !valid_clip(c.nlm_clip,65535) ||
        !valid_clip(c.hsc_clip,32767) || !valid_clip(c.bcc_clip,255) ||
        c.edge_clip[0] > c.edge_clip[1] || c.nlm_h <= 0 || c.hue < 0 || c.hue >= 360)
        throw std::runtime_error("invalid clip, NLM sigma or hue");
    // Upstream NumPy 2 accepts these offsets for its uint16 Bayer arithmetic.
    for (int v : c.black)
        if (v < 0 || v > 65535) throw std::runtime_error("black offsets must fit uint16");
    auto signed16 = [](int v) { return v >= -32768 && v <= 32767; };
    if (c.alpha < 0 || c.alpha > 65535 || c.beta < 0 || c.beta > 65535 ||
        c.fcs_gain < 0 || c.fcs_gain > 255 ||
        !signed16(c.brightness) || !signed16(c.saturation) ||
        !signed16(c.edge_gain[0]) || !signed16(c.edge_gain[1]) ||
        !signed16(c.fcs_intercept) || !signed16(c.fcs_slope))
        throw std::runtime_error("parameters outside reference integer dtype range");
    for (double v : c.awb)
        if (v < 0 || v > 32767) throw std::runtime_error("invalid AWB gain");
    for (int v : c.range)
        if (v < 0 || v > 65535) throw std::runtime_error("invalid BNF range weight");
    for (double v : c.distance)
        if (v < 0) throw std::runtime_error("invalid BNF distance weight");
    if (c.range[3] <= 0 || c.distance[12] <= 0 || c.range_threshold[0] <= 0 ||
        c.range_threshold[1] <= 0 || c.range_threshold[2] <= 0)
        throw std::runtime_error("BNF center must have positive weight");
    c.contrast /= 32;
    for (int i = 0; i < 256; ++i)
        c.gamma[i] = static_cast<int>(std::lround(std::pow(i/1024.0,0.5)*1024))/4;
    return c;
}
}
