# sample · openISP C++ 最小可运行示例

本目录演示如何通过 [include/openisp.h](../include/openisp.h) 的 C ABI 调用 `src/` 编译生成的静态库 `libopenisp.a`，完成从 12-bit Bayer RAW 到 YUV444 及可预览 RGB（PPM）的完整处理流程。

## 目录内容

| 文件 | 说明 |
| --- | --- |
| [isp_demo.cpp](isp_demo.cpp) | 调用 `isp_init` / `isp_process` / `isp_release` 及可选 `IspTrace` 回调的最小示例 |
| [data/test.RAW](data/test.RAW) | 1920×1080 未打包小端 RAW16（12-bit 有效位，RGGB 排列）测试原图 |
| [data/config.csv](data/config.csv) | 与 `test.RAW` 配套的 ISP 流水线参数表 |

## 编译与运行

在仓库根目录执行：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target isp_demo --parallel 4

# 使用默认参数处理 sample/data/test.RAW，输出到 tmp/sample_out.yuv 与 tmp/sample_out.ppm
./build/isp_demo

# 打印每个 ISP 阶段的尺寸与数据类型
./build/isp_demo --trace
```

如需验证多线程或颜色融合等优化开关，只需在 CMake 配置阶段开启对应宏：

```bash
cmake -S . -B build-opt -DCMAKE_BUILD_TYPE=Release \
  -DISP_STAGE2_COLOR_FUSION=ON -DISP_STAGE5_THREAD_POOL=ON
cmake --build build-opt --target isp_demo --parallel 4
OMP_NUM_THREADS=4 ./build-opt/isp_demo
```

也可以通过命令行参数替换为自己的 RAW 与配置：

```bash
./build/isp_demo --config sample/data/config.csv --raw sample/data/test.RAW \
  --width 1920 --height 1080 --output tmp/out.yuv --ppm tmp/out.ppm
```
