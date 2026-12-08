# zlib-ng zcache (`zcache-writer`)

基于 `zlib-ng` v2.5（Oryon CS-PGO 内核）构建的 Android `/system/lib64/libz.so` 透明解压缓存垫片与 KernelSU 模块。

对白名单内的应用，在首次对 APK/ZIP 的 raw-deflate 流（`windowBits == -15`）解压时，在后台线程异步记录其解压结果；同一进程内后续再次读取相同压缩流时直接从本地缓存回放，减少重复 CPU 解压开销。

## 工作原理

1. **进程级白名单与线程过滤（`zs_decide` / `zs_thread_match`）**
   - 配置通过模块化装脚本 `common.sh` 附着在 `libz.so` 尾部（`ZSHIMCONF` trailer）；仅对白名单进程生效，其它所有进程及 zygote/usap 均直接透传至内嵌的原生 `zlib-ng` 核心（`libzcor`）。
   - 支持按线程名（`prctl(PR_GET_NAME)`）过滤，默认仅对 `UnityMain` 生效（`threads=UnityMain`），支持逗号分隔与末尾 `*` 前缀通配（如 `UnityMain,Loading.*`），留空或 `*` 表示对全线程生效；引擎初始化延迟到首个命中线程调用 `inflateInit2_` 时才触发（`zc_<pid>.bin` 与 `zcache-writer` 按需创建）。
2. **开头 ≤ 4 KiB 压缩数据查表（`step_pending`）**
   - `libz.so` 只可见原始压缩流而不可见文件路径，因此以内容寻址：首次 `inflate()` 取前 `min(avail_in, 4096)` 字节压缩数据计算 `XXH64`（混入长度）作为查找键，在 4096 桶哈希表 `g_idx` 中检索记录。
3. **后台异步写盘与索引发布（`writer_main` / `zcache-writer`）**
   - 未命中时走真实 `zlib-ng` 解压（`M_RECORD`），同时按 64 KiB extent 将压缩输入与解压输出拷贝至上限 32 MiB 的复用缓冲池，由独立后台线程 `zcache-writer` 顺序执行 `pwrite()`、`idx_publish()` 与 `fallocate(FALLOC_FL_PUNCH_HOLE)` 空间回收，并重置该线程调度优先级与 `uclamp`。
   - 同时在内存中记录每 4 KiB 压缩块的 `XXH64`（`bh[]`）和 `(in_bytes, out_bytes)` 进度检查点（`ck[]`）。
4. **逐块校验与自动无缝回退（`step_replay` / `fallback` / `rebuild`）**
   - 命中候选记录（`M_REPLAY`）时，每吐出对应偏移的解压数据前，会先通过 `consume_verify()` 现场校验调用方传入的每一个 4 KiB 压缩输入块；仅放行已校验通过区间内的输出，并通过 `pread()`（小读走 per-thread extent 缓存）直接拷贝返回。
   - 若后续块哈希失配（例如前缀相同但正文不同的流）或调用方读取超出此前记录长度，自动调用 `rebuild()` 重放已核对过的压缩前缀以还原 `zlib-ng` 内部字典/窗口状态，再无缝切回真解压继续执行并重新记录。

## 安装兼容性自检与原版系统库自动回退（v1.3）

模块内置独立检测工具 **`zcheck`**（静态规则不链接 `libz.so`，使用 API 28 + 通用 ARMv8-A 编译）：

1. **安装时自动真机探测（`customize.sh`）**
   - 先通过 `zcheck copy-stock`（若当前已挂载旧版模块，则在私有 mount namespace 中安全剥离挂载层）提取系统底层真实的 `/system/lib64/libz.so` 作为符号参考。
   - 调用 `zcheck probe` 对 `libz_plain.so` 和 `libz_shim.so` 执行：`dlopen` 检查、对比系统原版 98 个公共导出符号是否缺失、与纯 C 参考实现核对 `crc32`/`adler32`、以及多压缩级别/流式分块的 `deflate` + `inflate` 往返校验。若设备不支持 `oryon-1` 等指令集会在此步骤安全失败（`SIGILL`）并被捕获。
   - 若任一项不兼容，自动调用 `zcheck embed` 将系统原版 `libz.so` 内嵌回垫片中并二次 `probe`，通过后写入 `core.state`（`CORE_MODE=stock`），保证 **zcache 缓存功能仍照常可用，仅底层解压核心回退为系统原版 `libz.so`**；`/vendor/lib64/libz.so` 不兼容时同样跳过挂载保留原版。
2. **OTA 更新与开机双保险（`post-fs-data.sh`）**
   - 处于 `stock` 模式时，每次开机都会比对 `/system/lib64/libz.so` 的 MD5；系统升级变更后自动重新提取内嵌并自检。
   - 连续两次未能完成开机的 `bootcount` 保护：在 `prebuilt` 模式下回退纯 `libz_plain.so`，在 `stock` 模式下直接跳过挂载保持系统原样。

## 缓存文件与日志位置（v1.1+）

- 缓存目录默认为白名单应用根目录：`/data/user/<userId>/<pkg>/`
- **临时缓存文件**：`/data/user/<userId>/<pkg>/zc_<pid>.bin`，`open()` 创建后立即 `unlink()`，仅由进程文件描述符持有，进程退出/被杀后内核自动回收，不留磁盘残留；初始化时会使用 `is_zcache_file()` 严格匹配并清理遗留的 `zc_<数字>.bin` 与 `zcache.log*`，不触碰应用自身目录或数据。
- **运行日志**：`/data/user/<userId>/<pkg>/zcache.log`（可在 `zcache.conf` 中通过 `log=0` 关闭）。

## 配置与安全保护

编辑 `module/zcache.conf`（刷入后位于 `/data/adb/modules/zlib_ng_zcache/zcache.conf`），重启生效：

```ini
# 白名单进程名（Android 应用即包名，每行一个）
com.bilibili.star.bili

# 单进程临时缓存文件空间上限（MiB）
max_mb=768
# 解压输出小于该阈值（字节）的流不缓存
min_out=1024
# 是否每 5 秒输出统计日志到 <app>/zcache.log（1 开启 / 0 关闭）
log=1
# 仅缓存匹配线程名上的流（逗号分隔，支持末尾 * 前缀通配；留空或 * 表示全线程生效）
threads=UnityMain
```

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

## 本地构建与 GitHub Actions

### GitHub Actions 自动构建
仓库已配置 [`.github/workflows/build.yml`](.github/workflows/build.yml)：
- 每次推送到 `main` 分支会自动构建并校验 **`generic`**（通用 ARM64）、**`oryon`**（骁龙 8 Elite `-mcpu=oryon-1`）和 **`prebuilt`** 三个版本的模块包并上传 Artifacts；
- 也支持在 Actions 页面点击 **Run workflow** 手动选择 `zlib_profile=custom` 并传入任意 `custom_arch_flags`（如 `-mcpu=cortex-x4`）为其他机型编译专属核心；推送 `v*` 标签时会自动发布 GitHub Release。

### 本地构建（Linux / Windows）

详见 [zlib-ng/BUILD.md](zlib-ng/BUILD.md)：

```bash
# Linux：从源码编译 generic 版 zlib-ng 并打包完整模块
ZLIB_MODE=generic ./build.sh

# Linux：使用 prebuilt 预编译核心打包
ZLIB_MODE=prebuilt ./build.sh
```

```powershell
# Windows：使用 prebuilt 预编译核心构建与打包
powershell -ExecutionPolicy Bypass -File .\build.ps1
python .\scripts\package.py .\out\zlib_ng_zcache_ksu_v1.3.zip
python .\scripts\verify_release.py .\out\zlib_ng_zcache_ksu_v1.3.zip
```
