# 双程模糊怎么算？从一个像素读懂 halide_demo.cpp

拿一张灰度图，想把每个像素替换成周围 `3×3` 个数的平均值。最直接的写法是每到一个坐标，就把九个像素读出来相加。往下挪一行，新旧两个窗口有六个数相同。能不能把上一轮的部分结果留下来？

[halide_demo.cpp](halide_demo.cpp) 把这件事拆成两步。第一趟沿水平方向，把左、中、右三个点合成一个中间值。第二趟沿竖直方向，把上、中、下三个中间值合成一个输出。**双程说的是两个方向的计算依赖。** 执行时可以先算完整张横向图，也可以边算边用，甚至让中间数组完全消失。

这篇从代码出发，按 Halide 六篇经典论文的脉络，串联起手写调度、循环降低、两代自动调度器与反向自动微分检查点六个对照实验。

| 阅读顺序 | 运行模式 | 从源码哪里读起 | 这一步要弄清楚什么 |
| --- | --- | --- | --- |
| 准备 | [双程计算](#双程计算) · [运行方法](#运行方法) · [共同的校验流程](#共同的校验流程) | `BoxBlur`、`main`、`check_output` | 哪些值由 C++ 算，哪些值由 Halide 算 |
| 读 IR | [怎样读懂 stmt 文件](#怎样读懂-stmt-文件) | `compile_to_lowered_stmt`、`realize` | 怎样从调度追到循环、缓冲分配和向量访问 |
| 00 | [blur2012](#blur2012) | `run_blur2012`、`schedule_tile` | 为什么左上角算出 5，直接九点平均却得到 6 |
| 01 | [schedule2013](#schedule2013) | `run_schedule2013`、`StoreCount` | 如何测量重叠区域多算了多少次 |
| 03 | [lowering](#lowering) | `schedule_output`、`run_lowering` | 同样生产 10 行，为什么滑窗只分配了 4 个行槽 |
| 04 | [mullapudi2016](#mullapudi2016) | `run_autoscheduler` 的第一个参数分支 | 怎么从输出条带推导临时数组 |
| 02 | [adams2019](#adams2019) | `run_autoscheduler` 的第二个参数分支 | 怎么读懂拆分后仍然叫 `x` 的外层循环 |
| 05 | [gradient](#gradient) | `reference_gradient`、`check_finite_difference`、`run_gradient` | 为什么同一个角点会收到四份贡献 |

## 双程计算

### 1. 沿着一个像素走两趟

约定 `x` 是列号，向右增加，`y` 是行号，向下增加，左上角的坐标为 `(0,0)`。源代码写 `source(x,y)`，画成矩阵时第一个下标习惯上是行号，所以同一个点写作 `I[y][x]`。

先看程序生成的 FP32 图像。`main` 里的公式是 `((5*x + 13*y + x*y) % 64) / 64.0f`。为了看清运算，下面把所有值都放大 64 倍，算到最后再还原。取左上角的九个像素，目标是中间的 `out(1,1)`。

```text
            x=0   x=1   x=2       横向三点和
    y=0       0     5    10   →      15
    y=1      13    19    25   →      57
    y=2      26    33    40   →      99
                                     ↓
                              15 + 57 + 99 = 171
```

![图 1 双程滤波计算一个内部点，三行横向结果经纵向求和得到输出](assets/box_blur/01-two-pass.png)

*图 1　沿三条分支分别算出横向值，再沿同一列合并。图中三条分支表示数据依赖，实际的先后顺序由调度决定。*

原图 `source` 的每个像素都在 `0` 到 `63/64` 之间，均小于 1。第一趟把每行的三个像素相加，没有除以 3，所以横向结果已经可能大于 1。

| 第一趟的输出，也是第二趟的输入 | 横向三点和 | 实际值 |
| --- | --- | ---: |
| `blurx(1,0)` | `(0 + 5 + 10) / 64` | 0.234375 |
| `blurx(1,1)` | `(13 + 19 + 25) / 64` | 0.890625 |
| `blurx(1,2)` | `(26 + 33 + 40) / 64` | 1.546875 |

第二趟读到的三个数中，`blurx(1,2)=99/64=1.546875` 已经大于 1。把它们沿竖直方向相加，得到 `out(1,1)=(15+57+99)/64=2.671875`，与直接累加原图的九个像素相同。

每一趟求和后是否除以 3，取决于 `BoxBlur` 里的 `finish`。

```cpp
auto finish = [filter](Expr sum) {
    return filter == Filter::IntegerMean ? cast<uint16_t>(sum / 3) : sum;
};
horizontal(x, y) = finish(edge(x - 1, y) + edge(x, y) + edge(x + 1, y));
output(x, y) = finish(horizontal(x, y - 1) + horizontal(x, y) + horizontal(x, y + 1));
```

`horizontal` 和 `output` 是两个 Halide 函数，构造时传入的名字分别是 `blurx` 和 `out`。`finish` 在两个位置各用一次。

| 分支 | 第一趟 | 第二趟 | 常量图上会怎样 |
| --- | --- | --- | --- |
| `IntegerMean`，仅 `blur2012` | 三点和整除 3 | 三个整数结果再整除 3 | 输入全为整数 `c` 时，输出仍是 `c` |
| `Sum`，其余五个模式的前向计算 | 三点和 | 三个和再相加 | 输入全为 `c` 时，输出是 `9c` |

通常所说的均值模糊还要做归一化。对于上面的浮点例子，九点**平均值**是 `171/(64×9)=0.296875`。程序的浮点实验保留了未归一化的九点和，后面计算损失和梯度时也按这个定义来。

### 2. 为什么能拆成两个方向

把一次水平求和的权重写成一行，把一次垂直求和的权重写成一列，两者做外积就能还原二维核。

```text
    [1]                 [1  1  1]
    [1] × [1  1  1]  =  [1  1  1]
    [1]                 [1  1  1]
```

这类核叫可分离核。对浮点求和，把纵向表达式里的三个 `blurx` 展开就能得到完整的九点和。若二维权重无法写成一列与一行的外积，单独一对这样的水平、垂直滤波通常无法精确还原它。整数版还有逐趟截断，后面会看到合并两次除法会改变结果。

再算下一行 `out(1,2)`，需要横向结果的第 1、2、3 行。前两行刚用过，只要补算第 3 行。对足够大的内部区域，若能保留横向结果，平均每个输出约需两次横向加法和两次纵向加法。直接累加九个数需八次加法。若把所有横向表达式都展开，三个横向和加一次纵向和，仍需 `3×2+2=8` 次加法。这笔账忽略边界、除法、访存和编译器化简，说明了**复用如何省下运算**。

### 3. 左上角没有左邻居，程序读了什么

`BoundaryConditions::repeat_edge(input)` 将超出范围的坐标拉回最近的有效位置。`reference_blur` 用两次 `std::clamp` 分别处理列和行。下面同样省略公共的 `1/64`。

```text
目标 out(0,0)     请求的坐标                         实际读到的值
                  (−1,−1)  (0,−1)  (1,−1)           0    0    5
                  (−1, 0)  (0, 0)  (1, 0)    →      0    0    5
                  (−1, 1)  (0, 1)  (1, 1)          13   13   19
```

第一行和第二行都来自原图第 0 行。左侧两列都落到原图第 0 列。因此原图的四个点分别出现了 4、2、2、1 次。横向求和得到 5、5、45，浮点输出为 `55/64=0.859375`。这四个出现次数在反向传播时还会用到。

### 4. 先用伪代码写出整图算法

以下伪代码用闭区间，`W`、`H` 是宽和高。为了看清访问范围，允许中间图使用逻辑行号 `−1` 和 `H`。若自己用普通数组实现，可以将中间图的第 `y` 行存到下标 `y+1`。

```text
edge(x, y):
    return input[clamp(y, 0, H-1)][clamp(x, 0, W-1)]

finish(s):
    若使用整数平均，返回 floor(s / 3)    # 本例输入非负
    否则返回 s

for y = -1 .. H:
    for x = 0 .. W-1:
        blurx[y][x] = finish(edge(x-1,y) + edge(x,y) + edge(x+1,y))

for y = 0 .. H-1:
    for x = 0 .. W-1:
        out[y][x] = finish(blurx[y-1][x] + blurx[y][x] + blurx[y+1][x])
```

从输出往回推，`W×H` 个输出需要 `W×(H+2)` 个横向结果。左右各多一列发生在读取原图时，原图的逻辑请求范围才变成 `(W+2)×(H+2)`。边界函数负责把这些请求映射回大小为 `W×H` 的真实输入。上面的整图数组只是其中一种实现，`BoxBlur` 的函数定义没有要求把它全部分配出来。

## 运行方法

在本目录打开终端。程序会自行生成单通道测试图，无需准备照片。它输出校验结果、循环代码和调度文本，不会写出滤波后的图片。

```bash
# 从 openISP_cpp 仓库根目录进入本目录，已经在 test_demo 时跳过第一行
cd test_demo
export HALIDE_BUILD_DIR=/path/to/halide/build
bash run.sh --help
bash run.sh all
```

[run.sh](run.sh) 在 Linux 下用 C++17 编译一次，然后按上表顺序启动六次 `halide_demo`。通过 `HALIDE_BUILD_DIR` 指定 Halide 源码构建目录（需含 `include/Halide.h` 和 `src/libHalide.so`）；若使用已安装的 Halide，可分别设置 `HALIDE_INCLUDE_DIR`、`HALIDE_LIBRARY_DIR`，并用 `MULLAPUDI2016_PLUGIN`、`ADAMS2019_PLUGIN` 指定两个自动调度插件文件。编译器可以用 `CXX` 指定，输出默认落在仓库根目录 `tmp/` 下（也可通过 `OPENISP_TMPDIR` 覆盖）。

| 在 `test_demo` 执行 | 用途 |
| --- | --- |
| `bash run.sh blur2012` | 第一次只看整数平均。其余五个模式可以同样单独运行 |
| `bash run.sh manual` | 不加载自动调度插件，依次运行 00、01、03、05 |
| `bash run.sh all` | 跑全六个实验，比较两个自动调度器时用这一条 |
| `bash run.sh build` | 只编译，进入输出目录后可用 `./halide_demo lowering` 等命令反复运行 |

每次启动脚本都会打印 `Outputs:`，后面是本次新建的输出目录。**接下来的文件查看命令都在这行指定的目录中运行**，需要 `rg`（ripgrep）。如果只运行了一个模式，只会出现它对应的文件。`all`、`manual` 和 `build` 由脚本处理，直接调用 C++ 可执行文件时只能传单个实验名，两个自动调度模式还要传入插件路径。

## 共同的校验流程

![图 2 参考计算与 Halide 流水线通过 check_output 逐点对照](assets/box_blur/02-check.png)

*图 2　两条路径分开写，最后按相同坐标比较。参考图先于待测流水线执行，图中并列表示它们采用各自的计算方法。*

以浮点前向为例，`main` 先创建 `Buffer<float> source`，用 `input.set(source)` 将它绑定到二维的 `ImageParam`。普通 C++ 的 `reference_blur` 对每个输出枚举九个偏移，不调用 `BoxBlur`。这样，假如 Halide 的第二趟不小心写成了沿 `x` 再扫一遍，参考图仍然按二维邻域计算，可以发现这个错误。

```text
reference_blur(source):
    对每个输出坐标 (x, y):
        sum = 0
        对 dy ∈ {-1, 0, 1}:
            对 dx ∈ {-1, 0, 1}:
                sum += source[clamp(y+dy)][clamp(x+dx)]
        expected[y][x] = sum
    返回 expected

check_output(name, pipeline, expected):
    把降低后的循环和缓冲分配写到 name.stmt
    actual = 在目标 CPU 上即时编译并执行 pipeline，尺寸取自 expected
    max_error = 0
    对每个坐标 p:
        error = abs(actual[p] - expected[p])
        如果 error 是 NaN 或大于 0.00001，报告 name 和坐标 p，停止
        max_error = max(max_error, error)
    打印已核对的点数和 max_error
```

源码用 `!(error <= tolerance)` 判断失败，遇到 NaN 也会报错。整数图上的差异只要有 1 就会超过容差。程序在比较前就写出了 `.stmt`，看到终端打印 `checked` 才能确认该次逐点校验完成。以下实测使用 Halide 22.1.0、Clang 22 和 x86-64 CPU。不同环境下的调度、临时变量后缀和缓冲行数可能变化。

## 怎样读懂 stmt 文件

运行 `bash run.sh lowering` 后，终端会报告三次逐点校验的结果，输出目录里还会多出 `lowering_root.stmt`、`lowering_strip.stmt` 和 `lowering_window.stmt`。三次输出的像素完全一样，为什么要留三份文件？打开它们，能看到同一个横向滤波分别在整图开始时、每个条带开始时、每行输出前执行。

**`.stmt` 是 Halide 把函数定义和调度转换为循环、缓冲分配和读写语句后，导出的一份文本中间表示（IR）。** 这一步转换叫 lowering，通常译作“降低”。比如 `compute_at` 指定生产者应该在哪一层计算，降低后就可以在那一层的循环中找到实际的生产语句。

### 1. 文件从哪里来，运行时还要读它吗

在 [halide_demo.cpp](halide_demo.cpp) 的 `check_output` 中，导出 IR 和执行流水线是相邻的两次调用。

```cpp
pipeline.compile_to_lowered_stmt(name + ".stmt", {input}, Text, target);
Buffer<T> actual = pipeline.realize(context, {expected.width(), expected.height()}, target);
```

第一行中，`name` 来自实验和调度的名字，`{input}` 声明流水线的输入参数，`Text` 选择纯文本格式，`target` 来自 `get_host_target()`。第二行使用同一份已调度的 `pipeline`，按参考图的尺寸即时编译并执行，得到能够逐点比较的 `actual`。

```text
BoxBlur 的函数定义 + 手工调度或插件选出的调度
                    │
              已调度的 Pipeline
                    ├── compile_to_lowered_stmt
                    │       └── 导出 Halide IR → name.stmt，供人阅读
                    │
                    └── realize
                            └── 即时编译 → CPU 执行 → actual → 与 expected 比较
```

两次调用的用途不同。`realize` 不会把磁盘上的 `.stmt` 读回来，手改文件也不会改变运行结果。要调整循环，应修改 C++ 里的调度再运行。**本例生成的 `.stmt` 可以删除**，需要时重新运行相应模式即可。若要比较优化前后的差异，先保留两次运行各自的 `Outputs:` 目录。

### 2. 第一次打开文件，先读哪几行

从 `lowering_window.stmt` 入手。在 `Outputs:` 指向的目录执行下面的命令，先略过长索引表达式，只看函数边界、循环和缓冲的作用域。

```bash
rg -n '^internal func|^external|halide_do_par_for|allocate blurx|for \(out.*\.yi,|produce blurx|consume blurx|free blurx' lowering_window.stmt
```

第一步，找到入口函数中的 `halide_do_par_for`，记下它调用的任务函数名。这次名字是 `out_2_par_for_out__2_s0_y_yo`。再回到文件开头找同名的 `internal func`。编译器把并行循环体提取成了单独的函数，文件里任务函数的定义排在调用者前面。执行顺序要顺着调用关系读。

第二步，在任务函数中找 `allocate blurx`。下面节选完整条带的分支，省去了输入边界处理和具体的向量读写。

```text
allocate blurx$2[float32 * out$2.extent.0.required * 4]
for (out$2.s0.y.yi, 0, 7) {
    …
    produce blurx$2 {
        …
    }
    consume blurx$2 {
        …
    }
}
free blurx$2
```

- **看分配。** `float32` 每个元素占 4 字节，`out$2.extent.0.required` 是所需宽度，本例代入 127。表达式最右边的 `4` 表示行槽数，所以一份缓冲是 `127×4×4=2,032` 字节。`$2` 是编译器区分同名对象的编号，与维数、行号无关。
- **看循环。** 本次 Halide 22.1.0 的文本格式把 `for` 后两个数打印为最小下标和最大下标。`0, 7` 覆盖 0 到 7，共 8 行。`yi` 是条带内的行号，外层 `yo` 由并行任务传入。
- **看缩进。** `allocate` 在 `yi` 外，整个条带共用这份缓冲。`produce` 和 `consume` 在 `yi` 内，说明生产和消费逐行交错。第一轮准备 3 行，随后每轮只补 1 行。到 `free` 时，本条带对这份缓冲的使用结束。

第三步，再往下找第二处 `allocate blurx`。93 行可以分成 11 个完整的 8 行条带和 1 个 5 行尾带，编译器为两种情况生成了不同分支。一个任务只走其中一个分支，不能把文本中两处 4 行分配加成 8 行。

### 3. 常见语句和符号

| 在文件里搜什么 | 怎么读 | 可以核对什么 |
| --- | --- | --- |
| `allocate`、`free` | 一块临时缓冲的分配和使用结束位置 | 数组有多大，能否跨循环迭代复用 |
| `produce blurx`、`consume blurx` | 产生横向结果的代码块，以及使用这些结果的代码块 | 两个阶段是分开执行，还是逐行交错 |
| `for`、`if` | 循环范围和条件分支 | 分块顺序、完整块与尾块如何处理 |
| `let` | 给表达式的值起局部名字 | 顺着临时变量追踪范围、偏移和索引 |
| `ramp(base, 1, 8)` | 从 `base` 开始，步长 1，共 8 个连续下标 | 这一处向量访问覆盖哪些列 |
| `halide_do_par_for` | 交给 Halide 运行时调度的并行循环 | 哪个循环被拆成任务，任务体在哪里 |
| `% 4` | 在本例的行索引上对 4 取模 | 与 4 行分配一起核对循环缓冲 |
| `in Stack` | IR 指定采用栈存储 | [Adams2019](#adams2019) 为哪一块中间结果指定了栈存储 |

例如 `ramp(16, 1, 8)` 对应第 16 到 23 列。这里能看出向量表达式一次处理 8 个元素。要确认目标 CPU 最终用了一条还是多条向量指令，需要继续看同一目标平台的汇编。仅凭 `ramp` 也无法判断向量化带来了多少加速。

### 4. 六个实验共生成哪些文件

`bash run.sh all` 编译一次示例程序，每次调用 `check_output` 都会按传入的名字导出一份 IR。可以先用 `ls -1 *.stmt` 查看本次输出。

| 实验 | 文件名 | 份数 | 建议先比较的内容 |
| --- | --- | ---: | --- |
| [双程整数平均](#blur2012) | `blur2012_*.stmt` | 5 | 整图、内联、分块、向量化、并行怎样改变循环 |
| [五种调度](#schedule2013) | `schedule2013_*.stmt` | 5 | 写入点数相同时，整图和滑窗各保留多少行 |
| [循环降低](#lowering) | `lowering_*.stmt` | 3 | `allocate` 和 `produce` 分别落在哪一层 |
| [解析模型](#mullapudi2016) | `mullapudi2016.stmt` | 1 | 条带任务的生产位置与分配高度 |
| [树搜索](#adams2019) | `adams2019.stmt` | 1 | 横向分块与栈上数组的大小 |
| [反向计算](#gradient) | `gradient_*.stmt` | 4 | 自动微分生成的导数，以及三种手写方案何时保存前向值 |

一共 19 份。想单独研究编译器怎样安排循环，建议先看 `lowering_*.stmt`。`schedule2013` 的部分候选还开启了 `trace_stores()`，里面会出现用于统计写入的跟踪代码。

### 5. 从调度语句继续看到机器指令

以自动调度为例，可以先在 `.schedule.txt` 找 `compute_at`，再到 `.stmt` 找 `produce`，检查选中的位置怎样变成了循环。继续往下，LLVM 后端还会对这些计算做优化和指令选择。

| 文件 | 所处层次 | 适合回答的问题 |
| --- | --- | --- |
| `halide_demo.cpp` | C++ 源码 | 算法、手工调度和验证方法怎样定义 |
| `.schedule.txt` | 插件返回的调度语句 | 自动调度器选择了哪些拆分、并行和向量化操作 |
| `.stmt` | 降低后的 Halide IR | 实际生成的循环、缓冲和索引如何组织 |
| `.ll` | 文本形式的 LLVM IR | 计算和向量操作怎样表示给后端 |
| `.s` | 目标平台汇编 | 后端为这台 CPU 选择了哪些指令 |
| `.o` | 可重定位目标文件 | 哪些编译结果可以交给链接器使用 |

本例只主动导出 `.stmt` 和两个自动调度器的 `.schedule.txt`。脚本还会生成可执行文件 `halide_demo`。表中的 `.ll`、`.s` 和 `.o` 是可另行导出的形式，运行 `all` 时不会逐个写入磁盘。若想分析 ARM 上的 NEON 或 SVE 指令，需要针对相应的 ARM 目标生成汇编。这里实测的 `get_host_target()` 选择了 x86-64。

## blur2012

### 实验 00　两趟分别取整，能否改成最后除以 9

![图 3 整数平均的两条参考计算与五种 Halide 调度](assets/box_blur/03-blur2012.png)

*图 3　左边两条路径比较舍入规则，右边五种实现都与中间的逐趟取整参考值比较。*

`run_blur2012` 在 `main` 创建浮点图之前就被调用。它自己生成一幅 `513×97` 的 UInt16 图，像素为 `(5*x + 13*y + x*y) % 1024`。这些样本只占 10 位，三点和最多是 `3069`。第一趟整除 3 后，每个中间值又回到 0 到 1023，第二趟的三点和也能放进 UInt16。

这个公式在左上角给出的几个整数恰好就是前面表格里的 0、5、13、19。这一次不用除以 64。沿用刚刚算出的三行和，逐步对比两种算法。

```text
逐趟取整     5 // 3 = 1      5 // 3 = 1      45 // 3 = 15
             (1 + 1 + 15) // 3 = 5

最后取整     (5 + 5 + 45) // 9 = 6
```

`//` 表示非负整数除法。前两行各舍掉了余数 2，后面再相加时已经找不回它们。运行时第一行统计的就是有多少个坐标出现这种差异。

```text
对每个输出坐标 (x, y):
    total = 0
    sum_of_means = 0
    对 y-1、y、y+1 三行:
        row = 该行在 x-1、x、x+1 的三个值之和，取值前限制坐标
        total += row
        sum_of_means += row // 3
    expected[y][x] = sum_of_means // 3
    若 expected[y][x] 与 total // 9 不等，different 加 1

对每个候选调度:
    重新建立 IntegerMean 版本的 BoxBlur
    只给本次函数图施加该调度
    check_output(本次名称, 本次流水线, expected)
```

| `blur2012_` 后缀 | 具体执行方式 | 打开 `.stmt` 要找什么 |
| --- | --- | --- |
| `root` | 先生产全部横向值，再遍历输出 | `allocate blurx` 的高度含 `H+2` |
| `inline` | 生成一个输出时直接展开三次横向表达式，保留各次整除 | 找不到独立的 `allocate blurx` |
| `tile` | 每个 `256×32` 输出块单独准备横向值，再消费 | 完整块的 `uint16 * 256 * 34` |
| `tile_simd` | 两个阶段沿水平方向每组处理 8 个元素 | `ramp` 所表示的一组连续下标 |
| `tile_parallel` | 保留向量化，把外层条带 `yo` 分给并行任务 | `halide_do_par_for` 和任务函数 |

看 `schedule_tile` 时，先把 `xo`、`yo` 理解为块的编号，`xi`、`yi` 是块内的列和行。`blur.horizontal.compute_at(blur.output, xo)` 把生产位置放到横向外块循环里。完整块对应以下伪代码。

```text
对每个 32 行条带 yo:                         # 最后一档允许多个 yo 并行
    对条带内的每个 256 列分块 xo:
        确定本块有效宽度 w 和高度 h
        先算 w × (h+2) 个横向平均值
        再从这块临时数组中读相邻三行，写出 w × h 个结果
        结束本块，临时数组可以回收
```

满块横向缓冲占 `256×34×2=17,408` 字节，即 17 KiB。`513=2×256+1`，`97=3×32+1`，恰好在右边、下边各留一个尾部。`GuardWithIf` 用条件保护有效范围。最后一块只有一个输出点，也仍需三行横向结果。

```bash
rg -n 'allocate blurx|produce blurx' blur2012_{root,inline,tile}.stmt
rg -n -m 2 'ramp\(' blur2012_tile_simd.stmt
rg -n 'halide_do_par_for' blur2012_tile_parallel.stmt
```

本次 `two_pass_vs_div9=342`。五档各核对 `513×97=49,761` 个输出，`max_abs_error` 都为 0。342 记录两种公式的分歧，五个零说明调度都保留了原先的舍入顺序。

## schedule2013

### 实验 01　能不能只生产一次横向结果

![图 4 内联统计源码引用，其他四种调度统计写入并与几何预测对照](assets/box_blur/04-schedule2013.png)

*图 4　五个分支都要校验输出。只有真实生成了中间值写入的分支才启用写入跟踪。*

从这里起，输出尺寸换成 `127×93`。把 `x` 固定在某一列，连续看三行。假设当前任务从第 8 行开始。

| 当前输出 | 依赖的 `blurx` 行 | 保留旧值后需要新增的行 |
| --- | --- | --- |
| 第 8 行 | 7、8、9 | 7、8、9 |
| 第 9 行 | 8、9、10 | 10 |
| 第 10 行 | 9、10、11 | 11 |

这就是滑窗。一个任务内部连续生产 8 行输出时，先准备 3 行，再补 7 行，一共生产 10 行。若另一个任务从第 16 行开始，它会重新准备 15、16、17 行，其中 15 和 16 已被前一个任务用过。两个任务各存一份，就可以独立启动。

```text
root           先算全图横向结果，再算所有输出
inline         对每个输出点展开三行横向表达式
window         整幅图从第一行开始，保留窗口，逐行补算
tile           按 32×32 分块，每块先算齐所需横向结果再输出
strip_window   按 8 行分带，带间并行，每带内部独立滑动
```

`window` 使用 `store_root().compute_at(out, y)`，缓冲跨整幅图的行循环存活。`strip_window` 使用 `store_at(out, yo).compute_at(out, yi)`，同一条带的输出行共享缓冲，不同条带各用各的。这里 `out` 是源码中 `blur.output` 的简写。

### StoreCount 到底在数什么

`trace_stores()` 让生成的代码在写入 `blurx` 时触发事件。`StoreCount` 继承 `JITUserContext`，把回调交给 `realize`。回调只处理指定生产者的写事件，遇到一次写多个元素的事件就累加对应的 `lanes`。多个条带可能同时更新计数，所以用原子加法。

```text
若为 inline:
    核对输出
    打印源码中对 blurx 的引用数 3 × W × H
    继续下一个候选

让 blurx 产生写入事件，计数器清零
每次收到事件:
    若是写事件且函数名等于本次 blurx 的名字:
        原子累加本次写入的元素数
带着这个计数器执行 check_output
B = 向上取整(H / 每段高度)
打印实际计数和预测值 W × (H + 2 × B)
```

每段都多生产上下各一行。横向分块的邻块会读到相同的原图列，但它们生产的 `blurx` 列互不重叠。因此在这个手工分块方案中，只需统计纵向分了多少段。

| 调度 | 纵向分段 | 预测的写入点数 | 实测写入点数 |
| --- | --- | ---: | ---: |
| `root` | 93 | 127 × 95 | 12,065 |
| `window` | 93 | 127 × 95 | 12,065 |
| `tile` | 32 + 32 + 29 | 127 × 99 | 12,573 |
| `strip_window` | 11 × 8 + 5 | 127 × 117 | 14,859 |

`inline` 只打印 `3×127×93=35,433` 次源码级引用。这里没有独立的 `blurx` 缓冲，编译器还可能消去重复表达式。引用次数、写入元素数、CPU 指令数和实际内存流量是四种计量，不能混合比较。

**源码只打印 `blurx_stores` 和 `predicted`，没有对相等性做断言。** 如果以后修改了分块方式，看到 `checked` 通过还要再核对这两列。特别注意 `root` 和 `window` 都写了 12,065 个元素，究竟有多少行同时占用空间，还得看下一节的分配位置。

## lowering

### 实验 03　把计算位置和存储位置翻译成循环

![图 5 整图、整带、带内滑窗的生产时机和行槽数对比](assets/box_blur/05-lowering.png)

*图 5　从上往下读每一列。三列固定相同的输出分带、并行和向量宽度，只调整横向阶段。*

上个实验的 `window` 是全图滑窗。这里的 `lowering_window` 是**带内滑窗**，对应上个实验的 `strip_window`，还增加了横向向量化。仅凭相同的文件后缀容易把两者弄混。

`schedule_output` 先将 `y` 分成外层条带 `yo` 和内部行号 `yi`，每带 8 行，`yo` 并行。输出和横向阶段都沿 `x` 方向每组处理 8 个元素。回到 [`.stmt` 的读法](#怎样读懂-stmt-文件)，这次把三份文件并排看。下面摘自 `run_lowering`，三个分支每次只执行一个。

```cpp
if (mode == "root") {
    blur.horizontal.compute_root();
} else if (mode == "strip") {
    blur.horizontal.store_at(blur.output, yo).compute_at(blur.output, yo);
} else {
    blur.horizontal.store_at(blur.output, yo).compute_at(blur.output, yi);
}
```

`store_at` 决定缓冲在哪一层建立，`compute_at` 决定在哪一层生产。后两档都把存储放在 `yo`，只把计算位置从 `yo` 移到 `yi`，循环就有了下面的区别。

```text
root:
    分配全图横向缓冲，生产逻辑行 -1 到 93
    并行处理各条带，读取已经算好的相邻三行

strip:
    并行处理每个条带 [b, b+h):
        分配 h+2 行
        生产 b-1 到 b+h 的横向结果
        对带内每行 y，读三行并写出 out

window:
    并行处理每个条带 [b, b+h):
        分配循环使用的行槽
        对带内每行 y:
            首行生成 y-1、y、y+1，之后只补 y+1
            用对应的三个槽生成 out 的第 y 行
```

上面的伪代码概括逻辑行为。编译器还会拆出尾部、循环开头和结尾等分支。用下面两条命令对照实际的 `.stmt`。

```bash
rg -n 'allocate blurx|produce blurx|\.yi,|halide_do_par_for' lowering_*.stmt
rg -n -m 2 '% 4' lowering_window.stmt
```

三份文件中，整图和完整条带的分配语句分别如下。单独看 `allocate` 能算出数组尺寸，再结合语句所在的函数和循环，就知道哪些输出共享这块存储。

```text
lowering_root.stmt
allocate blurx[float32 * out.extent.0.required * (out.extent.1 + 2)]

lowering_strip.stmt
allocate blurx$1[float32 * out$1.extent.0.required * 10]

lowering_window.stmt
allocate blurx$2[float32 * out$2.extent.0.required * 4]
```

| 方案 | 分配与生产的位置 | 单份横向缓冲 | 字节数 |
| --- | --- | --- | ---: |
| `root` | 并行任务启动前分配并生产，所有条带共享 | 127 × 95 × 4 | 48,260 |
| `strip` | 每个完整条带分配一份，在 `yi` 循环前生产 | 127 × 10 × 4 | 5,080 |
| `window` | 每个条带在 `yi` 外分配，在 `yi` 内逐行生产 | 127 × 4 × 4 | 2,032 |

这里按 FP32 每个元素 4 字节计算。`strip` 的 5 行尾带只需要 7 行横向结果。后两种方案允许多个条带同时运行，每个活跃任务都有自己的缓冲，表中单份大小不能直接当作整个程序的峰值内存。

举个槽位复用的例子。将行号按 4 取模，第 7、8、9 行使用槽 3、0、1。第 10 行进入槽 2，第 11 行又写入槽 3。覆盖发生时已没有当前或未来输出需要第 7 行。三行是计算一行输出的依赖宽度，四个槽是这次编译器选定的实现。

对一个完整条带，`strip` 和 `window` 都会生成 10 行。前者一次性留住 10 行，后者把生产分散到 8 次消费之前。`check_output` 只验证两者的输出是否相同，行槽数要由读者从 IR 核实。

## mullapudi2016

### 实验 04　让插件决定在哪一层生产

![图 6 按估计尺寸和模型参数选择分组分块并核对调度和输出](assets/box_blur/06-mullapudi2016.png)

*图 6　黄色框对应一次插件调用。绿色框给出这台机器上的选择，换一个目标 CPU 时应重新查看生成文件。*

手工调度的三个实验都在程序里写明了 `compute_at` 的位置。到了 `run_autoscheduler`，代码只建立 `BoxBlur`，然后给插件描述问题。

```text
加载 Mullapudi2016 插件
建立没有手工调度的 BoxBlur
设置输入和输出的估计范围，x 为 [0,127)，y 为 [0,93)
给模型传入 parallelism=8、last_level_cache_size=262144、balance=10
对 pipeline 调用 apply_autoscheduler
如果 schedule_source 为空，报错停止
将调度写入 mullapudi2016.schedule.txt，检查写文件是否成功
对已经施加调度的 pipeline 调用 check_output
```

`parallelism` 给模型估计可利用的并行度，`262144` 字节相当于 256 KiB，`balance` 参与计算与访存的权衡。输入的 `set_estimate` 与输出的 `set_estimates` 给出常见的坐标范围。实际执行尺寸仍由 `realize` 确定，模型参数也没有把运行时线程数锁定为 8。

```bash
cat mullapudi2016.schedule.txt
rg -n 'allocate blurx|produce blurx|\.y_i,|halide_do_par_for' mullapudi2016.stmt
```

先读调度文件中 `out` 的 `split(y, y_o, y_i, 8)` 和 `parallel(y_o)`。可以在纸上画出一根高 8 行、横跨全图的条带。再看 `blurx.compute_at(out, y_o)`，每个任务要先生成自己要读的所有横向结果。

以第 8 到 15 行的输出为例，横向图要覆盖第 7 到 16 行，首尾都算上共 10 行。每行 127 个 FP32，单份占 `127×10×4=5,080` 字节。实际 IR 中可找到 `allocate blurx[float32 * out.extent.0 * 10]`，与手工 `strip` 的完整条带相符。

插件输出了最终方案，程序没有导出所有候选的评分，也没有给这个模式开启写跟踪。不能直接把手工实验的 14,859 当成本次实测。特别要检查插件对尾带的处理是否与 `GuardWithIf` 相同。

## adams2019

### 实验 02　从一份搜索结果还原临时数组

![图 7 搜索扩展部分调度并评分，最后核对 8×6 输出块与 64 个横向值](assets/box_blur/07-adams2019.png)

*图 7　中间的回路概括插件内部的束搜索。示例通过一次 API 调用触发搜索，终端只报告最终方案的校验结果。*

同一个 `run_autoscheduler` 换成 Adams2019 插件，输入、边界和参考图都保持不变。把下面的伪代码分两层读。

```text
示例程序:
    设置和上节相同的尺寸估计
    选择 Adams2019，parallelism=8，beam_size=32
    result = pipeline.apply_autoscheduler(target, params)
    检查并保存 result.schedule_source
    check_output("adams2019", 已调度的 pipeline, 九点和参考图)

插件中的搜索思路（简化）:
    从尚未排完的循环树出发
    重复扩展候选，例如拆分输出循环、选择生产者位置
        提取候选特征，用代价模型评分
        根据束宽保留一批候选，继续做余下的决定
    选出完整方案并应用到流水线
```

束宽 32 控制每轮保留的候选规模。程序没有训练模型，也没有把 32 份程序逐个编译计时。用下面的命令检查这次选中的循环树。

```bash
cat adams2019.schedule.txt
rg -n 'for \(out\.s0\.x\.x|allocate blurx|produce blurx' adams2019.stmt
```

本次结果中有四处需要连起来读。

| 调度片段 | 如何还原循环 |
| --- | --- |
| `split(y, y, yi, 6, TailStrategy::ShiftInwards)` | 外层仍叫 `y`，每块有 6 行，块内行号叫 `yi` |
| `split(x, x, xi, 8, TailStrategy::ShiftInwards)` | 外层仍叫 `x`，每块有 8 列，块内列号叫 `xi` |
| `reorder({xi, yi, x, y})` | 从内向外给出顺序。外到内读作 `y → x → yi → xi` |
| `blurx` 的 `compute_at(out, x)` | 进入横向外块后，给整个 `8×6` 的输出块准备中间值 |

这样一块需要 `8×(6+2)=64` 个 FP32 中间值，合计 256 字节。对应的 `.stmt` 在横向外循环中出现 `allocate blurx[float32 * 64] in Stack`。与上一节的 5,080 字节相比，这是**单份横向缓冲**的差别，整体内存占用还要计入其他阶段和同时运行的任务。

再看最右边。127 列的下标是 0 到 126，最后 7 列凑不满 8 个位置。`ShiftInwards` 把最后一块起点往左挪到 119，它与上一个覆盖 112 到 119 的块共享第 119 列。内存占用更小的方案仍然可能多做一些计算。两个插件本次都通过 11,811 个输出点的比较，速度还需另外测量。

## gradient

### 实验 05　输出变了，哪个输入该承担多少

把前向滤波记成 `F`，输入为 `I`，输出为 `O=F(I)`。`run_gradient` 用 `RDom pixel` 遍历全部输出，先执行标量初始化 `loss() = 0.0f`，再通过更新定义累加 `0.5f * value * value`。于是

```text
L = ½ × Σ O(x,y)²
∂L/∂O(x,y) = O(x,y)
```

现在要回答的是，改变一个输入像素，整个损失会怎样变化。最终生成的图仍有 `127×93` 个值，每个值代表对对应输入像素的导数。

![图 8 从参考梯度和中心差分到自动微分及三种手写检查点的验证流程](assets/box_blur/08-gradient.png)

*图 8　先用两个点检查参考梯度，再把自动生成的导数和三种手写实现各自与整幅参考梯度比较。*

### 1. reference_gradient 如何沿读取路径往回加

前向一个输出读取九次，每次读取对求和结果的系数都是 1。反向就把这个输出的伴随值，也就是 `O(x,y)`，分别加到九次读取所落到的输入位置。这种从一个输出向多个位置分发贡献的写法叫 scatter。

```text
G 全部清零
对每个输出坐标 (x,y):
    对每个偏移 (dx,dy) ∈ {-1,0,1} × {-1,0,1}:
        u = clamp(x+dx, 0, W-1)
        v = clamp(y+dy, 0, H-1)
        G[v][u] += O[y][x]
```

前面看到 `O(0,0)` 读取了四次 `I(0,0)`。另外，`O(1,0)` 和 `O(0,1)` 各读它两次，`O(1,1)` 读它一次。这次固定住输入角点，枚举所有用过它的输出。

| 输出位置 | 该输出值 | 读取 `I(0,0)` 的次数 | 加回角点的贡献 |
| --- | ---: | ---: | ---: |
| `O(0,0)` | 55/64 | 4 | 220/64 |
| `O(1,0)` | 87/64 | 2 | 174/64 |
| `O(0,1)` | 135/64 | 2 | 270/64 |
| `O(1,1)` | 171/64 | 1 | 171/64 |

所以 `G(0,0)=(220+174+270+171)/64=13.046875`。如果先对坐标去重，或者用赋值替代 `+=`，这个角点就会出错。多个输出还可能同时写同一个输入位置，所以直接将这段参考循环并行化会产生写冲突。

### 2. check_finite_difference 怎样独立检查参考梯度

![图 9 两次扰动同一输入像素并恢复原值，用标量损失中心差分核对参考梯度](assets/box_blur/09-finite-difference.png)

*图 9　每个检查点要重新做两次完整前向计算。第二次扰动以保存的原值为基准。*

`reference_loss` 调用 `reference_blur` 重算浮点九点和，再用双精度累加标量损失。它不调用反向函数，因此可以检查手写的贡献累加是否正确。

```text
ε = 1 / 256
对 p ∈ {(0,0), (63,46)}:
    v = I[p]
    I[p] = v + ε
    plus = reference_loss(I)
    I[p] = v - ε
    minus = reference_loss(I)
    I[p] = v
    numerical = (plus - minus) / (2 × ε)
    如果绝对误差是 NaN 或大于 0.00001，报错退出
```

`(0,0)` 检查复制边缘的重复贡献，`(63,46)` 检查内部邻域。两处的参考梯度分别为 `13.046875` 和 `44.296875`，本次中心差分的绝对误差都是 0。程序只做这两点的数值差分，随后四次 `check_output` 才是全图比较。

### 3. 自动微分怎样和手写 gather 对上

`propagate_adjoints(loss)(input.name())` 先从标量损失反推各阶段的伴随，再按输入名取出输入导数函数。若函数未定义，程序直接抛出异常。若成功，就执行 `gradient_ad`，将导数图与上面的 `G` 比较。

剩下的三种实现改为固定一个输入坐标，主动读取所有影响它的输出，将贡献加起来后只写一次。这个方向叫 gather。为什么还能直接用 `BoxBlur`？考虑一行只有三个元素的输入，三点求和加上边缘复制可以写成矩阵乘法。

```text
[O₀]   [2  1  0] [I₀]
[O₁] = [1  1  1] [I₁]
[O₂]   [0  1  2] [I₂]
```

源图左边缘的第一个像素被取了两次，所以左上角的系数为 2。右边缘同理。这个矩阵转置后不变，纵向也有同样的性质。水平与竖直算子作用于不同维度，可以交换顺序。于是本例的 `Fᵀ=F`，有 `G=FᵀO=F(O)`。换成其他边界规则、更宽的核或非对称权重，需要重新核对转置关系。整数取整版也不能套用这个线性推导。

```text
自动微分:
    用 RDom 定义标量损失
    generated = 对 loss 求伴随，取输入对应的导数
    确认 generated 有定义，执行并逐点比较 G

手写 gather，分别使用三种前向值保留方案:
    forward = BoxBlur(复制输入边缘)
    adjoint = 对 forward.output 按 [0,W) × [0,H) 复制边缘
    backward = BoxBlur(adjoint)
    给 backward.output 设置 8 行条带、并行和向量化
    决定 forward.output 是重算、整图保存，还是按带保存
    执行 backward.output 并逐点比较 G
```

`forward.output` 是一个函数，代码在这里显式传入 `{{0,width},{0,height}}`，限定作为伴随图使用时的有效范围。否则在角点回读 `out(-1,0)`，可能会把原滤波公式延伸到图外求值，和重复读取已经算好的 `out(0,0)` 含义不同。

### 4. 检查点究竟保留了谁

前几个实验关注 `blurx` 能存多久。这里要看的是前向输出 `out`，它现在被反向的 `grad` 读取。以下四份文件中，第一份来自自动微分，另外三份来自同一份手写 gather。

| 文件 | 反向计算时怎样取得值 |
| --- | --- |
| `gradient_ad.stmt` | Halide 生成输入导数，检查 `produce input_d` 一类的函数名 |
| `gradient_inline.stmt` | 把前向表达式内联到反向计算，没有独立的 `allocate out` |
| `gradient_root.stmt` | 在并行梯度任务启动前准备整张前向结果 |
| `gradient_tile.stmt` | 在每个反向 `yo` 任务内准备本带需要的 `out`，内部完整条带需要 10 行 |

```bash
rg -n -m 2 'produce input_d' gradient_ad.stmt
rg -n 'allocate out|produce out|halide_do_par_for' gradient_{inline,root,tile}.stmt
```

这里的 `tile` 指反向计算中的 8 行条带。第一节里的 `blur2012_tile` 才是 `256×32` 的二维输出块。比较不同实验时，先确认名字指的是哪个阶段、哪个循环。

## 怎样自己核对结果

整套 `all` 会留下 19 份 `.stmt` 和两份 `.schedule.txt`。五份整数输出各核对 49,761 个值，其余十四份各核对 11,811 个值。本次 19 次比较的 `max_abs_error` 均为 0。若想复核手算的单点值，可在调试器里停在 `check_output` 的 `pipeline.realize` 返回之后，查看 `actual` 和 `expected`。也可以在自己的临时副本中、`float max_error = 0;` 之前加上这段打印，重新编译后运行对应模式。

```cpp
std::cout.precision(12);
std::cout << name << " samples " << +actual(0, 0) << " "
          << +actual(1, 1) << " " << +actual(63, 46) << '\n';
```

下面是加入打印后抽查的值，原程序默认只输出统计信息。

| 抽查对象 | `(0,0)` | `(1,1)` | `(63,46)` |
| --- | ---: | ---: | ---: |
| `blur2012` 五种调度的整数平均 | 5 | 19 | 739 |
| `schedule2013` 五种调度的浮点九点和 | 0.859375 | 2.671875 | 4.921875 |
| `gradient` 的自动微分及三种手写实现 | 13.046875 | 26.875 | 44.296875 |

如果自己的结果有出入，可以从症状回到最小的一段代码。

| 现象 | 优先检查 |
| --- | --- |
| 整数结果有些像素只差 1 | 先手算左上角，检查两次 `finish` 是否都保留了整除 |
| 只有边缘出错 | 核对 `repeat_edge`、`clamp` 和边界重复读取次数 |
| `checked` 通过，但写入量不符 | 核对段数、尾部策略、跟踪的函数名和 `event->lanes` |
| 中间值生产次数一样，缓冲却不同 | 画出 `allocate` 和 `produce` 相对于 `yi` 的位置，检查环形索引 |
| 参考梯度在角点出错 | 核对四个输出贡献的权重 `4、2、2、1`，检查累加和扰动后的输入恢复 |
| 自动调度结果和本文不同 | 先核对目标 CPU、插件版本和尺寸估计，再读自己生成的调度与 IR |

## 方案总结

双程模糊先沿行计算，再沿列组合。在这份代码里，**前向结果是否正确、横向结果一共写多少次、同时需要保留几行**，分别由三种证据回答。用参考图和 `check_output` 查第一项，用 `StoreCount` 查第二项，用 `.stmt` 的分配与索引查第三项。

理解了这个区别，六个实验就能连起来。先固定舍入和边界，再从整图、内联、分块与滑窗中选择复用方式。自动调度器替你选择循环，生成文件让你检查它选了什么。到了反向计算，生产者从 `blurx` 换成了前向的 `out`，仍然要决定中间值保留多久、在哪一级重算。若要判断哪种方案在目标设备上更快，还需要单独做计时实验。
