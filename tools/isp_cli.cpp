#include "openisp.h"
#include <algorithm>
#include <charconv>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>
#ifdef ISP_STAGE1_BASELINE
#include <sys/resource.h>
#endif

namespace {
int integer(const std::string& text, int minimum, int maximum) {
    int value=0;
    auto result=std::from_chars(text.data(),text.data()+text.size(),value);
    if (result.ec!=std::errc{} || result.ptr!=text.data()+text.size() || value<minimum || value>maximum)
        throw std::runtime_error("invalid integer argument: "+text);
    return value;
}
void write_binary(const std::filesystem::path& path, const void* data, std::size_t bytes) {
    std::ofstream output(path,std::ios::binary);
    output.write(static_cast<const char*>(data),bytes);
    output.close();
    if (!output) throw std::runtime_error("cannot write "+path.string());
}
void dump(void* user, const char* name, IspScalar dtype, const void* data, int w, int h, int channels) {
    const auto& dir=*static_cast<const std::filesystem::path*>(user);
    const char* suffix=dtype==ISP_F64 ? ".f64" : dtype==ISP_I32 ? ".i32" : ".u8";
    const std::size_t element=dtype==ISP_F64 ? 8 : dtype==ISP_I32 ? 4 : 1;
    write_binary(dir/(std::string(name)+suffix),data,std::size_t(w)*h*channels*element);
}
std::vector<uint16_t> load_raw(const std::string& path, std::size_t pixels) {
    std::ifstream file(path,std::ios::binary);
    std::vector<uint8_t> bytes(2*pixels);
    if (!file.read(reinterpret_cast<char*>(bytes.data()),bytes.size()) ||
        file.peek()!=std::char_traits<char>::eof())
        throw std::runtime_error("RAW must contain exactly width*height unpacked little-endian uint16 samples");
    std::vector<uint16_t> raw(pixels);
    for (std::size_t i=0; i<pixels; ++i) raw[i]=bytes[2*i] | (uint16_t(bytes[2*i+1])<<8);
    return raw;
}
void usage() {
    std::cout<<"isp_cli process|benchmark --config CSV --raw RAW --width W --height H\n"
               "  process [--output YUV] [--dump-dir DIR]\n"
               "  benchmark [--warmup N] [--iterations N]\n";
}
}

int main(int argc,char** argv) {
    try {
        if (argc==2 && std::string(argv[1])=="--help") { usage(); return 0; }
        if (argc<2 || argc%2!=0) throw std::runtime_error("specify a mode followed by flag/value pairs");
        const std::string mode=argv[1];
        if (mode!="process" && mode!="benchmark") throw std::runtime_error("unknown mode");
        std::map<std::string,std::string> args;
        for (int i=2; i<argc; i+=2) {
            const std::string key=argv[i];
            const bool common=key=="--config" || key=="--raw" || key=="--width" || key=="--height";
            const bool optional=mode=="process" ? key=="--output" || key=="--dump-dir"
                                                : key=="--warmup" || key=="--iterations";
            if ((!common && !optional) || !args.emplace(key,argv[i+1]).second)
                throw std::runtime_error("unexpected or duplicate flag: "+key);
        }
        auto get=[&](const char* key,const char* fallback=nullptr) -> std::string {
            const auto it=args.find(key);
            if (it!=args.end()) return it->second;
            if (fallback) return fallback;
            throw std::runtime_error(std::string("missing flag: ")+key);
        };
        const int w=integer(get("--width"),2,16777216), h=integer(get("--height"),2,16777216);
        using Handle=std::unique_ptr<IspHandle,decltype(&isp_release)>;
        IspHandle* handle=nullptr;
        char error[256];
        if (isp_init(&handle,get("--config").c_str(),w,h,error,sizeof error)!=ISP_OK)
            throw std::runtime_error(error);
        Handle pipeline(handle,isp_release);
        const auto raw=load_raw(get("--raw"),std::size_t(w)*h);
        std::vector<uint8_t> yuv(raw.size()*3);
        auto frame=[&](IspTrace trace=nullptr,void* user=nullptr) {
            if (isp_process(pipeline.get(),raw.data(),raw.size(),yuv.data(),yuv.size(),
                            trace,user,error,sizeof error)!=ISP_OK) throw std::runtime_error(error);
        };
        if (mode=="process") {
            auto directory=std::filesystem::path(get("--dump-dir",""));
            if (!directory.empty()) {
                std::filesystem::create_directories(directory);
                frame(dump,&directory);
            } else frame();
            auto output=get("--output","");
            if (!output.empty()) write_binary(output,yuv.data(),yuv.size());
            return 0;
        }
        const int warmup=integer(get("--warmup","2"),0,100000);
        const int iterations=integer(get("--iterations","5"),1,100000);
        for (int i=0; i<warmup; ++i) frame();
        std::vector<double> ms;
        ms.reserve(iterations);
        const auto steady_start=std::chrono::steady_clock::now();
        for (int i=0; i<iterations; ++i) {
            const auto start=std::chrono::steady_clock::now();
            frame();
            ms.push_back(std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count());
        }
        const double steady_elapsed=std::chrono::duration<double>(
            std::chrono::steady_clock::now()-steady_start).count();
        auto sorted=ms;
        std::sort(sorted.begin(),sorted.end());
        const double median=(sorted[(iterations-1)/2]+sorted[iterations/2])/2;
        const double p90=sorted[(9*iterations-1)/10];
#ifdef ISP_STAGE1_BASELINE
        // One fresh process per measurement. RSS includes the entire process.
        struct rusage usage{};
        if (getrusage(RUSAGE_SELF,&usage)!=0) throw std::runtime_error("getrusage failed");
        uint64_t fingerprint=14695981039346656037ULL;
        for (const auto value:yuv) fingerprint=(fingerprint^value)*1099511628211ULL;
#endif
        std::cout<<std::setprecision(10)<<"{\"width\":"<<w<<",\"height\":"<<h
#ifdef ISP_STAGE1_BASELINE
                 <<",\"peak_rss_kib\":"<<usage.ru_maxrss
                 <<",\"yuv_fnv1a64\":\""<<std::hex<<fingerprint<<std::dec<<"\""
#endif
                 <<",\"warmup\":"<<warmup<<",\"iterations\":"<<iterations
                 <<",\"min_ms\":"<<sorted.front()<<",\"median_ms\":"<<median
                 <<",\"p90_ms\":"<<p90<<",\"max_ms\":"<<sorted.back()
                 <<",\"fps_at_median\":"<<1000/median
                 <<",\"megapixels_per_second\":"<<double(w)*h/(1000*median)
                 <<",\"steady_elapsed_s\":"<<steady_elapsed
                 <<",\"latencies_ms\":[";
        for (std::size_t i=0; i<ms.size(); ++i) {
            if (i!=0) std::cout<<',';
            std::cout<<ms[i];
        }
        std::cout<<"]}\n";
    } catch (const std::exception& e) {
        std::cerr<<"isp_cli: "<<e.what()<<'\n';
        return 1;
    }
}
