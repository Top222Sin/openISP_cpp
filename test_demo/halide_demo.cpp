#include "Halide.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <utility>

using namespace Halide;

namespace {

constexpr int width = 127;
constexpr int height = 93;
constexpr int strip_height = 8;
constexpr int simd_width = 8;
constexpr float tolerance = 1e-5f;

enum class Filter { Sum, IntegerMean };

// Same stencil in all six lessons. Only the 2012 example rounds after each pass.
struct BoxBlur {
    Var x{"x"}, y{"y"};
    Func horizontal, output;

    BoxBlur(const Func &edge, const char *horizontal_name, const char *output_name,
            Filter filter = Filter::Sum)
        : horizontal(horizontal_name), output(output_name) {
        auto finish = [filter](Expr sum) {
            return filter == Filter::IntegerMean ? cast<uint16_t>(sum / 3) : sum;
        };
        horizontal(x, y) = finish(edge(x - 1, y) + edge(x, y) + edge(x + 1, y));
        output(x, y) = finish(horizontal(x, y - 1) + horizontal(x, y) + horizontal(x, y + 1));
    }
};

Buffer<float> reference_blur(const Buffer<float> &src) {
    Buffer<float> expected(width, height);
    expected.for_each_element([&](int x, int y) {
        float sum = 0;
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -1; dx <= 1; ++dx) {
                sum += src(std::clamp(x + dx, 0, width - 1),
                           std::clamp(y + dy, 0, height - 1));
            }
        }
        expected(x, y) = sum;
    });
    return expected;
}

template<typename T>
void check_output(const std::string &name, Pipeline pipeline, const ImageParam &input,
                  const Target &target, const Buffer<T> &expected, JITUserContext *context = nullptr) {
    pipeline.compile_to_lowered_stmt(name + ".stmt", {input}, Text, target);
    Buffer<T> actual = pipeline.realize(context, {expected.width(), expected.height()}, target);
    float max_error = 0;
    actual.for_each_element([&](int x, int y) {
        const float error = std::abs(actual(x, y) - expected(x, y));
        if (!(error <= tolerance)) {
            throw std::runtime_error(name + ": mismatch at " + std::to_string(x) + "," + std::to_string(y));
        }
        max_error = std::max(max_error, error);
    });
    std::cout << name << ": checked " << expected.width() * expected.height() << " values, max_abs_error="
              << max_error << '\n';
}

// A tile owns a private horizontal buffer. Split x before vectorizing xi.
void schedule_tile(BoxBlur &blur, int tile_width, int tile_height, bool simd, bool parallel) {
    Var xo("xo"), yo("yo"), xi("xi"), yi("yi");
    blur.output.tile(blur.x, blur.y, xo, yo, xi, yi, tile_width, tile_height,
                     TailStrategy::GuardWithIf);
    blur.horizontal.compute_at(blur.output, xo);
    if (simd) {
        blur.output.vectorize(xi, simd_width, TailStrategy::GuardWithIf);
        blur.horizontal.vectorize(blur.x, simd_width, TailStrategy::GuardWithIf);
    }
    if (parallel) {
        blur.output.parallel(yo);
    }
}

// 00: full 256x32 tiles plus a one-column and a one-row tail.
void run_blur2012(const Target &target) {
    constexpr int w = 513, h = 97;
    Buffer<uint16_t> source(w, h), expected(w, h);
    source.for_each_element([&](int x, int y) {
        // Three 10-bit samples fit in a uint16_t sum in both passes.
        source(x, y) = (5 * x + 13 * y + x * y) % 1024;
    });
    int different = 0;
    expected.for_each_element([&](int x, int y) {
        int sum = 0, sum_of_means = 0;
        for (int dy = -1; dy <= 1; ++dy) {
            int row = 0;
            for (int dx = -1; dx <= 1; ++dx) {
                row += source(std::clamp(x + dx, 0, w - 1), std::clamp(y + dy, 0, h - 1));
            }
            sum += row;
            sum_of_means += row / 3;
        }
        expected(x, y) = sum_of_means / 3;
        different += expected(x, y) != sum / 9;
    });
    std::cout << "blur2012: two_pass_vs_div9=" << different << " differing pixels\n";
    ImageParam input(UInt(16), 2, "input");
    input.set(source);
    for (const std::string mode : {"root", "inline", "tile", "tile_simd", "tile_parallel"}) {
        BoxBlur blur(BoundaryConditions::repeat_edge(input), "blurx", "out", Filter::IntegerMean);
        if (mode == "root") {
            blur.horizontal.compute_root();
        } else if (mode == "inline") {
            blur.horizontal.compute_inline();
        } else {
            schedule_tile(blur, 256, 32, mode != "tile", mode == "tile_parallel");
        }
        check_output("blur2012_" + mode, Pipeline(blur.output), input, target, expected);
    }
}

// 01: count logical stores to the traced producer, including halo rows.
struct StoreCount : JITUserContext {
    const std::string producer;
    std::atomic<int> points{0};

    explicit StoreCount(const Func &func) : producer(func.name()) {
        handlers.custom_trace = [](JITUserContext *ctx, const halide_trace_event_t *event) -> int32_t {
            auto &count = *static_cast<StoreCount *>(ctx);
            if (event->event == halide_trace_store && count.producer == event->func) {
                count.points.fetch_add(event->lanes, std::memory_order_relaxed);
            }
            return 0;
        };
    }
};

void run_schedule2013(const ImageParam &input, const Target &target,
                      const Buffer<float> &expected) {
    for (const std::string mode : {"root", "inline", "window", "tile", "strip_window"}) {
        BoxBlur blur(BoundaryConditions::repeat_edge(input), "blurx", "out");
        int band = height;
        if (mode == "root") {
            blur.horizontal.compute_root();
        } else if (mode == "inline") {
            blur.horizontal.compute_inline();
        } else if (mode == "window") {
            blur.horizontal.store_root().compute_at(blur.output, blur.y);
        } else if (mode == "tile") {
            band = 32;
            schedule_tile(blur, 32, band, false, true);
        } else {
            band = strip_height;
            Var yo("yo"), yi("yi");
            blur.output.split(blur.y, yo, yi, band, TailStrategy::GuardWithIf).parallel(yo);
            blur.horizontal.store_at(blur.output, yo).compute_at(blur.output, yi);
        }
        const std::string name = "schedule2013_" + mode;
        if (mode == "inline") {
            check_output(name, Pipeline(blur.output), input, target, expected);
            std::cout << name << ": no blurx buffer, " << 3 * width * height
                      << " source-level blurx references\n";
            continue;
        }
        blur.horizontal.trace_stores();
        StoreCount count(blur.horizontal);
        check_output(name, Pipeline(blur.output), input, target, expected, &count);
        const int bands = (height + band - 1) / band;
        const int predicted = width * (height + 2 * bands);
        std::cout << name << ": blurx_stores=" << count.points.load()
                  << ", predicted=" << predicted << '\n';
    }
}

void schedule_output(BoxBlur &blur, const Var &yo, const Var &yi) {
    blur.output.split(blur.y, yo, yi, strip_height, TailStrategy::GuardWithIf)
        .parallel(yo)
        .vectorize(blur.x, simd_width, TailStrategy::GuardWithIf);
}

void run_lowering(const ImageParam &input, const Target &target,
                  const Buffer<float> &expected) {
    for (const std::string mode : {"root", "strip", "window"}) {
        BoxBlur blur(BoundaryConditions::repeat_edge(input), "blurx", "out");
        Var yo("yo"), yi("yi");
        schedule_output(blur, yo, yi);
        blur.horizontal.vectorize(blur.x, simd_width, TailStrategy::GuardWithIf);
        if (mode == "root") {
            blur.horizontal.compute_root();
        } else if (mode == "strip") {
            blur.horizontal.store_at(blur.output, yo).compute_at(blur.output, yo);
        } else {
            blur.horizontal.store_at(blur.output, yo).compute_at(blur.output, yi);
        }
        check_output("lowering_" + mode, Pipeline(blur.output), input, target, expected);
    }
}

void run_autoscheduler(const std::string &mode, const std::string &plugin, ImageParam &input,
                       const Target &target, const Buffer<float> &expected) {
    load_plugin(plugin);
    BoxBlur blur(BoundaryConditions::repeat_edge(input), "blurx", "out");
    input.dim(0).set_estimate(0, width);
    input.dim(1).set_estimate(0, height);
    blur.output.set_estimates({{0, width}, {0, height}});
    Pipeline pipeline(blur.output);
    const auto params = mode == "mullapudi2016"
        ? AutoschedulerParams("Mullapudi2016", {{"parallelism", "8"},
              {"last_level_cache_size", "262144"}, {"balance", "10"}})
        : AutoschedulerParams("Adams2019", {{"parallelism", "8"}, {"beam_size", "32"}});
    const auto result = pipeline.apply_autoscheduler(target, params);
    if (result.schedule_source.empty()) {
        throw std::runtime_error(mode + ": autoscheduler returned an empty schedule");
    }
    std::ofstream schedule(mode + ".schedule.txt");
    schedule << result.schedule_source;
    schedule.close();
    if (!schedule) {
        throw std::runtime_error(mode + ": could not write the schedule");
    }
    check_output(mode, pipeline, input, target, expected);
    std::cout << mode << ": generated " << mode << ".schedule.txt\n";
}

Buffer<float> reference_gradient(const Buffer<float> &forward) {
    Buffer<float> gradient(width, height);
    gradient.fill(0);
    forward.for_each_element([&](int x, int y) {
        // d(0.5 * out^2)/d(out) = out. Scatter one contribution per read.
        for (int dy = -1; dy <= 1; ++dy) {
            for (int dx = -1; dx <= 1; ++dx) {
                gradient(std::clamp(x + dx, 0, width - 1),
                         std::clamp(y + dy, 0, height - 1)) += forward(x, y);
            }
        }
    });
    return gradient;
}

double reference_loss(const Buffer<float> &input) {
    const auto forward = reference_blur(input);
    double loss = 0;
    forward.for_each_element([&](int x, int y) {
        const double value = forward(x, y);
        loss += 0.5 * value * value;
    });
    return loss;
}

void check_finite_difference(Buffer<float> &src, const Buffer<float> &gradient) {
    constexpr float epsilon = 1.0f / 256;
    const std::array<std::pair<int, int>, 2> positions{{{0, 0}, {width / 2, height / 2}}};
    for (const auto &[x, y] : positions) {
        const float original = src(x, y);
        src(x, y) = original + epsilon;
        const auto plus = reference_loss(src);
        src(x, y) = original - epsilon;
        const auto minus = reference_loss(src);
        src(x, y) = original;
        const auto diff = (plus - minus) / (2 * epsilon);
        const auto error = std::abs(diff - gradient(x, y));
        if (!(error <= tolerance)) {
            throw std::runtime_error("finite difference mismatch at " + std::to_string(x) + "," + std::to_string(y));
        }
        std::cout << "finite_difference(" << x << ',' << y << "): abs_error=" << error << '\n';
    }
}

void run_gradient(const ImageParam &input, const Target &target, const Buffer<float> &expected) {
    BoxBlur blur(BoundaryConditions::repeat_edge(input), "blurx", "out");
    Func loss("loss");
    RDom pixel(0, width, 0, height, "pixel");
    Expr value = blur.output(pixel.x, pixel.y);
    loss() = 0.0f;
    loss() += 0.5f * value * value;
    Func generated = propagate_adjoints(loss)(input.name());
    if (!generated.defined()) {
        throw std::runtime_error("Halide did not produce a derivative for the input image");
    }
    check_output("gradient_ad", Pipeline(generated), input, target, expected);

    // With a symmetric radius-one kernel and repeat-edge boundaries, the
    // blur's transpose is the same blur. Gather dL/d(out) = out at each input.
    for (const std::string mode : {"inline", "root", "tile"}) {
        BoxBlur forward(BoundaryConditions::repeat_edge(input), "blurx", "out");
        Func clamped_adjoint = BoundaryConditions::repeat_edge(forward.output, {{0, width}, {0, height}});
        BoxBlur backward(clamped_adjoint, "gradx", "grad");
        Var yo("yo"), yi("yi");
        schedule_output(backward, yo, yi);
        if (mode == "root") {
            forward.output.compute_root();
        } else if (mode == "tile") {
            forward.output.store_at(backward.output, yo).compute_at(backward.output, yo);
        } else {
            forward.output.compute_inline();
        }
        check_output("gradient_" + mode, Pipeline(backward.output), input, target, expected);
    }
}

}  // namespace

int main(int argc, char **argv) {
    const std::string mode = argc >= 2 ? argv[1] : "";
    const bool automatic = mode == "mullapudi2016" || mode == "adams2019";
    if ((automatic && argc != 3) ||
        (!automatic && (argc != 2 || (mode != "blur2012" && mode != "schedule2013" &&
                                      mode != "lowering" && mode != "gradient")))) {
        std::cerr << "usage: halide_demo blur2012|schedule2013|lowering|gradient\n"
                     "       halide_demo mullapudi2016|adams2019 PLUGIN\n";
        return 2;
    }

    try {
        const Target target = get_host_target();
        std::cout << mode << ": target=" << target.to_string() << '\n';
        if (mode == "blur2012") {
            run_blur2012(target);
            return 0;
        }
        Buffer<float> source(width, height);
        source.for_each_element([&](int x, int y) {
            source(x, y) = static_cast<float>((5 * x + 13 * y + x * y) % 64) / 64.0f;
        });
        ImageParam input(Float(32), 2, "input");
        input.set(source);
        const auto forward = reference_blur(source);
        if (mode == "schedule2013") {
            run_schedule2013(input, target, forward);
        } else if (mode == "lowering") {
            run_lowering(input, target, forward);
        } else if (automatic) {
            run_autoscheduler(mode, argv[2], input, target, forward);
        } else {
            const auto gradient = reference_gradient(forward);
            check_finite_difference(source, gradient);
            run_gradient(input, target, gradient);
        }
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
