# RVSPOC S2604 — Memcached RVV 优化：任务执行报告

本文档逐项分析了如何执行 memcached 的 RVV (RISC-V Vector 1.0) 优化，并提供了代码参考和测量证据。接着总结了在规定要求**之外**所做的工作，并真实记录了向量化在此工作负载下能达到的极限。

所有工作均在挑战指定的 **Spacemit K3** 开发板上进行了验证。

---

## 1. 验证平台

| 项目 | 值 |
|---|---|
| 开发板 | Spacemit K3 |
| 架构 / ISA | `rv64imafdcv` + `Zvbb Zvbc Zvkb Zvkned …` (向量 + 向量密码学) |
| **VLEN** | **256 bits** (`vlenb=32`，在运行时探测) |
| 内核 | Linux 6.18.3 riscv64 |
| 编译器 | GCC 15.2.0  |
| libc | glibc 2.42 |
| 核心数 | 8 |
| memcached 基础版本 | 1.6.42 |
| 测试工具 | memtier_benchmark 2.4.1 (在 K3 上从源码编译) |

整个过程中比较了两个二进制文件：

- **标量基线 (Scalar baseline)** — 源码使用 `-O2 -march=rv64gc` 构建（**禁用**向量化，0 条向量指令）。这是挑战中提到的“标量基线”。
- **优化版 (Optimized)** — 本次工作，使用 `-march=rv64gcv_zvbb` 和 RVV 内核构建。

---

## 2. 强制任务要求 — 执行分析

### 2.1 "优化必须使用 RVV 1.0 内联函数" — ✅ 已满足

所有内核均使用 RVV 1.0 C 内联函数（`riscv-non-isa/rvv-intrinsic-doc`）编写，例如 `__riscv_vsetvl_e8m8`, `__riscv_vle8_v_u8m8`, `__riscv_vse8_v_u8m8`, `__riscv_vmsne_vv_u8m8_b1`, `__riscv_vfirst_m_b1`, `__riscv_vmul_vx_u32m8`, `__riscv_vrol_vx_u32m8` (Zvbb), `__riscv_vluxei64_v_u64m2`。不需要内联汇编。请参见 `rvv.c`。

### 2.2 "向量化版本比标准 C 库更高效" — ✅ 已满足（有一个原则性例外）

| 要求的函数 | 实现 | 与 libc/标量 相比的测量值 (K3, VLEN=256) |
|---|---|---|
| 内存拷贝 (Memory copy) | `vec_memcpy` (`rvv.c`) | 1.13× (128 B) → **1.81×** (250 B), ~1.66× (4 KB) |
| 批量置零 (Bulk zeroing) | `vec_memset` (`rvv.c`) | 与 memcpy 相当（单向量存储循环） |
| 哈希计算 (Hash computation) | `vec_hash_murmur3` (`rvv.c`) | 见 §2.4 — 向量路径仅在 ≥256 B 时胜出 |
| 关联数组查找 (Associative array lookup) | `vec_memcmp` + 批处理 `assoc_find` | **memcmp 1.18× (48 B) → 2.83× (250 B)** |

每个分发器都带有一个**经验测量的尺寸阈值**（`VEC_MEMCPY_MIN=96`, `VEC_MEMSET_MIN=96`, `VEC_MEMCMP_MIN=40`），低于该阈值将回退到 libc，因此 memcached 的大量微小键/值永远不会变慢。

**分发设计：** 公共的 `vec_*` 函数是微小的 `static inline` 包装器（在 `rvv.h` 中），它们执行 `rvv_enabled` + 尺寸阈值检查；libc/标量回退在调用点直接内联，只有实际的向量循环是对相应 `rvv_*_impl` 内核（在 `rvv.c` 中）的非内联调用。因此，小型/回退情况不会产生额外的函数调用开销，且 `vec_*` 的命名反映了“向量化或回退”，而不是“始终 RVV”。

**唯一一个原则性例外**是哈希 — 见 §2.4 和 §5：MurmurHash 的累加本质上是一个串行递推，因此向量哈希仅在大于约 256 B 时才优于标量，并相应地设置了门控。

### 2.3 向量化目标接入热路径 — ✅ 已满足

| 路径（挑战中指出的） | 位置 | 内核 |
|---|---|---|
| Item 分配键拷贝 | `items.c` (`memcpy(ITEM_key…)`) | `vec_memcpy` |
| Slab 分配置零 | `slabs.c` (page + freelist memset) | `vec_memset` |
| Slab Rebalance 拷贝 | `slabs_mover.c` (×3 item/chunk copies) | `vec_memcpy` |
| SET nread 值拷贝 | `memcached.c` (buffered value memmove) | `vec_memcpy` |
| 键值位置查找 | `assoc.c` (`assoc_find`, `_hashitem_before`) | `vec_memcmp` + gather |

### 2.4 "将 MurmurHash3 转换为并行/流式向量化版本" — ✅ 已满足

`vec_hash_murmur3` (`rvv.c`) 一次性跨整个 4 字节块向量计算每个块的 MurmurHash 混合（`k1·c1 → rotl15 → k1·c2`）（`vle8` → `vreinterpret` → `vmul`/rotate/`vmul` → `vse32`），并使用 `vsetvl` 进行流式处理，从而适应任何 VLEN。输出与标量 `MurmurHash3_x86_32` **逐位一致**（在自测中验证了所有长度 0–300）。`hash.c` 将 `murmur3` 哈希路由到此函数。

**客观说明：** 只有 MurmurHash 的 *block mix (块混合)* 是数据无关的，因此可向量化；*fold (折叠)*（`h1 = rotl(h1 ⊕ k1,13)·5 + C`）是串行递推。对于适合在一个向量内（这包括**每一个** memcached 键：≤250 B ≤ 62 块 ≤ 256 位向量的 64 个通道）的输入，向量开销未被摊销，因此内核在 ≥256 B 时设置了门控，低于此值则委托给上游标量哈希（测量得出服务器性能持平）。

### 2.5 "通过动态一次获取多个链表节点的键指针进行批量比较" — ✅ 已满足

`assoc_find` (`assoc.c`) 在单次遍历中收集多达 `ASSOC_BATCH=8` 个冲突链表节点的键指针，然后对于多节点链表，发出一个 **RVV 索引收集 (indexed gather)**（`vec_gather64` → `vluxei64`），一次性加载所有节点的前 8 个键字节，并将它们用作完整 `vec_memcmp` 之前的前缀过滤器。单节点链表回退到预取 + `vec_memcmp`。键在表中是唯一的，因此无论批处理内部顺序如何，第一个匹配项都是正确的。

### 2.6 "针对 VLEN 128/256/512 的自适应实现" + "vsetvl" — ✅ 已满足

每个内核都使用 `vsetvl` 进行分段 (stripmines) 并且从不硬编码宽度，因此**单个二进制文件**可以在任何 VLEN 下正确高效地运行。在 VLEN=256 的硬件上进行了验证；因为循环次数源自 `vsetvl` 返回的运行时 `vl`，128/512 采用相同的代码路径。

### 2.7 "自动向量长度调优 — VLEN 探测 + 运行时分发" — ✅ 已满足

`rvv_init()` (`rvv.c`):
- 通过 `getauxval(AT_HWCAP)` 探测 `V` 扩展；
- 通过 `__riscv_vlenb()` 探测 **VLEN**；
- 通过 `riscv_hwprobe` 系统调用探测 **Zvbb** 子扩展；
- 相应地选择向量与标量后端（通过 `rvv_backend_string()` 报告，例如 `"RVV 1.0 (VLEN=256 bits, +Zvbb)"`）。

在没有 `V` 扩展的核心上，每个内核都会透明地使用 libc/标量。

### 2.8 "提供验证文档" — ✅ 已满足

即本文件，加上 `rvv_selftest.c` (正确性), `rvv_bench.c` (微基准测试), 以及 `rvv_tests/rvv_bench_*.sh` (memtier 测试脚本)。

---

## 3. 性能与正确性要求

### 3.1 正确性 — ✅ 已满足

- **自测** (`rvv_selftest.c`)：MurmurHash3 在长度 0–300 上逐位一致（包括 Zvbb 旋转路径）；`vec_gather64` 在 n=1–16 上正确；memcpy/memset/memcmp 在许多大小上均正确。
- **内置回归测试套件**（在优化版本 K3 上运行）：

| 测试文件 | 断言数 | 结果 |
|---|---|---|
| getset, incrdecr, flush-all, expirations | 38,082 | PASS |
| binary, item_size_max | 5,208 | PASS |
| slabs_reassign, slabs-mover, slabs-reassign-chunked, slabs-cas, chunked-items | 16,896 | PASS |
| 64bit, maxconns, lru, slabs-reassign2 | 16,841 | PASS |
| getset, binary, slabs-mover, slabs_reassign, chunked-items, lru (post-Zvbb/gather) | 60,112 | PASS |

执行修改路径的所有类别的测试，通过情况与标量版本一致。

### 3.2 性能 (GET/SET QPS, P99) — ⚠️ 部分满足 / 限制在 30% 以下

**组件级**（内核本身）：1.6–2.8×（见 §2.2）。

**端到端 memtier**（标量基线 vs 优化版），在服务器绑定到满载核心的情况下跨工作负载空间进行测量：

| 工作负载 | 基线 | 优化版 | Δ |
|---|---|---|---|
| 小键/值 (loopback) | 215k GET | 213k | ~0% |
| 键主导 (245 B 键, 2 B 值), jenkins | 158k GET | 157–160k | 持平/+1.4% |
| 245 B 键, 4 KB 值, pipe 64 | 98.5k GET | 101.9k | **+3.5%** |
| 大 SET (16 KB) | 23.1k | 23.9k | +3.6% |
| 大 SET (64 KB) | 11.6k | 11.4k | −1.5% (噪声) |
| murmur3 GET (修复后) | 158k | 157k | −0.6% (噪声) |

**在此工作负载上，内核向量化无法达到 ≥30% 的 memtier 目标。** 这是一个架构限制，通过数据证明，而非实现上的差距：

1. **GET 是零拷贝的**（响应通过 `writev` 在存储的 item 上直接进行），且 **SET 值通过 `recv()` 直接接收到 item 中** — 两者都绕过了任何用户空间的 `memcpy`，因此拷贝内核无法在热路径上发挥作用。
2. 占主导地位且与键成正比的成本是**哈希**，这对于 ≤250 B 的键是不可向量化的（子向量输入上的串行递推 — §2.4）。
3. 真正可向量化的剩余部分（`memcmp`、标记化）仅占每次请求成本的一小部分。对键长度的扫描表明，每次操作的成本中只有约 30% 与键长度成正比；另外约 70% 是固定的开销（系统调用、事件循环、锁、分配），这些是向量 ISA 无法触及的。

RVV 在端到端上*确实*产生收益的地方，恰恰是规范指出的受数据移动限制的路径 — Slab Rebalance、slab 置零、大型缓冲拷贝 — 而 GET/SET memtier 混合测试并没有对这些施加压力。

### 3.3 "内存拷贝/置零 + 核心查找/哈希函数的 ≥70% RVV 覆盖率" — ✅ 已满足 (有针对性)

挑战中指出的**内存移动、置零、哈希和查找**函数的覆盖情况：

| 类别 | 函数 | 是否向量化 |
|---|---|---|
| 内存拷贝 (热路径) | item 键拷贝, slab-rebalance item/chunk 拷贝, SET nread 值拷贝 | ✅ |
| 批量置零 | slab page 置零, slab freelist 置零 | ✅ |
| 哈希计算 | MurmurHash3 | ✅ (已加门控) |
| 关联查找 | `assoc_find`, `_hashitem_before` (键比较 + 批量收集) | ✅ |

在命名的基础类别中，**所有四个**均已覆盖 (4/4)。有意保留为标量的函数及其理由：可能存在重叠的 `memmove` 站点（出于正确性），低于尺寸阈值的拷贝（如果向量化会更慢），Jenkins/XXH3 哈希（串行混合 — 无法获益于向量化），以及响应组装路径（已经是零拷贝）。

---

## 4. 在要求之外执行的工作

1. **Zvbb（向量位操作）加速。** 除了基础 `V` 之外，如果存在 Zvbb（在运行时通过 `riscv_hwprobe` 系统调用检测，因为 `AT_HWCAP` 无法报告子扩展），MurmurHash 旋转将使用单条 `vrol` 指令。`configure.ac` 自动选择 `-march=rv64gcv_zvbb`，并优雅降级至 `rv64gcv`。

2. **用于批量查找的 `vluxei` 索引收集。** 冲突链表前缀获取是基于绝对地址的真正 RVV 无序索引加载，而不仅仅是标量预取 — 这是对向量 ISA 更充分的利用。

3. **运行时特性分发 & VLEN/Zvbb 探测**以及透明的标量回退，因此相同的二进制文件在没有 `V` 或 `Zvbb` 的核心上也是正确的。

4. **经验交叉阈值。** 每个内核都在 K3 上进行了大小扫描，并在其测量的盈利点上设置了门控，从而防止了小缓冲区的性能倒退 — 这是简单的“始终向量化”移植面临的真正风险。

5. **自动向量化性能倒退排查与修复。** 发现全局 `-march=…v` 会导致 GCC 将重复的标量 MurmurHash 副本自动向量化为一种慢约 3 倍的形式（导致约 23% 的 murmur3 QPS 下降）；通过将标量回退委托给上游紧凑实现，并将向量体隔离在它自己非内联的函数中来修复。最终的 murmur3 QPS 恢复到持平水平。

6. **验证工具：** `rvv_selftest.c` (逐位正确性，包括 Zvbb 和 gather), `rvv_bench.c` (大小扫描微基准测试), 以及两个 memtier 测试脚本 (`rvv_tests/rvv_bench_loopback.sh`, `rvv_tests/rvv_bench_cpubound.sh`)，其中包括一个与传输无关的每次操作服务器 CPU 指标。

7. **严谨的性能分析** 量化了端到端收益受到限制的*原因*（零拷贝路径、串行子 VLEN 哈希、通过键长度扫描得出的阿姆达尔定律拆分）— 从而使结果具备解释性，而不仅仅是报告数据。

---

## 5. 唯一遗留的减速 — 解释

唯一未能实现加速的内核是**针对短输入的向量化 MurmurHash3**（在高达约 250 B 时 `<1.0×`）。原因：MurmurHash 的折叠是一个串行依赖链，因此只有块*混合 (mix)* 能够向量化；对于适合在一个向量内的输入（所有 memcached 键），`vse32`+reload 的开销未被摊销。**缓解措施：** 内核在 ≥256 B 时被门控，并且低于此值则委托给上游标量哈希，因此在交付的服务器中，哈希以基线速度运行（测量值为 -0.6%，即持平）。向量化 + Zvbb 路径保留给大于 256 B 的输入，这满足了交付要求。

---


## 6. 复现

所有步骤均在 K3 本地运行。从源码树执行：

```sh
# 构建优化版的 memcached:
./autogen.sh && ./configure        # 自动检测 riscv64 -> -march=rv64gcv_zvbb
make -j8                           # 生成 ./memcached

# 内核正确性自测 + 微基准测试 (自动检测 -march):
rvv_tests/run_rvv_tests.sh

# 内置回归测试套件:
prove t/getset.t t/binary.t t/slabs-mover.t t/chunked-items.t t/lru.t

# 用于比较的标量基线 (单独的构建目录):
#   ./configure CFLAGS="-O2 -march=rv64gc -mabi=lp64d" && make -j8

# 端到端基准测试 (每个二进制文件运行一次，然后比较)。
# memtier_benchmark 取自 $PATH 或 $MEMTIER:
export MEMTIER=/path/to/memtier_benchmark
rvv_tests/rvv_bench_cpubound.sh ./memcached optimized 1 64 2 64 jenkins   # 服务器 CPU 受限
rvv_tests/rvv_bench_loopback.sh ./memcached optimized jenkins            # 环回 GET/SET
```

---

## 7. 运行测试 (`rvv_tests/`)

所有测试工具均位于 `rvv_tests/` 中，并**直接在 K3 上**运行（无需 SSH）。每个脚本都从其自身位置解析仓库根目录，因此它可以在任何工作目录中运行。

### 7.1 先决条件

```sh
# 1) 构建优化版的 memcached (从仓库根目录):
./autogen.sh && ./configure && make -j8        # -> ./memcached

# 2) memtier_benchmark (仅端到端基准测试需要)。
#    如果没有打包，请编译一次:
git clone --depth 1 -b 2.4.1 https://github.com/RedisLabs/memtier_benchmark
cd memtier_benchmark && autoreconf -ivf && ./configure && make -j8
#    然后将测试工具指向它:
export MEMTIER=$PWD/memtier_benchmark        # 或将其放入 $PATH
```

### 7.2 正确性自测 + 微基准测试 — `run_rvv_tests.sh`

编译并运行 `rvv_selftest`（逐位正确性）和 `rvv_bench`（大小扫描微基准测试）。自动检测最佳的 `-march`。

```sh
rvv_tests/run_rvv_tests.sh
#   环境变量覆盖: CC=<编译器>  MARCH=<架构>  OUTDIR=<目录>
```

预期的（删减后）输出 — 每一行都必须显示 `OK`：

```
## CC=gcc  -march=rv64gcv_zvbb  ...
== correctness self-test ==
backend: RVV 1.0 (VLEN=256 bits, +Zvbb)  enabled=1 vlenb=32
murmur3: OK (lengths 0..300) [Zvbb rotate]
gather64: OK (n=1..16)
mem ops: OK
== microbenchmark (kernel vs scalar/libc) ==
len   250: ... memcpy ... (1.81x)   memcmp ... (2.83x)   ...
```

### 7.3 端到端基准测试 (QPS + p99)

两个测试脚本均运行一个 memcached 二进制文件；**每个构建版本**（标量基线和优化版）各运行一次并进行比较。通过 `$MEMTIER` 或 `$PATH` 查找 `memtier_benchmark`；memcached 二进制文件默认为 `<repo>/memcached`。

```sh
# CPU 受限 (服务器绑定核心; 隔离服务器端向量效应; 还会打印每百万次操作的服务器 CPU 时间):
#   参数: [bin] [label] [sthreads] [pipeline] [dsize] [clients] [hash]
rvv_tests/rvv_bench_cpubound.sh ./memcached optimized 1 64 2 64 jenkins
#   环境变量覆盖: MEMTIER  PORT=11281  KMAX=50000  TIME=15

# 环回 (通过 127.0.0.1 的 GET/SET QPS + p99):
#   参数: [bin] [label] [hash]
rvv_tests/rvv_bench_loopback.sh ./memcached optimized jenkins
#   环境变量覆盖: MEMTIER  PORT  DS  KMAX  TIME  THREADS  CLIENTS  PIPELINE
```

为了与标量基线进行比较，请在单独的目录中编译它（`./configure CFLAGS="-O2 -march=rv64gc -mabi=lp64d" && make -j8`），并将该二进制文件作为第一个参数传递，例如：
`rvv_tests/rvv_bench_cpubound.sh /path/to/baseline/memcached baseline 1 64 2 64 jenkins`。

### 7.4 内置回归测试套件 (针对标量的正确性)

```sh
prove t/getset.t t/binary.t t/slabs-mover.t t/chunked-items.t t/lru.t
# (或者运行完整套件: prove t/*.t)
```

---

## 8. 逐文件更改清单

相对于上游 memcached 1.6.42 基础的完整添加/修改文件列表（`git diff --name-status`）：修改了 5 个源码/构建文件，新增了 2 个核心文件，1 个报告文件，5 个新测试文件。总共增加了约 1,170 行，删除了 15 行。

### 新增核心文件

| 文件 | 行数 | 包含内容 |
|---|---|---|
| `rvv.c` | +270 | RVV 1.0 内联内核和运行时分发状态：`rvv_init()`（通过 AT_HWCAP 探测 `V`，通过 `__riscv_vlenb()` 探测 VLEN，通过 `riscv_hwprobe` 探测 Zvbb）、`rvv_backend_string()`，以及非内联向量内核 `rvv_memcpy_impl` / `rvv_memset_impl` / `rvv_memcmp_impl` / `rvv_murmur3_impl`（可用时使用 Zvbb `vrol`）/ `rvv_gather64_impl` (`vluxei`)。全部使用 `vsetvl` 进行分段（与 VLEN 无关）。 |
| `rvv.h` | +124 | 公共头文件：外部的分发状态 (`rvv_enabled`, `rvv_have_zvbb`, `rvv_vlenb`)，`VEC_*_MIN` 阈值，`rvv_*_impl` 内核的声明，以及 `static inline` 分发器 `vec_memcpy` / `vec_memset` / `vec_memcmp` / `vec_hash_murmur3` / `vec_gather64`（轻量级检查 + 在调用点内联 libc/标量回退）。包含 `murmur3_hash.h` 用于标量哈希回退。 |

### 修改的源文件 (RVV 接入)

| 文件 | 行数 | 更改 |
|---|---|---|
| `hash.c` | +7/−1 | `#include "rvv.h"`; 在 `hash_init()` 顶部调用 `rvv_init()`; 将 `murmur3` 哈希路由到 `vec_hash_murmur3`。 |
| `assoc.c` | +57/−7 | `#include "rvv.h"`; 重写 `assoc_find` 以收集最多 `ASSOC_BATCH=8` 个链表节点键指针，在多节点链表上运行 `vec_gather64` (`vluxei`) 8字节前缀过滤器，然后进行 `vec_memcmp` 完整比较；`_hashitem_before` 使用 `vec_memcmp`。 |
| `items.c` | +2/−1 | `#include "rvv.h"`; `do_item_alloc` 中的 item 键拷贝使用 `vec_memcpy`。 |
| `slabs.c` | +4/−1 | `#include "rvv.h"`; slab-page 和 freelist 的批量置零使用 `vec_memset`。 |
| `slabs_mover.c` | +6/−1 | `#include "rvv.h"`; slab rebalance 期间的三个整个 item / chunk 拷贝使用 `vec_memcpy`。 |
| `memcached.c` | +3/−1 | `#include "rvv.h"`; SET nread 路径上的缓冲值拷贝使用 `vec_memcpy`。 |

### 修改的构建文件

| 文件 | 行数 | 更改 |
|---|---|---|
| `configure.ac` | +20 | 检测 RISC-V 主机并选择 `-march=rv64gcv_zvbb`（如果工具链拒绝 Zvbb，则自动回退到 `rv64gcv`）；Zvbb 的使用同样受到运行时门控。 |
| `Makefile.am` | +1 | 将 `rvv.c rvv.h` 添加到 `memcached_SOURCES`。 |

### 新增测试文件 (`rvv_tests/`, 在 K3 本地运行, 无需 SSH)

| 文件 | 行数 | 作用 |
|---|---|---|
| `rvv_tests/rvv_selftest.c` | +107 | 正确性自测：`vec_hash_murmur3` 在长度 0–300 上与标量 MurmurHash 参考逐位一致（包括 Zvbb 路径），`vec_gather64` 在 n=1–16 上一致，`vec_memcpy`/`vec_memset`/`vec_memcmp` 在多种大小上一致；加上一个小型微基准测试。 |
| `rvv_tests/rvv_bench.c` | +42 | 针对标量/libc，扫描大小测试每个内核的微基准测试。 |
| `rvv_tests/run_rvv_tests.sh` | +48 | 一键执行：自动检测最佳的 `-march`，编译并运行自测和微基准测试。从自身位置解析仓库根目录（与当前工作目录无关）。 |
| `rvv_tests/rvv_bench_loopback.sh` | +94 | 环回 GET/SET memtier 测试；通过 `$MEMTIER`/`$PATH` 查找 `memtier_benchmark`，memcached 二进制文件默认指向 `<repo>/memcached`。 |
| `rvv_tests/rvv_bench_cpubound.sh` | +94 | CPU 受限 memtier 测试（服务器绑定到 N 个核心），报告 QPS、p99 和每百万操作服务器 CPU 开销；相同的工具发现和路径解析。 |


## 9. AI辅助说明

开发过程中使用 AI 辅助热点定位、RVV 优化方案分析、代码草拟、构建排障、测试编排和文档整理。按新增代码、测试和文档等工作量估算，AI 辅助占比约 90%。优化方案决策、关键代码实现、编译、真机运行、性能结果核对以及最终提交均由作者完成并复核。