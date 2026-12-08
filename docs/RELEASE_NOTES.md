## `v2.1` 更新内容：单库直编 + 纯内存 64 KiB Slab LRU

这是 `v2.x` 架构重构的首个正式发布版本：将 `zcache` 直接源码编入 `zlib-ng` 单一 `libz.so`，并全面转向**零后台线程、零临时文件、纯内存 64 KiB Slab LRU**。

### 核心改动与优势

1. **单库直编融合（Single ELF，139 KiB）**
   - 直接将 `zshim.c` + `xxhash` 编译进 `zlib-ng`（内部 `zng_real_*` 隐藏调用），彻底去掉内嵌 `libzcor` 双 ELF、`tramp.S` 跳板与 `dlopen`/`dlsym` 解析开销；
   - 移除系统原厂 `libz.so` 自动回退（`core=stock`），安装期由 `zcheck probe` 在子进程实测所有导出符号与加解密校验，不兼容则安全中止安装。
2. **零后台线程、零临时文件**
   - 彻底移除 `zcache-writer` 后台线程与磁盘匿名临时文件（无 `pthread_create`、`mmap`、`mincore`、`pwritev`、`fallocate`、`posix_fadvise` 导入），进程内零额外线程（`THREADS=1`），无磁盘写入、无 Page Cache 被系统回收造成的冷页回温抖动。
3. **1 MiB Superblock + 64 KiB Slab 直持池（默认 `max_mb=256`，可配置）**
   - 录制直接写入 64 KiB Slab 并在 `inflateEnd()` 时对整块及 `>= 32 KiB` 尾块**直接移交指针所有权**（零二次拷贝），`< 32 KiB` 小尾块打包在 Scudo Primary 范围内（`<= 65408 B`）；
   - `inflateEnd()` 单流最大卡顿毛刺从 `4.86 ~ 6.12 ms` 降至 **`24 ~ 96 µs`**（降幅 98%+）；LRU 淘汰的 Slab 直接还回内部 freelist 复用热页，淘汰重录稳态仅 **`~65.3 ms`**，峰值内存大幅下降。
4. **4 项热路径优化 & 默认配置调优**
   - `log=0` 跳过 `now_ns()` 与原子统计写；复用首块 4 KiB `XXH3_64bits` 哈希（命中/录制免重复哈希）；每线程 TLS `ctx_get` 快槽（基于 `g_ctx_epoch`）与热线程名正匹配缓存（免 `prctl`）；合并 `zs_rec` + `slabs[]` + `ck[]` + `bh[]` 为单次分配并复用 `zs_ctx` 暂存数组；
   - 默认 `max_mb=256`、`min_out=1024`、`log=1`（便于查看 `<app>/zlib_ng_zcache_stats.log` 命中与内存统计）、`threads=UnityMain`。

---

## 骁龙 8 Elite (`CPU 7` `taskset 80`) 实机对比速览

| 阶段 / 样本 | 原生 `libz 1.3.2` | Plain `zlib-ng` | `v1.8` (异步文件) | `v2.1` 整块 `malloc` 基线 | **`v2.1` 最终版 (Slab+热路径)** |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **进歌 (`506` 项 / `45.74 MiB`) · 建库 P1** | `44.16 ms` | `17.32 ms` | `22.86 ms` *(双线程)* | `34.23 ms` (`end max 1,869 µs`) | **`31.31 ms` (`end max 18 µs`)** |
| **进歌 · 命中回放 P3** | `42.46 ms` | `17.27 ms` | `1.58 ms` (`28.95 GiB/s`) | `1.39 ms` (`33.00 GiB/s`) | **`1.36 ms` (`33.71 GiB/s`)** |
| **结算 (`1,056` 项 / `149.70 MiB`) · 建库 P1** | `168.48 ms` | `57.04 ms` | `71.86 ms` *(双线程)* | `113.86 ms` (`end max 4,859 µs`) | **`102.84 ms` (`end max 24 µs`)** |
| **结算 · 命中回放 P3** | `168.32 ms` | `57.02 ms` | `4.74 ms` (`31.58 GiB/s`) | `4.37 ms` (`34.25 GiB/s`) | **`4.32 ms` (`34.69 GiB/s`)** |
| **结算 `max_mb=64` 淘汰重录 (`P1 / P3` / `VmHWM`)** | — | — | — | `114.81 / 108.01 ms` (`132.8 MiB`) | **`82.56 / 65.84 ms` (`104.2 MiB`)** |

---

## 升级注意事项

- **`zcache.conf` 变更**：`max_mb` 默认改为 `256`（进程内 RAM 上限，请勿设得过大以免占用游戏可用堆内存），`log` 默认改为 `1`；旧版 `core=`、`cold_mode=`、`persist=` 配置项已废弃并自动忽略。
- **无自动回退**：本版不再提供 `prebuilt` 包与自动回退系统原厂 `libz.so` 功能，刷入时会由 `zcheck probe` 自动阻断不兼容指令集，请按芯片选择对应包（不确定请选择 `generic`）。

---

## 刷机包选型（6 个变体）

- **`oryon`**：高通 骁龙 8 Elite (SM8750 / 8e) 首选（`-mcpu=oryon-1` + Full-LTO；**切勿刷 `oryon-sve`**）
- **`oryon-sve`**：高通 骁龙 8 Elite Gen 5 (SM8850 / 8e5)（ARMv9.2-A + SVE/SVE2）
- **`mtk-9400`**：联发科 天玑 9400 / 9400+ / 9500（`cortex-x925`，禁用 SVE）
- **`mtk-9300`**：联发科 天玑 9300 / 9300+ 及 骁龙 8 Gen 3（`cortex-x4`，禁用 SVE）
- **`mtk-armv9`**：联发科 天玑 9000 / 9200 / 8300 / 8400（ARMv9.0-A，兼容 Android 12+）
- **`generic`**：其它 ARM64 / 老机型 / 通用运行期探测兼容版（Android 9+）
