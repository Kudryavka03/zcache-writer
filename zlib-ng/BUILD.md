# `zlib-ng` 源码与 Android 编译指南

本目录存放用于替换 Android `/system/lib64/libz.so`（以及 `/vendor/lib64/libz.so`）的 `zlib-ng` 源码（基于上游 `zlib-ng` commit `5e45574`）。

## 相对上游所做的补丁改动

1. **`zlib.map.in`（Android ABI 符号导出表）**
   - 对齐 Android 原生 `libz.so` 导出的全量 **98 个公共符号**（包含 `z_errmsg`、`deflate_copyright`、`inflate_copyright`、`compress_z`、`uncompress2_z` 等），确保任何系统库或 App `dlsym` 时不会缺符号。
2. **`deflate.c` / `inftrees.c` / `zutil.c` / `zutil.h`**
   - 将 `deflate_copyright`、`inflate_copyright`、`z_errmsg` 的可见性从 `Z_INTERNAL` 调整为 `Z_EXPORT`，使 `libz.so` 与原生 Android Bionic/zlib 行为一致。
3. **`CMakeLists.txt`（`# === ORYON_PGO_PATCH ===` 区块）**
   - 统一强制 `-Wl,-soname,libz.so`、`-Wl,-z,max-page-size=16384`（16 KiB 页对齐兼容）、`-Wl,-z,now`、`-Wl,-Bsymbolic-functions`、`-fno-plt`、`-mbranch-protection=bti` 等选项；
   - 提供 `ZNG_LTO`（默认 `ON` 启用 `-flto=full`）、`ZNG_EXTRA_CFLAGS`、`ZNG_EXTRA_LDFLAGS` 与两阶段 PGO 选项 `ZNG_PGO_MODE`（`GEN` / `CSGEN` / `USE`）+ `ZNG_PROFDATA_PATH`。

---

## 编译档位说明

| 档位 (`ZNG_PROFILE`) | 适用设备 | 默认 API | 指令集与微架构调度 (`NATIVE_ARCH_OVERRIDE` / 特性) | LTO & 对齐 |
| :--- | :--- | :---: | :--- | :--- |
| **`generic`**（推荐通用） | 所有 ARM64 Android 设备 | `28` | 关闭 `-mcpu` 锁死，开启 `WITH_RUNTIME_CPU_DETECTION=ON`（运行时自动探测 NEON/CRC32/PMULL+EOR3/DotProd） | `ZNG_LTO=OFF` |
| **`oryon`** | 骁龙 8 Elite（SM8750 / 8e） | `35` | `-mcpu=oryon-1`（无 SVE，需 NDK r28+/r29） | `Full-LTO` + `-falign-functions=32 -falign-loops=16` |
| **`oryon-sve`** | 骁龙 8 Elite Gen 5（SM8850 / 8e5）等 ARMv9.2+SVE Oryon | `35` | `-march=armv9.2-a+aes+sha2+sha3 -mtune=oryon-1`（启用 ARMv9.2 + SVE/SVE2） | `Full-LTO` + `-falign-functions=32 -falign-loops=16` |
| **`mtk-9400`** | 联发科天玑 9400 / 9400+ / 9500 | `35` | `-march=armv9.2-a+aes+sha2+sha3+nosve+nosve2 -mtune=cortex-x925`（全大核共同 ISA，禁用 SVE 防异构踩坑） | `Full-LTO` + `-falign-functions=32 -falign-loops=16` |
| **`mtk-9300`** | 联发科天玑 9300 / 9300+（及骁龙 8 Gen 3 等） | `34` | `-march=armv9.2-a+aes+sha2+sha3+nosve+nosve2 -mtune=cortex-x4`（禁用 SVE） | `Full-LTO` + `-falign-functions=32 -falign-loops=16` |
| **`mtk-armv9`** | 联发科天玑 9000 / 9200 / 8300 / 8400 等 ARMv9.0 | `31` | `-march=armv9-a+aes+sha2+nosve+nosve2 -mtune=cortex-x3`（兼容无 SHA3/EOR3 机型） | `Full-LTO` + `-falign-functions=32 -falign-loops=16` |
| **`custom`** | 其它特定 SoC | `35` | 自定义 `ZNG_ARCH_FLAGS`（`WITH_NATIVE_INSTRUCTIONS=ON`） | `Full-LTO` + `-falign-functions=32 -falign-loops=16` |

> **提示**：用 `oryon` / `oryon-sve` / `mtk-*` / `custom` 档位编出来的 `libz.so` 如果刷到不支持对应指令集的机器上，模块安装脚本会通过 `zcheck` 自动拦截并回退到系统原版 `libz.so`，不会卡开机。

---

## 本地编译方法

### Linux / macOS（或 GitHub Actions `ubuntu-latest`）

需要 `cmake`、`ninja` 与 Android NDK（`ANDROID_NDK_HOME`）：

```bash
# 仅编译 zlib-ng（输出 libz.so 与头文件到 out/zlib-ng/）
ZNG_PROFILE=generic ./scripts/build_zlib_ng.sh
# 或针对骁龙 8 Elite / 8 Elite Gen 5（需要 NDK r29 / Clang 19+）
ZNG_PROFILE=oryon ./scripts/build_zlib_ng.sh
ZNG_PROFILE=oryon-sve ./scripts/build_zlib_ng.sh
# 或针对联发科天玑系列
ZNG_PROFILE=mtk-9400 ./scripts/build_zlib_ng.sh

# 一键编译 zlib-ng + zshim + zcheck 并打包成可刷入的 KernelSU zip：
ZLIB_MODE=generic ./build.sh
ZLIB_MODE=oryon ./build.sh
ZLIB_MODE=oryon-sve ./build.sh
ZLIB_MODE=mtk-9400 ./build.sh
ZLIB_MODE=mtk-9300 ./build.sh
ZLIB_MODE=mtk-armv9 ./build.sh
# 或自定义目标架构：
ZLIB_MODE=custom ZNG_ARCH_FLAGS="-mcpu=cortex-x4" ANDROID_API=34 ./build.sh
```

### Windows PowerShell

需要 Android SDK CMake / Ninja 与 Android NDK（自动从 `ANDROID_NDK_HOME` 或 `%LOCALAPPDATA%\Android\Sdk` 查找）：

```powershell
# 1. 从源码编译通用 ARM64 版 zlib-ng
powershell -ExecutionPolicy Bypass -File .\scripts\build_zlib_ng.ps1 -Profile generic -OutDir .\out\zlib-ng-generic

# 2. 用刚编出来的 zlib-ng 构建完整 zcache + zcheck 并打包
powershell -ExecutionPolicy Bypass -File .\build.ps1 -CoreLib .\out\zlib-ng-generic\libz.so -VendorLib .\out\zlib-ng-generic\libz.so -IncludeDir .\out\zlib-ng-generic\include
python .\scripts\package.py .\out\zlib_ng_zcache_ksu_generic.zip --plain .\out\zlib-ng-generic\libz.so --vendor .\out\zlib-ng-generic\libz.so
```

---

## 可选：两阶段 CS-PGO（Context-Sensitive PGO）训练流程

若希望复现与预置 `oryon` 核心同级的两阶段 CS-PGO 优化，可按以下流程在真机上采样：

1. **阶段 1（`GEN` 插桩）**：传 `-DZNG_PGO_MODE=GEN` 编译插桩版 `libz.so`，推送至设备（例如 `/data/local/tmp/zng_pgo1` 可写目录），使用真实工作负载（例如 `zcache_test` 或自写解压回放工具）运行解压，拉回 `.profraw` 并用 NDK `llvm-profdata merge -o pgo1.profdata *.profraw` 合并。
2. **阶段 2（`CSGEN` 二次插桩）**：传 `-DZNG_PGO_MODE=CSGEN -DZNG_PROFDATA_PATH=/abs/path/pgo1.profdata` 重新编译，在设备上再跑一轮采样生成 `/data/local/tmp/zng_pgo2/*.profraw`，然后合并：
   ```bash
   llvm-profdata merge -output=cspgo.profdata pgo1.profdata /path/to/pgo2/*.profraw
   ```
3. **阶段 3（`USE` 最终构建）**：设置环境变量 `ZNG_PROFDATA_PATH=/abs/path/cspgo.profdata` 后执行 `ZNG_PROFILE=oryon ./scripts/build_zlib_ng.sh`，即可产出带有完整 CS-PGO 优化的 `libz.so`。
