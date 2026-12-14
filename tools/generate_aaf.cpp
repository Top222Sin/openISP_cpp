#include "Halide.h"
#include <fstream>
#include <iostream>

using namespace Halide;

int main(int argc, char** argv) {
    if (argc!=4 && argc!=5) return 2;
    try {
        const std::string prefix=argv[1], schedule=argv[3];
        const Target target(argv[2]);
        ImageParam input(Int(32),2,"blc");
        // scipy.ndimage.correlate(mode="reflect") includes the edge pixel.
        Func edge=BoundaryConditions::mirror_image(input);
        Var x("x"), y("y");
        Func aaf("aaf");
        Expr sum=7*edge(x,y);
        for (int dy=-2; dy<=2; dy+=2)
            for (int dx=-2; dx<=2; dx+=2) sum+=edge(x+dx,y+dy);
        aaf(x,y)=sum/16;
        input.dim(0).set_estimate(0,1920);
        input.dim(1).set_estimate(0,1080);
        aaf.set_estimates({{0,1920},{0,1080}});
        std::ofstream log(prefix+".schedule.txt");
        log.exceptions(std::ios::failbit|std::ios::badbit);
        if (schedule=="manual") {
            Var xo,yo,xi,yi;
            aaf.tile(x,y,xo,yo,xi,yi,128,32,TailStrategy::GuardWithIf)
               .vectorize(xi,8).parallel(yo);
            log << "aaf.tile(x,y,xo,yo,xi,yi,128,32,TailStrategy::GuardWithIf)"
                   ".vectorize(xi,8).parallel(yo);\n";
        } else {
            if (argc!=5) return 2;
            load_plugin(argv[4]);
            Pipeline pipeline(aaf);
            AutoschedulerParams params(schedule,{{"parallelism","4"}});
            const auto result=pipeline.apply_autoscheduler(target,params);
            if (result.schedule_source.empty()) throw std::runtime_error("Empty AAF schedule");
            log << result.schedule_source;
        }
        log.close();
        aaf.compile_to_lowered_stmt(prefix+".stmt",{input},Text,target);
        aaf.compile_to_file(prefix,{input},"isp_aaf",target);
    } catch (const std::exception& ex) {
        std::cerr << ex.what() << '\n';
        return 1;
    }
}
