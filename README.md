# zlib-ng zcache (`zcache-writer`)

基于 `zlib-ng`（Oryon CS-PGO 内核）构建的 Android `/system/lib64/libz.so` 透明解压缓存垫片与 KernelSU 模块。

---

## 为什么会有这个奇怪的项目

这是一个奇怪的项目。但俗话说，它有它存在的理由。那么这个项目是为了解决什么而生的呢？

我是一名 **BanG Dream!** 玩家。在游戏里冲榜时，我需要和队友在同一个房间里不断重复打几首相同的歌曲，俗称**周回**。但即便用的是搭载**骁龙 8 Elite** 这种几乎顶尖 SoC 的 Android 平板，我在进歌和结算阶段的周回速度依旧比不过性能弱得多的苹果平板用户，经常拖慢整个房间的节奏。

于是我对邦邦（国服）做了 **SimplePerf** 性能采样分析，定位出谱面载入与结算阶段必定会触发的两大开销：

1. **频繁显式触发 GC**：这部分的卡顿可以通过避免游戏内存被压进交换分区（zRAM），让 GC 扫描时不再一页页从压缩交换区换回数据，从而明显改善；
2. **反复解压安装包内的同一批 `deflate` 资源**：每次载入与结算，游戏主线程都会重新从 APK 中读取并解压大量完全相同的内置资源（结算阶段一次就要解压上千个条目、上百 MB 数据；部分中低端机型光这一段就能卡接近 1 秒）。

可是 **APK 安装包本身是不能动的**——只要重新打包（哪怕只是改成无压缩 `STORE`），就会破坏签名并触发完整性/反作弊风险。我也考虑过用系统层 Hook，在检测到游戏读取对应路径时重定向到一份事先改成 `STORE` 的备份包，但依然担心 Hook 注入本身会带来稳定性或风控隐患。

后来注意到，Unity 解压 APK 内置资源时调用的是**系统层 `/system/lib64/libz.so`**。既然应用天然信任了系统自带的 `libz.so`，那么完全可以在不动 APK、不对游戏进程做任何代码注入的前提下，直接通过替换系统层的 `libz.so` 来实现“按内容识别的透明解压缓存”。这就是 `zcache-writer` 诞生的原因。

---

## 缓存机制：既然 `libz` 不知道文件名，如何命中且不错读？

Unity 的 `ApkFile` 在读取安装包时，会先自己从 ZIP 里把压缩后的字节读出来（每次最多 16 KiB），再递交给 `libz` 解压，因此 **`libz` 层根本拿不到任何文件路径或 ZIP 条目名**。

为此，[zshim.c](zshim.c) 设计了一套**按压缩流内容寻址 + 逐块校验 + 失败无缝回退**的缓存机制：

1. **进程白名单与线程过滤（`zs_decide` / `zs_thread_match`）**
   - 配置通过模块挂载脚本 [common.sh](module/common.sh) 附着在 `libz.so` 尾部（`ZSHIMCONF` trailer）；非白名单进程及 `zygote`/`usap` 零开销直接透传至内嵌的原生 `zlib-ng` 核心（`libzcor`）。
   - 在 `inflateInit2_()` 中只拦截 `windowBits == -15`（`-MAX_WBITS`，APK/ZIP 专用的 raw-deflate 流），并支持按线程名（`prctl(PR_GET_NAME)`）过滤。默认 `threads=UnityMain`，只缓存真正卡住游戏主线程的解压流；引擎初始化也延迟到首个匹配线程首次解压时才触发（`zc_<pid>.bin` 与后台线程按需创建）。
2. **开头 ≤ 4 KiB 压缩数据查表（`step_pending`）**
   - 当某条流第一次调用 `inflate()` 时，取最开头 `klen = min(avail_in, 4096)` 字节压缩数据计算 `XXH64`（并混入 `klen`）作为查找键，去 4096 桶内存哈希表 `g_idx`（`idx_find`）中匹配：
     - **未命中（`M_RECORD`）**：正常走 `zlib-ng` 解压并交还游戏，同时记录压缩输入的每 4 KiB 块 `XXH64`（`bh[]`）和 `(已消耗压缩字节, 已输出解压字节)` 进度检查点（`ck[]`）。
     - **候选命中（`M_REPLAY`）**：进入回放状态，但**绝不盲信前 4 KiB**，后续每吐出一段数据都要继续校验。
3. **后台线程 `zcache-writer` 异步写盘与空间回收（`writer_main`）**
   - 未命中需要录制时，游戏线程只按 64 KiB extent 把压缩输入与解压输出 `memcpy` 进上限 32 MiB 的复用缓冲池就立即返回，不堵主线程。
   - 独立后台线程 `zcache-writer` 顺序完成 `pwrite()` 写盘、索引发布（`idx_publish`）以及对淘汰/覆盖旧记录的 `fallocate(FALLOC_FL_PUNCH_HOLE)` 打洞回收；线程启动后会主动重置 `nice=0` 与 `uclamp_min=0`，避免继承 `UnityMain` 的高优先级而抢占超大核。
   - 总解压输出小于 `min_out`（默认 `1024` 字节）的极小流不入缓存（实测几百个小文件直接用 `zlib-ng` 原地解压一共仅约 `0.5 ms`，走缓存反而产生系统调用与 64 KiB extent 空间放大）。
4. **逐 4 KiB 块校验 + 进度检查点放行（`step_replay` / `consume_verify`）**
   - 命中回放时，先查检查点 `ck[]` 计算目标输出偏移需要验证到哪一块压缩输入，再把游戏送进来的压缩字节按每 4 KiB 算一次 `XXH64` 与 `bh[]` 逐块核对。
   - 仅在已核对通过的输入区间内，才通过 `pread()`（`< 8 KiB` 的小块读取会缓存在 per-thread 64 KiB `tls->buf` 中直接 `memcpy`，减少系统调用）把解压结果拷贝给游戏。
   - 由于 `XXH64` 只对**压缩后**的小数据计算（压缩比约 8.6×），在 Oryon 大核上整轮校验耗时仅约 `~1 ms`。
5. **分歧/延展无缝回退重建（`fallback` / `rebuild`）与匿名文件生命周期**
   - 若中途出现任一 4 KiB 块哈希失配（例如两个不同文件前 4 KiB 恰好相同，记为 `fallback_diverge`），或游戏本次要读的长度超过了上次记录的长度（`fallback_extend`），垫片会从缓存读取前面已验证过的压缩前缀，悄悄喂给真正的 `zlib-ng` 把解压器内部字典/窗口状态精确还原到当前已交付偏移，随后无缝切换回真解压继续执行并发布新记录，**保证输出永远逐字节一致**。
   - 缓存临时文件 `zc_<pid>.bin` 在 `open()` 后立即 `unlink()`，仅由游戏进程文件描述符持有，进程退出或被杀时由内核自动回收；初始化清理只匹配 `zc_<数字>.bin` 与 `zcache.log*`，不触碰应用其它文件。

---

## 实测 Benchmark

### 1. 模拟 Unity 真实读取流：全热 `zcache` vs 直接读 `STORE`（未压缩）vs `zlib-ng v2.5`

* **测试环境**：小米平板 8 Pro（骁龙 8 Elite），测试进程命名为 `UnityMain` 并绑定在主线程所在的超大核 `CPU 7`（`taskset 80`）；在系统页缓存与 `zcache` 均完全预热后连续跑 7 轮取中位数，输出全量经过 `XXH64` 逐字节比对通过（`fb_div=0`、`fb_ext=0`）。
* **测试样本**：直接抓取自邦邦国服真机的两份实际读取清单：
  - **结算流（`flow_settle.txt`）**：`1,056` 个条目，读取压缩输入 `17.34 MiB` → 输出解压结果 `149.70 MiB`（`8.63×`，其中 `1,025` 条 `≥ 1 KiB` 命中缓存，`31` 条 `< 1 KiB` 走原版解压）；
  - **进歌加载流（`flow_load.txt`）**：`506` 个条目，读取压缩输入 `5.28 MiB` → 输出解压结果 `45.74 MiB`（`8.66×`，`493` 条命中，`13` 条 `< 1 KiB`）。

#### 结算读取（1,056 文件 / 149.70 MiB）

| 读取缓冲块 | 直接读 `STORE`（全热） | 原包 + `zcache`（全热） | 原包 + `zlib-ng v2.5` | **`zcache` 比 `STORE` 多花** | 相比 `zlib-ng` 节省 |
| :---: | :---: | :---: | :---: | :---: | :---: |
| **`64 KiB`** | `18.47 ms` (`8.50 GB/s`) | `20.23 ms` (`7.76 GB/s`)<br>*(读原包 `2.86` + zcache `17.21`)* | `58.90 ms` (`2.67 GB/s`) | **`+1.76 ms`** | **`38.66 ms`** |
| **`16 KiB`** | `15.26 ms` (`10.29 GB/s`) | `20.02 ms` (`7.84 GB/s`)<br>*(读原包 `2.72` + zcache `16.98`)* | `66.48 ms` (`2.36 GB/s`) | **`+4.76 ms`** | **`46.45 ms`** |
| **`4 KiB`** | `19.37 ms` (`8.10 GB/s`) | `23.73 ms` (`6.62 GB/s`)<br>*(读原包 `2.62` + zcache `20.17`)* | `72.31 ms` (`2.17 GB/s`) | **`+4.35 ms`** | **`48.58 ms`** |

#### 进歌加载（506 文件 / 45.74 MiB）

| 读取缓冲块 | 直接读 `STORE`（全热） | 原包 + `zcache`（全热） | 原包 + `zlib-ng v2.5` | **`zcache` 比 `STORE` 多花** | 相比 `zlib-ng` 节省 |
| :---: | :---: | :---: | :---: | :---: | :---: |
| **`64 KiB`** | `4.14 ms` (`11.58 GB/s`) | `5.36 ms` (`8.95 GB/s`)<br>*(读原包 `0.75` + zcache `4.58`)* | `17.90 ms` (`2.68 GB/s`) | **`+1.22 ms`** | **`12.54 ms`** |
| **`16 KiB`** | `4.28 ms` (`11.20 GB/s`) | `5.36 ms` (`8.95 GB/s`)<br>*(读原包 `0.68` + zcache `4.57`)* | `19.45 ms` (`2.47 GB/s`) | **`+1.08 ms`** | **`14.09 ms`** |
| **`4 KiB`** | `5.67 ms` (`8.46 GB/s`) | `6.74 ms` (`7.11 GB/s`)<br>*(读原包 `0.71` + zcache `5.71`)* | `21.27 ms` (`2.25 GB/s`) | **`+1.07 ms`** | **`14.53 ms`** |

**结果解读**：
* 在全热状态下，通过 `zcache` 读取原版压缩包仅比“把 APK 重打包成无压缩 `STORE` 并直读”多出 **`1.07 ～ 4.76 ms`**，基本已经摸到直读 `STORE` 的理论天花板；
* 这多出的几毫秒主要来自两部分：Unity 仍然会先从 `base.apk` 读出压缩字节喂给 `libz`（结算约 `2.6～2.9 ms`、进歌约 `0.7 ms`），再加上 `inflateInit2_`/`inflateEnd`、小文件真解压以及 `XXH64` 逐块核对（约 `1～2 ms`）；
* 在 `4 KiB` 小块读取下，直读 `STORE` 需要更多次 `pread` 系统调用，而 `zcache` 内部的 64 KiB 每线程缓冲（`tls->buf`）减少了系统调用次数，因此总差距依然维持在 `+4.35 ms` / `+1.07 ms`。

### 2. 游戏内实际周回稳态表现（`v1.2` + `threads=UnityMain`）

在实际运行国服邦邦并连续周回多首歌后，`zcache.log` 观测到的稳态数据：
* 临时缓存磁盘实际占用稳定在约 **`124 MiB`**（`records=1332`）；
* 单轮周回的数据量缓存命中率达 **`97.3% ～ 99.7%`**（例如单轮读取 `141.8 MiB` 中 `141.4 MiB` 直接走缓存，耗时 `18.7 ms`，吞吐 **`7.55 ～ 7.93 GB/s`**；仅剩 `< 1 KiB` 小文件走 `zlib-ng` 解压约 `0.5 ms`）；
* `fallback_diverge=0`（全程零分歧回退）。

---

## 安装兼容性自检、双核心预备与状态显示（v1.3 / v1.4）

模块内置独立检测工具 **`zcheck`**（不链接 `libz.so`，使用 API 28 + 通用 ARMv8-A 编译）：

1. **安装时同步预备双核心（[customize.sh](module/customize.sh)）**
   - 通过 `zcheck copy-stock`（若当前已挂载旧版模块，则在私有 mount namespace 中安全剥离挂载层）提取系统底层真实的 `/system/lib64/libz.so`：
     - **当场改名并内嵌系统原版核心**：用 `zcheck embed` 将系统原版 `libz.so` 的 `DT_SONAME` 改为 `libzcor` 并嵌入生成 **`libz_shim_stock.so`**，再通过 `zcheck probe` 完整校验；
     - **保留自带 `zlib-ng` 核心**：模块原有的垫片保存为 **`libz_shim_prebuilt.so`**，并同样做 `dlopen`、98 个公共导出符号、`crc32`/`adler32` 与 `128 KiB` 多级别/流式 `deflate`+`inflate` 校验（不支持对应指令集的 CPU 会在子进程安全触发 `SIGILL` 并被捕获）。
   - 同时检测 `/vendor/lib64/libz.so` 的预置核心兼容性（`VENDOR_PREBUILT_OK`），全部探测结果写入 `core.state`。
2. **配置文件自由切换与开机动态状态（[post-fs-data.sh](module/post-fs-data.sh)）**
   - 在 `zcache.conf` 中通过 `core=auto|prebuilt|stock` 随时切换（重启生效），`core=auto` 在预置核心不兼容时自动改挂已备好的 `libz_shim_stock.so`（仍开启 zcache 缓存，仅底层解压核心退回系统原版）。
   - `stock` 模式下开机还会比对 `/system/lib64/libz.so` MD5，系统 OTA 升级后自动重新内嵌并校验；连续两次未完成开机的 `bootcount` 保护会自动进入安全模式回退。
   - **KernelSU 模块管理器实时描述**：每次安装与开机后，`customize.sh` / `post-fs-data.sh` 会自动更新 `module.prop` 的 `description`，直接标明当前是 `[缓存运行中]` 还是 `[已回退·无缓存(安全模式)]`、当前使用的系统与 vendor zlib 核心来源。

---

## 缓存文件与日志位置（v1.1+）

- 缓存目录默认为白名单应用根目录：`/data/user/<userId>/<pkg>/`
- **临时缓存文件**：`/data/user/<userId>/<pkg>/zc_<pid>.bin`，`open()` 创建后立即 `unlink()`，仅由进程文件描述符持有，进程退出/被杀后内核自动回收，不留磁盘残留；初始化时会使用 `is_zcache_file()` 严格匹配并清理遗留的 `zc_<数字>.bin` 与 `zcache.log*`，不触碰应用自身目录或数据。
- **运行日志**：`/data/user/<userId>/<pkg>/zcache.log`（默认关闭，可在 `zcache.conf` 中设置 `log=1` 开启）。

---

## 配置说明

编辑 `module/zcache.conf`（刷入后位于 `/data/adb/modules/zlib_ng_zcache/zcache.conf`），修改后重启生效：

```ini
# 白名单进程名（Android 应用即包名，每行一个）
com.bilibili.star.bili

# 核心选择（修改后重启生效）：
#   auto     - 优先自带 zlib-ng，不兼容时自动回退系统原生 libz
#   prebuilt - 强制使用自带 zlib-ng（保留启动失败安全保护）
#   stock    - 强制使用系统原生 /system/lib64/libz.so（仍开启 zcache 缓存；vendor 保持原生）
core=auto

# 单进程临时缓存文件空间上限（MiB）
max_mb=768
# 解压输出小于该阈值（字节）的流不缓存
min_out=1024
# 是否每 5 秒输出统计日志到 <app>/zcache.log（0 关闭 / 1 开启，默认关闭）
log=0
# 仅缓存匹配线程名上的流（逗号分隔，支持末尾 * 前缀通配；留空或 * 表示全线程生效）
threads=UnityMain
```

---

## 目录结构

```text
├── .github/workflows/build.yml  # GitHub Actions 自动编译 generic / oryon / prebuilt / custom
├── build.ps1 / build.sh         # Windows 与 Linux 全量构建脚本
├── zshim.c                      # libz.so 垫片与 zcache 引擎实现
├── zcheck.c                     # 安装期自检、原生库提取与核心重内嵌工具
├── zcache_test.c                # 正确性与回放性能测试程序
├── tramp.S / tramp_names.h / libz.map  # 非拦截符号 ARM64 跳板与导出表
├── zlib-ng/                     # 补丁版 zlib-ng 源码与编译文档 (zlib-ng/BUILD.md)
├── include/                     # 预编译版对应的 zlib-ng v2.5 头文件
├── third_party/                 # xxHash 实现与许可
├── prebuilt/                    # 预编译 Oryon CS-PGO zlib-ng v2.5 核心
├── scripts/                     # zlib-ng 编译、跳板生成、核心内嵌、校验与打包脚本
└── module/                      # KernelSU 模块脚本与默认配置
```

---

## Release 刷机包选型指南

在 [Releases](../../releases) 中会同时发布 **7 个版本** 的模块包，请按你的 SoC 选择对应版本：

| 设备 / 芯片型号 | 推荐下载包 | 说明 |
| :--- | :--- | :--- |
| **高通 骁龙 8 Elite（SM8750 / 8e）**<br>*(如小米平板 8 Pro、小米 15 等)* | **首选 `prebuilt`**<br>*(纯源码复现选 `oryon`)* | `prebuilt` 包含在 8 Elite 真机上完成**两阶段 CS-PGO** 采样优化的预编译核心；**切勿刷 `oryon-sve`**（1 代 Oryon 无 ARMv9/SVE，会 `SIGILL` 并被安装器回退） |
| **高通 骁龙 8 Elite Gen 5（SM8850 / 8e5）** | **`oryon-sve`** | 针对支持 ARMv9.2-A 与 SVE/SVE2 的新一代 Oryon（启用 `armv9.2-a` + SVE + `-mtune=oryon-1`） |
| **联发科 天玑 9400 / 9400+ / 9500** | **`mtk-9400`** | 基于 ARMv9.2-A 全大核公共指令集（`aes+sha2+sha3`），针对 `cortex-x925` 调度优化并显式禁掉 SVE |
| **联发科 天玑 9300 / 9300+**<br>*(也适用于骁龙 8 Gen 3)* | **`mtk-9300`** | 基于 ARMv9.2-A（`aes+sha2+sha3`），针对 `cortex-x4` 调度优化并显式禁掉 SVE（兼容 Android 14+ / API 34） |
| **联发科 天玑 9000 / 9200 / 8300 / 8400** | **`mtk-armv9`** | ARMv9.0-A 保守公共集（`aes+sha2`，兼容部分无 SHA3/EOR3 核心），针对 `cortex-x3` 调度（兼容 Android 12+ / API 31） |
| **其它 ARM64 设备 / 不确定型号 / Android 9+ 老机型** | **`generic`** | 通用 `armv8-a` + 运行期 CPU 特性探测，几乎全设备兼容 |

> **选包提示**：
> - **不怕刷错变砖**：安装脚本在刷入时会运行 `zcheck probe` 在子进程实测所有导出符号与解压校验；如果误刷了不兼容指令集的包，会自动捕获 `SIGILL` 并安全回退使用系统原生 `/system/lib64/libz.so`（同时保持 zcache 缓存开启），`vendor` 也会保持原生不受影响。
> - **关于热缓存命中后各包的差异**：对白名单游戏进入稳态周回后，`97%～99.7%` 的解压都会直接走 `zcache` 内存/磁盘回放；不同编译档位主要影响**首轮冷启动录制、`< 1 KiB` 极小流、非白名单 App 及 `/vendor` 侧**的解压效率。

---

## 本地构建与 GitHub Actions

### GitHub Actions 自动构建与各档位编译参数

仓库已配置 [`.github/workflows/build.yml`](.github/workflows/build.yml)：
- 每次推送到 `main` 分支或推送 `v*` 标签会自动使用 **Android NDK r29（Clang 21 + LLD 21）** 构建并校验以下全部 **7 个发布变体**（推标签时自动上传到 GitHub Release）；
- 也可以在 Actions 页面点击 **Run workflow**，选择 `zlib_profile`（`all` / `prebuilt` / `oryon` / `oryon-sve` / `mtk-9400` / `mtk-9300` / `mtk-armv9` / `generic` / `custom`），并在选用 `custom` 时传入 `custom_arch_flags` 与可选的 `android_api` 覆盖默认值。

#### 1. 公共底层参数（所有源码编译版共用）

定义于 [`zlib-ng/CMakeLists.txt`](zlib-ng/CMakeLists.txt)（`# === ORYON_PGO_PATCH ===` 区块）与 [`scripts/build_zlib_ng.sh`](scripts/build_zlib_ng.sh)：
- **CMake 特性开关**：`ZLIB_COMPAT=ON`、`WITH_GZFILEOP=ON`、`WITH_OPTIM=ON`、`WITH_ARMV8=ON`、`WITH_NEON=ON`、`WITH_CRC32_CHORBA=ON`
- **公共编译参数**：`-O3 -g0 -fno-plt -fno-stack-protector -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 -fno-unwind-tables -fno-asynchronous-unwind-tables -fno-semantic-interposition -mno-outline -mbranch-protection=bti -fomit-frame-pointer`
- **公共链接参数**：`-fuse-ld=lld -Wl,-Bsymbolic-functions -Wl,--icf=safe -Wl,--gc-sections -Wl,-z,now -Wl,-z,max-page-size=16384 -Wl,-soname,libz.so`
- **垫片与工具（`libz_shim.so` / `zcheck`）**：统一使用 `aarch64-linux-android28-clang -march=armv8-a -Wl,-z,max-page-size=16384` 编译，确保任何设备上自检与挂载层都能正常运行。

#### 2. 各预设档位专属参数差异

| 档位 (`zlib_profile`) | 默认 `ANDROID_API` | 架构与调度参数 (`NATIVE_ARCH_OVERRIDE`) | 运行期探测 | LTO | 函数/循环对齐 & PGO |
| :--- | :---: | :--- | :---: | :---: | :--- |
| **`prebuilt`** | `35`（原机产物） | `-mcpu=oryon-1` | `OFF` | `Full-LTO` (`--lto-O3`) | `-falign-functions=32 -falign-loops=16` + **两阶段 CS-PGO** |
| **`oryon`** | `35` | `-mcpu=oryon-1` | `OFF` | `Full-LTO` (`--lto-O3 --lto-CGO3`) | `-falign-functions=32 -falign-loops=16`（CI 无 PGO） |
| **`oryon-sve`** | `35` | `-march=armv9.2-a+aes+sha2+sha3 -mtune=oryon-1` | `OFF` | `Full-LTO` (`--lto-O3 --lto-CGO3`) | `-falign-functions=32 -falign-loops=16`（开启 ARMv9.2+SVE/SVE2） |
| **`mtk-9400`** | `35` | `-march=armv9.2-a+aes+sha2+sha3+nosve+nosve2 -mtune=cortex-x925` | `OFF` | `Full-LTO` (`--lto-O3 --lto-CGO3`) | `-falign-functions=32 -falign-loops=16`（禁用 SVE 防大小核失配） |
| **`mtk-9300`** | `34` | `-march=armv9.2-a+aes+sha2+sha3+nosve+nosve2 -mtune=cortex-x4` | `OFF` | `Full-LTO` (`--lto-O3 --lto-CGO3`) | `-falign-functions=32 -falign-loops=16`（禁用 SVE） |
| **`mtk-armv9`** | `31` | `-march=armv9-a+aes+sha2+nosve+nosve2 -mtune=cortex-x3` | `OFF` | `Full-LTO` (`--lto-O3 --lto-CGO3`) | `-falign-functions=32 -falign-loops=16`（保守无 SHA3/SVE） |
| **`generic`** | `28` | 不锁死（NDK 默认 `armv8-a`） | **`ON`** | `OFF` | 无额外对齐，支持 NEON/DotProd/CRC32/PMULL+EOR3 运行时探测 |
| **`custom`** | `35`（可覆盖） | 手动传入 `custom_arch_flags` | `OFF` | `Full-LTO` (`--lto-O3 --lto-CGO3`) | `-falign-functions=32 -falign-loops=16` |

> **`prebuilt` 与 GitHub Actions `oryon` 的区别**：两者的编译与链接参数完全一致，唯一差异在于 `prebuilt` 使用了骁龙 8 Elite 真机两阶段采样得到的 `cspgo.profdata`（`-fprofile-use=...`）来优化 `inflate`/`deflate` 状态机分支布局，而 CI 云端没有真机环境因此不带 PGO；其余架构如希望启用 CS-PGO，可参考 [`zlib-ng/BUILD.md`](zlib-ng/BUILD.md) 在本机真机采样后传入 `ZNG_PROFDATA_PATH`。
>
> **为什么 `mtk-*` 统一加了 `+nosve+nosve2`**：天玑全大核集群在调度时可能跨越微架构略有差异的大核（且上游 `zlib-ng` 本身没有 SVE/SVE2 专用解压内核，主要吃 `NEON` + `DotProd` + `CRC32` + `PMULL+EOR3`），显式关闭 SVE 不会损失 `zlib-ng` 性能，同时可避免异构核或内核态 SVE 上下文带来的兼容风险；而高通 8 Elite Gen 5（SM8850）全核原生支持 ARMv9.2+SVE，因此单独提供开启 SVE 的 `oryon-sve` 档位。

### 本地构建（Linux / Windows）

详见 [`zlib-ng/BUILD.md`](zlib-ng/BUILD.md)：

```bash
# Linux：从源码编译任意预设档位并打包完整模块
ZLIB_MODE=generic ./build.sh
ZLIB_MODE=oryon ./build.sh
ZLIB_MODE=oryon-sve ./build.sh
ZLIB_MODE=mtk-9400 ./build.sh
ZLIB_MODE=mtk-9300 ./build.sh
ZLIB_MODE=mtk-armv9 ./build.sh

# Linux：使用 prebuilt 预编译核心打包
ZLIB_MODE=prebuilt ./build.sh
```

```powershell
# Windows：从源码编译指定档位（或使用 prebuilt 核心）并打包
powershell -ExecutionPolicy Bypass -File .\scripts\build_zlib_ng.ps1 -Profile mtk-9400 -OutDir .\out\zlib-ng-mtk-9400
powershell -ExecutionPolicy Bypass -File .\build.ps1 -CoreLib .\out\zlib-ng-mtk-9400\libz.so -VendorLib .\out\zlib-ng-mtk-9400\libz.so -IncludeDir .\out\zlib-ng-mtk-9400\include
python .\scripts\package.py .\out\zlib_ng_zcache_ksu_mtk-9400_v1.4.zip --plain .\out\zlib-ng-mtk-9400\libz.so --vendor .\out\zlib-ng-mtk-9400\libz.so
python .\scripts\verify_release.py .\out\zlib_ng_zcache_ksu_mtk-9400_v1.4.zip
```
