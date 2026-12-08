## `v1.7` 更新内容

1. **全区域只读 `mmap` 零系统调用直拷回放（`g_data_map`）**
   - 缓存命中回放时不再逐块走 `pread()` 系统调用，直接在核对通过的区间内从只读 `mmap` 映射执行用户态 NEON `memcpy()`，稳态结算有效吞吐达 **`21～22.1 GB/s`**（实测反超无压缩 `STORE` 直读）。
2. **后台线程异步预填页表（`MADV_POPULATE_READ` PTE Pre-population）**
   - 后台 `zcache-writer` 在写完解压输出 extent 后异步预建立共享只读页表项 PTE（`< 5.14` 旧内核自动退回按页轻触），彻底消除建完库后第一轮读取的 `~20 ms` 次要缺页开销；同会话建完库首轮即达 **`7.35 ms`（结算）/ `2.42 ms`（进歌）**，几乎不拖慢建库过程（`< 1 ms`）。
3. **升级 `xxHash v0.8.3`（`XXH3_64bits` NEON+标量双管线）**
   - 用 AArch64 NEON + 标量双管线混跑的 `XXH3_64bits` 替代手写标量 `XXH64`，骁龙 8 Elite CPU 7 实测 `4 KiB` 块校验吞吐达 **`46.2 GB/s`**（较 `XXH64` 提速 **`2.79×`**）。
4. **延迟 `inflateInit2_` 初始化与每线程上下文复用 + 后台去绑定调优**
   - 热命中路径跳过 `zlib-ng` `32 KiB` 解压窗口分配与释放；使用 64 KiB 位图 Extent 分配器精准复用 `FALLOC_FL_PUNCH_HOLE` 空洞；后台 `zcache-writer` 重置 `nice=0`、全核亲和度与 `uclamp_min=0`。
5. **规范命名与安全性收敛（禁用跨启动磁盘持久化）**
   - 进程临时文件与日志统一命名为 `zlib_ng_zcache_temp_<pid>.bin` 与 `zlib_ng_zcache_stats.log`（启动自动清理旧版 `zc_*.bin` 与 `zlib_ng_zcache_persist_*` 遗留文件）；彻底移除/禁用跨启动持久化机制，杜绝 F2FS `nobarrier` 极端断电/强杀撕裂风险。

---

## 骁龙 8 Elite (`CPU 7`) 实机对比速览（`64 KiB` 读块，全量 `XXH64` 校验 PASS）

| 阶段 / 数据集 | 系统原生 `libz` | `zlib-ng v2.5` | 无压缩 `STORE` 直读 | `zcache v1.7` 建完库首轮 `P2` | `zcache v1.7` 稳态 `Steady` |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **结算热态 (`1,056` 项 / `149.70 MiB`)** | `170.28 ms` | `58.77 ms` | `9.61 ms` | **`7.35 ms`** (`21.36 GB/s`) | **`7.14 ms`** (`21.99 GB/s`) |
| **进歌热态 (`506` 项 / `45.74 MiB`)** | `42.93 ms` | `17.94 ms` | `5.48 ms` | **`2.42 ms`** (`19.79 GB/s`) | **`2.31 ms`** (`20.76 GB/s`) |
| **结算 UFS 闪存冷读 (`mincore=0`)** | — | `68.67 ms` | `87.73 ms` | **`8.39 ms`** (`-79.33 ms` vs `STORE`) | — |
| **进歌 UFS 闪存冷读 (`mincore=0`)** | — | `31.43 ms` | `25.00 ms` | **`2.87 ms`** (`-22.13 ms` vs `STORE`) | — |

---

## 刷机包选型（7 个变体）

- **`prebuilt`**：高通 骁龙 8 Elite (SM8750 / 8e) 首选（真机两阶段 CS-PGO 核心；切勿刷 `oryon-sve`）
- **`oryon`**：高通 骁龙 8 Elite (SM8750) GitHub CI 纯源码复现版
- **`oryon-sve`**：高通 骁龙 8 Elite Gen 5 (SM8850 / 8e5)（ARMv9.2-A + SVE/SVE2）
- **`mtk-9400`**：联发科 天玑 9400 / 9400+ / 9500（`cortex-x925`，禁用 SVE）
- **`mtk-9300`**：联发科 天玑 9300 / 9300+ 及 骁龙 8 Gen 3（`cortex-x4`，禁用 SVE）
- **`mtk-armv9`**：联发科 天玑 9000 / 9200 / 8300 / 8400（ARMv9.0-A，兼容 Android 12+）
- **`generic`**：其它 ARM64 / 老机型 / 通用运行期探测兼容版（Android 9+）
