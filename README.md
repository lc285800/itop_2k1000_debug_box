# 2K1000 外设调试盒

在 iTOP 龙芯 2K1000 上运行服务，用电脑浏览器调试 `can0` 和 `can1`。板端使用 Linux SocketCAN 收发报文，调用 Debian 9 自带的 `iproute2` 配置通道。界面文件随程序部署，运行不需要额外安装 Python、Node.js 或 Qt。

## 编译和运行

在已配置龙芯 GCC 4.9.3 的 Ubuntu 虚拟机里，把 `2k1000_debug_box/` 复制到 Linux 工作目录后编译。工具链配置见 [Ubuntu 交叉编译记录](../docs/ubuntu24-app-cross-compile.md)。也可以在能运行同一套工具链的 WSL 环境中执行相同命令。

```sh
cd 2k1000_debug_box
make CC=mips64el-linux-gcc OUTPUT=build/debug-box-mips64el
```

把 `build/debug-box-mips64el` 和整个 `web/` 目录放到板上的同一目录。在板上以 root 进入该目录并启动服务。配置 CAN 接口需要 `CAP_NET_ADMIN`。

```sh
chmod +x debug-box-mips64el
./debug-box-mips64el
```

服务默认监听板上的 `127.0.0.1:8080`。在电脑上开 SSH 转发，再访问 `http://127.0.0.1:8080/`。

```sh
ssh -L 8080:127.0.0.1:8080 root@192.168.2.140
```

电脑直连板卡时，也可以指定板卡有线地址启动，再访问 `http://192.168.2.140:8080/`。能访问该监听地址的设备可以操作 CAN，仅在可信直连网络使用此方式。

```sh
./debug-box-mips64el --bind 192.168.2.140
```

## CAN 调试

1. 将两路 CAN 接到同一测试总线。分别选中 `can0` 和 `can1`，用相同波特率配置并启用。
2. 选 `can0` 发一条标准帧，例如 ID `123`、数据 `11 22 33`。日志会显示 `can0 TX` 和 `can1 RX`。
3. 选 `can1` 发一条扩展帧，例如 ID `18DA0102`、数据 `44 55 66`，查看 `can0 RX`。
4. 按通道过滤日志，或导出当前筛选结果为 CSV。清空只影响这张浏览器页面，暂停会暂时停止更新，服务端继续接收。服务端保留最近 512 帧，页面最多显示最近 300 帧。高流量总线适合用 `candump` 做完整采集。

TX 表示内核已接受发送请求。验证实物总线时，以另一通道实际收到内容相同的 RX 为准。当前支持经典 CAN 数据帧发送，监视也能显示收到的 RTR 帧。卡片上的 RX、TX 为本次服务运行期间的计数，时间列使用浏览器本地时区。

## 开发和扩展

本机 Linux 可以用模拟总线查看相同界面。当两路启用且配置相同波特率时，发送时会生成对端 RX。

```sh
make OUTPUT=build/debug-box-host
./build/debug-box-host --demo
```

`can.c` 实现 CAN 通道操作和报文缓冲。`server.c` 提供 HTTP 服务并将 `/api/can/` 路由交给 CAN 模块。`web/` 是浏览器界面。增加其他外设时可增加独立的后端模块、API 路径和界面入口。
