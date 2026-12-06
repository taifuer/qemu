# Pre-copy 最终 RAM 传输的取消响应

## 问题与基线

基线为本 fork `7461456c8acfd87582947965abe580c5a4ca7d05`，基于 QEMU
`v11.1.4`。最终 RAM drain 在持有 BQL 时等待网络发送，普通 QMP
`migrate_cancel` 因等待 BQL 而无法进入关闭迁移通道的代码。
主通道和 4 通道 multifd 已分别实际复现 10 秒 QMP 响应超时。

成立条件是：源 VM 已停止，剩余 RAM 正在最终发送；对端持续停止接收，
socket 缓冲或 multifd 发送槽被耗尽；取消使用普通 QMP 命令。
持续背压可让等待无限延长。网络恢复、I/O 报错或独立的 OOB `yank`
可以打断等待，因此这里确认的是持锁 I/O 导致控制路径饥饿；现有等待链
尚未形成已证明的两个 mutex 相互等待闭环。

## 上游对照

| 项目 | 上游 v11.1.4 | 本 fork 基线 | 上游 master 对照 |
|---|---|---|---|
| 提交 | `d82d18399754` | `7461456c8acf` | `1774f2209b91` |
| 最终 RAM drain 持 BQL | 是 | 是 | 是 |
| `multifd_send()` 持发送调度锁等待空闲槽 | 是 | 是 | 是 |
| `multifd_send_sync_main()` 持发送调度锁完成整个 barrier | 否 | 是 | 否 |
| 取消直接调用 `multifd_send_abort()` | 否 | 是 | 否 |

本 fork 基线的整个 `migration/ram.c` 与 release 相同。上述 release 与 master
的 `ram_save_complete()`、`migration_cancel()`、`qmp_migrate_cancel()` 和
`multifd_send_sync_main()` 函数逐字相同。master 对照固定到
`1774f2209b91274da1b83294a08ae1ab08995cd6`，其提交日期为 2026-12-04。

共享 VFIO 的 barrier 调度锁负责保持跨通道一致同步点。它与 RAM iovec 合并
均未引入这项 BQL 持锁发送行为。已有 `multifd_send_abort()` 不获取该调度锁，
可以直接关闭通道并唤醒 `channels_ready`、`sem_sync` 及设备等待者。

上游已有 `37c74b1dbb20`，修复发送线程退出时遗漏同步唤醒；网络一直阻塞时，
发送线程尚未退出，仍需要可执行的取消入口。直接向上游移植本次 BQL 修改，
还需处理其取消路径对所有 multifd 通道的主动中断。

## 线程和锁依赖

| 等待位置 | 基线迁移线程持锁 | 阻塞对象 |
|---|---|---|
| RAM 主通道发送 | BQL、`bitmap_mutex` | socket 可写 |
| `multifd_send()` | BQL、`bitmap_mutex`、`multifd_send_mutex` | `channels_ready` |
| `find_dirty_block()` 内 per-round barrier | 同上 | `channels_ready`、`sem_sync` |
| 兼容旧目的端的 per-section barrier | BQL、`multifd_send_mutex` | 同上 |
| RAM 末尾 `qemu_fflush()` | BQL | 主通道可写 |

现代 per-round barrier 位于扫描 dirty block 的循环内，分析需要覆盖这一层。
普通 `migrate_cancel` 未声明 `allow-oob`，需要主线程取得 BQL 后执行。

```mermaid
sequenceDiagram
    participant Q as QMP 主线程
    participant M as 迁移线程
    participant W as multifd 发送线程
    participant D as 目标端
    Note over M: 持 BQL 与 bitmap_mutex
    M->>W: 持调度锁派发 RAM 或请求 SYNC
    W->>D: 发送数据
    Note over W,D: 目标停止接收，网络写阻塞
    M->>M: 等待 channels_ready 或 sem_sync
    Q->>Q: 等待 BQL，取消命令尚未执行
    Note over Q,M: 关闭通道的取消路径也被等待挡住
```

主通道模式下，由迁移线程直接阻塞于网络写；QMP 等待 BQL 的关系相同。

## 修复实现

生产改动仅涉及 `migration/ram.c` 和 `migration/migration.c`：

1. 将原 `ram_save_complete()` 的发送体原样提取为
   `ram_save_complete_data()`。外层 wrapper 在普通源迁移线程的流式
   pre-copy 路径释放 BQL，调用发送体后恢复 BQL，覆盖全部成功和错误返回。
2. 在源 VM 成功停止后、最终切换准备前，关闭 auto-converge 的
   dirty-sync 定时器。已有迁移收尾继续负责完整 CPU 节流停止。

释放范围覆盖 RAM 页发送、内部 multifd barrier 和末尾 flush。
`bitmap_mutex`、RCU 和 multifd 调度锁保持原有保护与作用域；
恢复 BQL 发生在这些内部作用域退出之后。

同步快照、post-copy、COLO、CPR、mapped RAM 和 RDMA 保持原 BQL 规则。
特别是 mapped RAM 的文件 bitmap 遍历处于原 RCU 作用域之外，本次保留其
BQL 保护。修改不增加迁移参数、后台线程或线上协议字段。

```mermaid
sequenceDiagram
    participant Q as QMP 主线程
    participant M as 迁移线程
    participant W as multifd 发送线程
    participant D as 目标端
    Note over M: VM 已停止，最终 dirty sync 已完成
    M->>M: 释放 BQL，再进入原 bitmap 作用域
    M->>W: 持调度锁派发 RAM 或请求 SYNC
    W->>D: 发送阻塞
    Q->>Q: 取得 BQL，执行 migrate_cancel
    Q->>W: shutdown 通道，设置退出并唤醒信号量
    Note over Q,W: abort 不获取发送调度锁
    W-->>M: 网络等待与同步等待返回
    M->>M: 退出调度锁、bitmap 和 RCU 作用域
    M->>M: 恢复 BQL，执行已有失败收尾
    Note over Q,M: 源 VM 恢复；cleanup 完成后状态为 cancelled
```

## 锁和生命周期正确性

- **BQL 与 bitmap 顺序：**在外层释放 BQL；发送体返回后再恢复。
  若在 `multifd_send()` 内部局部释放再获取 BQL，调用方可能仍持 bitmap，
  会新增 `bitmap_mutex → BQL`，与现有反向顺序冲突。
- **dirty-sync 定时器：**虚拟时钟停止后，已经到期但尚未执行的回调仍可能
  运行一次。它持 BQL 进入 bitmap sync，可重新挡住取消。最终 dirty sync
  不增加 `dirty_sync_count`，不能依赖计数变化来消除这项时序。
  `cpu_throttle_dirty_sync_timer(false)` 在 BQL 内撤销此回调；
  最终 sync 的 `cpu_throttle_set()` 不会重启它。
- **bitmap 生产者：**原 RCU 和 bitmap 保护继续覆盖 RAM 扫描；最终 dirty
  sync 的 balloon 通知已停止 free-page hint。退出 bitmap 之后才重取 BQL。
- **VM 状态：**最终 dirty sync 仍在 BQL 内；源 VM 保持 `FINISH_MIGRATE`，
  `qmp_cont()` 在此状态拒绝运行。QMP 取消只设置状态、shutdown 和唤醒，
  不直接释放 RAMState。
- **恢复与重试：**迁移线程退出发送体后，既有 `migration_iteration_finish()`
  重新激活块设备、发送失败通知并按原运行状态恢复 VM；随后 cleanup BH
  清理迁移资源。再次迁移等待 `CANCELLED`，而非仅等待命令返回。
  下一次迁移 setup 会重新启用 dirty-sync 定时器并重置计数缓存。

这些软件测试使用无磁盘、无 VFIO 的 TCG VM，实际验证源执行恢复和内存重迁移；
块设备重新激活与 VFIO 回退沿用既有收尾，本次通过调用链分析核对。

## 可控故障注入

复用 `tests/migration-shmem-smoke.py` 的真实 QEMU/TCG、TCP、QMP 和内存校验：

1. 64 MiB VM 内预置 48 MiB 确定性非零随机数据；小 BIOS 持续更新 RAM 计数器。
2. 设置初始带宽 64 KiB/s、切换带宽估计 1 GiB/s、停机预算 1000 ms。
   `pause-before-switchover` 只用于建立可控起点，断言待传 RAM 至少 32 MiB。
3. `SIGSTOP` 目标进程并确认已停止，然后发送 `migrate-continue`。
4. 等待 trace 中 `ram_save_complete(dirty >= 8192, done=0)`，确认源计数器
   已停止，200 ms 后仍未出现 `done=1`，再发送 `migrate_cancel`。
5. 分别检查 QMP 响应、`CANCELLED` 和源计数器继续增长。
   **目标保持冻结直到源恢复通过验证。**
6. 使用同一个源进程向新目标重迁移，逐字节及 SHA-256 校验全部 48 MiB，
   并确认目的端计数器继续运行。

超时前保存 `.timeout.trace`，以保留清理前证据。异常清理关闭目标连接后，
排队中的 QMP 命令可能才开始执行，不能用清理后的 trace 推断此前已有响应。

```bash
python3 tests/migration-shmem-smoke.py \
  --qemu build/qemu-system-x86_64 \
  --work-dir build/final-drain \
  --final-drain-only --channels 4
```

`--channels 0` 测主通道；`--tls`、`--compression zlib|zstd` 和
`--auto-converge` 复用同一测试。原测试的切换前取消仍独立保留。

## 本地验证结果

构建环境：Debian 13 / x86_64，TCG，GCC 14.2，`--enable-werror`，
启用 log trace、GnuTLS 和 zstd。基线二进制在修改生产代码前独立保留。

| 配置 | 基线 QMP 响应 | 修复后 QMP 响应 | 修复后取消及源恢复 | 重迁移校验 |
|---|---:|---:|---:|---|
| 主通道 | 10,010.1 ms 超时 | 0.4 ms | 24.1 ms | 48 MiB 通过 |
| multifd 1 通道 | — | 0.6 ms | 1.5 ms | 48 MiB 通过 |
| multifd 4 通道 | 10,028.7 ms 超时 | 0.5 ms | 1.1 ms | 48 MiB 通过 |
| multifd 4 + TLS | — | 0.7 ms | 1.7 ms | 48 MiB 通过 |
| multifd 4 + zlib | — | 0.7 ms | 1.7 ms | 48 MiB 通过 |
| multifd 4 + TLS + zstd | — | 0.5 ms | 1.7 ms | 48 MiB 通过 |
| multifd 4 + auto-converge | — | 2.1 ms | 4.8 ms | 48 MiB 通过 |

以上是一次完整本地矩阵的观测值；取消及恢复时间包含状态轮询与计数器检查。
7 个新场景均通过，每个产生进入阻塞、取消、重迁移三条结果记录。
既有 122 个 C 用例、7 个报告解析测试、25 项 TCG 结果也通过。
本地 qtest 创建 AF_UNIX socket 受到环境限制；生产修复提交 `244c87be4bfc`
的 [Fork CI](https://github.com/taifuer/qemu/actions/runs/47663609411)
已通过全部验收，包括 7 个既有 migration qtest、新增矩阵及 ABI 对照，并保存 trace。

**动态覆盖：**本次验证了主通道与 multifd 在最终 RAM drain 遭遇背压时的
取消、源虚机恢复及再次迁移。`sync_wait_after_final_entry=false` 表示未观察到
位于 barrier 首个 `channels_ready` 等待之后的 trace，尚未区分派发等待与
barrier 首个等待。最终扫描延续先前游标，剩余 RAM 总量也无法单独区分这两处。
各 barrier 等待点、末尾独立 flush 和过期待执行的 dirty-sync timer 窗口已完成
源码锁序分析，尚未分别定点注入。`auto-converge` 用例验证能力开启时的取消
与重试；过期回调的精确窗口仍列为源码分析覆盖。

实测原始记录、基线清理前 trace 和构建源码摘要见
[验证记录](ram-final-drain-cancel-results.json)。

## 源码依据

- [Fork 基线 RAM 路径](https://github.com/taifuer/qemu/blob/7461456c8acfd87582947965abe580c5a4ca7d05/migration/ram.c)
- [Fork 基线 multifd 与 abort](https://github.com/taifuer/qemu/blob/7461456c8acfd87582947965abe580c5a4ca7d05/migration/multifd.c)
- [Fork 基线取消与恢复](https://github.com/taifuer/qemu/blob/7461456c8acfd87582947965abe580c5a4ca7d05/migration/migration.c)
- [上游 release RAM](https://github.com/qemu/qemu/blob/d82d183997549b1c62836a19621dad1cb48fbaf5/migration/ram.c)
- [上游 master RAM](https://github.com/qemu/qemu/blob/1774f2209b91274da1b83294a08ae1ab08995cd6/migration/ram.c)
- [上游 master 取消](https://github.com/qemu/qemu/blob/1774f2209b91274da1b83294a08ae1ab08995cd6/migration/migration.c)
- [上游 master multifd](https://github.com/qemu/qemu/blob/1774f2209b91274da1b83294a08ae1ab08995cd6/migration/multifd.c)
- [上游发送线程退出唤醒修复](https://github.com/qemu/qemu/commit/37c74b1dbb205506dc17cfc9cb3ba3ae7e207986)
- [QMP cancel 声明](https://github.com/taifuer/qemu/blob/7461456c8acfd87582947965abe580c5a4ca7d05/qapi/migration.json#L1280)
- [OOB yank 声明](https://github.com/taifuer/qemu/blob/7461456c8acfd87582947965abe580c5a4ca7d05/qapi/yank.json#L98-L100)

OOB `yank` 需管理连接提前协商 OOB，并执行已注册通道的 shutdown；它属于
I/O 故障处理入口。本回归始终使用普通 `migrate_cancel` 和 `CANCELLED` 判据。
