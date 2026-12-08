# zlib-ng zcache (`zcache-writer`)

基于 `zlib-ng`（Oryon CS-PGO 内核）构建的 Android `/system/lib64/libz.so` 透明解压缓存垫片与 KernelSU 模块。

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
     - **打完结算（`1,056` 个条目）**：读取 `17.34 MiB` 压缩数据 → 实时解压 `149.70 MiB`（`8.63×`，含 `28.2 MiB` 的 `global-metadata.dat`、`16 MiB` 级 Split 资源包等），用**系统原生 `libz 1.3.2`** 单解压就要耗时约 **`170 ms`**（结算）+ **`43 ms`**（进歌），中低端机型叠加掉频和 I/O 会直接拖垮至近 1 秒。
2. **主线程 `UnityMain` 重负载反序列化与资源管线（SimplePerf 采样热点）**
   - 进歌窗口（总跨度 `1,410 ms`，最大锁帧 **`368.1 ms + 208.3 ms + 152.8 ms`**）中 `UnityMain` 纯运行 `730.3 ms`；结算 Stage 1（总跨度 `910 ms`，最大锁帧 **`583.3 ms`**）中 `UnityMain` 运行 `715.2 ms`，随后 Stage 2（`424 ms`，最大锁帧 **`423.6 ms`**）继续运行 `411.5 ms`。
   - **SimplePerf 调用栈占比拆解**：
     - **结算 Stage 1（`203.79～204.70 s`，`583 ms` 核心锁帧采样）**：`libil2cpp.so`（`36.4%`）+ **原生 `libz.so`（`27.3%`；耗时 `~168 ms`，占 Stage 1 `UnityMain` CPU 的 `23.5%` → 换 `zlib-ng` 降至 `10.6%` / `~59 ms` → 换 `zcache v1.7` 压至 `< 1.0%` / `7.1 ms`）** + `libc.so`（`13.6%`）+ 内核（`13.6%`）+ `libunity.so`（`9.1%`）；Stage 2（`424 ms` UI/Spine 实例化）`libz.so` 为 `0%`，几乎全为 `libil2cpp.so`（`81.2%`）。
     - **进歌加载（`94.35～95.76 s`）**：`libil2cpp.so`（`63.3%`）+ `libunity.so`（`23.3%`）+ 内核（`10.0%`）+ **原生 `libz.so`（`~43 ms`，占 `UnityMain` CPU 的 `5.9%` / 首段 `368 ms` 锁帧 CPU `16.8%` → `zcache v1.7` 压至 `2.3 ms` / `0.3%`）**。
3. **切场集中触发 Boehm GC Stop-The-World 扫堆（`AssetGarbageCol`）**
   - 卸载旧场景和集中反序列化会瞬间拉高堆分配并显式触发 Boehm GC：进歌窗口内并行 GC 线程总 CPU 消耗 **`407.6 ms`**，把主线程 `UnityMain` 连续挂起停顿 4 次（`56.1 + 38.6 + 60.8 + 54.2 = 209.7 ms`）；若游戏匿名页再被内核压进 zRAM，扫堆时一页页解压换入还会让这部分卡顿直接翻倍（可通过常驻保活优化内存与 zRAM 来缓解，而**无法改动的 `libz` 反复解压开销，正是 `zcache-writer` 要解决的核心痛点**）。

![BanG Dream! 进歌与结算卡顿 Perfetto + SimplePerf 解剖](docs/images/bandori_perf_anatomy.png)

可是 **APK 安装包本身是不能动的**——只要重新打包（哪怕只是改成无压缩 `STORE`），就会破坏签名并触发完整性/反作弊风险。我也考虑过用系统层 Hook，在检测到游戏读取对应路径时重定向到一份事先改成 `STORE` 的备份包，但依然担心 Hook 注入本身会带来稳定性或风控隐患。

后来注意到，Unity 解压 APK 内置资源时调用的是**系统层 `/system/lib64/libz.so`**。既然应用天然信任了系统自带的 `libz.so`，那么完全可以在不动 APK、不对游戏进程做任何代码注入的前提下，直接通过替换系统层的 `libz.so` 来实现“按内容识别的透明解压缓存”。这就是 `zcache-writer` 诞生的原因。

如果你遇到了跟我一样的问题：追求极致延迟，但是迫于无法修改安装包，且游戏反复读取一大批deflate资源的情况下，您可以尝试使用本项目进行优化。

> [!CAUTION]
> <strong><span style="color: #d1242f;">注意以及免责声明：本项目类似于对APK进行dex2oat，无意且不存在任何修改/干涉任何游戏内的数据的情形，仅希望让延迟变得更低，通常情况下不会触发游戏反作弊。本项目通过干预系统ZLIB库实现解压缓存，会真实返回符合游戏预期的数据。但是依旧不排除部分游戏会因为检测到Root/挂载等情形触发反作弊检查或账号封禁。在出现游戏被触发反作弊检查/账号被封禁时，应优先检查自身设备环境问题。</span></strong>

---

## `v1.7` 更新说明（对比 `v1.4`）

1. **全区域只读 `mmap` 直拷回放（`g_data_map`）**：命中回放不再逐块走 `pread()` 系统调用与线程拷贝缓冲，直接通过匿名缓存文件的只读共享 `mmap` 映射执行用户态 NEON `memcpy()`，稳态结算吞吐从 `v1.4` 级别跃升至 **`21～22.1 GB/s`**（反超直接读取未压缩 `STORE` 数据）。
2. **后台线程顺手预填页表（`MADV_POPULATE_READ` PTE Pre-population）**：后台 `zcache-writer` 写完解压输出 extent 后，异步调用 `madvise(..., MADV_POPULATE_READ)`（不支持该标志的旧内核自动降级按页轻触）预先把共享页表项建好。**消除建完库后首次读取的 `~20 ms` 集中次要缺页**——使同会话第 2 次读取（建完库首轮）从 `26.7 ms` 直降为 **`7.35 ms`**，几乎不影响建库速度（`< 1 ms` 尾差）。
3. **升级 `xxHash v0.8.3`（`XXH3_64bits` NEON+标量双管线）**：用 AArch64 NEON + 标量双管线混跑的 `XXH3_64bits` 替换原手写标量 `XXH64`。实测在骁龙 8 Elite CPU 7 上对 `4 KiB` 校验块跑出 **`46.2 GB/s`**（比 `XXH64` 的 `16.55 GB/s` 快 **`2.79×`**）。
4. **延迟 `inflateInit2_` 初始化与每线程上下文复用**：拦截 `inflateInit2_(-15)` 后不再立即分配底层 `zlib-ng` `32 KiB` 解压窗口，仅在真正未命中或需要回退时才按需初始化，并每线程复用空闲 `zs_ctx`。
5. **64 KiB 位图 Extent 分配器 + 后台线程调度去绑定（`writer_sched_normal`）**：使用 64 KiB 粒度的位图精确管理 `fallocate(FALLOC_FL_PUNCH_HOLE)` 空洞复用；后台写线程主动重置 `nice=0`、全核 CPU 亲和度与 `uclamp_min=0`，避免继承 `UnityMain` 的高调度权重争抢超大核。
6. **正式文件命名与架构收敛（彻底禁用跨启动磁盘持久化）**：
   - 将进程匿名临时文件与日志规范命名为 `zlib_ng_zcache_temp_<pid>.bin`、`zlib_ng_zcache_stats.log`（启动时自动清理旧版本 `zc_*.bin` / `zlib_ng_zcache_persist_*.bin*` 遗留文件）；
   - **`v1.7` 全面移除/禁用跨启动磁盘持久化**：在 `v1.5～v1.6` 实机审计中发现，Android F2FS 默认 `fsync_mode=nobarrier` 下若遇到极端断电或强杀，跨文件的持久索引/数据块仍有极小概率出现状态撕裂；而匿名临时缓存仅在每次启动首次进入某张谱面/结算时建库一次、第 2 遍起即跑满 `7.35 ms`，因此 `v1.7` 彻底回归纯单次匿名临时缓存，从架构上保证 **100% 无跨启动脏数据风险**。

---

## 缓存机制：既然 `libz` 不知道文件名，如何命中且不错读？

Unity 的 `ApkFile` 在读取安装包时，会先自己从 ZIP 里把压缩后的字节读出来（每次最多 16 KiB），再递交给 `libz` 解压，因此 **`libz` 层根本拿不到任何文件路径或 ZIP 条目名**。

为此，[zshim.c](zshim.c) 设计了一套**按压缩流内容寻址 + 逐块校验 + 失败无缝回退**的缓存机制：

![zcache-writer 运行架构与状态机流程图](docs/images/zcache_architecture_flow.png)

1. **进程白名单与线程过滤（`zs_decide` / `zs_thread_match`）**
   - 配置通过模块挂载脚本 [common.sh](module/common.sh) 附着在 `libz.so` 尾部（`ZSHIMCONF` trailer）；非白名单进程及 `zygote`/`usap` 零开销直接透传至内嵌的原生 `zlib-ng` 核心（`libzcor`）。
   - 在 `inflateInit2_()` 中只拦截 `windowBits == -15`（`-MAX_WBITS`，APK/ZIP 专用的 raw-deflate 流），并支持按线程名（`prctl(PR_GET_NAME)`）过滤。默认 `threads=UnityMain`，只缓存真正卡住游戏主线程的解压流；引擎初始化也延迟到首个匹配线程首次解压时才触发（`zlib_ng_zcache_temp_<pid>.bin` 与后台线程按需创建）。
2. **开头 ≤ 4 KiB 压缩数据查表（`step_pending`）+ 延迟 `inflateInit2_`**：
   - 拦截到 `windowBits == -15` 后先延迟底层 `zlib-ng` 状态分配（并复用每线程空闲 `zs_ctx`）；当真正未命中或遇到需要回退的流时才按需初始化底层 `zlib-ng`，热命中路径完全跳过 32 KiB 窗口分配与释放。
   - 当某条流第一次调用 `inflate()` 时，取最开头 `klen = min(avail_in, 4096)` 字节压缩数据计算 **`XXH3_64bits`**（基于 ARM64 NEON 加速的 `xxHash v0.8.3`，并混入 `klen`）作为查找键，去 4096 桶内存哈希表 `g_idx`（`idx_find`）中匹配：
     - **未命中（`M_RECORD`）**：正常走 `zlib-ng` 解压并交还游戏，同时记录压缩输入的每 4 KiB 块 `XXH3_64bits`（`bh[]`）和 `(已消耗压缩字节, 已输出解压字节)` 进度检查点（`ck[]`）。
     - **候选命中（`M_REPLAY`）**：进入回放状态，但**绝不盲信前 4 KiB**，后续每吐出一段数据都要继续逐块校验。
3. **后台线程 `zcache-writer` 异步写盘与空间回收（`writer_main`）**
   - 未命中需要录制时，游戏线程只按 64 KiB extent 把压缩输入与解压输出 `memcpy` 进上限 32 MiB 的复用缓冲池就立即返回，不堵主线程。
   - 独立后台线程 `zcache-writer` 顺序完成 `pwrite()` 写盘、调用 `madvise(..., MADV_POPULATE_READ)`（不支持该特性的旧内核自动回退按页轻触）为刚写入的解压输出 extent 预先填充共享进程只读页表项（PTE）、原子推进已写边界 `g_file_end`、索引发布（`idx_publish`）以及对淘汰/覆盖旧记录的 `fallocate(FALLOC_FL_PUNCH_HOLE)` 打洞回收与 64 KiB 位图复用；线程启动后会主动重置 `nice=0`、全核亲和度与 `uclamp_min=0`，避免继承 `UnityMain` 的高优先级而抢占超大核。
   - 总解压输出小于 `min_out`（默认 `1024` 字节）的极小流不入缓存（实测几十个极小文件直接用 `zlib-ng` 原地解压一共仅约 `0.5 ms`，走缓存反而产生多余开销与 64 KiB extent 空间放大）。
4. **逐 4 KiB 块校验 + 零系统调用只读 `mmap` 直拷（`step_replay` / `serve`）**
   - 命中回放时，先查检查点 `ck[]` 计算目标输出偏移需要验证到哪一块压缩输入，再把游戏送进来的压缩字节按每 4 KiB 算一次 `XXH3_64bits` 与 `bh[]` 逐块核对。
   - 仅在已核对通过的输入区间内，才直接从匿名缓存文件的只读 `mmap` 映射（`g_data_map`）走用户态 NEON `memcpy()` 零系统调用交付解压结果（若 `mmap` 不可用则自动回退 `pread()` 与 64 KiB `tls->buf` 缓冲）。
   - 由于 `XXH3_64bits` 利用 NEON 向量通道且只对**压缩后**的小数据计算（压缩比约 8.6×），整轮校验开销极低。
5. **分歧/延展无缝回退重建（`fallback` / `rebuild`）与匿名文件生命周期**
   - 若中途出现任一 4 KiB 块哈希失配（例如两个不同文件前 4 KiB 恰好相同，记为 `fallback_diverge`），或游戏本次要读的长度超过了上次记录的长度（`fallback_extend`），垫片会从缓存读取前面已验证过的压缩前缀，悄悄喂给真正的 `zlib-ng` 把解压器内部字典/窗口状态精确还原到当前已交付偏移，随后无缝切换回真解压继续执行并发布新记录，**保证输出永远逐字节一致**。
   - 缓存临时文件 `zlib_ng_zcache_temp_<pid>.bin` 在 `open()` 后立即 `unlink()`，仅由游戏进程文件描述符持有，进程退出或被杀时由内核自动销毁，不存在跨启动损坏/掉电撕裂风险。

---

## 实测 Benchmark（`v1.7`）

![zcache v1.7 CPU 7 Benchmark](docs/images/benchmark_v17_cpu7.png)

### 模拟 Unity 真实读取流（骁龙 8 Elite / CPU 7）：`STORE`（冷/热）vs `zlib-ng v2.5`（冷/热）vs `zcache v1.7`（冷建库 / 建完库后读取）

* **测试环境**：小米平板 8 Pro（骁龙 8 Elite），测试进程命名为 `UnityMain` 并绑定主线程所在的超大核 **`CPU 7`**（含 15 ms 满频预热自旋）；为避免设备内置 `base.apk` 锁页干扰冷读测试，使用同一分区上的未锁页副本 `test_base.apk`，闪存冷读前均通过 `fdatasync` + `POSIX_FADV_DONTNEED` + `mincore()` 验证 `0` 页常驻 RAM；全部模式均经过全量输出 `XXH64` 逐字节校验一致（`fb_div=0`、`fb_ext=0`）。
* **测试样本**：直接抓取自邦邦国服真机的两份实际读取清单：
  - **结算流（`flow_settlement_204s.txt`）**：`1,056` 个条目，读取压缩输入 `17.34 MiB` → 输出解压结果 `149.70 MiB`（`8.63×`，`1,025` 条 `≥ 1 KiB` 入缓存，`31` 条 `< 1 KiB` 直通 `zlib-ng`）；
  - **进歌加载流（`flow_loading_94s.txt`）**：`506` 个条目，读取压缩输入 `5.28 MiB` → 输出解压结果 `45.74 MiB`（`8.66×`，`493` 条入缓存，`13` 条 `< 1 KiB`）。

#### A. 页缓存热状态（Page-Cache Warm，单次模式 5 轮 / 稳态回放 7 轮中位数）

##### 结算读取（1,056 文件 / 149.70 MiB）

| 读取缓冲块 | 直接读 `STORE`（热） | 原包 + `zlib-ng v2.5`（热） | `zcache v1.7` **冷建库**<br>*(首次录制 + 后台预填页表)* | `zcache v1.7` **建完库首轮**<br>*(PTE 已就绪，零次要缺页)* | `zcache v1.7` **建完库稳态**<br>*(零系统调用 `mmap` 直拷)* | **首轮 vs `STORE`** | **稳态 vs `zlib-ng`** |
| :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **`64 KiB`** | `9.61 ms`<br>*(`16.34 GB/s`)* | `58.77 ms`<br>*(`2.67 GB/s`)* | `71.70 ms`<br>*(读 `2.27` + 录 `69.30` / 尾 `1.72`)* | **`7.35 ms` (`21.36 GB/s`)**<br>*(读 `2.01` + zc `5.16`)* | **`7.14 ms` (`21.99 GB/s`)**<br>*(读 `1.89` + zc **`5.08`**)* | **快 `-2.26 ms`** | **快 `-51.63 ms`** |
| **`16 KiB`** | `9.81 ms`<br>*(`16.01 GB/s`)* | `66.00 ms`<br>*(`2.38 GB/s`)* | `81.56 ms`<br>*(读 `2.30` + 录 `78.89` / 尾 `0.54`)* | **`7.56 ms` (`20.78 GB/s`)**<br>*(读 `2.05` + zc `5.16`)* | **`7.09 ms` (`22.14 GB/s`)**<br>*(读 `1.82` + zc **`4.92`**)* | **快 `-2.25 ms`** | **快 `-58.91 ms`** |
| **`4 KiB`** | `13.90 ms`<br>*(`11.29 GB/s`)* | `71.78 ms`<br>*(`2.19 GB/s`)* | `90.84 ms`<br>*(读 `2.33` + 录 `87.49` / 尾 `0.32`)* | **`10.38 ms` (`15.13 GB/s`)**<br>*(读 `2.01` + zc `7.33`)* | **`9.77 ms` (`16.06 GB/s`)**<br>*(读 `1.78` + zc **`6.99`**)* | **快 `-3.52 ms`** | **快 `-62.00 ms`** |

##### 进歌加载（506 文件 / 45.74 MiB）

| 读取缓冲块 | 直接读 `STORE`（热） | 原包 + `zlib-ng v2.5`（热） | `zcache v1.7` **冷建库**<br>*(首次录制 + 后台预填页表)* | `zcache v1.7` **建完库首轮**<br>*(PTE 已就绪，零次要缺页)* | `zcache v1.7` **建完库稳态**<br>*(零系统调用 `mmap` 直拷)* | **首轮 vs `STORE`** | **稳态 vs `zlib-ng`** |
| :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **`64 KiB`** | `5.48 ms`<br>*(`8.76 GB/s`)* | `17.94 ms`<br>*(`2.67 GB/s`)* | `23.51 ms`<br>*(读 `0.69` + 录 `22.75` / 尾 `0.53`)* | **`2.42 ms` (`19.79 GB/s`)**<br>*(读 `0.62` + zc `1.73`)* | **`2.31 ms` (`20.76 GB/s`)**<br>*(读 `0.58` + zc **`1.65`**)* | **快 `-3.05 ms`** | **快 `-15.63 ms`** |
| **`16 KiB`** | `5.57 ms`<br>*(`8.60 GB/s`)* | `19.48 ms`<br>*(`2.46 GB/s`)* | `26.54 ms`<br>*(读 `0.71` + 录 `25.71` / 尾 `0.49`)* | **`2.44 ms` (`19.65 GB/s`)**<br>*(读 `0.61` + zc `1.70`)* | **`2.30 ms` (`20.88 GB/s`)**<br>*(读 `0.57` + zc **`1.61`**)* | **快 `-3.13 ms`** | **快 `-17.19 ms`** |
| **`4 KiB`** | `7.05 ms`<br>*(`6.81 GB/s`)* | `21.39 ms`<br>*(`2.24 GB/s`)* | `30.21 ms`<br>*(读 `0.69` + 录 `29.20` / 尾 `0.35`)* | **`3.31 ms` (`14.51 GB/s`)**<br>*(读 `0.61` + zc `2.36`)* | **`3.12 ms` (`15.38 GB/s`)**<br>*(读 `0.54` + zc **`2.23`**)* | **快 `-3.74 ms`** | **快 `-18.28 ms`** |

#### B. UFS 4.0 闪存真冷读（`mincore() = 0` 页常驻，3 轮中位数）

| 场景 / 读取块 | `STORE` 闪存冷读 | `zlib-ng v2.5` 闪存冷读 | `zcache v1.7` **全冷建库 (P1)** | **`zcache v1.7` 建完库立即读 (P2)** | **冷建库 vs `STORE` / `zlib-ng`** | **建完库 P2 vs 冷 `STORE` / `zlib-ng`** |
| :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **结算 `64 KiB`** | `87.73 ms` (`1.79 GB/s`) | `68.67 ms` (`2.29 GB/s`) | `84.20 ms` *(读 `13.16` + 录 `70.86`)* | **`8.39 ms`** (`18.70 GB/s`) | **快 `-3.52 ms`** / `+15.54 ms` | **快 `-79.33 ms`** / **快 `-60.27 ms`** |
| **结算 `16 KiB`** | `86.08 ms` (`1.82 GB/s`) | `76.16 ms` (`2.06 GB/s`) | `92.50 ms` *(读 `12.93` + 录 `79.22`)* | **`8.53 ms`** (`18.41 GB/s`) | `+6.42 ms` / `+16.34 ms` | **快 `-77.56 ms`** / **快 `-67.63 ms`** |
| **结算 `4 KiB`** | `83.04 ms` (`1.89 GB/s`) | `81.50 ms` (`1.93 GB/s`) | `102.05 ms` *(读 `13.18` + 录 `87.68`)* | **`11.28 ms`** (`13.92 GB/s`) | `+19.02 ms` / `+20.55 ms` | **快 `-71.76 ms`** / **快 `-70.22 ms`** |
| **进歌 `64 KiB`** | `25.00 ms` (`1.92 GB/s`) | `31.43 ms` (`1.53 GB/s`) | `35.02 ms` *(读 `13.85` + 录 `21.09`)* | **`2.87 ms`** (`16.70 GB/s`) | `+10.02 ms` / `+3.58 ms` | **快 `-22.13 ms`** / **快 `-28.56 ms`** |
| **进歌 `16 KiB`** | `25.01 ms` (`1.92 GB/s`) | `33.24 ms` (`1.44 GB/s`) | `36.65 ms` *(读 `13.59` + 录 `22.94`)* | **`2.78 ms`** (`17.23 GB/s`) | `+11.64 ms` / `+3.40 ms` | **快 `-22.23 ms`** / **快 `-30.46 ms`** |
| **进歌 `4 KiB`** | `25.02 ms` (`1.92 GB/s`) | `35.17 ms` (`1.36 GB/s`) | `39.24 ms` *(读 `13.45` + 录 `25.49`)* | **`3.67 ms`** (`13.08 GB/s`) | `+14.22 ms` / `+4.07 ms` | **快 `-21.36 ms`** / **快 `-31.50 ms`** |

**结果解读**：
* **冷建库开销可控**：仅第一次没进过该谱面/结算界面时，需要一边解压一边往内存池拷贝，结算耗时 `71.7～90.8 ms`（热盘，比 `zlib-ng` 多 `+12.9～19.1 ms`）、进歌 `23.5～30.2 ms`（仅多 `+5.6～8.8 ms`）；UFS 全冷读下单次结算冷建库（`84.20 ms` @ 64K）甚至快过冷读 `STORE`（`87.73 ms`），后台尾延迟 `< 1.8 ms`。
* **建完库首轮即达满血稳态（`v1.7` 后台预填充页表）**：`zcache-writer` 在写完解压输出 extent 后会顺手通过 `MADV_POPULATE_READ` 预先建立共享只读映射 `g_data_map` 的页表项（PTE），因此同一会话内**第二次读取（建完库首轮）即可直接跑进满血 `mmap` 零缺页速度**：结算 **`7.35 ～ 10.38 ms`**（`15.1～21.4 GB/s`）、进歌 **`2.42 ～ 3.31 ms`**（`14.5～19.8 GB/s`），**从第一轮命中起就比直接读未压缩 `STORE` 还快 `-2.3 ～ -3.7 ms`**（闪存冷盘场景比冷 `STORE` 快 **`-21.4 ～ -79.3 ms`**）。
* **稳态周回全量加速**：后续稳态周回中结算仅 **`7.09 ～ 9.77 ms`**（`16.1～22.1 GB/s`）、进歌仅 **`2.30 ～ 3.12 ms`**（`15.4～20.9 GB/s`），比原生 `zlib-ng` 快 **`15.6 ～ 62.0 ms`**。

---

## 安装兼容性自检、双核心预备与状态显示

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

## 缓存文件与日志位置（`v1.7`）

- 缓存目录默认为白名单应用根目录：`/data/user/<userId>/<pkg>/`
- **单次匿名临时缓存**：`/data/user/<userId>/<pkg>/zlib_ng_zcache_temp_<pid>.bin`，`open()` 创建后立即 `unlink()`，仅由进程文件描述符与只读 `mmap`（`g_data_map`）持有，进程退出或重启后由内核自动回收（`v1.7` 已彻底移除跨启动磁盘持久化，避免极端掉电撕裂与磁盘状态耦合）。
- **精确清理**：初始化清理只精确匹配专属前缀文件（含旧版 `zc_<数字>.bin`、`zlib_ng_zcache_persist_*.bin*`、`zcache.log*` 与 `zlib_ng_zcache_stats.log*`），不触碰应用其它文件。
- **运行日志**：`/data/user/<userId>/<pkg>/zlib_ng_zcache_stats.log`（默认关闭，可在 `zcache.conf` 中设置 `log=1` 开启）。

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

# 单个进程匿名缓存文件空间上限（MiB）
max_mb=768
# 解压输出小于该阈值（字节）的流不缓存
min_out=1024
# 是否每 5 秒输出统计日志到 <app>/zlib_ng_zcache_stats.log（0 关闭 / 1 开启，默认关闭）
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
├── docs/                        # Release 说明与架构/性能图表（docs/images/*）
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
> - **关于热缓存命中后各包的差异**：对白名单游戏进入稳态周回后，`97%～99.7%` 的解压都会直接走 `zcache` 内存回放；不同编译档位主要影响**首轮冷启动录制、`< 1 KiB` 极小流、非白名单 App 及 `/vendor` 侧**的解压效率。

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
python .\scripts\package.py .\out\zlib_ng_zcache_ksu_mtk-9400_v1.7.zip --plain .\out\zlib-ng-mtk-9400\libz.so --vendor .\out\zlib-ng-mtk-9400\libz.so
python .\scripts\verify_release.py .\out\zlib_ng_zcache_ksu_mtk-9400_v1.7.zip
```
