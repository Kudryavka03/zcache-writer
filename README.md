# zlib-ng zcache (`v2.1`)

单库直编融合 **`zlib-ng`** 与 **纯内存 64 KiB Slab LRU** 透明解压缓存的 Android `/system/lib64/libz.so` KernelSU 模块：
**零后台线程、零临时文件、零双 ELF 内嵌、`33.7 ~ 34.7 GiB/s` 纯内存回放。**

---

## 为什么会有这个奇怪的项目

这是一个奇怪的项目。但俗话说，它有它存在的理由。那么这个项目是为了解决什么而生的呢？

我是一名 **BanG Dream!** 玩家。在游戏里冲榜时，我需要和队友在同一个房间里不断重复打几首相同的歌曲，俗称**周回**。但即便用的是搭载**骁龙 8 Elite** 这种几乎顶尖 SoC 的 Android 平板，我在进歌和结算阶段的周回速度依旧比不过性能弱得多的苹果平板用户，经常拖慢整个房间的节奏。

于是我对邦邦（国服）做了 **Perfetto + SimplePerf** 联合真机采样与安装包静态解剖，定位出**整个 ~100 秒打歌演奏期都能稳跑 144 FPS（帧间隔 `6.9 ms`、`0` 次 GC、`0` 次 `libz`）**，所有卡顿全部集中在**进歌加载（`t = 94.35～95.76 s`）**与**打完结算（`t = 203.80～206.62 s`）**这两个切场瞬间：

### 实测剖析：邦邦进歌与结算阶段究竟在干什么、为什么这么卡？

1. **安装包资源 100% `DEFLATE` 压缩 → 每次切场都在主线程重走一遍“读包 + 解压税”**
   - 对 `BanGDream_10.1.3.apk` 的静态 ZIP 扫描显示，`assets/bin/Data/*` 下共 **`3,654` 个 Unity 2022.3.62f3c1 资源条目，其中 `3,654` 个全部采用 `DEFLATE` 压缩（`0` 个 `STORE` 无压缩条目）**。
   - iOS 端解压安装后资源直接裸存于 APFS 文件系统，而 Android 端每次切场都由 `UnityMain` 主线程顺序重读 `base.apk` 并调用 `/system/lib64/libz.so` 同步解压：
     - **进歌加载（`506` 个条目）**：读取 `5.28 MiB` 压缩数据 → 实时解压 `45.74 MiB`（`8.66×`），且在冷页缓存时会产生约 **`7,185` 页** 读入、让 `UnityMain` 同步阻塞 I/O **`55.1 ms`**；
     - **打完结算（`1,056` 个条目）**：读取 `17.34 MiB` 压缩数据 → 实时解压 `149.70 MiB`（`8.63×`，含 `28.2 MiB` 的 `global-metadata.dat`、`16 MiB` 级 Split 资源包等），用**系统原生 `libz 1.3.2`** 单解压就要耗时约 **`168 ~ 170 ms`**（结算）+ **`43 ~ 44 ms`**（进歌），中低端机型叠加掉频和 I/O 会直接拖垮至近 1 秒。
2. **主线程 `UnityMain` 重负载反序列化与资源管线（SimplePerf 采样热点）**
   - 进歌窗口（总跨度 `1,410 ms`，最大锁帧 **`368.1 ms + 208.3 ms + 152.8 ms`**）中 `UnityMain` 纯运行 `730.3 ms`；结算 Stage 1（总跨度 `910 ms`，最大锁帧 **`583.3 ms`**）中 `UnityMain` 运行 `715.2 ms`，随后 Stage 2（`424 ms`，最大锁帧 **`423.6 ms`**）继续运行 `411.5 ms`。
   - **SimplePerf 调用栈占比拆解**：
     - **结算 Stage 1（`203.79～204.70 s`，`583 ms` 核心锁帧采样）**：`libil2cpp.so`（`36.4%`）+ **原生 `libz.so`（`27.3%`；耗时 `~168 ms`，占 Stage 1 `UnityMain` CPU 的 `23.5%` → 换 `zlib-ng` 降至 `~57 ms` → 换 `zcache v2.1` 压至 `~4.3 ms`）** + `libc.so`（`13.6%`）+ 内核（`13.6%`）+ `libunity.so`（`9.1%`）；Stage 2（`424 ms` UI/Spine 实例化）`libz.so` 为 `0%`，几乎全为 `libil2cpp.so`（`81.2%`）。
     - **进歌加载（`94.35～95.76 s`）**：`libil2cpp.so`（`63.3%`）+ `libunity.so`（`23.3%`）+ 内核（`10.0%`）+ **原生 `libz.so`（`~44 ms`，占 `UnityMain` CPU 的 `5.9%` / 首段 `368 ms` 锁帧 CPU `16.8%` → `zcache v2.1` 压至 `~1.36 ms`）**。
3. **切场集中触发 Boehm GC Stop-The-World 扫堆（`AssetGarbageCol`）**
   - 卸载旧场景和集中反序列化会瞬间拉高堆分配并显式触发 Boehm GC：进歌窗口内并行 GC 线程总 CPU 消耗 **`407.6 ms`**，把主线程 `UnityMain` 连续挂起停顿 4 次（`56.1 + 38.6 + 60.8 + 54.2 = 209.7 ms`）。

![BanG Dream! 进歌与结算卡顿 Perfetto + SimplePerf 解剖](docs/images/bandori_perf_anatomy.png)

可是 **APK 安装包本身是不能动的**——只要重新打包（哪怕只是改成无压缩 `STORE`），就会破坏签名并触发完整性风险。既然应用天然信任系统层的 `/system/lib64/libz.so`，直接将 `zlib-ng` 与 `zcache` 融合编译进同一个标准 `libz.so`，就可以在不动 APK、不创建额外后台线程、不写临时文件的前提下实现“按内容识别的透明内存解压缓存”。

> [!CAUTION]
> <strong><span style="color: #d1242f;">注意以及免责声明：本项目类似于对 APK 进行 dex2oat，无意且不存在任何修改/干涉游戏内数据的情形，仅希望降低反复解压延迟，会真实返回与原厂 `zlib` 逐字节一致的数据。但仍不排除部分应用会因检测到 Root / 挂载等环境而触发风控或封禁，出现此类问题应优先排查自身设备环境。</span></strong>

---

## `v2.1` 架构重构：改了什么？优势在哪？

相比 `v1.8`（双 ELF 内嵌 + `zcache-writer` 后台线程 + 磁盘匿名临时文件 + `mmap`/`mincore` 回温 + 原厂回退），`v2.1` 完成了一次彻底的**结构简化与纯内存化重构**：

### 1. 单库直编融合（Single ELF，仅 ~139 KiB）
- 直接将 [zshim.c](zshim.c) 与 `xxHash` 作为源码编译进 `zlib-ng`（通过 [zcache_real_api.h](zcache_real_api.h) 将 `zlib-ng` 内部 `inflate*` 符号隐藏重命名为 `zng_real_*`），`zlib-ng` 其余导出（`deflate`、`crc32`、`adler32`、`uncompress` 等）零跳转直接暴露。
- 彻底去掉 `v1.8` 的 `libzcor` 内嵌 ELF、`tramp.S` 跳板、`dlopen`/`dlsym`/`android_dlopen_ext` 与原厂 `stock` 自动回退逻辑，ELF 体积仅 **139,520 B**（16 KiB 页对齐）。

### 2. 零后台线程、零临时文件、零 Page Cache 冷页抖动
- 彻底移除 `zcache-writer` 后台线程与磁盘匿名临时文件（二进制中零 `pthread_create`、`mmap`、`mincore`、`pwritev`、`fallocate`、`posix_fadvise` 导入），应用进程内**完全不新增任何线程**（实测全程 `THREADS=1`），也不会产生任何磁盘读写或缓存目录文件。
- **不再受内核 Page Cache 逐出困扰**：`v1.8` 将输出写在 tmp/匿名文件里，一旦被系统回收就会触发冷页风暴或被迫退回重解压；`v2.1` 所有缓存驻留在进程自身的有界匿名堆 LRU（默认 `max_mb=256`，可在 `zcache.conf` 自由调整）中，命中即纯内存拷贝，彻底告别冷页抖动。

### 3. 1 MiB Superblock + 64 KiB Slab 直持池（消除 Pass 1 双倍拷贝与停顿毛刺）
- **录制即存储，零二次拷贝**：录制期从 `1 MiB` superblock 切片的 **64 KiB Slab 池**直接取块；`ctx_finish()` 对整块与 `>= 32 KiB` 的尾块**直接移交指针所有权**，`< 32 KiB` 尾块紧凑打包在 Scudo Primary 范围内（`<= 65408 B`），不触发大块 `mmap`/`munmap`。
- **`inflateEnd()` 毛刺下降 98%+**：相比初始整块 `malloc` 版，单流最大 `inflateEnd()` 停顿从 `4,859 ~ 6,119 µs`（`4.9 ~ 6.1 ms`）压到 **`24 ~ 96 µs`**，`end_ms` 总和从 `46.2 ms` 降至 **`~4.8 ms`**。
- **淘汰即热复用，稳态重录仅 ~65 ms**：LRU 淘汰的记录直接把 64 KiB Slab 还回内部 freelist（不退还内核、不再触发冷缺页）。在 `max_mb=64` 持续高压淘汰压测中，稳态淘汰重录直接从整块 `malloc` 的 `108.0 ms` 降至 **`65.3 ~ 65.8 ms`（提速 39%）**，峰值内存 `VmHWM` 从 `132.8 MiB` 降至 **`104.2 MiB`**。

### 4. 4 项热路径微优化
1. **`log=0` 零计时零统计写**：关闭日志时热路径跳过 `now_ns()`（`clock_gettime`）与全局原子计数器更新。
2. **复用首块 `4 KiB` `XXH3` 哈希**：`step_pending()` 算出的首块原始指纹直接复用于命中路径（`consume_verify()` 第 0 块）与录制路径（`rec_in()` 第 0 块及 `< 4 KiB` 短流），砍掉重复哈希计算。
3. **TLS 双快槽**：每线程新增 `g_ctx_epoch` 校验的 1-slot `(last_strm, last_ctx)` 快槽（连续 `inflate()` 免锁 `g_ctx_lock` 查表），以及 `thr_match` 正匹配缓存（热线程 `UnityMain` 免 `prctl(PR_GET_NAME)` 系统调用）。
4. **单次元数据分配 + 暂存复用**：将 `zs_rec + slabs[] + ck[] + bh[]`（以及小尾块）合并为单次连续分配，并在 `zs_ctx` 回收时保留 `<= 1024` 容量的 `ck`/`bh` 暂存数组以减少 `realloc`。

### 5. 关于架构取舍的诚实说明
去掉后台线程后，新进程**第一次**把 ~172 MiB 物理页从零摸热时的内核 4 KiB 首次缺页（`~37 ms`）改由前台首次录制承担，因此极限空进程全冷建库 Pass 1 为 `~102 ms`（`v1.8` 为 `71.9 ms`，差值在后台线程上）；但在实际游戏中物理页按场景渐进分配，且一旦物理页进入 Slab 池后，即便后续触发 LRU 淘汰再录，稳态录制也只需 **`~65 ms`**（仅比纯 `zlib-ng` 多 ~8 ms），并换来**零额外线程、零磁盘 IO、`34.7 GiB/s` 内存直拷、与极低的代码复杂度**。

---

## 工作原理

1. **进程与线程过滤**：挂载脚本 [common.sh](module/common.sh) 将 `zcache.conf` 拼在 `libz_system.so` 尾部（`ZSHIMCONF` trailer）；非白名单进程、非 `windowBits == -15` 流及 `zygote`/`usap` 直接执行原生编译的 `zlib-ng`；白名单内按 `threads`（默认 `UnityMain`）走 TLS 缓存匹配。
2. **延迟 `inflateInit2_` + 首块内容寻址**：拦截 `windowBits == -15` 后先延迟底层 `inflate_state` 分配；首次 `inflate()` 取前 `klen = min(avail_in, 4096)` 字节算 `XXH3_64bits` 查 4096 桶哈希表 `g_idx`：
   - **命中（`M_REPLAY`）**：按进度检查点 `ck[]` 二分定位所需输入范围，对输入逐 `4 KiB` 算 `XXH3_64bits` 核对 `bh[]`（首块直接复用前面算好的哈希），校验通过后直接从 64 KiB Slab 与尾块执行 NEON `memcpy()`，全程不分配也不进入 `zng_real_inflate`。
   - **未命中（`M_RECORD`）**：调用 `zng_real_inflate` 真实解压并返回结果，同时将输入与输出流式写入 64 KiB Slab，在 `inflateEnd()` 时直接移交整块 Slab 所有权并按 LRU 上限发布入表（默认 `min_out=1024`，小于 1 KiB 的极小流不入库）。
   - **撞头分歧或延展读取（`rebuild`）**：若前 4 KiB 相同但后续分歧（`fb_diverge`）或读取超出已录范围（`fb_extend`），从当前记录保存的压缩前缀在瞬间状态中精确重放至已交付偏移并切回 `zng_real_inflate`，保证**逐字节绝对正确**。

---

## 实测 Benchmark（骁龙 8 Elite / CPU 7 `taskset 80`）

* **测试环境**：小米平板 8 Pro（骁龙 8 Elite），测试进程绑定超大核 **`CPU 7`**；样本直接来自国服《BanG Dream!》真机读取清单 `flow_load.txt`（`506` 条流 / `45.74 MiB` 输出）与 `flow_settle.txt`（`1,056` 条流 / `149.70 MiB` 输出）。所有对照组均已校验输出校验和与系统原生 `libz` 逐字节一致。

### A. `max_mb=256` 全量装入对比（`log=0`）

| 样本 | 版本 | Pass 1 总耗时 (`inflate` / `end`) | `end` max 毛刺 | Pass 2 / Pass 3 | Pass 3 吞吐 | `VmRSS` | 进程线程数 |
| :--- | :--- | :---: | :---: | :---: | :---: | :---: | :---: |
| **进歌** (`45.74 MiB`) | 原生 `libz 1.3.2` | `44.16 ms` | — | `~42.5 ms` | `1,077 MiB/s` | — | `1` |
| **进歌** (`45.74 MiB`) | Plain `zlib-ng` (CS-PGO) | `17.32 ms` | `0.10 µs` | `17.29 / 17.27 ms` | `2,649 MiB/s` | `8.61 MiB` | `1` |
| **进歌** (`45.74 MiB`) | `v1.8` (异步临时文件) | `22.86 ms` (`21.6 / 1.1`) | — | `1.64 / 1.58 ms` | `28.95 GiB/s` | `67.15 MiB` | **`2`** (含 `zcache-writer`) |
| **进歌** (`45.74 MiB`) | `v2.1` 初始整块 `malloc` | `34.23 ms` (`20.6 / 13.6`) | `1,868.65 µs` | `1.48 / 1.39 ms` | `33.00 GiB/s` | `70.16 MiB` | **`1`** |
| **进歌** (`45.74 MiB`) | **`v2.1` 最终版 (Slab+热路径)** | **`31.31 ms`** (`29.1 / 2.1`) | **`17.61 µs`** | **`1.42 / 1.36 ms`** | **`33.71 GiB/s`** | **`61.74 MiB`** | **`1`** |
| **结算** (`149.70 MiB`) | 原生 `libz 1.3.2` | `168.48 ms` | — | `168.32 ms` | `889 MiB/s` | — | `1` |
| **结算** (`149.70 MiB`) | Plain `zlib-ng` (CS-PGO) | `57.04 ms` | `0.47 µs` | `56.86 / 57.02 ms` | `2,626 MiB/s` | `21.80 MiB` | `1` |
| **结算** (`149.70 MiB`) | `v1.8` (异步临时文件) | `71.86 ms` (`69.7 / 1.9`) | — | `4.93 / 4.74 ms` | `31.58 GiB/s` | `197.57 MiB` | **`2`** (含 `zcache-writer`) |
| **结算** (`149.70 MiB`) | `v2.1` 初始整块 `malloc` | `113.86 ms` (`67.5 / 46.2`) | `4,858.85 µs` | `4.58 / 4.37 ms` | `34.25 GiB/s` | `202.90 MiB` | **`1`** |
| **结算** (`149.70 MiB`) | **`v2.1` 最终版 (Slab+热路径)** | **`102.84 ms`** (`97.8 / 4.86`) | **`24.38 µs`** | **`4.40 / 4.32 ms`** | **`34.69 GiB/s`** | **`193.77 MiB`** | **`1`** |

> * 注：开启默认统计日志 `log=1` 对性能影响极微弱（`flow_settle` Pass 1 约 `+0.9 ms`、Pass 3 约 `+0.14 ms`）；且实测验证 `min_out=1024` 比 `4096` 多缓 `77` 条 `1~4 KiB` 热流仅多占 `~0.3 MiB` 内存，即可避免每轮 `~0.3 ms` 的重解压损失。

### B. `max_mb=64` 持续 LRU 淘汰与热 Slab 复用压测（`flow_settle.txt`）

| 版本 | Pass 1 总耗时 | Pass 1 `end` max | Pass 2 | Pass 3 | `VmRSS` / `VmHWM` 峰值 |
| :--- | :---: | :---: | :---: | :---: | :---: |
| `v2.1` 初始整块 `malloc` (`64M, log=0`) | `114.81 ms` | `6,119.32 µs` | `108.78 ms` | `108.01 ms` | `107.61 / 132.84 MiB` |
| **`v2.1` 最终版 Slab (`64M, min_out=4k, log=1`)** | **`82.56 ms`** | **`93.80 µs`** | **`65.31 ms`** | **`65.84 ms`** | **`103.89 / 104.24 MiB`** |

* 当 Slab 物理页进入池中并触发持续 LRU 淘汰再录制时，**稳态重录直接从 `108 ms` 降到 `65.3 ~ 65.8 ms`（快 39%）**，峰值内存减少 **`28.6 MiB`**，且 4 线程并发 `zcache_test`（`max_mb=256` 与 `max_mb=64` 高压淘汰 + 损坏流/扩充流 S1..S9）全部通过 `PASS`。

---

## 配置与日志查看

配置文件位于模块目录 `/data/adb/modules/zlib_ng_zcache/zcache.conf`（源码见 [module/zcache.conf](module/zcache.conf)），修改后重启生效：

```ini
# 白名单进程名（Android 应用即包名，每行一个）
com.bilibili.star.bili

# 单进程纯内存 LRU 缓存上限（MiB）
max_mb=256
# 解压输出小于该阈值（字节）的流不缓存（默认 1024）
min_out=1024
# 是否每 5 秒输出统计日志到 <app>/zlib_ng_zcache_stats.log（0 关闭 / 1 开启，默认开启）
log=1
# 仅缓存匹配线程名上的流（逗号分隔，支持末尾 * 前缀通配；留空或 * 表示全线程生效）
threads=UnityMain
```

*(旧版 `core=`、`cold_mode=`、`persist=` 配置项已废弃，保留在配置中时会自动忽略。)*

- **运行日志**：开启 `log=1` 后，白名单应用内仅在发生读写变化时每 5 秒原子刷新 `/data/user/<userId>/<pkg>/zlib_ng_zcache_stats.log`（或在 KernelSU 管理器中直接点击模块的 **操作 / Action** 按钮查看当前挂载与命中统计）。
- **开机安全保护**：通过 [post-fs-data.sh](module/post-fs-data.sh) 与 [service.sh](module/service.sh) 维护 `.bootcount` 计数器，若连续两次开机未能完成 `sys.boot_completed`，第 3 次自动进入安全模式跳过挂载。

---

## 目录结构

```text
├── .github/workflows/build.yml  # GitHub Actions 自动编译 6 个发布档位并发布 Release
├── build.ps1 / build.sh         # Windows 与 Linux 全量构建与校验脚本
├── zshim.c                      # 纯内存 64 KiB Slab LRU 引擎与 zlib API 拦截实现
├── zcache_real_api.h            # zlib-ng 内部隐藏符号映射头文件 (zng_real_*)
├── zcheck.c                     # 安装期子进程 ABI/加解密探测与系统原库提取工具
├── zcache_test.c                # 多线程正确性与回放基准测试程序
├── zlib-ng/                     # 补丁版 zlib-ng 源码（含 ZNG_ENABLE_ZCACHE 直编支持）
├── third_party/                 # xxHash v0.8.3 实现与许可
├── scripts/                     # zlib-ng 编译、打包与 Release ELF/导入自动化校验脚本
├── docs/                        # Release Notes 与分析图片
└── module/                      # KernelSU 模块脚本与默认配置
```

---

## Release 刷机包选型指南（6 个档位）

> [!IMPORTANT]
> 从 `v2.1` 起已**移除回退原厂 `libz.so` 的逻辑**；安装时 `zcheck probe` 会在子进程实测所有导出符号及 `deflate`/`inflate`，若CPU不支持对应指令集将直接中止安装。请按芯片型号选包，不确定时优先选择 **`generic`**。

| 设备 / 芯片型号 | 推荐下载包 | 说明 |
| :--- | :--- | :--- |
| **高通 骁龙 8 Elite（SM8750 / 8e）**<br>*(如小米平板 8 Pro、小米 15 等)* | **`oryon`** | `-mcpu=oryon-1` + Full-LTO（API 35）；**切勿刷 `oryon-sve`**（1 代 Oryon 无 ARMv9/SVE） |
| **高通 骁龙 8 Elite Gen 5（SM8850 / 8e5）** | **`oryon-sve`** | 开启 `armv9.2-a` + SVE/SVE2 + `-mtune=oryon-1`（API 35） |
| **联发科 天玑 9400 / 9400+ / 9500** | **`mtk-9400`** | ARMv9.2-A（`aes+sha2+sha3`），针对 `cortex-x925` 调度，显式禁用 SVE（API 35） |
| **联发科 天玑 9300 / 9300+**<br>*(也适用于骁龙 8 Gen 3)* | **`mtk-9300`** | ARMv9.2-A（`aes+sha2+sha3`），针对 `cortex-x4` 调度，显式禁用 SVE（API 34+） |
| **联发科 天玑 9000 / 9200 / 8300 / 8400** | **`mtk-armv9`** | ARMv9.0-A（`aes+sha2`），针对 `cortex-x3` 调度，禁用 SVE（API 31+） |
| **其它 ARM64 设备 / 不确定型号 / Android 9+** | **`generic`** | 通用 `armv8-a` + 运行期 CPU 特性探测（API 28+），全设备稳妥兼容 |

---

## 本地构建与 GitHub Actions

推送到 `main` 分支或推送 `v*` 标签后，[`.github/workflows/build.yml`](.github/workflows/build.yml) 会自动使用 **Android NDK r29** 构建并校验上述全部 6 个变体：

```bash
# Linux（自动编译融合版 libz_zcache.so + 纯净版 libz_vendor.so + zcheck 并打包校验）
ZLIB_MODE=oryon ./build.sh
ZLIB_MODE=generic ./build.sh
```

```powershell
# Windows PowerShell（需已安装 Android NDK r29）
powershell -ExecutionPolicy Bypass -File .\build.ps1 -Profile oryon
powershell -ExecutionPolicy Bypass -File .\build.ps1 -Profile generic
```

| 档位 (`zlib_profile`) | 默认 `ANDROID_API` | 架构参数 (`NATIVE_ARCH_OVERRIDE`) | 运行期探测 | LTO |
| :--- | :---: | :--- | :---: | :---: |
| **`oryon`** | `35` | `-mcpu=oryon-1` | `OFF` | `Full-LTO` (`--lto-O3 --lto-CGO3`) |
| **`oryon-sve`** | `35` | `-march=armv9.2-a+aes+sha2+sha3 -mtune=oryon-1` | `OFF` | `Full-LTO` (`--lto-O3 --lto-CGO3`) |
| **`mtk-9400`** | `35` | `-march=armv9.2-a+aes+sha2+sha3+nosve+nosve2 -mtune=cortex-x925` | `OFF` | `Full-LTO` (`--lto-O3 --lto-CGO3`) |
| **`mtk-9300`** | `34` | `-march=armv9.2-a+aes+sha2+sha3+nosve+nosve2 -mtune=cortex-x4` | `OFF` | `Full-LTO` (`--lto-O3 --lto-CGO3`) |
| **`mtk-armv9`** | `31` | `-march=armv9-a+aes+sha2+nosve+nosve2 -mtune=cortex-x3` | `OFF` | `Full-LTO` (`--lto-O3 --lto-CGO3`) |
| **`generic`** | `28` | `armv8-a`（NDK 默认） | **`ON`** | `OFF` |
