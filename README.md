# PZEM-004T 电能监测

ESP32-S3 通过 UART 读取 PZEM-004T 的电压、电流和有功功率，在 SSD1306 OLED 上显示读数，并通过局域网发送给 Java 上位机。上位机显示实时功率曲线，支持超限报警和 CSV 记录。

```text
PZEM-004T ── UART / Modbus RTU ──▶ ESP32-S3 ── I²C ──▶ SSD1306 OLED
                                      │
                                      └── Wi-Fi / TCP 8080 ──▶ Java 上位机
```

| 目录 | 内容 |
| --- | --- |
| [esp32-firmware/](esp32-firmware/) | ESP-IDF 固件。负责采集、OLED 显示和 TCP 上报，入口为 [main.c](esp32-firmware/main/main.c)。 |
| [java-desktop/](java-desktop/) | Maven 管理的 Java Swing 上位机。负责接收数据、绘图、报警和记录，入口为 [WaveformApp.java](java-desktop/src/main/java/com/nilm/WaveformApp.java)。 |

## 硬件和接线

准备 ESP32-S3 开发板、PZEM-004T V3.0 TTL 模块、128×64 的 SSD1306 I²C OLED 和 USB 数据线。PZEM-004T 的 100 A 版本使用配套外置电流互感器，10 A 版本使用板载分流器。[PZEM-004T V3.0 手册](https://www.donskytech.com/wp-content/uploads/2025/01/PZEM-004T-V3.0-Datasheet-User-Manual.pdf)

**PZEM 的测量侧涉及市电。** 测量侧接线应由具备资质的人员断电操作，并按模块的对应型号接线图安装。按模块手册给 TTL 接口供电。若模块的 UART 信号为 5 V，应通过电平转换器连接 ESP32-S3 的 3.3 V GPIO。[ESP32-S3 数据手册](https://www.espressif.com/sites/default/files/documentation/esp32-s3_datasheet_en.pdf)

| 外设引脚 | ESP32-S3 连接 | 说明 |
| --- | --- | --- |
| PZEM TX | GPIO15（RX） | UART 接收 |
| PZEM RX | GPIO16（TX） | UART 发送 |
| PZEM TTL GND | GND | TTL 通信侧共地 |
| OLED SDA | GPIO5 | I²C 数据线 |
| OLED SCL | GPIO4 | I²C 时钟线 |
| OLED GND | GND | OLED 与开发板共地 |
| OLED VCC | 3V3 | 适用于支持 3.3 V 供电的 OLED 模块 |

固件使用 UART2，参数为 9600 波特、8N1，Modbus 地址为 `0xF8`。OLED 默认 I²C 地址为 `0x3C`。

## 下载项目

```sh
git clone https://github.com/allay-12/PZEM-esp32s3-display.git
cd PZEM-esp32s3-display
```

## 启动 Java 上位机

电脑需要 JDK 21、Apache Maven 和图形桌面。在仓库根目录打开终端，运行以下命令。第一次运行时 Maven 会下载依赖。[Maven 安装说明](https://maven.apache.org/install.html)

```sh
cd java-desktop
mvn compile org.codehaus.mojo:exec-maven-plugin:3.5.0:java "-Dexec.mainClass=com.nilm.WaveformApp"
```

窗口打开后，终端会显示 TCP 服务已启动，端口为 `8080`。用 `ipconfig` 查询 Windows 电脑在当前局域网的 IPv4 地址。确保开发板能访问该地址的 TCP `8080` 端口，必要时在电脑防火墙中允许私有网络的入站连接。

## 配置和烧录 ESP32-S3

1. 安装 ESP-IDF v5.1.2，并打开已加载 ESP-IDF 环境的终端。[ESP-IDF 安装和烧录指南](https://docs.espressif.com/projects/esp-idf/en/v5.1.2/esp32s3/get-started/index.html)
2. 在仓库根目录执行以下命令。首次配置工程时运行 `set-target`。

   ```sh
   cd esp32-firmware
   idf.py set-target esp32s3
   idf.py menuconfig
   ```

3. 在 `PZEM network settings` 中填入以下配置并保存。开发板使用 2.4 GHz Wi-Fi，热点或路由器需支持 WPA2-Personal。留空 Wi-Fi SSID 或服务器地址时，固件只在 OLED 上显示读数。网络配置保存在本地 `sdkconfig` 中。

   | 菜单项 | 填写内容 |
   | --- | --- |
   | `Wi-Fi SSID` | 路由器或热点的名称 |
   | `Wi-Fi password` | Wi-Fi 密码 |
   | `Java server IPv4 address` | 运行上位机的电脑在局域网内的 IPv4 地址 |

   在同一个菜单工具中，可以通过 `Serial flasher config → Flash size` 和 `Component config → ESP PSRAM` 按板卡型号调整 Flash 容量和 PSRAM 设置。

4. 编译、烧录并打开串口监视器。将 `COM3` 换成开发板的实际串口，例如 Linux 上的 `/dev/ttyUSB0`。

   ```sh
   idf.py build
   idf.py -p COM3 flash monitor
   ```

   看到 `Read OK` 表示读取到 PZEM 数据。连接成功时，固件会打印 `已连接到 Java 服务器`，上位机终端会显示收到的 JSON。按 `Ctrl+]` 退出串口监视器。

## 数据格式和上位机功能

ESP32-S3 约每 2 秒读取一次 PZEM，连接成功后约每 200 毫秒向上位机发送最近一次成功采集的读数。每条 TCP 消息是一行 JSON，以换行符结束。

```json
{"voltage":230.10,"current":0.560,"power":128.3}
```

| 字段 | 含义 |
| --- | --- |
| `voltage` | 电压（V） |
| `current` | 电流（A） |
| `power` | 有功功率（W） |

- **功率曲线**约每秒更新一次，保留最近 120 个显示点。
- **超限报警**默认开启，阈值为 500 W。功率达到或超过阈值时会高亮并发出提示音。
- **CSV 记录**默认关闭。勾选「记录数据至本地 CSV」后，上位机会将显示读数追加到启动目录下的 `NILM_History_Data.csv`。程序重启时会重写该文件，只保留超限记录。需要完整历史时，请在重启前备份。
- **清空历史**需要在启动上位机前设置环境变量 `PZEM_HISTORY_PASSWORD`，弹窗会用它校验输入。Windows PowerShell 示例为 `$env:PZEM_HISTORY_PASSWORD = '这里填写自设密码'`。清空后 CSV 只保留表头。

## 无硬件测试

启动上位机后，在另一个 PowerShell 窗口运行以下命令，直接向本机发送一条样例读数。仪表盘应显示约 230.10 V、0.560 A 和 128.3 W。

```powershell
$client = [System.Net.Sockets.TcpClient]::new('127.0.0.1', 8080)
$writer = [System.IO.StreamWriter]::new($client.GetStream())
$writer.WriteLine('{"voltage":230.10,"current":0.560,"power":128.3}')
$writer.Dispose()
$client.Dispose()
```

## 常见问题

| 现象 | 检查项 |
| --- | --- |
| 串口报告 PZEM 读取超时 | 检查 TX/RX 是否交叉连接，以及 TTL 侧供电、电平和共地。 |
| OLED 无显示 | 检查 SDA、SCL、供电和 I²C 地址。若地址不同，在 `main.c` 中修改 `SSD1306_ADDR`。 |
| OLED 有读数，上位机没数据 | 确认上位机已启动、固件配置的是电脑当前 IPv4 地址、路由器允许设备互访，且防火墙放行 TCP `8080`。 |
| 上位机报告端口被占用 | 结束占用 `8080` 的程序，或同时修改 `main.c` 的 `JAVA_SERVER_PORT` 和 `WaveformApp.java` 的 `PORT`。 |
