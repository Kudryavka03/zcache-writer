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
     - **结算 Stage 1（`203.79～204.70 s`，`583 ms` 核心锁帧采样）**：`libil2cpp.so`（`36.4%`）+ **原生 `libz.so`（`27.3%`；耗时 `~168 ms`，占 Stage 1 `UnityMain` CPU 的 `23.5%` → 换 `zlib-ng` 降至 `10.6%` / `~59 ms` → 换 `zcache` 压至 `~1.1%` / `7.8 ms`）** + `libc.so`（`13.6%`）+ 内核（`13.6%`）+ `libunity.so`（`9.1%`）；Stage 2（`424 ms` UI/Spine 实例化）`libz.so` 为 `0%`，几乎全为 `libil2cpp.so`（`81.2%`）。
     - **进歌加载（`94.35～95.76 s`）**：`libil2cpp.so`（`63.3%`）+ `libunity.so`（`23.3%`）+ 内核（`10.0%`）+ **原生 `libz.so`（`~43 ms`，占 `UnityMain` CPU 的 `5.9%` / 首段 `368 ms` 锁帧 CPU `16.8%` → `zcache` 压至 `2.2 ms` / `0.3%`）**。
3. **切场集中触发 Boehm GC Stop-The-World 扫堆（`AssetGarbageCol`）**
   - 卸载旧场景和集中反序列化会瞬间拉高堆分配并显式触发 Boehm GC：进歌窗口内并行 GC 线程总 CPU 消耗 **`407.6 ms`**，把主线程 `UnityMain` 连续挂起停顿 4 次（`56.1 + 38.6 + 60.8 + 54.2 = 209.7 ms`）；若游戏匿名页再被内核压进 zRAM，扫堆时一页页解压换入还会让这部分卡顿直接翻倍（可通过常驻保活优化内存与 zRAM 来缓解，而**无法改动的 `libz` 反复解压开销，正是 `zcache-writer` 要解决的核心痛点**）。

![BanG Dream! 进歌与结算卡顿 Perfetto + SimplePerf 解剖](docs/images/bandori_perf_anatomy.png)

可是 **APK 安装包本身是不能动的**——只要重新打包（哪怕只是改成无压缩 `STORE`），就会破坏签名并触发完整性/反作弊风险。我也考虑过用系统层 Hook，在检测到游戏读取对应路径时重定向到一份事先改成 `STORE` 的备份包，但依然担心 Hook 注入本身会带来稳定性或风控隐患。

后来注意到，Unity 解压 APK 内置资源时调用的是**系统层 `/system/lib64/libz.so`**。既然应用天然信任了系统自带的 `libz.so`，那么完全可以在不动 APK、不对游戏进程做任何代码注入的前提下，直接通过替换系统层的 `libz.so` 来实现“按内容识别的透明解压缓存”。这就是 `zcache-writer` 诞生的原因。

如果你遇到了跟我一样的问题：追求极致延迟，但是迫于无法修改安装包，且游戏反复读取一大批deflate资源的情况下，您可以尝试使用本项目进行优化。

> [!CAUTION]
> <strong><span style="color: #d1242f;">注意以及免责声明：本项目类似于对APK进行dex2oat，无意且不存在任何修改/干涉任何游戏内的数据的情形，仅希望让延迟变得更低，通常情况下不会触发游戏反作弊。本项目通过干预系统ZLIB库实现解压缓存，会真实返回符合游戏预期的数据。但是依旧不排除部分游戏会因为检测到Root/挂载等情形触发反作弊检查或账号封禁。在出现游戏被触发反作弊检查/账号被封禁时，应优先检查自身设备环境问题。</span></strong>

---

## `zcache` 核心优势与冷页/异常自愈机制

### 为什么比普通解压加速甚至无压缩 APK 更快？

1. **超越无压缩 `STORE` 的内存级回放吞吐（`20.15 ～ 21.65 GB/s`）**：
   - 缓存命中后无需解压窗口状态分配与 `inflate()` 状态机计算，也不再走逐块 `pread()` 系统调用，而是直接在核对通过的区间内，从只读共享映射（`g_data_map`）执行用户态 NEON `memcpy()`。
   - 在骁龙 8 Elite `CPU 7` 实测中，结算读取（`149.70 MiB`）稳态仅需 **`7.79 ms`**（原生 `libz` 为 `173.35 ms` = **提速 `22.3×`**，无压缩 `STORE` `pread` 为 `16.39 ms` = **快 `2.1×`**）；进歌加载（`45.74 MiB`）仅需 **`2.22 ms`**（原生 `libz` 为 `43.48 ms` = **提速 `19.6×`**，无压缩 `STORE` 为 `4.97 ms` = **快 `2.2×`**）。
2. **建完库首轮即达稳态（后台预填页表 `MADV_POPULATE_READ`）**：
   - 后台线程写完解压输出后，立即异步调用 `madvise(..., MADV_POPULATE_READ)`（不支持时自动降级按页轻触）提前建好共享页表项（PTE）。同一会话内**建完库后的第一次回放（`P2`）直接跑进 `8.16 ms`（结算）/ `2.55 ms`（进歌）**，彻底消除传统缓存“首轮踩数千次次要缺页”的性能阶跃。
3. **紧致双文件隔离存储，文件体积缩小 `43.5% ～ 53.4%`**：
   - `zlib_ng_zcache_temp_<pid>.bin` 仅保存页对齐的**连续解压输出页面**（结算 `151.8 MiB`、进歌 `46.8 MiB`，相比混合输入输出存储的 `268.9 MiB / 100.4 MiB` 分别节省 **`43.5%` / `53.4%`**）；原始压缩输入完全隔离在未建 `mmap` 的冷文件 `zlib_ng_zcache_in_<pid>.bin` 中，大幅减轻系统 Page Cache 压力、降低后台杀进程与回收概率。
4. **全量块级内容寻址安全校验（`xxHash v0.8.3` `XXH3_64bits`）**：
   - `zcache` 绝不盲信文件头 `4 KiB`。回放前按进度检查点 `ck[]` 二分定位当前需要交付的压缩输入区间，对输入字节按每 `4 KiB` 计算一次 NEON 加速的 `XXH3_64bits`（单核 `CPU 7` 吞吐达 `~46 GB/s`）与录制指纹逐块核对，确保输出与原生 `libz` 逐字节一致。
5. **纯匿名生命周期 & 非侵入后台调度**：
   - 两个临时文件均在 `open()` 后立即 `unlink()`，仅由当前进程 FD 与只读 `mmap` 持有，游戏退出或被系统杀死后由内核毫秒级自动回收；后台 `zcache-writer` 线程启动后主动重置 `nice=0`、全核 CPU 亲和度与 `uclamp_min=0`，绝不与游戏主线程争抢超大核。

### 遇到冷页、缓存被逐或异常流边界时会如何处理？

1. **内核回收导致的缓存缺页 / 冷页（`mincore()` 毫秒级驻留体检 + `cold_mode=bypass` 零停顿回退）**：
   - **问题本质**：游戏切换场景或系统内存紧张时，内核可能把已缓存输出页从 Page Cache 逐出。如果像传统缓存那样在主线程硬读冷缓存，会触发密集随机小页缺页风暴（实测 `100%` 逐出时耗时暴涨至 `157 ～ 164 ms` / `51 ～ 68 ms`，甚至远慢于直接解压）。
   - **默认零停顿策略（`cold_mode=bypass`）**：每次复用前先通过 `mincore()` 检查输出范围所有页的常驻情况（`resident` vs `npages`）。一旦发现任一页面已被系统逐出，**前台主线程不再触碰冷缓存页，立即直通内嵌 `zlib-ng`（或回退原厂 `stock`）实时解压返还游戏**！在 `100%` 逐出的最坏情况下，结算仅 `62.30 ～ 75.41 ms`、进歌仅 `19.01 ～ 34.07 ms`，比硬踩冷页快 **`2.0× ～ 2.7×`**，彻底避免卡顿尖峰。
   - **后台大文件优先批量回温（`rewarm=1`, `W_REWARM`）**：旁路的同时，`zcache` 将缺页条目按 **3 级优先级** 排入后台回温队列——**`≥ 1 MiB` 大文件插队至高优队列 `g_rw_hi` 队头、`≥ 256 KiB` 追入 `g_rw_hi` 队尾、`＜ 256 KiB` 入低优队列 `g_rw_lo`**。后台线程先等待前台 **20 ms 空闲防抖**（不抢游戏主线程正在进行的磁盘 I/O），再以每批最多 `64 项 / 16 MiB` 按缓存文件偏移（`out_off`）升序合并顺序读取：先用 **1 MiB 切片** 发送 `POSIX_FADV_WILLNEED` 预读，再用 `MADV_POPULATE_READ`（且明确不在 `g_data_map` 上设置 `MADV_RANDOM`，防止内核退化为单页同步读）重新把干净页面预热回 Page Cache。实测 **`151.8 MiB` 全量回温耗时仅 `~121.9 ms`，前台空闲 `150 ms` 即可 `100%` 恢复全条目热态（`1,024/1,024` & `493/493`）**，下次读取立即重回 `7～9 ms / 3 ms`。
   - **多策略可调**：支持在 `zcache.conf` 中切换 `cold_mode=bypass`（默认）、`adaptive`（按常驻页比例动态决定直读还是回退）、`pread`、`mmap`。
2. **前 `4 KiB` 撞头分歧（`fb_diverge`）或截断流超长读取（`fb_extend`）**：
   - 若两个不同资产前 `4 KiB` 压缩数据恰好相同导致后续哈希分歧，或游戏本次读取超过上次录制的总长度，触发 `rebuild()` 无缝重建：仅在此时按需从冷文件 `zlib_ng_zcache_in_<pid>.bin` 中 `pread` 读出已校验前缀对应的压缩数据，在后台/瞬态 `zlib-ng` 流中快速重放到已交付偏移以精确恢复 DEFLATE 字典与滑窗状态，随后立即切回真实解压继续返还游戏，并在后台异步写入完整新记录覆盖旧槽位（同步调用 `fallocate(FALLOC_FL_PUNCH_HOLE)` 回收旧洞），全程对上层游戏零感知。
3. **极小流与非目标流零开销直通**：
   - 对 `windowBits != -15`、非白名单进程、非目标线程以及解压总长度 `< min_out`（默认 `1024` 字节）的小碎片流，不占用缓存池与索引槽位，直接由 ARM64 汇编跳板或 `zlib-ng` 原地完成。

---

## 缓存机制：既然 `libz` 不知道文件名，如何命中且不错读？

Unity 的 `ApkFile` 在读取安装包时，会先自己从 ZIP 里把压缩后的字节读出来（每次最多 16 KiB），再递交给 `libz` 解压，因此 **`libz` 层根本拿不到任何文件路径或 ZIP 条目名**。

为此，[zshim.c](zshim.c) 设计了一套**按压缩流内容寻址 + 页常驻感知 + 逐块校验 + 失败无缝回退**的架构：

![zcache-writer 运行架构、状态机与冷页自适应回温流程图](docs/images/zcache_architecture_flow.png)

1. **进程白名单与线程过滤（`zs_decide` / `zs_thread_match`）**
   - 配置通过模块挂载脚本 [common.sh](module/common.sh) 附着在 `libz.so` 尾部（`ZSHIMCONF` trailer）；非白名单进程及 `zygote`/`usap` 零开销直接透传至内嵌的原生 `zlib-ng` 核心（`libzcor`）。
   - 在 `inflateInit2_()` 中只拦截 `windowBits == -15`（`-MAX_WBITS`，APK/ZIP 专用的 raw-deflate 流），并支持按线程名（`prctl(PR_GET_NAME)`）过滤。默认 `threads=UnityMain`，只缓存真正卡住游戏主线程的解压流；引擎初始化也延迟到首个匹配线程首次解压时才触发。
2. **延迟 `inflateInit2_` + 首块内容寻址（`step_pending`）+ `mincore()` 体检**
   - 拦截到 `windowBits == -15` 后先延迟底层 `zlib-ng` 状态分配（并复用每线程空闲 `zs_ctx`），热命中路径完全跳过 `32 KiB` 窗口分配与释放。
   - 首次调用 `inflate()` 时，取最开头 `klen = min(avail_in, 4096)` 字节压缩数据计算 **`XXH3_64bits`**（混入 `klen`）查 4096 桶内存哈希表 `g_idx`：
     - **未命中（`M_RECORD`）**：正常走 `zlib-ng` 解压并交还游戏，同时记录压缩输入每 `4 KiB` 块 `XXH3_64bits`（`bh[]`）和进度检查点（`ck[]`）。
     - **候选命中**：立即对输出页范围执行 `mincore()` 检查常驻位图：
       - **热页命中（`resident == npages`，`M_REPLAY`）**：进入只读 `mmap` 零拷贝高速回放路径（仍**绝不盲信前 4 KiB**，后续每吐出一段数据都要继续逐块校验）；
       - **冷页缺页（`resident < npages`）**：按 `cold_mode`（默认 `bypass`）前台零停顿回退 `zlib-ng` 实时解压，同时把该槽位按大小优先级送入 `W_REWARM` 后台回温。
3. **后台线程 `zcache-writer` 异步写盘、PTE 预填与优先回温（`writer_main`）**
   - 未命中录制时，主线程按 `64 KiB` 粒度把输入与输出拷入上限 `32 MiB` 的复用缓冲池即返回。
   - 独立后台线程主动重置 `nice=0`、全核亲和度与 `uclamp_min=0`，将连续输出页顺序写入 `zlib_ng_zcache_temp_<pid>.bin`（并调 `MADV_POPULATE_READ` 预填共享只读 `g_data_map` 的 PTE），将压缩输入隔离写入冷文件 `zlib_ng_zcache_in_<pid>.bin`（不建 `mmap`），最后原子入表并回收覆盖旧项的 `PUNCH_HOLE` 空洞。
   - 空闲时优先处理 `W_REWARM` 回温队列：大文件优先、`20 ms` 防抖、`out_off` 升序排批、`1 MiB` 切片 `WILLNEED` + `MADV_POPULATE_READ`。
4. **逐 `4 KiB` 块校验 + 零系统调用只读 `mmap` 直拷（`step_replay` / `serve`）**
   - 命中热回放时，先二分查检查点 `ck[]` 算出目标输出偏移需要核对到哪一块压缩输入，再对游戏送进来的压缩字节按每 `4 KiB` 算一次 `XXH3_64bits` 与 `bh[]` 逐块校验。
   - 仅在已核对通过的输入区间内，才直接从匿名缓存文件的只读 `mmap` 映射（`g_data_map`）走用户态 NEON `memcpy()` 零系统调用交付解压结果（若 `mmap` 不可用则自动回退 `pread()` 与 `64 KiB` 缓冲）。
5. **分歧/延展无缝回退重建（`fallback` / `rebuild`）与匿名生命周期**
   - 仅当出现 `fb_diverge`（前 `4 KiB` 相同但后续分叉）或 `fb_extend`（本次需要超过上次录制长度）时，按需从冷文件 `zlib_ng_zcache_in_<pid>.bin` 中 `pread` 读回已校验压缩前缀并重放精确恢复字典状态，随后切回 `zlib-ng` 解压交付并异步覆盖新记录。
   - 匿名临时文件创建后立即 `unlink()`，进程退出即自动销毁，零空间泄露与跨启动撕裂风险。

---

## 实测 Benchmark（骁龙 8 Elite / CPU 7）

![zcache CPU 7 Benchmark](docs/images/benchmark_cpu7.png)

### 模拟 Unity 真实读取流：`STORE`（冷/热）vs 原生/`zlib-ng` vs `zcache`（热态 / 逐出冷页旁路 / 150ms 回温恢复）

* **测试环境**：小米平板 8 Pro（骁龙 8 Elite），开启 CPU `105°C` 温度墙放宽以避免长跑降频；测试进程命名为 `UnityMain` 并绑定超大核 **`CPU 7`**；使用同一分区的未锁页 APK 副本 `test_base.apk`，冷读及逐出场景均通过 `fdatasync` + `POSIX_FADV_DONTNEED` + `mincore()` 验证常驻页比例；全部测试组先经全量输出 `XXH64` 逐字节校验一致，再取无哈希损耗的纯性能中位数。
* **测试样本**：直接抓取自邦邦国服真机的两份实际读取清单：
  - **结算流（`flow_settle.txt`）**：`1,056` 条目，`17.34 MiB` → **`149.70 MiB`**（`8.63×`，`1,024` 条大流缓存大小仅 **`151.8 MiB`**，较旧版 `268.9 MiB` **缩小 `43.5%`**）；
  - **进歌加载流（`flow_load.txt`）**：`506` 条目，`5.28 MiB` → **`45.74 MiB`**（`8.66×`，`493` 条大流缓存大小仅 **`46.8 MiB`**，较旧版 `100.4 MiB` **缩小 `53.4%`**）。

#### A. 页缓存热状态对比（`64 KiB` / `16 KiB` / `4 KiB`）

| 数据集 / 读块 | 直接读 `STORE` | 系统原生 `libz` | `zlib-ng v2.5` | `zcache` **冷建库 `P1`** | `zcache` **建完库首轮 `P2`** | `zcache` **稳态回放 `Steady`** | **稳态 vs 原生 `libz`** | **稳态 vs `STORE`** |
| :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **结算 `64 KiB`** | `16.39 ms` | `173.35 ms` | `61.02 ms` | `86.07 ms` | **`8.16 ms`** | **`7.79 ms` (`20.15 GB/s`)** | **快 `22.3×` (`-165.56 ms`)** | **快 `2.1×` (`-8.60 ms`)** |
| **结算 `16 KiB`** | `21.23 ms` | `177.05 ms` | `69.11 ms` | `92.52 ms` | **`9.07 ms`** | **`8.02 ms` (`19.56 GB/s`)** | **快 `22.1×` (`-169.03 ms`)** | **快 `2.6×` (`-13.21 ms`)** |
| **结算 `4 KiB`** | `28.15 ms` | `184.35 ms` | `74.11 ms` | `98.74 ms` | **`11.92 ms`** | **`10.92 ms` (`14.37 GB/s`)** | **快 `16.9×` (`-173.43 ms`)** | **快 `2.6×` (`-17.23 ms`)** |
| **进歌 `64 KiB`** | `4.97 ms` | `43.48 ms` | `18.54 ms` | `26.15 ms` | **`2.55 ms`** | **`2.22 ms` (`21.65 GB/s`)** | **快 `19.6×` (`-41.26 ms`)** | **快 `2.2×` (`-2.75 ms`)** |

#### B. 缓存被系统逐出 / 冷页对抗 + 后台大文件优先回温实测（`64 KiB` 主对比，含 `16K / 4K` 全冷对照）

| 逐出与冷页工况 | 旧版 `mmap` 硬踩缺页 | `STORE` / `zlib-ng` 全冷参考 | `zcache` **`bypass` 当轮耗时** | 空闲 **`150 ms` 优先回温后下轮** | **回温完成率** | **核心结论** |
| :---: | :---: | :---: | :---: | :---: | :---: | :--- |
| **结算 · `25%` 被逐出 (`64K`)** | — | — | **`21.92 ms`** | **`8.85 ms`** | **`256 / 256` (`100%`)** | 缺页命中部分直接走 `zlib-ng`，不阻塞热区 |
| **结算 · `50%` 被逐出 (`64K`)** | — | — | **`41.10 ms`** | **`8.96 ms`** | **`512 / 512` (`100%`)** | 空闲 `150 ms` 内全部恢复零缺页稳态 |
| **结算 · `100%` 仅 Cache 冷 (`64K`)** | `157.40 ms` | `61.02 ms` (`zlib-ng` 热) | **`62.30 ms`** | *(同全冷组 `150ms` 回温)* | `100%` | 比旧版硬读冷页快 **`2.53×`** |
| **结算 · `100%` APK+Cache 双冷 (`64K`)** | `164.41 ms` | `91.19 ms` (`STORE`) / `72.35 ms` (`zng`) | **`75.41 ms`** | **`9.41 ms`** *(曲线轮 `7.44 ms`)* | **`1,024 / 1,024` (`100%`)** | 比旧版快 **`2.18×`**，甚至快于冷 `STORE` (`91.19 ms`) |
| **结算 · `100%` 双冷 (`16K / 4K`)** | `162.69 / 164.51 ms` | `88.67 / 92.27 ms` (`STORE`) | **`82.91 / 87.37 ms`** | **`11.83 / 15.06 ms`** | **`1,024 / 1,024` (`100%`)** | `16K/4K` 小块读取下 `150ms` 后同样 100% 回温 |
| **进歌 · `25% / 50%` 被逐出 (`64K`)** | — | — | **`8.06 / 11.85 ms`** | **`6.33 / 4.16 ms`** | **`100%` (`123/123`, `246/246`)** | 轻度回收下甚至感知不到回退成本 |
| **进歌 · `100%` 仅 Cache / 双冷 (`64K`)** | `50.98 / 68.27 ms` | — | **`19.01 / 34.07 ms`** | **`3.08 ms`** | **`493 / 493` (`100%`)** | 仅 Cache 冷快 **`2.68×`**，双冷 `150ms` 即回 `3 ms` |

* **大文件优先回温节奏（结算 `151.8 MiB` `64K` 实测）**：全量同步回温总吞吐开销 **`121.86 ms`**；在前台仅停顿 **`100 ms`** 时，最大的一批资源（含 `9.61 MiB` 等 `27` 个大文件）已提前全部回温，当轮读取直降至 **`34.67 ms`**；停顿 **`150 ms`** 后 `1,024/1,024` 全部回温完毕，读取直接恢复 **`7.44 ms`**。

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

## 缓存文件与日志位置

- 缓存目录默认为白名单应用根目录：`/data/user/<userId>/<pkg>/`
- **热态只读映射匿名输出池**：`/data/user/<userId>/<pkg>/zlib_ng_zcache_temp_<pid>.bin`（仅存页对齐连续解压输出；`open()` 创建后立即 `unlink()`，仅由进程 FD 与只读 `g_data_map` 持有）。
- **冷区压缩输入保留文件**：`/data/user/<userId>/<pkg>/zlib_ng_zcache_in_<pid>.bin`（`open()` 后立即 `unlink()`，不进 `mmap`；仅在发生前缀分歧或超长读取 `rebuild()` 时按需 `pread`）。
- **精确清理**：初始化清理只精确匹配专属前缀文件（含旧版 `zc_<数字>.bin`、`zlib_ng_zcache_persist_*.bin*`、`zcache.log*` 与 `zlib_ng_zcache_stats.log*`），不触碰应用其它文件。
- **运行日志**：`/data/user/<userId>/<pkg>/zlib_ng_zcache_stats.log`（默认关闭，可在 `zcache.conf` 中设置 `log=1` 开启，新增冷页旁路、优先级回温耗时与队列统计字段）。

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
# 冷页被系统逐出时的处理策略：
#   bypass   - (默认) 前台零停顿回退当前 zlib 核心解压，并在后台大文件优先批量回温
#   adaptive - 仅对低压缩比大文件按需 pread 缓存，其余直退 zlib
#   pread    - 始终从缓存文件精确偏移 pread 读回
#   mmap     - 直接触发系统 mmap 缺页异常读取
cold_mode=bypass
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
python .\scripts\package.py .\out\zlib_ng_zcache_ksu_mtk-9400_v1.8.zip --plain .\out\zlib-ng-mtk-9400\libz.so --vendor .\out\zlib-ng-mtk-9400\libz.so
python .\scripts\verify_release.py .\out\zlib_ng_zcache_ksu_mtk-9400_v1.8.zip
```
