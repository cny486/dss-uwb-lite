# NET-001 · 极简版启动器

output/IMU-Minimal/Start-UWB.cmd 调用同目录 Start-UWB.ps1。内部模式核对三个端口、所属进程及设备地址，默认要求网卡地址就绪。显式 -Offline 使用回环地址。仅在同一安装路径、--service、只有三个预期回环监听且无其他 TCP 连接时才自动替换错误的闲置服务。外部模式沿用原行为。见[现场核对](../verification/NET-001.md)。
