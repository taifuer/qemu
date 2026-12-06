# QEMU 迁移优化：改动范围与数据路径

本文按**传输对象和数据路径**组织本 fork 的改动：VFIO 主通道、VFIO 设备状态 multifd、通用 RAM multifd。共享接口、缓冲区优化、顺序与生命周期、统计与验证分别说明。

性能改动基线：QEMU `v11.1.4`（`d82d18399754`）至 `cbeff777bbfd`；AMD GIM `9.4.0.K` 至 `07fa7816b7c6`。后续 [最终 RAM 传输取消修复](ram-final-drain-cancel.md) 独立记录正确性分析与验证。本文讨论 pre-copy 迁移模式，分别说明运行中的预拷贝迭代和最终停机阶段；VFIO `STOP_COPY` 属于最终停机阶段。

## 1. 传输对象与执行阶段

| 路径 | 传输对象 | 运行中的预拷贝迭代 | 最终停机阶段 |
| --- | --- | --- | --- |
| VFIO 主通道 | 驱动导出的设备状态字节流 | `vfio_save_iterate()` → `vfio_save_block()` | 设备 multifd 关闭时继续使用 |
| VFIO 设备状态 multifd | 同一设备状态流及最终设备配置 | 设备数据仍走主通道 | `save_complete_precopy_thread` 进入 `STOP_COPY` 后使用 |
| RAM multifd | Guest 系统 RAM | 多通道传输 RAM | 多通道传输剩余 RAM |

VFIO multifd 与 RAM multifd 的上游实现原本就存在。本 fork 为前者接入共享区间和完成回调，为后者增加连续页 iovec 合并。提前协商多借用模式，是为了让 VFIO 预拷贝和最终阶段复用同一 session。

源码：[VFIO 主通道](https://github.com/taifuer/qemu/blob/cbeff777bbfda2bd54009c100666f05baf92e5ea/hw/vfio/migration.c)、[VFIO multifd](https://github.com/taifuer/qemu/blob/cbeff777bbfda2bd54009c100666f05baf92e5ea/hw/vfio/migration-multifd.c)。

## 2. QEMU 已实现的优化

### 2.1 共享关闭时也有收益的改动

| 改动 | 原始实现 | 当前实现 | 作用范围 |
| --- | --- | --- | --- |
| VFIO multifd 单缓冲接收 | 通用层先接收整包，再 `g_memdup2()` 到 VFIO 排序缓冲 | 先读取包头，再直接接收到最终排序缓冲 `lb->data` | VFIO multifd 的 buffered 接收分支，包含legacy/unmarked 发送端和非共享目标；省一次完整 payload memcpy |
| 设备 ID 内联 | 每个设备包 `g_strdup()`，完成后释放 | 既有 send-data slot 内保存 256 字节 ID | shared、legacy 设备包均省一次分配与释放；64 位宿主每个 slot 内联多占 248 字节 |
| 接收元数据及时回收 | GArray 随历史最大 packet idx 扩张 | hash table 只保留尚未退休的包，完成前缀及时删除 | VFIO multifd；元数据纳入排队内存预算 |
| RAM 连续 iovec 合并 | 每个非零 RAM 页一个描述符 | 按原页序合并地址连续的页 | 未压缩 RAM multifd 网络路径，源端与目的端均生效 |

旧主通道 staging buffer 还改为**首次 legacy `read()` 时分配**。共享会话、只使用 legacy multifd worker 的会话可省去这块最多 1 MiB 的闲置缓冲；实际使用旧主通道的会话仍分配相同大小的缓冲。

其中，单缓冲接收、ID 内联和元数据回收改善设备数据路径；RAM iovec 合并单独作用于 Guest RAM。实现说明分别见 [VFIO 缓冲管理](vfio-shmem-cleanup.rst) 与 [RAM iovec 合并](multifd-iov.rst)。

### 2.2 共享传输的 QEMU 配套实现

| 配套实现 | 解决的问题 |
| --- | --- |
| 主通道源端 `async + flush` | 让 QEMUFile 直接引用共享 payload，明确发送完成后归还区间的时机 |
| 主通道目的端 `qemu_file_read_into()` | 将尚未预读的 payload 直接接收到共享映射，完整接收后 COMMIT |
| multifd 源端外部 iovec 与完成回调 | 多个 channel 引用驱动区间，省去入队 payload 副本，网络消费完成后 RELEASE |
| multifd 目的端按序预留、并行填充 | 将网络数据直接填入 ring，同时保持驱动消费的字节流顺序 |
| 有限在途窗口与多 VF FIFO 准入 | 限制借用和排队规模，使多个设备 producer 按序获得 channel 资源 |
| 接收准备合并加锁 | 将 ready、共享模式与窗口检查合并到一次接收锁获取，实际读取时继续检查取消与索引 |

当前 `async + flush` 只接入**共享主通道源端**。legacy 主通道继续使用 `qemu_put_buffer()`；legacy multifd 源端仍保留入队 `g_memdup2()`。以上配套共同构成共享传输，性能对照时按主通道与 multifd 分别测量。

## 3. VFIO 主通道的数据路径

以下图先展示大块 dirty framebuffer 数据。源端 GPU DMA 与目的端 GPU DMA 沿用驱动原路径；Socket/TLS 内部处理统一放在 QIO 节点。实线表示数据传输，虚线表示同一物理页的映射关系。

### 3.1 源端：去掉两处 payload 中转

```mermaid
flowchart TB
    V["源端 GPU framebuffer"] -->|"GPU DMA"| R["驱动迁移 ring"]
    R -->|"原始：read / copy_to_user"| B["QEMU VFIO data_buffer"]
    B -->|"原始：qemu_put_buffer / memcpy"| F["QEMUFile 内部缓冲"]
    F --> N["QIO：Socket 或 TLS 发送"]
    R -.->|"当前：mmap 同一物理页"| M["QEMU 共享映射"]
    M -->|"当前：async 引用，flush 发送"| N
```

原路径有两处显式 payload 搬运：驱动 ring → QEMU `data_buffer`，以及 `data_buffer` → QEMUFile 内部缓冲。共享映射替代前者，`qemu_put_buffer_async()` 的地址引用替代后者。`qemu_fflush()` 成功后才 RELEASE；按块 flush 保证驱动复用该范围时，QEMU 已结束对它的发送访问。

这套路径使用 QIO 普通发送语义。Socket 内核缓冲和 TLS 加密继续使用各自的处理流程。

### 3.2 目的端：直接填充共享区间

```mermaid
flowchart TB
    N["QIO：Socket 或 TLS 接收"] -->|"原始 payload 接收；当前帧头预读"| F["QEMUFile 内部缓冲"]
    F -->|"原始：write / copy_from_user"| R["驱动迁移 ring"]
    N -->|"当前：未预读 payload 直接接收"| M["QEMU 已 RESERVE 的共享映射"]
    F -->|"当前：已预读 payload 部分 memcpy"| M
    M -.->|"同一物理页；完成后 COMMIT"| R
    R -->|"GPU DMA"| V["目的端 GPU framebuffer"]
```

原版 `qemu_file_get_to_fd()` 直接 `write(data_fd, f->buf, ...)`，目的端 QEMU 原本就没有另一块 VFIO 用户态中转缓冲。新增 `qemu_file_read_into()` 先消费 QEMUFile 已预读的数据，再把剩余部分直接读入共享映射，省去向驱动 `write()` 产生的 `copy_from_user()`。已预读 payload 部分保留一次 memcpy。

源码：[原版接收](https://github.com/taifuer/qemu/blob/d82d183997549b1c62836a19621dad1cb48fbaf5/migration/qemu-file.c)、[当前 QEMUFile](https://github.com/taifuer/qemu/blob/cbeff777bbfda2bd54009c100666f05baf92e5ea/migration/qemu-file.c)、[当前 VFIO 接入](https://github.com/taifuer/qemu/blob/cbeff777bbfda2bd54009c100666f05baf92e5ea/hw/vfio/migration.c)。

## 4. VFIO multifd 的数据路径

本节处理最终停机阶段的设备 DATA packet。设备 CONFIG packet 保持缓冲和既有加载时序。multifd 通过自己的 QIO channel 传输，payload 绕过主通道 QEMUFile。

### 4.1 源端：外部 iovec 代替入队复制

```mermaid
flowchart TB
    R["驱动迁移 ring"] -->|"原始及当前 legacy：read / copy_to_user"| P["VFIO 临时 packet"]
    P -->|"g_memdup2"| B["multifd 自有 payload 副本"]
    B --> N["multifd channel：core 追加外层包头"]
    R -.->|"当前 shared：mmap 与 PEEK"| M["共享 payload 映射"]
    M -->|"外部 iovec 引用"| N
    H["独立 12 字节 VFIO 包头"] -->|"外部 iovec 引用"| N
```

共享源端用两个外部 iovec 表示 12 字节 VFIO 包头与共享 payload；multifd core 另外添加自己的 device-state 包头。完成回调在 channel 消费完当前任务后 RELEASE。每 VF 的在途任务数受 `min(max_leases, multifd_channels)` 限制。

这项优化利用已有的多通道传输，改变 payload 所有权与回收时机。GPU copy worker 仍沿用原有同步搬运方式。

### 4.2 目的端：分开看单缓冲接收与共享直接接收

```mermaid
flowchart TB
    N["multifd channel"] -->|"原始：整包接收"| T["通用层临时 packet 缓冲"]
    T -->|"原始：g_memdup2"| B["VFIO 最终排序缓冲"]
    N -->|"当前 buffered：读头后直接接收"| B
    B -->|"非共享目标：按序 write / copy_from_user"| R["驱动迁移 ring"]
    N -->|"当前 marked DATA：按序 RESERVE 后接收"| M["共享目标映射"]
    B -->|"unmarked 发送端接入共享目标：按序 memcpy 回放"| M
    M -.->|"同一物理页；完成后 COMMIT"| R
```

这里包含两层收益：

1. **单缓冲接收：**channel callback 先读取包头，随后直接填充最终的 `lb->data`。shared 关闭或对端为 legacy/unmarked 发送端时，也省去原来“通用收包缓冲 → VFIO 排序缓冲”的完整 payload memcpy。
2. **共享直接接收：**发送端声明 `ORDERED_ADMISSION`，且目标已建立共享 backend 时，网络线程直接填充预留的 ring 范围。多个包可乱序完成，驱动只发布连续完成前缀。unmarked 发送端（包括当前 legacy 模式与旧版本 QEMU）继续先收完整包，再按序回放。

接收元数据单独保存在 hash table 中，完成前缀退休后删除。共享直接路径额外限制 idx 窗口，控制已接收但尚未完成 QEMU 元数据通知的包数。

源码：[原版 multifd 收包](https://github.com/taifuer/qemu/blob/d82d183997549b1c62836a19621dad1cb48fbaf5/migration/multifd.c)、[原版 VFIO 排序副本](https://github.com/taifuer/qemu/blob/d82d183997549b1c62836a19621dad1cb48fbaf5/hw/vfio/migration-multifd.c)、[当前 channel callback](https://github.com/taifuer/qemu/blob/cbeff777bbfda2bd54009c100666f05baf92e5ea/hw/vfio/migration-multifd.c)、[有序共享接收](https://github.com/taifuer/qemu/blob/cbeff777bbfda2bd54009c100666f05baf92e5ea/hw/vfio/migration-multifd-recv.c)。

### 4.3 驱动流中保留的工作

AMD ring 同时承载每帧前缀和 dirty framebuffer 数据。前缀包含 header、context、manifest、bitmap 及对齐填充；其 private message buffer 与 ring 间的复制继续保留，长度可能按运行时 dirty-page 粒度对齐至 MiB 级。manifest 也可能来自固件与 GPU scratch 的导出。大块 dirty framebuffer 直接在 ring 与 framebuffer 间 DMA。

图中标出的复制消除针对 ring 与 QEMU 间的数据搬运，以及相应 QEMU payload 副本。AMD 帧格式、manifest 导入／导出、GPU DMA 和普通 Socket/TLS 处理保持各自职责。驱动细节见 [AMD 共享缓冲设计](https://github.com/taifuer/MxGPU-Virtualization/blob/07fa7816b7c67d889e7a94cc448f3710435aaec4/gim/docs/development/migration-shmem.md)。

## 5. RAM multifd：独立的描述符优化

原版 RAM multifd 已直接引用 Guest RAM。本次合并的是本地 I/O 描述符，不增加 payload 缓冲，也不改变线上页序。

```mermaid
flowchart TB
    P["原页序：0、1、4、5、6、2"] --> O["原始：6 个单页 iovec"]
    P --> A["当前：0–1、4–6、2，共 3 个 iovec"]
    O --> Q["QIO 传输相同的 payload 字节序"]
    A --> Q
    H["独立 packet header"] --> Q
```

源端在零页检测后按现有 offset 顺序合并；目的端逐页更新接收 bitmap，再使用同样的区间构造接收 iovec。相邻页只在同一 RAMBlock、同一批次中合并。

| 连续 128 个非零 4 KiB 页 | 原始 | 当前 |
| --- | ---: | ---: |
| 普通发送，包含独立 header | 129 个 iovec | 2 个 iovec |
| 目的端 payload | 128 个 iovec | 1 个 iovec |
| payload 字节数 | 512 KiB | 512 KiB |

收益是减少 descriptor 处理和人为的页边界。普通 `writev()` 本就能一次接收多个 iovec，性能评估需要测量 CPU 和吞吐；预分配数组容量、packet 数及 payload 大小保持原值。mapped RAM 文件路径、压缩路径和 VFIO device payload 使用各自原有处理方式。

详细设计：[multifd-iov.rst](multifd-iov.rst)。生产实现：[multifd-iov.h](https://github.com/taifuer/qemu/blob/cbeff777bbfda2bd54009c100666f05baf92e5ea/migration/multifd-iov.h)、[multifd-nocomp.c](https://github.com/taifuer/qemu/blob/cbeff777bbfda2bd54009c100666f05baf92e5ea/migration/multifd-nocomp.c)。

## 6. 顺序、生命周期与观测

这些机制支撑共享传输的正确性和可验证性，性能评估与 payload 优化分别记录。

| 机制 | 作用 |
| --- | --- |
| session、映射、lease 引用 | 保证迟到回调期间页仍有效，最后一个引用退出后才解除映射 |
| 跨 channel 的一致 SYNC 边界 | 避免直接接收按 idx 等待时形成跨 SYNC 的循环等待 |
| CONFIG 边界、idx 窗口、预算检查 | 检测非法包并限制队列；及时唤醒已失去接收资格的等待者 |
| shutdown、唤醒、回调排空与 join 顺序 | 让取消和网络失败结束借用，随后销毁上下文 |
| 共享等待与发送期间释放 BQL | 让相关共享路径阻塞时仍可处理 QMP；普通流式 pre-copy 的最终 RAM drain 由独立修复在外层释放 BQL |
| trace 与报告 | 记录共享完成字节、兼容回放复制、借用峰值和各类等待，为实机对照定位瓶颈 |

`copied_bytes` 记录 unmarked 发送端向共享 ring 回放的 memcpy；QEMUFile 预读 payload、Socket/TLS 内部复制有各自路径。`shared_bytes` 表示排除兼容回放后，成功 RELEASE／COMMIT 的 payload 字节；`compat_bytes` 单独记录成功提交的兼容回放字节，两者互斥。统计定义和取消时序见 [共享实现](vfio-shmem.rst)。

## 7. 文档与验证索引

| 文档 | 主要内容 |
| --- | --- |
| 本文 | 优化分类、阶段范围、原始与当前数据路径 |
| [vfio-shmem.rst](vfio-shmem.rst) | 共享 ABI 接入、配置、所有权、多通道顺序、兼容及验收 |
| [vfio-shmem-cleanup.rst](vfio-shmem-cleanup.rst) | VFIO 接收缓冲、元数据、ID 分配与控制流程精简 |
| [multifd-iov.rst](multifd-iov.rst) | 通用 RAM 描述符优化及独立测试 |
| [ram-final-drain-cancel.md](ram-final-drain-cancel.md) | 最终 RAM drain 的取消、锁序及源 VM 恢复验证 |
| [AMD dirty-run 设计](https://github.com/taifuer/MxGPU-Virtualization/blob/07fa7816b7c67d889e7a94cc448f3710435aaec4/gim/docs/development/migration-precopy-runs.md) | 驱动连续脏页区间与 DMA 请求边界，legacy/shared 均适用 |

上述生产版本已通过 QEMU 122 个 C 用例、7 个报告测试、25 项 TCG 迁移／故障恢复结果，以及托管 CI 的 7 个既有 migration qtest。AMD 两个种子的生产 helper、并发模拟、sanitizer 和 ABI 检查通过。GPU 性能由实机对照记录。

验证记录：[QEMU CI](https://github.com/taifuer/qemu/actions/runs/47598190063)、[AMD CI](https://github.com/taifuer/MxGPU-Virtualization/actions/runs/47598338254)。
