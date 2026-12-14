# openISP C++ 移植

这里是本地维护的 C++17 软件 ISP，基于 [openISP 上游提交 231add9](https://github.com/cruxopen-labs/openISP/tree/231add9a9896d22885a8ad51f986f9a791a36a36) 的 `isp_pipeline.py` 和 `model/`。本目录由独立 Git 仓库管理，和相邻的 [Python 参考实现](../openISP/README.md) 配套使用。[上游许可证](LICENSE.openISP)

**目前可以把它用作通用 CPU 性能优化的基线。** 项目移植了从 Bayer RAW 到 YUV444 的软件流水线，加入了逐层多线程、工作区复用、C 接口、逐层结果导出和性能测试。构建产物包括静态库 `libopenisp.a` 和命令行工具 `isp_cli`。各阶段仍以整图为单位依次执行。上游的 `hwmodel/`、固件、RTL 和 FPGA 工程不在移植范围内。

默认构建开启多线程，关闭非局部均值降噪（NLM）。**切换线程数用于比较执行效率，切换 NLM 会改变图像内容。** 相邻 Python 仓库的本地分支也已关闭 NLM，与上游原始提交有这一处算法差异。

[流水线和接口](#流水线和接口) · [已经做了哪些优化](#已经做了哪些优化) · [平台与验证结果](#平台与验证结果) · [构建和运行](#构建和运行) · [后续优化方向](#后续优化方向)

## 流水线和接口

### 输入、输出与数据依赖

- 输入为连续、未打包的 Bayer RAW16，每像素一个 `uint16_t`。命令行按小端读取文件，宽高均为不小于 2 的偶数，总像素数不超过 16,777,216。
- CSV 可选 `rggb`、`bggr`、`gbrg`、`grbg` 四种排列，坏点校正（DPC）支持 `gradient` 和 `mean` 模式。
- 输出为交错的 8 位 YUV444，每个像素按 `Y、U、V` 排列，每帧 `宽 × 高 × 3` 字节。1920×1080 的输出应为 6,220,800 字节。

[层表](src/pipeline.cpp) 顺序调用 15 个阶段。读代码时要区分调用顺序和数据依赖。下图沿着实际读取的缓冲区连线。

```text
RAW → DPC → BLC → AAF → AWB → CNF → CFA → CCM
                                          ├→ GC（Gamma，供逐层对照）
                                          └→ CSC

CSC 的 Y  → NLM 或直通 → BNF → EE → BCC → Y
CSC 的 UV + EE 生成的边缘图 → FCS → HSC → U,V
最终打包使用 BCC 的亮度和 HSC 的色度。
```

[颜色处理代码](src/layer/color.cpp) 中，`gc` 和 `csc` 都读取 `ws[CCM]`。虽然先调用 `gc`，`csc` 并不读取 Gamma 输出。类似地，[FCS](src/layer/yuv.cpp) 需要同时读取 CSC 的色度和 EE 的边缘图。做跨阶段融合或回收缓冲区前，要找出每个结果的最后一个消费者。

### 代码入口

| 位置 | 职责 |
| --- | --- |
| [include/openisp.h](include/openisp.h) | C ABI、状态码、句柄和逐层回调 |
| [src/config.cpp](src/config.cpp) | 读取 CSV、检查尺寸和参数、预计算 Gamma 查找表 |
| [src/mat.h](src/mat.h) · [src/layer.h](src/layer.h) | 连续图像存储、反射边界、各阶段的工作缓冲 |
| [Bayer](src/layer/bayer.cpp) · [颜色](src/layer/color.cpp) · [YUV](src/layer/yuv.cpp) | 三组图像算法 |
| [src/parallel.h](src/parallel.h) | 线程数、按行和按元素切分、小任务串行回退 |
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

逐层对照使用 [03_accuracy.py](../tools/03_accuracy.py)。它在内存中修正 Python 参考的 GRBG 色噪滤波（CNF）二维索引和 NumPy 2 下边缘增强（EE）的整数运算，不改写 Python 源文件。下文的对齐结论限于这份参考实现、测试输入和配置。

## 已经做了哪些优化

### 1. NLM 开关与画质取舍

`ISP_ENABLE_NLM=ON` 时，[nlm](src/layer/yuv.cpp) 在搜索窗口内比较 `3×3` 邻域，计算指数权重后对亮度加权平均。默认 `OFF` 时，程序仍执行 `nlm` 这一层，将 CSC 的 Y 通道复制到 `ws[NLM]` 供双边滤波（BNF）使用。这样省掉了非局部搜索和加权运算，仍有一次亮度复制。

[ISP 性能分析报告](../tools/ISP性能分析.md) 记录了 i7-10875H、1920×1080 下的两组历史实验。逐层分析时 NLM 占 1,183.6 ms，约为各层总耗时的 81.9%。关闭 NLM 后，BNF 成为该次逐层测试的最大热点，占 34.3%。

| 历史实验及统计口径 | NLM 开启 | NLM 关闭 | 如何解读 |
| --- | ---: | ---: | --- |
| 逐层计时汇总，报告第 2、6.4 节 | 1,445 ms | 272 ms | 用于定位耗时集中的阶段 |
| 单线程绑核基准，报告第 6.3 节 | 1,909 ms | 759 ms | 这组整帧墙钟时间下降约 60.2% |
| 同一单线程基准的指令数 | 15.72 G | 3.88 G | 减少约 75.4% |
| 同一单线程基准的 CPU 周期数 | 6.57 G | 1.50 G | 减少约 77.1% |

逐层汇总和整帧基准的测量范围、运行条件不同，应在同一行内比较。以上数字比较的是 C++ 版本中开启和关闭 NLM 的差异，不能据此推算从 Python 移植到 C++ 的加速比。

**画质影响尚未量化。** 低光、高噪场景可能更依赖非局部降噪。评估是否保留直通方案时，需要补充代表性场景下的画质对照。验证 C++ 与 Python 一致性时，两侧还要选择相同的 NLM 路径。

### 2. 分层多线程

`ISP_MULTITHREAD=ON` 时使用 C++17 标准库的 `std::thread`。代码直接读取环境变量 `OMP_NUM_THREADS`，没有引入 OpenMP 或 TBB。未设置正整数时采用 `hardware_concurrency()` 的提示值，取不到时退回单线程。编译时设为 `OFF` 后始终串行。

| 阶段 | 切分方式 | 切分依据 |
| --- | --- | --- |
| DPC、AAF、AWB、CNF、CFA、NLM、BNF、EE、FCS | 按输出行 | 每个线程读取上游结果，写自己的行 |
| BLC | 按行对 | 保持 `2×2` Bayer 单元完整 |
| CCM、CSC | 按元素，切点对齐到 3 | 一个 RGB 像素的三个通道由同一线程处理 |
| GC、HSC、BCC | 按元素 | 各元素可以独立更新 |
| YUV 打包 | 按行 | 读取亮度、色度，写交错 YUV |

`run_rows` 和 `run_elements` 在任务过小时直接串行执行。进入并行分支后，主线程处理第一块，当前调用创建其余线程，全部 `join` 后才进入下一阶段。当前没有常驻线程池，整帧中的多个阶段也没有并发流水执行。

原项目记录了 i7-10875H（8 核 16 线程）上处理 1920×1080 输入的一组历史结果。原记录没有标明这张表的 NLM 配置，不能与上一节拼成一组加速比。

| 线程数 | 墙钟时间 wall | 用户态 CPU 时间 user | user / wall |
| ---: | ---: | ---: | ---: |
| 1 | 1.833 s | 1.449 s | 0.79 |
| 2 | 1.552 s | 2.488 s | 1.60 |
| 4 | 0.501 s | 1.580 s | 3.15 |
| 8 | 0.634 s | 3.988 s | 6.29 |

`user / wall` 可粗略反映同时使用了多少个逻辑 CPU。上表中 8 线程使用了更多 CPU 时间，墙钟耗时却高于 4 线程。选择部署配置时还要比较帧延迟和吞吐量。用 `lscpu -e=CPU,CORE,SOCKET` 查清物理核与逻辑核的对应关系，再按需用 `taskset` 绑核，控制温度与频率变化。

### 3. 内存和计算

| 已实现 | 工作方式与边界 |
| --- | --- |
| 连续存储和跨帧复用 | `Mat` 以 `std::vector<int32_t>` 连续存放数据。相同尺寸下，句柄内的 `Workspace` 可以在后续帧复用已有容量。每层仍有独立缓冲，部分滤波阶段还要另建边界扩展图 |
| Gamma 查表 | 初始化时生成 256 项 LUT，处理像素时直接索引 |
| 边界映射 | `pad_reflect` 在每次扩边时先生成列索引表，再逐行复制，减少重复的边界坐标计算 |
| 省去无效的色相计算 | [Python HSC](../openISP/model/hsc.py) 先做色相旋转，随后用原输入计算饱和度并覆盖两路结果。C++ 只计算最终保留的饱和度结果 |

从 Halide 的调度角度看，这条流水线整体接近整图物化（breadth-first）。例如 1920×1080 的一份三通道 `int32_t` 中间图就有 `1920×1080×3×4 = 24,883,200` 字节，约 23.7 MiB。跨帧复用减少了反复申请内存的需要，仍要在单帧内部写出、读回这些中间图。

## 平台与验证结果

下表针对当前 C++17 静态库和 `isp_cli`。测试使用 [config.csv](../openISP/config/config.csv) 与 [test.RAW](../openISP/raw/test.RAW)，除专门的 NLM 对照外，均使用默认的亮度直通路径。

| 目标 | 构建与运行方式 | 已验证的范围 |
| --- | --- | --- |
| x86-64 Linux | GCC 16，Release，原生运行 | 1080p 整帧上，串行构建、多线程构建限制为 1 线程和 4 线程的 YUV 逐字节一致 |
| ARM64 Linux | [AArch64 工具链](cmake/aarch64-linux-gnu.cmake) 交叉编译，QEMU 用户态运行 | 4 线程处理同一帧，结果与 x86-64 逐字节一致。未在 ARM 真机上测量性能 |
| ARM64 Android | NDK r29，`arm64-v8a`，API 23，静态链接 C++ 运行库 | 交叉构建成功，得到 Android AArch64 可执行文件。未验证设备端运行、输出或性能 |
| Windows、macOS、ARM32 | 暂无专用适配和验证记录 | 可移植性待验证 |
| CUDA、OpenCL、FPGA | 当前 C++ 库未提供这些后端 | 上游硬件工程独立于本目录 |

另外做了两项精度检查，回答的问题不同。

- **移植是否对齐。** 在 x86-64 上裁剪原图左上角 `32×32`，使用 NumPy 2.2.6 及上文说明的兼容性修正。15 个阶段、额外的 `edge` 图和最终 `out` 共 17 项全部通过，最大绝对误差为 0。这里没有对整幅 1080p 图像跑 Python 对照。
- **关闭 NLM 是否影响输出。** 在 x86-64 上保持 4 线程，分别构建开启和关闭 NLM 的版本。对同一帧，6,220,800 个输出字节中有 1,020,642 个不同。这个数按 Y、U、V 字节统计，不能直接解释成像素数或画质评分。

## 构建和运行

以下命令从包含 `04doc/` 的工作区根目录开始，在同一个 Bash 会话中执行。先运行第一节，后续各节复用其中的路径变量和参数。需要 CMake 3.16 或更高版本和支持 C++17 的编译器。构建目录、编译临时文件和输出统一放在本次新建的 `01_tmp/openisp-cpp-XXXXXX/` 中。

### x86-64 Linux

```bash
src="$PWD/04doc/00blog/00basic/00halide/_src/openISP_cpp"
ref="$src/../openISP"
mkdir -p "$PWD/01_tmp"
work=$(mktemp -d "$PWD/01_tmp/openisp-cpp-XXXXXX")
echo "Outputs: $work"
export TMPDIR="$work"
args=(--config "$ref/config/config.csv" --raw "$ref/raw/test.RAW"
      --width 1920 --height 1080)

cmake -S "$src" -B "$work/x86" -DCMAKE_BUILD_TYPE=Release
cmake --build "$work/x86" --parallel 4
cli="$work/x86/isp_cli"
OMP_NUM_THREADS=1 "$cli" process "${args[@]}" --output "$work/one.yuv"
OMP_NUM_THREADS=4 "$cli" process "${args[@]}" --output "$work/four.yuv"
cmp "$work/one.yuv" "$work/four.yuv"
wc -c "$work/four.yuv"
```

`cmp` 成功时没有输出，`wc -c` 应报告 6,220,800 字节。需要逐层查看时，可给 `process` 增加 `--dump-dir "$work/stages"`。导出会写入多张整图，做性能比较时关闭它。

```bash
OMP_NUM_THREADS=4 "$cli" benchmark "${args[@]}" --warmup 2 --iterations 5
```

`benchmark` 先读取 RAW、初始化句柄，再预热和计时。单次计时覆盖 `isp_process`，包括输入复制、各阶段计算和最终打包，不含文件读取和初始化。输出 JSON 包含每帧耗时、中位数、P90、按中位数折算的 FPS 和每秒百万像素数。上面的 5 次迭代用于确认流程，正式比较时应增加样本并记录线程、频率和温度条件。

### 串行基准与 NLM 对照

[CMakeLists.txt](CMakeLists.txt) 中 `ISP_MULTITHREAD` 默认开启，`ISP_ENABLE_NLM` 默认关闭，`ISP_FRAME_POINTERS` 默认开启以保留性能采样需要的帧指针。用单独的构建目录隔离选项，避免复用旧的 CMake 缓存。

```bash
cmake -S "$src" -B "$work/serial" -DCMAKE_BUILD_TYPE=Release -DISP_MULTITHREAD=OFF
cmake --build "$work/serial" --parallel 4
"$work/serial/isp_cli" process "${args[@]}" --output "$work/serial.yuv"
cmp "$work/one.yuv" "$work/serial.yuv"

cmake -S "$src" -B "$work/nlm" -DCMAKE_BUILD_TYPE=Release -DISP_ENABLE_NLM=ON
cmake --build "$work/nlm" --parallel 4
OMP_NUM_THREADS=4 "$work/nlm/isp_cli" process "${args[@]}" --output "$work/nlm.yuv"
```

`serial.yuv` 与 `one.yuv` 可以直接逐字节比较。`nlm.yuv` 应与 `four.yuv` 做算法和画质对照，可用 `cmp -l "$work/four.yuv" "$work/nlm.yuv" | wc -l` 统计不同的字节数。

### ARM64 Linux

以下示例使用 `aarch64-linux-gnu-g++` 和 `qemu-aarch64`。`-L` 指向目标机运行库所在的目录，按本机交叉工具链布局调整。

```bash
cmake -S "$src" -B "$work/arm64" -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$src/cmake/aarch64-linux-gnu.cmake"
cmake --build "$work/arm64" --parallel 4
OMP_NUM_THREADS=4 qemu-aarch64 -L /usr/aarch64-linux-gnu \
  "$work/arm64/isp_cli" process "${args[@]}" --output "$work/arm64.yuv"
cmp "$work/four.yuv" "$work/arm64.yuv"
```

QEMU 适合核对功能与数据一致性。评估 NEON、缓存、线程调度和功耗时需要在目标 ARM 设备上运行。

### ARM64 Android

先让 `ANDROID_NDK_HOME` 指向本机 NDK 根目录。此处只构建并识别目标文件。后续可通过 ADB 在真机运行，采集调用栈时可改用 `RelWithDebInfo` 并保留帧指针。

```bash
cmake -S "$src" -B "$work/android" -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-23 -DANDROID_STL=c++_static
cmake --build "$work/android" --parallel 4
file "$work/android/isp_cli"
```

### 与 Python 逐层对照

在小端 x86-64 Linux 上使用 Python 3、NumPy 2.x 和 SciPy。脚本开始时会清理自己的输出目录，以下写法把工具的临时根目录限定在本次 `$work` 内，避免覆盖其他实验。

```bash
OMP_NUM_THREADS=4 python3 -B - "$src/../tools" "$work" "$cli" <<'PY'
from pathlib import Path
import runpy
import sys

tools, work, cli = map(Path, sys.argv[1:])
sys.path.insert(0, str(tools))
import isp_common
isp_common.TMP_ROOT = work
sys.argv = ["03_accuracy.py", "--binary", str(cli), "--crop", "32", "--atol", "0"]
runpy.run_path(str(tools / "03_accuracy.py"), run_name="__main__")
PY
```

预期 17 项全部通过，并且每项 `max_abs` 和 `changed` 都是 0。可通过 `--crop-origin X Y` 选取其他区域，起点应为偶数坐标。完整性能工具和测量方法见 [tools 导读](../tools/README.md)，包括 [基准测试](../tools/01_benchmark.py)、[峰值内存](../tools/02_peak_memory.py)、[perf 分析](../tools/06_perf_profile.py) 和 [单线程基线](../tools/07_isp_baseline.py)。

## 后续优化方向

当前没有手写 NEON、SVE/SVE2 或 AVX 内核。编译器可能自动向量化部分循环，实际指令要看目标平台汇编。项目也没有接入 Halide 编译器或自动调度器。下面是可基于当前版本逐项验证的改造计划。

| 顺序 | 要做的实验 | 验收依据 |
| --- | --- | --- |
| 1 | 固定精度与性能基线，分开记录 NLM 开关、分辨率、线程数和 CPU 型号 | 逐层误差、整帧延迟、峰值内存可复现 |
| 2 | 先试 CCM 的局部复用，让 GC 和 CSC 读取同一份已按原规则转换的结果 | 比较中间读写和整帧耗时，开启 `IspTrace` 时仍能按顺序取得完整输出 |
| 3 | 对 Bayer 邻域滤波和 BNF 尝试分块、滑窗、行缓冲与跨阶段存储复用 | 检查边缘、块接缝和尾块，统计重复计算与同时存活的缓冲 |
| 4 | 对目标 ARM CPU 上的实际热点尝试 NEON，保留标量路径 | 在真机核对汇编、尾部处理、精度和吞吐 |
| 5 | 比较常驻线程池与当前逐次建线程的实现，调整任务粒度 | 记录不同分辨率下的线程开销、帧延迟和抖动 |
| 6 | 为相同片段编写 Halide 版本，对照手写 C++ 的整图、分块和滑窗实现 | 结合 `.stmt` 核对分配与生产位置，在相同输入和线程条件下计时 |
| 7 | 比较手工调度与两代自动调度器 | 分开记录搜索编译成本和稳态执行成本，按硬件与分辨率选择配置 |

建议先从第 2 步的颜色分支入手。它没有邻域依赖，能先验证融合、数据类型和回调语义。再把相同的对照方法扩展到需要相邻行的滤波器。相关原理与示例见 [Halide 论文导读](../../README.md) 和 [双程模糊及调度实验](../test_demo/README.md)。
