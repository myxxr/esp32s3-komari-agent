# ESP32 Komari Agent

把一块 ESP32 / ESP32-S3 接入 [Komari](https://github.com/komari-monitor/komari) 监控面板，像一台服务器一样显示在线状态、CPU 占用、内存、磁盘、TCP/UDP 连接数和网络流量。

仓库里带一个最小示例（连 WiFi + 上报），接进你自己的项目只要三行代码。

## 特性

- 走 Komari **v2 JSON-RPC** 接口（`/api/clients/v2/rpc`），兼容新版面板
- 只用 **HTTP POST** 轮询上报，不依赖 WebSocket 库——ESP32 上 `WebSocketsClient` 握手容易失败
- 上报跑在**独立 FreeRTOS 任务**里（钉在 Core 0），不阻塞主循环
- CPU 占用取自 **FreeRTOS 运行时统计**，不是估算值
- TCP/UDP 连接数遍历 **lwIP PCB 链表**得到，等价于 Linux 下读 `/proc/net/tcp`
- 只依赖 **ArduinoJson**（6.x / 7.x 都兼容）
- 支持 **HTTP 与 HTTPS**（HTTPS 默认跳过证书校验，也可指定 CA）

## 目录结构

```
esp32s3-komari-agent/
├── library.properties
├── src/
│   ├── komari.h          # 对外接口
│   └── komari.cpp        # 上报实现
└── examples/
    └── minimal/
        └── minimal.ino    # 最小示例：WiFi + Komari
```

## 硬件

一块 ESP32 / ESP32-S3，加上能上公网的 WiFi。没有别的要求。

这个库只负责上报设备自身状态（CPU、内存、连接数、流量），不涉及传感器采集。要接温湿度传感器请在你自己的业务代码里处理——Komari 的数据模型没有自定义指标字段。

## 依赖

Arduino IDE → 库管理器 → 安装 **ArduinoJson**（Benoit Blanchon）。

不需要 WebSockets 库。

## 开发板设置

| 选项 | 值 |
|---|---|
| Board | ESP32S3 Dev Module（或其他 ESP32 型号） |
| Flash Size | 按你的模块选 |
| PSRAM | 有就选 OPI PSRAM，没有就 Disabled |
| Partition Scheme | Default 4MB with spiffs |
| Upload Speed | 460800（921600 容易失败） |
| USB CDC On Boot | Disabled（日志走板载串口芯片） |

## 快速开始

**1. 在 Komari 面板添加节点**，拿到 agent token。

**2. 改 `examples/minimal/minimal.ino` 顶部配置**

```cpp
const char*    WIFI_SSID    = "YOUR_WIFI_SSID";
const char*    WIFI_PASS    = "YOUR_WIFI_PASSWORD";
const char*    KOMARI_HOST  = "192.168.1.100";    // 面板地址，不带 http://
const uint16_t KOMARI_PORT  = 25774;              // HTTP 默认 25774，HTTPS 通常 443
const char*    KOMARI_TOKEN = "YOUR_AGENT_TOKEN";
const bool     KOMARI_TLS   = false;              // 面板是 https 就改成 true
```

**3. 编译上传**，串口应看到：

```
=== ESP32 Komari Agent ===
连接 WiFi...
已连接，IP: 192.168.1.50
[Komari] 目标 192.168.1.100:25774, 堆总量 3xxxxx
[Komari] 上报任务已启动（Core 0）
[Komari] 基础信息上报成功
[Komari] 初始化成功，开始上报
```

面板上就会出现一个新节点。

## HTTPS

面板套了 SSL 时，第四个参数传 `true`：

```cpp
setupKomari("panel.example.com", 443, "YOUR_AGENT_TOKEN", true);
```

默认**跳过证书校验**（内部调用 `setInsecure()`），适合自签证书或内网面板——ESP32 上没有系统根证书库，不跳过几乎必然失败。

要严格校验就传入 CA：

```cpp
// ROOT_CA_PEM 要常驻，不能是局部变量
komariSetCACert(ROOT_CA_PEM);
setupKomari("panel.example.com", 443, "YOUR_AGENT_TOKEN", true);
```

注意几个代价：

| 项目 | 说明 |
|---|---|
| 堆占用 | TLS 握手约需 45KB 空闲堆，ESP32 够用，但堆紧张时可能失败 |
| 握手时间 | 约 1–2 秒，首条上报会比 HTTP 慢 |
| CPU | 加密运算有开销，面板上 CPU 曲线会比 HTTP 高几个点 |
| 端口 | HTTPS 通常是 443；如果你的面板是 25774 + 反代 SSL，按实际情况填 |

串口会打印当前模式，方便确认：

```
[Komari] TLS: 跳过证书校验
[Komari] 目标 https://panel.example.com:443, 堆总量 3xxxxx
```

## 单独作为库使用

想接到自己的项目里，只需要三行：

```cpp
#include <komari.h>

void setup() {
  // WiFi 连上之后
  setupKomari("192.168.1.100", 25774, "YOUR_AGENT_TOKEN");
}

void loop() {
  agentPostOnce();   // 每轮调用即可，内部已放到独立任务
  delay(10);
}
```

如果还想上报网络流量，在你收发数据的地方调用：

```cpp
komariAddTraffic(上行字节, 下行字节);
```

## 上报内容

基础信息（启动时发一次）：

| 字段 | 值 |
|---|---|
| `cpu_name` | ESP32-S3 dual-core Xtensa LX7 @ 240MHz |
| `cpu_cores` | 2 |
| `mem_total` | `ESP.getHeapSize()` |
| `disk_total` | `ESP.getFlashChipSize()` |
| `ipv4` / `ipv6` | 网卡地址（IPv6 优先公网，回退链路本地） |

实时状态（默认每 3 秒）：

| 字段 | 来源 |
|---|---|
| `cpu.usage` | FreeRTOS 任务运行时间统计 |
| `ram.total/used` | 堆总量 - 空闲堆 |
| `disk.used` | `ESP.getSketchSize()` |
| `connections.tcp/udp` | lwIP PCB 链表遍历 |
| `network.up/down` | 应用层累计差值（见下方限制） |
| `uptime` | `millis()/1000` |

## 已知限制

**网络流量是应用层统计。** ESP32 的 lwIP 预编译库没有开启 `LWIP_STATS` / MIB2，拿不到网卡级的收发字节数。本项目统计的是 HTTP 收发量，数值偏小，但趋势准确。要精确统计需要在路由器侧按 MAC 计量。

**历史数据存在 RAM 里。** 如果你的项目需要保存历史曲线，建议用环形缓冲存内存或写 LittleFS / SD 卡，本库不负责这部分。

**连接数包含监听套接字。** 数量级与 Linux 面板一致，但 ESP32 的 UDP 端点里固定有 DHCP / DNS / mDNS 几个，所以 UDP 不会低于 3。

## 协议说明

Komari 服务端的接口改过一版，这是新手最容易踩的坑：

| 版本 | 接口 | 现在的状态 |
|---|---|---|
| 旧 | `POST /api/clients/uploadBasicInfo`、`WS /api/clients/report` | 新版服务端已移除，访问返回 404 |
| 新 | `POST /api/clients/v2/rpc?token=xxx` | 当前唯一可用 |

网上搜到的 ESP8266 / ESP32 Komari 示例大多基于旧接口，直接抄下来会一直 404——**这个库就是为了解决这个问题写的**。

新接口是一套 JSON-RPC 2.0 报文，结构就是「方法名 + 参数」：

```json
{"jsonrpc":"2.0","method":"方法名","params":{...}}
```

请求地址固定为：

```
POST http://<host>:<port>/api/clients/v2/rpc?token=<token>
```

本库会发两种方法：

| 方法 | 时机 | 参数 |
|---|---|---|
| `agent.basicInfo` | 启动时一次 | `info`：芯片、内存、Flash、IP |
| `agent.report` | 每 3 秒 | `report`：CPU、内存、连接数、流量 |

### 为什么不用 WebSocket

官方 agent 走 `ws://.../api/clients/v2/rpc` 推 `agent.report`。但在 ESP32 上实测，`WebSocketsClient` 握手只收到断开回调，连不上（同一地址用电脑端的 .NET WebSocket 客户端却能正常保持连接）。

所以本项目改成 POST 轮询，服务端同样接受，返回 `{"result":{"status":"success"}}`。代价是每 3 秒一次 HTTP 请求，对服务端压力可以忽略。

## 安全提示

**不要把 WiFi 密码和 agent token 提交到仓库。** 本仓库里的配置全部是占位符。如果你要 fork 并改动，建议把凭据放到单独的 `secrets.h` 并加入 `.gitignore`。

## License

MIT
