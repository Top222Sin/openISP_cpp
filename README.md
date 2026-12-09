# openISP C++ 移植

> **本仓库为本地开发版**，用于性能实验与教学分析，不是上游官方实现。
> 独立 Git 管理（`main` 分支），与 `../openISP`（Python 参考）配对使用。
>
> 两个编译开关：`ISP_ENABLE_NLM`（默认 OFF，停用非局部均值）、
> `ISP_MULTITHREAD`（默认 ON，各层多线程）。详见下文。

移植基于 openISP 提交 `231add9a9896d22885a8ad51f986f9a791a36a36` 的 `isp_pipeline.py` 和它调用的 `model/` 算法。输入是连续、未打包的 Bayer RAW16，CLI 从文件按小端读取，每像素一个 `uint16`。输出是 `uint8` 的 YUV444，字节顺序为 `Y,U,V`，每帧 `宽×高×3` 字节。Bayer 宽高须为偶数。原项目还有独立的 `hwmodel/`、固件和 RTL 路径，本目录实现 Python 图像流水线。[上游固定提交](https://github.com/cruxopen-labs/openISP/tree/231add9a9896d22885a8ad51f986f9a791a36a36) · [上游许可证](LICENSE.openISP)

## 目录和接口

| 位置 | 职责 |
|---|---|
| `include/openisp.h` | C ABI，C 和 C++ 调用方均可使用 |
| `src/config.*` | 装载 CSV、校验尺寸与参数、准备查找表 |
| `src/mat.h` | 内部 Mat、像素布局及反射边界 |
| `src/layer.h`、`src/layer/` | 层定义与 Bayer、颜色、YUV 三组算法实现 |
| `src/pipeline.cpp` | 按层表执行前向调用，组装最终 YUV |
| `tools/isp_cli.cpp` | RAW 文件入口、逐层输出和计时 |

对外三个入口为 `isp_init`、`isp_process` 和 `isp_release`。`init` 读取参数并返回不透明句柄。尺寸参数传 0 时沿用 CSV。`process` 接收调用方的输入输出缓冲区并复用句柄内的工作区。`release` 释放句柄。用独立句柄并发处理不同帧。供调试的回调会收到只在调用期间有效的中间缓冲区。

```cpp
#include "openisp.h"

IspStatus run_frame(const char* config, int w, int h, const uint16_t* raw,
                    uint8_t* yuv, char* error, size_t capacity)
{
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

`process` 中的调用顺序如下。用于逐层比较的 Gamma 输出来自 CCM 支路，CSC 输入仍是 CCM。

```text
RAW → DPC → BLC → AAF → AWB → CNF → CFA → CCM → CSC ─┬→ Y → NLM → BNF → EE → BCC → Y
                                           └→ Gamma  └→ UV → FCS(EE 的边缘图) → HSC → U,V
```

上游脚本的兼容语义包括 BNF CSV 只读取距离权重前 3 行、FCS 上下限都从 `fcs_edge_min` 设置、HSC 后写的饱和度覆盖先前的色相旋转，以及 NumPy 2 的窄整数转换。原 CSV 的 `r_gain`、`gr_gain`、`gb_gain` 不符合上游识别的 `awb_*` 键名，沿用脚本默认增益。GRBG 的 CNF 写入按正确二维坐标实现。四种 Bayer 排列以及 DPC 的 gradient、mean 模式均可从 CSV 选择。

## x86-64 Linux

在仓库根目录运行。

```bash
cmake -S 本目录 -B build/x86 -DCMAKE_BUILD_TYPE=Release
cmake --build build/x86 --parallel
build/x86/isp_cli process \
  --config 04doc/00blog/00basic/00halide/_src/openISP/config/config.csv \
  --raw 04doc/00blog/00basic/00halide/_src/openISP/raw/test.RAW --width 1920 --height 1080 \
  --output 01_tmp/openisp-output.yuv
```

## NLM 开关（ISP_ENABLE_NLM）

默认 **OFF**：停用非局部均值去噪，CSC 的 Y 通道直通给 BNF。

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release                  # 默认 OFF
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DISP_ENABLE_NLM=ON  # 恢复 NLM
```

**为什么默认关闭**：NLM 每像素做 35 次 `exp` 与 35 个 3×3 patch 距离，
实测占单帧 **81.9%**（1183 ms / 1445 ms）。停用后单帧降至 272 ms，
指令数减少 75.4%，降噪改由下游 BNF（双边滤波）承担。

**代价**：低光高噪场景的降噪能力会下降（NLM 用远距离相似块降噪的优势缺失）。
切换本开关会改变输出图像，Python 参考侧（`../openISP` 的 `isp_pipeline.py`）
必须同步修改，否则逐阶段比对必然不一致。

原 NLM 实现完整保留在 `src/layer/yuv.cpp` 的 `#ifdef ISP_ENABLE_NLM` 内。

## 多线程（ISP_MULTITHREAD）

各层按行（或按元素）切分到多线程，默认开启。

```bash
cmake -S 本目录 -B build/mt -DCMAKE_BUILD_TYPE=Release -DISP_MULTITHREAD=ON   # 默认
cmake -S 本目录 -B build/st -DCMAKE_BUILD_TYPE=Release -DISP_MULTITHREAD=OFF  # 串行基准
```

线程数在运行时决定，无需重编译：

```bash
OMP_NUM_THREADS=8 build/mt/isp_cli benchmark ...      # 指定 8 线程
taskset -c 0-3 build/mt/isp_cli benchmark ...         # 绑 4 个物理核
```

**两种配置的输出逐字节一致**——并行只改变执行顺序，不改算法语义。

### 并行策略

| 层 | 切分方式 | 说明 |
| --- | --- | --- |
| dpc / aaf / awb / cnf / cfa / nlm / bnf / ee / fcs | 按行 | 读 pad 或上游（只读）、写自身输出行，行间无依赖 |
| blc | 按「行对」 | 行步长为 2，以 2x2 Bayer 单元为单位，不会拆到两个线程 |
| ccm / csc | 按元素（align=3） | 3 通道一组，不把像素从中间切开 |
| gc / hsc / bcc | 按元素（align=1） | 纯逐元素 |
| YUV 打包 | 按行 | 逐像素读 luma/HSC、写 yuv |

实现见 `src/parallel.h`：只用 C++17 `std::thread`，不引入 TBB/OpenMP，
保持零第三方依赖（交叉编译 ARM 不受影响）。

### 实测（i7-10875H，8 物理核 / 16 线程，1920×1080）

用 `perf stat` 的 `user/wall` 算平均并行度——这个指标不受笔记本降频影响，
比单纯比墙钟时间可靠：

| 线程 | wall | user | 实测并行度 |
| --- | --- | --- | --- |
| 1 | 1.833 s | 1.449 s | 0.79 |
| 2 | 1.552 s | 2.488 s | 1.60 |
| 4 | 0.501 s | 1.580 s | 3.15 |
| 8 | 0.634 s | 3.988 s | 6.29 |

指令数从 15.56G 涨到 15.87G（+2%），并行开销很小。

**注意两个坑**：
1. **不要用未绑核的 `OMP_NUM_THREADS=2` 判断并行效果**。OS 可能把两个线程
   调度到同一物理核的两个超线程上（共享执行单元），实测 1369 ms vs 单核
   1397 ms，几乎没加速；绑到不同物理核（`taskset -c 0,1`）则是 751 ms。
2. 笔记本有功耗墙，同一配置连跑会降频，墙钟时间在 ±30% 内波动。
   判断并行是否生效要看 `user/wall`，不要看墙钟。

## ARM64 Android

Android 真机用 NDK 构建 `arm64-v8a` 产物，并通过 ADB 运行。下面保留调试符号和帧指针，C++ 运行库静态链接。NDK 定位和 ADB 接入步骤见 [CPU 微基准的 Android 构建说明](../01code/README.md#android-真机构建与运行)。

```bash
export ANDROID_NDK_HOME=/home/zodiac/ndk-ext4/android-ndk-r29
cmake -S 本目录 -B build/android-arm64 \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-23 -DANDROID_STL=c++_static
cmake --build build/android-arm64 --parallel
```

测试入口和结果口径见 [Python 对齐、benchmark 和 simpleperf](../04tools/README.md)。
