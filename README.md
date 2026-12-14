# 2K1000 外设调试盒

在 iTOP 龙芯 2K1000 上运行服务，用电脑浏览器调试 CAN、RS-232、RS-485 和以太网。CAN 使用 Linux SocketCAN，串口使用 Linux `termios`，以太网使用 Linux 套接字、`ip` 和 `ping`，地址模式切换使用 NetworkManager。运行时随程序部署 `web/` 和 `deployment/`。

当前实验板的调试网页通过 `http://192.168.2.140:8084/` 打开，RS-232 页面是 `http://192.168.2.140:8084/serial#232`。

## 编译和运行

在已配置龙芯 GCC 4.9.3 的 Ubuntu 虚拟机里，把 `2k1000_debug_box/` 复制到 Linux 工作目录后编译。工具链配置见 [Ubuntu 交叉编译记录](../docs/ubuntu24-app-cross-compile.md)。也可以在能运行同一套工具链的 WSL 环境中执行相同命令。

```sh
cd 2k1000_debug_box
make CC=mips64el-linux-gcc OUTPUT=build/debug-box-mips64el
```

把 `build/debug-box-mips64el`、`web/` 和 `deployment/` 放到板上的同一目录。在板上以 root 进入该目录并启动服务。配置 CAN 接口需要 `CAP_NET_ADMIN`。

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

### Debian 9 开机自启（SysV init）

当前板卡的 PID 1 是 SysV init。将编译好的程序、`web/` 和 `deployment/` 复制到板上，在包含这些文件的目录执行以下命令。服务绑定实验板 `eth0` 的固定地址。若板卡地址不同，先修改脚本中的 `BIND_ADDRESS`。

```sh
install -d /opt/2k1000-debug-box
install -m 755 debug-box-mips64el /opt/2k1000-debug-box/
cp -a web deployment /opt/2k1000-debug-box/
install -m 755 deployment/2k1000-debug-box.init /etc/init.d/2k1000-debug-box
update-rc.d 2k1000-debug-box defaults
service 2k1000-debug-box start
```

开机启动的是网页服务。串口在点击「打开串口」后才打开，CAN 启用、波特率配置和周期发送都由用户触发。已由系统启用的 CAN 接口允许网页和 `candump` 同时监听。SSH 终端可照常登录。

```sh
service 2k1000-debug-box status
service 2k1000-debug-box restart
```

### 手动更新板卡上的正式版

板卡正式服务使用 `8084` 端口，读取 `/opt/2k1000-debug-box` 下的程序和网页。独立预览服务使用自己的目录。把需要发布的改动合到同一个工作区后，从该工作区一起打包程序、`web/` 和 `deployment/`。

1. 在 Windows PowerShell 执行编译、打包和上传。这里使用本机已配置的 WSL Ubuntu 22.04 和龙芯 GCC 4.9.3。

   ```powershell
   Set-Location G:\itop_2k1000\2k1000_debug_box
   wsl -d Ubuntu-22.04 --cd /mnt/g/itop_2k1000/2k1000_debug_box -- bash -lc 'make -B CC=~/.local/itop-debugbox-gcc493/opt/gcc-4.9.3-64-gnu/bin/mips64el-linux-gcc OUTPUT=build/debug-box-mips64el && tar -czf build/2k1000-debug-box.tar.gz -C "$PWD/build" debug-box-mips64el -C "$PWD" web deployment'
   if ($LASTEXITCODE -ne 0) { throw '编译或打包失败' }
   scp .\build\2k1000-debug-box.tar.gz root@192.168.2.140:/tmp/
   if ($LASTEXITCODE -ne 0) { throw '上传失败' }
   ssh root@192.168.2.140
   ```

2. 结束网页中的测试会话后，在板卡 SSH 终端执行。记下最后输出的备份路径。

   ```sh
   (
     set -e
     app=/opt/2k1000-debug-box
     stage=$(mktemp -d /opt/.2k1000-debug-box.new.XXXXXX)
     backup=$(mktemp -d /opt/.2k1000-debug-box.backup.XXXXXX)/release
     tar -xzf /tmp/2k1000-debug-box.tar.gz -C "$stage"
     chmod 755 "$stage" "$stage/debug-box-mips64el"
     test -f "$stage/web/box.html"
     test -f "$stage/web/wifi.html"
     test -r "$stage/deployment/eth1-network.sh"
     service 2k1000-debug-box stop
     mv -T "$app" "$backup"
     printf 'Backup: %s\n' "$backup"
     mv -T "$stage" "$app"
     service 2k1000-debug-box start
     service 2k1000-debug-box status
   )
   ```

3. 打开 [正式版盒子状态](http://192.168.2.140:8084/box) 和 [正式版 Wi-Fi 设置](http://192.168.2.140:8084/wifi)。确认盒子状态只显示一路硬件 RTC，试鸣提示位于蜂鸣器卡片内，Wi-Fi 页能读取当前连接。

需要回滚时，在板卡上把 `backup` 改成第二步输出的实际路径，再执行以下命令。新版本会保留在另一个目录，便于检查。

```sh
(
  set -e
  app=/opt/2k1000-debug-box
  backup=/opt/.2k1000-debug-box.backup.XXXXXX/release
  test -x "$backup/debug-box-mips64el"
  saved=$(mktemp -d /opt/.2k1000-debug-box.rolled-back.XXXXXX)
  service 2k1000-debug-box stop
  if [ -d "$app" ]; then mv -T "$app" "$saved/release"; fi
  mv -T "$backup" "$app"
  service 2k1000-debug-box start
  service 2k1000-debug-box status
)
```

## CAN 调试

1. 将两路 CAN 接到同一测试总线。分别选中 `can0` 和 `can1`，用相同波特率配置并启用。
2. 选 `can0` 发一条标准帧，例如 ID `123`、数据 `11 22 33`。日志会显示 `can0 TX` 和 `can1 RX`。
3. 选 `can1` 发一条扩展帧，例如 ID `18DA0102`、数据 `44 55 66`，查看 `can0 RX`。
4. 按通道过滤日志，或导出当前筛选结果为 CSV。清空只影响这张浏览器页面，暂停会暂时停止更新，服务端继续接收。板端和网页均保留最近 10,000 条记录（两路 TX、RX 和诊断合计）。向下滚动查看历史，CSV 包含全部符合筛选条件的缓存记录。暂停期间超出容量的旧记录无法补回。高流量总线适合用 `candump` 做完整采集。

帧格式和类型分别选择。标准 ID 为 11 位，扩展 ID 为 29 位。数据帧可填 0～8 字节，远程请求帧（RTR）只需填写 0～8 的请求长度（DLC）。日志和 CSV 都包含帧类型及 DLC。

选择「周期」后设置 `10～60000 ms` 的间隔和发送次数。第一帧立即发送并计入总数，次数填 `0` 会持续发送。每个通道可运行一个周期任务，通道卡片显示进度。点击「停止周期发送」、停用通道或重新配置波特率都会结束该通道的任务。关掉浏览器后板端会继续发送，重新打开页面可以查看和停止。调度受板端负载影响，延迟后会按间隔继续发送。

监视区的「序号」按通道、方向分别从 1 计数，单次和周期发送共用 TX 序号，诊断不计入收发。清空后本页重新计数，刷新后恢复服务累计序号。滚动淘汰旧记录不会重排序号。悬停周期发送序号可查看任务进度，CSV 另保留周期序号和总数。

TX 表示内核已接受发送请求。验证实物总线时，以另一通道实际收到内容相同的 RX 为准。卡片上的 RX、TX 为本次服务运行期间的计数，时间列使用浏览器本地时区。

## 总线诊断

在「报文监视」里选择 `can0`、`can1` 或「全部通道」，诊断栏和日志会一起切换。点「仅看诊断」筛出 `ERR`，再点「导出 CSV」可保存当前筛选结果。「清空」只清页面日志，驱动计数仍会显示。

| 字段或事件 | 含义和排查顺序 |
| --- | --- |
| `ERROR-ACTIVE` | 本端控制器处于错误主动状态。要确认链路通畅，再看对端是否收到相同 ID 和数据。 |
| `TEC` / `REC` | 控制器当前的发送 / 接收错误计数，适合在发送前后对比。 |
| 总线错误 / Bus-Off | 驱动累计上报的总线错误次数 / 进入 Bus-Off 的次数。`—` 表示该项不可用。 |
| 未收到 ACK / ACK 槽错误 | 先看对端是否已启用并能应答，再核对波特率、CAN_H / CAN_L 接线和两端端接。 |
| 错误警告 / 错误被动 | 本端错误水平已升高。观察 TEC、REC 哪一项变化，并结合对端状态和日志排查。 |
| `Bus-Off` | 本端控制器因错误退出总线。排查原因后，停用故障通道，再按原波特率重新启用。 |

诊断栏只读取本端控制器和驱动提供的信息。不同驱动上报的事件可能不同。持续故障时，普通错误日志会限频，诊断栏仍显示驱动提供的计数。

### 双通道台架验证

1. **建立正常基线。** 只在由板卡两路 CAN 组成的独立测试总线上操作。先以 `250 kbit/s` 启用两路，记录 `can0` 的诊断栏。用 `can0` 单次发送标准数据帧 `123`，数据 `11 22 33`，确认 `can1` 收到相同报文。
2. **观察对端停用的表现。** 停止所有周期任务，再停用 `can1`。切到 `can0`，打开「仅看诊断」，用 `can0` 单次提交同一帧，短暂观察 ACK 相关 `ERR`、TEC 或控制器状态的变化。控制器可能自动重发，记录现象后先停用 `can0`。这一步的验证目标是观察对端停用前后的差别，能看到哪些事件由驱动决定。
3. **恢复并复测。** 按原波特率重新启用 `can1` 和 `can0`，取消「仅看诊断」，发送相同报文并确认 `can1 RX` 恢复。需要留档时，在恢复前后分别导出日志。

## RS-232 和 RS-485 调试

开发指南 v1.3 的 3.2.10、3.2.11 节给出了端口映射。两种接口共用串口配置、收发和日志界面，各自独立打开和关闭。

| 界面 | 板端串口 | 接线和默认设置 |
| --- | --- | --- |
| RS-232 | `/dev/ttyS3` | 使用 USB 转 RS-232 或另一台 RS-232 设备。核对 TX、RX 和信号地，默认 `115200 8N1`。 |
| RS-485 | `/dev/ttyS4` | 使用 USB 转 RS-485 或另一台 RS-485 设备，按底板标识接 A 对 A、B 对 B，检查终端匹配。板载电路负责切换收发方向，默认 `9600 8N1`。 |

`/dev/ttyS0` 是系统调试控制台。该工具只打开上表两个设备节点。RS-232 与 RS-485 的电气接口需要各自匹配的转换器，两端同时设置相同的波特率、数据位、校验和停止位。

1. 从左侧选择对应接口，设置参数，点「打开串口」。设备节点权限不足时，用有权访问该设备的账户启动服务。需改参数时先关闭串口。提示「串口已被另一个调试盒实例打开」时，先在持有该串口的实例里关闭它，再在当前实例打开，避免多个进程分读同一条接收流。
2. 选择文本或 HEX。文本按 UTF-8 发出，HEX 用两位十六进制表示每个字节，例如 `00 11 FF`。需要时选 CR、LF 或 CRLF，每次可提交 1～512 字节（含行尾）。
3. 在对端确认收到发送内容，再从对端回发，观察网页 `RX`。RS-232 和 RS-485 在服务启动后都默认使用自动分组。接收空闲间隔取四个字符的传输时间和 20 ms 中较大的值，`115200 8N1` 下为 20 ms。每组最多 512 字节，长数据按顺序记录为多行。打开「接收分组设置」可随时选自动、手动空闲间隔（1～2000 ms），或「按驱动读取」立即记录每次交付。设置按通道生效，无需关闭串口，服务重启后恢复自动。
4. 「收发日志」显示每次分组，「连续接收」按顺序显示 RX 字节并保留原有换行。串口传输的是字节流，日志的分组取决于驱动交付、空闲间隔或所用协议。`TX` 表示字节已交给驱动。网页保留最近 250 条日志，较早记录需要及时导出。
4. 两种显示都支持 HEX / 文本、暂停、清空和导出。CSV 保存当前串口的收发日志，数据以原始 HEX 表示。用完点「关闭串口」，释放设备并恢复打开前的串口设置。

选择「周期」可按 `10～60000 ms` 重发相同内容。第一组立即发送并计入次数，`0` 表示持续。板端执行发送任务，每路串口可运行一个。日志与 CSV 会记录完整提交的各组 TX 的周期序号，点击「停止周期发送」或关闭串口可结束任务。关闭浏览器后，正在运行的任务仍会继续。

## eth1 以太网调试

通过 `eth0` 的 `192.168.2.140:8084` 打开网页，从侧栏选择「以太网调试」。PC 的 USB 网卡接板卡 `eth1`。当前直连示例为 PC `192.168.3.100/24`、板卡 `192.168.3.140/24`，测试网段的默认网关留空。

1. 查看链路和速率，在「eth1 地址配置」选择用途。直连 PC 或被测设备时，选「手动测试」，输入板卡在测试网段的地址和前缀长度，再点「应用手动配置」。接入提供 DHCP 的路由器时，选「DHCP 自动获取」，再点「启用 DHCP」。成功后显示当前模式和地址，所选配置会保存并在以后自动连接。DHCP 取址失败或网段与 `eth0` 管理口重叠时会尝试恢复原连接。DHCP 网关可作为上网出口，优先级低于当前实验板的 Wi-Fi 默认路由。
2. 在「连通性」填对端 IPv4，点「Ping」查看对端应答。
3. 选择 TCP 客户端时填对端 IPv4 和端口。TCP 服务端填本地监听端口，每次接收一个测试客户端。UDP 填本地端口。对端地址可留空，此时先接收一个数据报，再向它的发送方回复。
4. 点「开始测试」。TCP 客户端会在会话卡片内显示连接成功、对端拒绝或连接超时等结果。会话就绪后可用文本或 HEX 收发。日志按时间顺序显示方向、对端、字节数和内容。TCP 是字节流，同一条应用报文可能对应多条 RX。单次可提交 512 字节，超出 512 字节的单个 UDP 数据报会保留原始长度，并标明日志只显示前 512 字节。
5. 点「停止测试」即可释放当前测试会话的连接与监听端口。`eth1` 的地址、链路和系统路由由各自的配置管理，管理面仍通过 `eth0` 访问。

## 盒子状态

从侧栏进入「盒子状态」。上半区读出 CPU 温度、系统时间和板卡默认硬件时钟（`/dev/rtc0`）。两个时钟都按北京时间显示，网页会把 RTC 的 UTC 读数转换为北京时间。读不到数据时，页面显示「读取失败」。板上可用 `cat /sys/class/hwmon/hwmon0/temp1_input` 核对温度，输出单位为毫摄氏度。

CPU 卡片只读显示风扇 PWM2 是否启用和设定占空比。两线风扇没有转速反馈。风扇由独立的 SysV 启动脚本配置为接近连续全功率供电（99.98%），需要 PMON 已按开发指南配置 PWM2 引脚复用。部署时在板上执行：

```sh
install -m 755 deployment/2k1000-fan.init /etc/init.d/2k1000-fan
update-rc.d 2k1000-fan defaults
service 2k1000-fan start
service 2k1000-fan status
```

下半区可以手动试鸣。蜂鸣器响 0.3 秒，结束后自动释放接口，结果显示在蜂鸣器卡片内。

## Wi-Fi 设置

通过网线管理口打开 [Wi-Fi 设置](http://192.168.2.140:8084/wifi)，点击「搜索热点」，从列表选择热点。WPA/WPA2 个人热点填写密码，开放热点可直接连接。列表中显示「已配置」的热点可以留空使用板卡已有密码。连接结果会显示当前热点和板卡通过 DHCP 取得的 IPv4 地址。

网页沿用板卡现有的 `wpa_supplicant` 和 DHCP 配置。建议通过直连的管理网线填写密码。网页新建的热点配置仅在本次运行期间有效，重启板卡后沿用系统已有的 Wi-Fi 配置。

## 开发和扩展

本机 Linux 可以用模拟模式查看相同界面。模拟 CAN 在两路配置同一波特率时生成对端 RX，模拟串口会在同一端口回显发送字节。

```sh
make OUTPUT=build/debug-box-host
./build/debug-box-host --demo
```

`can.c` 实现 CAN 通道操作和报文缓冲，`can_diag.c` 读取 Linux CAN 驱动的状态和计数。`serial.c` 管理两路串口，`net.c` 管理网口测试。`server.c` 提供 HTTP 服务，`web/` 是浏览器界面。以太网演示模式在本机回环地址运行 TCP／UDP，真实板卡模式绑定 `eth1`。
