BeeGFS Windows 客户端（WinFsp，BeeGFS 8.4.x）
============================================
版本：以 beegfs_mount.exe --version 为准（本目录中的 exe）。


内容
----
beegfs_mount.exe   客户端挂载程序（--version / --help 查看版本与用法）
winfsp-x64.dll     自构建 WinFsp 2.2 用户态运行库（与 exe 同目录）
winfsp-x64.sys     自构建 WinFsp 内核驱动（测试签名）
winfsp-x64.cer     WDK 测试证书
install.bat        安装/信任驱动（管理员，只能执行一次 + 可能需要重启）
uninstall.bat      停止/删除开机挂载服务，并卸载本包安装的驱动服务（只删除指向本目录驱动的 WinFsp 服务）
mount.bat          挂载命令封装
install-service.bat   注册开机自动挂载的 Windows 服务（管理员）
uninstall-service.bat 删除该服务

要求
----
- Windows 10 / Server 2019 x64 或更新；管理员权限用于安装驱动。当前只在
  Windows Server 2022 build 20348 上完成验证；Windows 10 / Server 2019 需按
  docs/testing/WINDOWS_OS_SUPPORT.md 重新验证。
- 驱动为测试签名，需要 testsigning；Secure Boot 必须关闭。
- BeeGFS 8.4 服务端（默认 mgmtd 端口 8008）。
- 包内已带 VC++ 运行库 DLL（msvcp140*.dll、vcruntime140*.dll，app-local），
  新机器无需另装 VC++ 2015-2022 可再发行包。
- 如果机器上已经有别的 WinFsp（例如其他 WinFsp 产品），install.bat 会拒绝
  复用它的驱动并退出：本包的驱动带缓存清理补丁。请先卸载原 WinFsp，或按
  docs/artifacts/WINFSP_BUILD_RECORD.md 用 fsptool unload → 覆盖 → fsptool load
  切换到本包驱动。

安装（一次性）
--------------
1. 将压缩包解压到一个固定的目录，例如 D:\beegfs-win64（注册后的驱动路径指向该目录，
   之后不要移动或删除此目录）。
2. 以管理员身份运行 install.bat。
3. 如果提示 "not running yet"，重启一次 Windows，然后再次运行 install.bat。
4. 可选：把该目录加入 PATH，之后可在任意命令行直接运行 beegfs_mount。
   命令示例：setx PATH "%PATH%;D:\beegfs-win64"

挂载
----
mount.bat X: 192.0.2.10
或
beegfs_mount.exe X: 192.0.2.10 8008

成功时输出 "BeeGFS mounted on X:"。Ctrl+C 或停止进程即卸载。

开机自动挂载（可选）
--------------------
以管理员身份运行：
  install-service.bat X: 192.0.2.10 [8008]
这会写入 mount.conf 并创建服务 BeeGFSClient（开机自动启动并挂载；异常退出会按
5s/10s/30s 自动重启）。删除：
  uninstall-service.bat（同时删除 mount.conf）

升级（保留 mount.conf）
----------------------
1. 停止并删除旧服务（如有）：uninstall-service.bat
   或停止手动挂载的 beegfs_mount.exe。
2. 将新版本 zip 解压到同一目录（覆盖 beegfs_mount.exe 与 winfsp 文件；
   保留 mount.conf 可在启动服务前重新执行 install-service.bat 生成）。
3. 如果更换了驱动：先卸载所有挂载，然后使用 fsptool unload → 覆盖 winfsp-x64.sys →
   fsptool load（不要用 sc stop；WinFsp 服务默认拒绝 stop）。驱动未变时跳过。
4. 重新注册服务：install-service.bat X: 192.0.2.10 [8008]，
   或直接运行 beegfs_mount.exe 挂载。
5. 验证：beegfs_mount.exe --version；type X:\win-test\hello.txt。

用户身份与权限（可选）
----------------------
把 identity.conf 放在 beegfs_mount.exe 同目录（或设置环境变量
BEEGFS_IDENTITY_FILE 指向文件）即可启用按 Windows 用户的权限映射，每行：
  <账户> = <BeeGFS uid>:<BeeGFS gid>:<rw|ro>
<账户> 可写 SID、用户名、DOMAIN\用户名 或通配 *；SID 匹配优先。
示例见 identity.conf.example：管理员映射 root，example-user 可读写，example-ro 只读，其他用户
只读映射到 nobody。没有该文件时保持旧行为（uid/gid 0、可读写）。
只读用户：打开写句柄、创建/删除/改名/截断/SetAttr/SetSecurity 均返回拒绝访问；
读和目录列举正常。

挂载日志：C:\ProgramData\beegfs-win-mount.log（每次挂载追加版本、挂载点和诊断信息）。

快速验证
--------
dir X:\win-test
type X:\win-test\hello.txt

功能
----
- BeeMsg 发现、元数据与存储协议；连接池、IOCP、并行条带读写、1 秒元数据缓存、
  只读预读、异步 IRP。
- 读写、截断、改名、删除、目录列举、statfs、文件版本、符号链接（引擎解析；
  Windows 中显示为 NT reparse point，可用 mklink 创建，del 只删除链接）。
- 删除已打开文件后，已打开的句柄仍可读取（删除前会先为其它句柄建立数据会话）。
- Windows ACL/EA 可持久化为 BeeGFS xattr（user.windows.acl/eas）；需要服务端
  storeClientXAttrs=true，否则退化为本次挂载内存态。

限制（实验室构建，未达到生产资质）
--------------------------------
- 性能（单存储目标、Release）：挂载盘 8 线程写 81.8 MiB/s、读 109.6 MiB/s，
  随机读约 4671 IOPS，stat 约 6.7k ops/s；详见 docs/bench/PERFORMANCE.md。
- 多客户端一致性为保守策略：同一挂载内每个文件同时只允许一个写句柄（第二个写打开返回
  共享冲突 32），读句柄可并存；跨挂载写者依赖文件版本在关闭时递增、重开时失效缓存；
  服务端开启 sysRemoteInvalEnabled 时客户端会接收推送失效（元数据缓存立即刷新）。
  本包驱动含 cache-purge 补丁：收到推送失效时，已打开句柄的缓存页与**内存映射页**会
  被刷新（mmap 读取能看到其他客户端的变化）。局限：同尺寸、纯数据的远端覆盖不产生推送，
  从不发起其它 I/O 的纯 mmap 读者仍可能读到旧页。详见 docs/architecture/MMAP_COHERENCE.md。
- 跨客户端独占写锁为可选（BEEGFS_WRITE_LOCKS=1，BeeGFS FLockEntry NOWAIT）；持有者被
  硬杀时锁要等到其 client 节点被移除后才释放，默认关闭。字节范围锁为可选
  （BEEGFS_RANGE_LOCKS=1，FLockRange）；阻塞授权需要入站 UDP 8004 防火墙规则，
  且 Windows LockFileEx 由 WinFsp 内核处理，不会走该路径。
- BeeGFS 配额保持服务端语义（只读 GetQuotaInfo 查询），不映射为 Windows 卷配额；
  Windows 共享模式由 WinFsp 驱动在本机强制，不传播给其他客户端。
- Windows SID 默认不映射 BeeGFS UID/GID；可选的 identity.conf 按用户显式映射
  （见上文）。默认安全描述符较宽松。
- xattr 持久化受服务端开关限制；DeleteReparsePoint 已实现但未在实验环境行使。
- 不要用于生产环境。

卸载
----
以管理员身份运行 uninstall.bat；如需关闭测试签名：
bcdedit /set testsigning off  然后重启。
