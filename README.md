# openISP C++ 串行参考与七阶段优化实验

本项目是一个基于 C++17 实现的软件 ISP 与优化学习工程，移植自 [openISP 上游提交 231add9](https://github.com/cruxopen-labs/openISP/tree/231add9a9896d22885a8ad51f986f9a791a36a36) 的 `isp_pipeline.py` 和 `model/`，并与子目录中的 [Python 参考实现](openISP/README.md) 配套使用。[上游许可证](LICENSE.openISP)

默认构建逐层执行与 Python 参考等价的软件流水线。**七个开关默认全部关闭，NLM 始终执行。** 每帧重新创建工作区，每层生成整图，Gamma 表在执行 GC 时生成。不启用跨层融合、行缓冲、显式 SIMD、工作线程或 Halide。产物为 `libopenisp.a` 和 `isp_cli`，覆盖上游软件模型，范围不含 `hwmodel/`、固件、RTL 和 FPGA 工程。

要跟代码调试，先编译下文的 `Debug -O0` 版本。要比较速度，先跑 `python3 -B tests/compare.py 1 12 --iterations 5`，两组都用 Release，只改变颜色融合开关。

## 目录结构

| 目录 | 作用 |
| --- | --- |
| [include/](include/) | 对外 C ABI 头文件（`openisp.h`），定义句柄、状态码与逐层观察回调 `IspTrace` |
| [src/](src/) | 核心 C++17 ISP 静态库源码（配置解析、流水线调度、线程池以及 `bayer` / `color` / `yuv` / `halide_aaf` 四组算子） |
| [sample/](sample/) | 面向初学者的最小可运行示例（[sample/README.md](sample/README.md)），自带 1920×1080 原始 RAW 与配置，调用 `src/` 库输出 YUV444 和可预览 RGB（PPM） |
| [test_demo/](test_demo/) | Halide 统一教学实验（[test_demo/README.md](test_demo/README.md)），用双程模糊串联手写调度、循环降低、两代自动调度与反向自动微分六个实验 |
| [openISP/](openISP/) | 上游 Python 参考实现及测试数据集，供 C++ 各阶段做 0 误差逐层对齐 |
| [tools/](tools/) | 命令行工具与代码生成器：`isp_cli.cpp`（单帧处理/压测）与 `generate_aaf.cpp`（Halide AOT 生成器） |
| [tests/](tests/) | 自动化回归与报告脚本：`compare.py`（逐层 0 误差比对与多配置计时）、`report.py`（汇总对比表） |
| [cmake/](cmake/) | 构建辅助脚本：ARM64 Linux 交叉编译工具链与 Halide AOT 集成规则 |

## 流水线和接口

### 输入、输出与数据依赖

- 输入为连续、未打包的 Bayer RAW16，每像素一个 `uint16_t`。命令行按小端读取文件，宽高均为不小于 2 的偶数，总像素数不超过 16,777,216。
- CSV 可选 `rggb`、`bggr`、`gbrg`、`grbg` 四种排列，坏点校正（DPC）支持 `gradient` 和 `mean` 模式。
- 输出为交错的 8 位 YUV444，每个像素按 `Y、U、V` 排列，每帧 `宽 × 高 × 3` 字节。1920×1080 的输出应为 6,220,800 字节。

默认构建按[层表](src/pipeline.cpp) 顺序调用 15 个阶段。读代码时要区分调用顺序和数据依赖。下图沿着实际读取的缓冲区连线。

```text
RAW → DPC → BLC → AAF → AWB → CNF → CFA → CCM
                                          ├→ GC（Gamma，供逐层对照）
                                          └→ CSC

CSC 的 Y  → NLM → BNF → EE → BCC → Y
CSC 的 UV + EE 生成的边缘图 → FCS → HSC → U,V
最终打包使用 BCC 的亮度和 HSC 的色度。
```

[颜色处理代码](src/layer/color.cpp) 的串行实现中，`gc` 和 `csc` 都读取 `ws[CCM]`。虽然先调用 `gc`，`csc` 并不读取 Gamma 输出。类似地，[FCS](src/layer/yuv.cpp) 需要同时读取 CSC 的色度和 EE 的边缘图。做跨阶段融合或回收缓冲区前，要找出每个结果的最后一个消费者。

### 代码入口

| 位置 | 职责 |
| --- | --- |
| [include/openisp.h](include/openisp.h) | C ABI、状态码、句柄和逐层回调 |
| [src/config.cpp](src/config.cpp) | 读取 CSV、检查尺寸和参数 |
| [src/mat.h](src/mat.h) · [src/layer.h](src/layer.h) | 连续图像存储、反射边界、各阶段的工作缓冲 |
| [Bayer](src/layer/bayer.cpp) · [颜色](src/layer/color.cpp) · [YUV](src/layer/yuv.cpp) | 三组图像算法 |
| [src/parallel.h](src/parallel.h) · [线程池](src/thread_pool.cpp) | 串行遍历，阶段 5 开启后分派工作给常驻线程 |
| [src/pipeline.cpp](src/pipeline.cpp) | 初始化、逐阶段执行、回调、YUV 打包和资源释放 |
| [tools/isp_cli.cpp](tools/isp_cli.cpp) | `process` 处理单帧并可导出各层结果，`benchmark` 预热并统计延迟 |

### 在应用中调用

`isp_init` 读取配置并创建句柄，宽或高传 0 时沿用 CSV 对应值。`isp_process` 接收调用方提供的输入和输出，长度参数按元素数传入，两个缓冲区不能重叠。下面的单帧示例要求调用者显式传入实际宽高，并预先分配好缓冲区。

```cpp
#include "openisp.h"

IspStatus run_frame(const char* config, int w, int h, const uint16_t* raw,
                    uint8_t* yuv, char* error, size_t capacity)
{
    if (w <= 0 || h <= 0) return ISP_INVALID_ARGUMENT;
    IspHandle* isp = nullptr;
    IspStatus status = isp_init(&isp, config, w, h, error, capacity);
    if (status == ISP_OK) {
        const size_t pixels = size_t(w) * h;
        status = isp_process(isp, raw, pixels, yuv, pixels * 3,
                             nullptr, nullptr, error, capacity);
        isp_release(isp);
    }
    return status;
}
```

处理视频流时，把 `isp_init` 和 `isp_release` 移到帧循环外，连续调用 `isp_process`。每个句柄一次只能处理一帧，多帧并发请使用独立句柄。`IspTrace` 可以查看各阶段输出，指针仅在回调期间有效。需要保留结果时要在回调内复制数据。

### 与 Python 对齐时保留的行为

移植时保留了参考实现中的若干特殊处理。BNF 的距离权重只从 CSV 读取前 3 行，FCS 的两个阈值都取自 `fcs_edge_min`。原 CSV 中的 `r_gain`、`gr_gain`、`gb_gain` 与脚本识别的 `awb_*` 键名不同，因而沿用默认增益。窄整数转换、截断和回绕也会影响最终像素，不能随意更换顺序。

[Python 入口](openISP/isp_pipeline.py) 用 `NLM(yuvimg_csc[:,:,0], 1, 4, nlm_h, nlm_clip)` 处理亮度。对照 [nlm.py](openISP/model/nlm.py) 和 [yuv.cpp](src/layer/yuv.cpp) 时，先取反射扩展后的 3×3 中心块，再按原脚本的两层 `range(6)` 遍历候选块。距离是九个平方差分别乘 1/9 后的和，权重为 `exp(-距离 / h²)`。两端都保留 Python 对扩展坐标的排除条件，最后用最大权重追加一次中心值，再归一化、截断、裁剪，交给 BNF。直接改成对称的 7×7 搜索会改变结果。

HSC 也保留了 Python 先算色相旋转、再用原输入的饱和度结果覆盖两通道的行为。Python 参考另修复了 [CNF](openISP/model/cnf.py) 中 GRBG 对二维数组使用三维下标的问题。逐层比较以各阶段的数值为准，C++ 的整型工作缓冲统一为 `int32_t`，最终 YUV 逐字节比较。

## 七个独立的编译开关

在 [CMakeLists.txt](CMakeLists.txt) 用 `-D宏名=ON` 开启，`-D宏名=OFF` 关闭。开启时同名宏定义为 1，关闭时不定义。编号表示实验顺序，开启某一项不会自动开启前几项。

| 阶段 | CMake 选项与同名宏 | 改动与对照方法 |
| --- | --- | --- |
| 1 | `ISP_STAGE1_BASELINE` | 在原有耗时统计上增加最终 YUV 指纹、进程峰值 RSS。像素计算不变。 |
| 2 | `ISP_STAGE2_COLOR_FUSION` | 逐像素执行 CCM，按原规则量化后立即做 CSC。无回调时省去 CCM、GC 两张整图和无下游依赖的 GC 运算。开回调时保留两个结果和原回调顺序。 |
| 3 | `ISP_STAGE3_BAYER_WINDOW` | 对 Bayer 坏点校正 DPC 做 128×32 分块。每块只保留 5 行，每行最多 132 个值，向下滑动一行只读一行新数据。边缘沿整幅 RAW 反射，块间不做镜像。 |
| 4 | `ISP_STAGE4_NEON` | 仅 ARM64 的 YUV444 打包。每次处理 8 个像素，亮度截断、色度取低 8 位，尾列用标量。其他平台显式开启会在配置时报错。 |
| 5 | `ISP_STAGE5_THREAD_POOL` | 每个句柄创建一个常驻线程池，调用线程也参与工作。各层完成后再进入下一层，BLC 按行对分，颜色矩阵按完整 RGB 像素分。 |
| 6 | `ISP_STAGE6_HALIDE` | 用 [手写调度的 Halide AAF](tools/generate_aaf.cpp) 替换 C++ 抗混叠滤波，其他算子保持各自的选择。 |
| 7 | `ISP_STAGE7_AUTOSCHEDULE` | 同一份 AAF 定义交给 Adams2019 或 Mullapudi2016。可单开，和 6 同开时使用自动调度，每帧只执行一次 AAF。 |

阶段 2 的中间图各有 `1920 × 1080 × 3 × 4` 字节。关掉逐层导出后，理论上能少保存约 47.46 MiB。阶段 3 仍要输出整张 DPC 图，替换的是带边界的输入副本。阶段 4 只负责最后一次打包，判断它是否值得保留要看 ARM 真机的端到端测量。

## 编译与单帧核对

以下命令从本仓库根目录开始，在同一 Bash 会话执行。需要 CMake 3.16+、支持 C++17 的编译器。请用独立构建目录，避免旧缓存中的选项与当前参考配置冲突。

```bash
ref="$PWD/openISP"
mkdir -p "$PWD/tmp"
work=$(mktemp -d "$PWD/tmp/openisp-cpp-XXXXXX")
export TMPDIR="$work"
args=(--config "$ref/config/config.csv" --raw "$ref/raw/test.RAW"
      --width 1920 --height 1080)

cmake -S . -B "$work/ref" -DCMAKE_BUILD_TYPE=Debug -DCMAKE_CXX_FLAGS_DEBUG="-O0 -g"
cmake --build "$work/ref" --parallel 4
"$work/ref/isp_cli" process "${args[@]}" --output "$work/ref.yuv"
wc -c "$work/ref.yuv"
```

`--parallel 4` 控制编译任务数，程序仍是单线程。`process` 可追加 `--dump-dir "$work/stages"` 导出各层。调试时按 `dpc.i32`、`blc.i32` 一路找到首个差异，`bcc.f64` 保存亮度浮点值，`out.u8` 保存最终输出。

### 一次只改一个变量

```bash
export OMP_NUM_THREADS=4 HL_NUM_THREADS=4 ISP_TASKS_PER_THREAD=4
for fusion in OFF ON; do
  build="$work/fusion-$fusion"
  cmake -S . -B "$build" -DCMAKE_BUILD_TYPE=Release \
    -DISP_STAGE1_BASELINE=ON -DISP_STAGE2_COLOR_FUSION="$fusion"
  cmake --build "$build" --parallel 4
  "$build/isp_cli" process "${args[@]}" --output "$build/frame.yuv"
  cmp "$work/ref.yuv" "$build/frame.yuv"
  "$build/isp_cli" benchmark "${args[@]}" --warmup 1 --iterations 5 > "$build/stats.json"
done
python3 -B tests/report.py OFF="$work/fusion-OFF/stats.json" ON="$work/fusion-ON/stats.json"
```

`benchmark` 在计时前读 RAW、初始化句柄并预热，只计 `isp_process`，包含帧内工作区分配和释放。第一阶段在计时结束后对最后一帧计算 `yuv_fnv1a64`，通过 `getrusage` 读取 `peak_rss_kib`。峰值覆盖整个进程，包括预热、输入和输出，不能直接当成某层的内存占用。每组单独启动进程，避免继承前一组的峰值。

## 自动逐层回归

[compare.py](tests/compare.py) 直接调用 `openISP/` 下的 `isp_pipeline.py`，依赖 Python 3、NumPy、SciPy、Matplotlib 和参考目录里的 RAW、CSV。脚本用临时输入与配置运行 Python，不会覆盖原图。每次运行都会在仓库 `tmp/` 下创建独立目录（可通过环境变量 `OPENISP_TMPDIR` 覆盖），首行打印输出路径，包含编译日志、分层结果和可选的 `results.json`。

```bash
# 0 表示全部关闭。其他数字直接列出要开启的阶段，例如 13 只开 1 和 3。
python3 -B tests/compare.py 0 1 12 13 15
python3 -B tests/compare.py 1 12 13 15 --iterations 5

# 手写 C++、手写 Halide、自动调度，分别比较
python3 -B tests/compare.py 1 16 17 --iterations 5
python3 -B tests/compare.py 17 --scheduler Mullapudi2016 --iterations 5

# 组合实验，在相同线程数下只替换 AAF
python3 -B tests/compare.py 1235 12356 12357 --iterations 5
```

默认只跑精度，`--iterations 5` 追加一次预热和五次 1080p 计时。脚本为每组使用独立的 Release 构建。全关的 `0` 用于验证串行算法，需要禁止编译器优化时用前面的 `Debug -O0`。要比较指纹和峰值内存，每组都带上 `1`。

| 用例 | 宽 × 高 | DPC | 检查点 |
| --- | --- | --- | --- |
| RGGB | 130×34 | gradient | 跨越 128×32 的水平和垂直分块，NEON 剩余 2 个像素 |
| BGGR | 22×18 | mean | 固定种子的随机 10 位 RAW 和均值坏点校正 |
| GBRG | 2×2 | gradient | 反射宽度超过图像尺寸、自动调度的最小输出范围 |
| GRBG | 20×16 | gradient | 从真实 RAW 非零位置裁剪，检查 CNF 的 Bayer 分支 |

先开逐层回调，对照 15 层、EE 的 `edge` 和最终 `out`，共 17 项，数值容差为零。再关回调复跑一次，逐字节核对 YUV，覆盖阶段 2 跳过 GC 的路径。小图与 Python 对齐后，整帧测试检查 C++ 各版本是否产生相同输出。指纹适合快速筛查，定位误差仍要看分层结果。

### 线程数、任务粒度和 Halide 调度

- 阶段 5 从 `OMP_NUM_THREADS` 读取包含调用线程的总数。未设置时使用硬件并发度，脚本默认设为 4。`ISP_TASKS_PER_THREAD` 默认 4，最大 64。以 1080 行和 4 线程为例，目标为 16 份，每次领取 68 行，最后一次取余下的行。线程池在 `isp_init` 创建，随句柄释放。
- 阶段 6、7 需要构建机上的 Halide。运行脚本前设置环境变量 `HALIDE_BUILD_DIR`，或直接调用 CMake 时传 `-DHALIDE_BUILD_DIR=/path/to/halide/build`。该目录需包含 `include/Halide.h` 和 `src/libHalide.so`。阶段 7 还需对应调度插件，CMake 选项为 `-DISP_AUTOSCHEDULER=Adams2019` 或 `Mullapudi2016`。
- [生成器](tools/generate_aaf.cpp) 在构建机上运行。AAF 的 5×5 核中心权重为 8，周围八个同色点权重为 1，和除以 16。边界按 SciPy 的 `reflect` 重复端点。手写调度按 128×32 分块，内层横向向量宽度为 8，外层纵向并行。自动调度以 1920×1080 和并行度 4 为估计值。[运行接口](src/layer/halide_aaf.cpp) 会查询自动调度的输出范围，小图需要扩展时仅扩展临时输出，保留真实输入边界。
- [构建规则](cmake/halide_aaf.cmake) 生成目标平台的 AOT 对象并链接到静态库。可在构建目录的 `aaf-*/isp_aaf.schedule.txt` 查看调度，在 `isp_aaf.stmt` 查看实际循环、边界及并行划分。Halide 使用自己的 `HL_NUM_THREADS`，即使关闭阶段 5，Halide 的 AAF 也可能并行。比较单线程时把两种线程数都设为 1。

## ARM64 与跨平台对照

Linux 交叉验证需要 `aarch64-linux-gnu-g++`、`qemu-aarch64` 和 `/usr/aarch64-linux-gnu` 的运行库。下列命令只测正确性，QEMU 模拟耗时不能代表 ARM CPU 性能。

```bash
python3 -B tests/compare.py --target arm64 0 14 123456 123457
```

ARM64 Linux 真机可在仓库根目录直接用默认的 `native` 模式运行 `python3 -B tests/compare.py 1 14 15 16 17 --iterations 5`。也可在构建机上给 CMake 传 `-DCMAKE_TOOLCHAIN_FILE=cmake/aarch64-linux-gnu.cmake`，得到 ARM64 Linux 的 `isp_cli`。

Android ARM64 使用 NDK 交叉编译。将 `ANDROID_NDK_HOME` 指向 NDK 根目录，以下示例只开启统计与 NEON，比较时另建目录关掉 NEON。

```bash
cmake -S . -B "$work/android" -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-23 -DANDROID_STL=c++_static \
  -DISP_STAGE1_BASELINE=ON -DISP_STAGE4_NEON=ON
cmake --build "$work/android" --parallel 4
```

在目标设备上使用相同的 RAW 和 CSV，执行 `isp_cli benchmark --config config.csv --raw test.RAW --width 1920 --height 1080 --warmup 1 --iterations 5`，保存标准输出。将设备 JSON 和本机结果放在同一目录后执行下面的命令，文件名可替换。

```bash
python3 -B tests/report.py x86="$work/fusion-OFF/stats.json" arm64="$work/arm64.json"
```

[report.py](tests/report.py) 接受单份 CLI JSON 或脚本生成的 `results.json`。它检查尺寸、预热次数、测量次数和最终 YUV 指纹，再按首行中位耗时除以当前行中位耗时给出倍率。不同设备间的倍率同时包含硬件、系统和编译器差异。评价 NEON 时应在同一台设备上比较 `1` 和 `14`。

## 本轮验证记录

x86-64 Linux，Intel Core i7-10875H，GCC 16.0.1，Release，原始 `test.RAW` 和 `config.csv`，1920×1080，预热 1 帧、测量 5 帧。线程池和 Halide 各设 4 线程，关闭的阶段不创建相应线程。下表为一轮实测，四组最终 YUV 指纹均为 `ada7b54ba88beff8`。

| 开启阶段 | 中位耗时（ms） | P90（ms） | 进程峰值（MiB） |
| --- | ---: | ---: | ---: |
| 1 串行基线 | 1447.86 | 1472.22 | 243.02 |
| 12 颜色融合 | 1422.47 | 1425.83 | 195.56 |
| 15 线程池 | 499.15 | 501.67 | 243.10 |
| 12357 颜色融合、DPC 行缓冲、线程池、自动调度 AAF | 470.68 | 478.83 | 195.76 |

单开颜色融合后，峰值减少约 47.46 MiB，和省去的两张三通道图相符。单开线程池后的中位耗时约为串行的 34%。另一次专门替换 AAF 的实验中，`1 / 16 / 17` 分别为 1613.78、1568.04、1625.51 ms。两轮串行基线已有波动，五帧数据不足以判定两种 Halide 调度谁更快。

本轮使用 NumPy 2.2.6、SciPy 1.15.3。四个小图用例已通过 Debug 串行、Release 分项与组合、两种自动调度器及 ARM64 Linux QEMU 的验证。Android ARM64 用 NDK r29 完成交叉编译，尚无 ARM Linux 或 Android 的真机性能数据。9 个 Release 版本与串行 Debug（`-O0`）输出的整帧 6,220,800 字节逐字节一致。整帧未运行 Python 逐层对照。
