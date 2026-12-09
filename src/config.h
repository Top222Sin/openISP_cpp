#pragma once
#include <array>
#include <string>

namespace isp {
enum Color { R, GR, GB, B };
struct Config {
    int w = 720, h = 1280;
    int dpc_threshold = 30, dpc_clip = 1023;
    bool dpc_mean = false;
    std::array<Color,4> bayer{R, GR, GB, B};
    std::array<int,4> black{};
    int alpha = 0, beta = 0, blc_clip = 1023;
    std::array<double,4> awb{1.5, 1, 1, 1.1};
    int awb_clip = 1023, cfa_clip = 1023;
    std::array<double,12> ccm{}, csc{};
    std::array<double,25> distance{};
    std::array<int,4> range{1,1,1,1};
    std::array<int,3> range_threshold{32,64,128};
    int bnf_clip = 255, nlm_h = 10, nlm_clip = 255;
    std::array<double,15> edge{};
    std::array<int,2> edge_gain{32,128}, edge_threshold{32,64}, edge_clip{-64,64};
    std::array<int,2> fcs_edge{32,64};
    int fcs_gain = 32, fcs_intercept = 2, fcs_slope = 3;
    int hue = 128, saturation = 256, hsc_clip = 255, brightness = 10, bcc_clip = 255;
    double contrast = 10.0/32;
    std::array<int,256> gamma{};
};
Config load_config(const char* path, int w, int h);
}
