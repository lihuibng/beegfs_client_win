BeeGFS Windows 0.3.28 跨客户端一致性测试包
==========================================

用途：在另一台机器上验证 0.3.28 部署包的跨客户端数据一致性，重点是内核 mmap
（已打开的内存映射视图能否看到另一个客户端写入的数据）和 Windows ACL/EA 缓存刷新。

前置条件
--------
1. 已用 beegfs-client-0.3.28-win64.zip 安装并成功挂载（例如 X:）。
2. 安装包内 winfsp-x64.sys 的 SHA-256 必须是
   6EAD58F42984FF95B0D20DF7F3EFB66E0BEBC73ABFFF060EAA28B143B4F9E31B
   （含 cache-purge 补丁；不含该补丁时第 2 步会显示 STALE）。
3. 服务端 meta 已开启 sysRemoteInvalEnabled=true（实验室已开启）。
4. 服务端 meta 已开启 storeClientXAttrs=true（ACL 测试需要；实验室已开启）。
5. 目录 X:\win-mut 可写（测试会在其中创建临时文件）。

测试工具（本目录）
------------------
handle_invalidation_test.exe  打开句柄的预读缓存是否被远端修改刷新
mmap_cross_client_test.exe    跨客户端 mmap 一致性（重点）
mmap_test.exe                 单客户端映射读写
acl_invalidation_test.exe     Windows ACL/EA 缓存是否在远端修改后刷新（重点）
mmap_dirty_conflict_test.exe  远端截断与本地脏映射页冲突（期望截断后的大小保持）
append_race_test.exe          同一句柄的并发追加写（期望两个缓冲区都完整保留）
async_flush_test.exe          flush 是否等待排队的异步写（需挂载时注入延迟）
winfsp-tests-x64.exe          WinFsp 一致性套件
winfsp-x64.dll                WinFsp 用户态库（与 winfsp-tests 同目录，app-local）
VC 运行库 DLL                 已随包提供（app-local），无需另装

注意：测试程序只在本机运行；它会以第二个协议客户端身份连接服务器，
因此不需要第二台安装客户端的机器。

步骤
----
1. 打开 cmd（建议以管理员身份，便于查看日志）：

   handle_invalidation_test.exe X: 192.0.2.20
   期望输出：
     mounted handle prefetched 131072 bytes of 'a'
     second client overwrote the file with 'b'
     same handle saw the new data: yes

2. 跨客户端 mmap 一致性（核心）：

   mmap_cross_client_test.exe X: 192.0.2.20
   期望输出：
     mapped view initial byte='a'
     mapped view after remote overwrite (truncated, meta push): byte='b' (fresh)
     local WriteFile ok=1; mapped view byte='d' (updated)
     mapped write visible to second client after flush: yes

   若第二行显示 STALE：
   - 先核对 winfsp-x64.sys 哈希（见上）；
   - 查看 C:\ProgramData\beegfs-win-mount.log 是否有错误；
   - 确认服务端 sysRemoteInvalEnabled=true；
   - 把完整输出和日志发回。

3. Windows ACL/EA 缓存（重点）：

   acl_invalidation_test.exe X: 192.0.2.20
   期望输出：
     local ACL persisted: Everyone mask=0x120089
     remote ACL after invalidation: Everyone mask=0x120116
     ACL cache refreshed after remote change: OK
     local EA persisted: user.probe='one'
     EA cache refreshed after remote change: OK

   该测试设置一个只读 ACL 和一个 EA，由第二个协议客户端改写持久化的
   user.windows.acl / user.windows.eas 并触发 meta 失效，然后重新打开文件；必须读到新的
   只写 ACL 和新的 EA 值。若显示 "ACL cache was not refreshed" 或 "EA cache was not
   refreshed"，请把 0.3.28 安装包、测试输出和挂载日志发回。

4. WinFsp 一致性套件（在本目录内运行，或把整个目录加入 PATH）：

   winfsp-tests-x64.exe --external --resilient X:
   期望最后打印 "--- COMPLETE ---" 且退出码为 0（78 项测试）。

5. 单客户端映射：

   mmap_test.exe X:
   期望 "mapped read-back: match" 与 "protocol read-back ... match=1"。

6. 同尺寸数据覆盖（含 2026-11-22 默认轮询加固）

   更正：本实验室 meta 的推送失效覆盖同尺寸写入。探针实测：另一客户端做同尺寸写入后，
   本端 watcher 收到该 entry 的 invalidation（mtime 同步前移），因此带 cache-purge 驱动
   的普通 0.3.28 挂载即可让映射视图刷新，无需轮询。

   步骤 A（用普通 0.3.28 挂载验证）：
     set BEEGFS_MMAP_TEST_SAMESIZE=1
     mmap_cross_client_test.exe X: 192.0.2.20
   期望：
     mapped view after remote overwrite (same-size (no truncate)): byte='b' (fresh)

   步骤 B（服务器不推送失效时的轮询回退，已在实验室 A/B 验证）：
   a. 把 `beegfs_mount-coherence-dev.exe` 复制到安装目录（与 winfsp-x64.dll 同目录）。
   b. 先做反向对照（关闭推送且显式关闭轮询，期望 STALE）：
      set BEEGFS_NO_PUSH_INVALIDATION=1
      set BEEGFS_MMAP_COHERENCE_MS=0
      set BEEGFS_MMAP_TEST_SAMESIZE=1
      set BEEGFS_MMAP_TEST_DELAY_MS=1500
      beegfs_mount-coherence-dev.exe X: 192.0.2.20
      mmap_cross_client_test.exe X: 192.0.2.20
   c. 再做默认轮询（关闭推送、默认 1000ms，期望 FRESH）：
      set BEEGFS_NO_PUSH_INVALIDATION=1
      beegfs_mount-coherence-dev.exe X: 192.0.2.20
      mmap_cross_client_test.exe X: 192.0.2.20
      挂载日志应出现 "coherence poll every 1000 ms (default: no push)" 与
      "purge 1 open path(s) for entry ..."。
   0.3.28 起轮询默认开启（无推送 1000ms；有推送时 5000ms 安全网），
   BEEGFS_MMAP_COHERENCE_MS=0 关闭、其他值覆盖（最小 250ms）。轮询会先刷新脏映射页
   再失效（会写回服务器），适合读多写少；每个打开文件每周期一次 stat。
   开发版挂载程序与 0.3.28 同源。
   注意 BeeGFS mtime 精度为 1 秒，同秒内同尺寸覆盖对轮询不可见，故测试使用
   BEEGFS_MMAP_TEST_DELAY_MS=1500。

7. 脏映射页与远端截断（重点）：

   mmap_dirty_conflict_test.exe X: 192.0.2.20
   期望：
     server size after invalidation/purge: 0
     server size after local close: 0
     remote truncate preserved: yes

   可用 `set BEEGFS_DIRTY_TRUNCATE_SIZE=4096` 测非零截断；保留范围内的首字节可能显示
   本地脏页（'x'），即无锁时的 last-writer-wins，但截断后的大小必须保持，不能被脏页写回
   重新扩展。

8. 并发追加写（重点）：

   append_race_test.exe X:
   期望：
     size=2097152 expected=2097152
     read=2097152 A=1048576 B=1048576
     append race: OK

   两个线程通过同一个 FILE_APPEND_DATA 句柄各追加 8 个 128 KiB 块；两个缓冲区都必须
   完整落盘，不能被同一个偏移覆盖。

一键 A4 验收
------------
在解压后的测试包目录，以管理员 PowerShell 运行：

   powershell -ExecutionPolicy Bypass -File a4-acceptance.ps1 `
     -PackageDir D:\beegfs-win64 -TestsDir . -Server 192.0.2.20 -Drive X:

脚本会检查安装包文件、版本、winfsp-x64.sys 哈希、WinFsp 服务、hello.txt，
并依次运行 handle_invalidation_test、acl_invalidation_test、mmap_test、
mmap_dirty_conflict_test、append_race_test、mmap_cross_client_test 和 winfsp-tests，
生成 A4-REPORT.txt；退出码 0 表示全部通过。
若 X: 已挂载则直接使用，否则临时挂载并在结束后卸载。随后在空闲的 Y: 上临时挂载一个
BEEGFS_ASYNC_WRITE_DELAY_MS=1000 的实例运行 async_flush_test，结束后卸载。

已知限制
--------
- 同尺寸、纯数据的远端覆盖在没有 meta 推送的服务器上可能不产生失效；此时可用步骤 B
  的轮询回退（1 秒 mtime 分辨率限制仍然存在）。
- 本实验室 meta 会推送同尺寸写入的失效（已在 0.3.28 上实测 fresh）。
- 无推送时，同一秒内且大小不变的远端覆盖仍无法被秒级 mtime 轮询发现；启用推送可覆盖。
- 本包不含服务器端日志；如需定位服务器问题，请反馈测试输出与挂载日志。
