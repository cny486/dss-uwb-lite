# H618 开发板本地编译包

本目录是开发板本地编译 Backend 和 Headless 所需的完整源码包。请将整个目录传到开发板，不需要传 Windows 工程和已有 build 目录。

## 编译环境

```bash
sudo apt update
sudo apt install -y build-essential cmake
```

## 编译 Backend

```bash
chmod +x *.sh linux/*.sh
./build_linux_arm64.sh Release OFF
```

输出文件：

```text
build-linux-arm64/bin/backend
```

## 检查架构

```bash
file build-linux-arm64/bin/backend
```

应显示 `ARM aarch64` 或 `ARM64`。

## 编译 Backend + Headless

开发板已经安装 ARM64 Qt 开发环境时执行：

```bash
./build_linux_arm64.sh Release ON
```

本包包含 `headless_app` 源码，`ON` 会同时编译两个目标。
