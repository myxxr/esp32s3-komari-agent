// Komari Agent for ESP32 / ESP32-S3 —— v2 JSON-RPC，纯 HTTP POST 上报
// 参考：komari-monitor/komari-agent 的 /api/clients/v2/rpc
// License: MIT
//
// 说明：
//   1. 旧版 /api/clients/uploadBasicInfo + /api/clients/report 已被服务端移除
//   2. 官方 WS 路径 (ws://.../api/clients/v2/rpc) 在 ESP32 上握手失败，
//      改为 HTTP POST 轮询上报（服务端同样接受，返回 status=success）
//   3. 仅依赖 ArduinoJson，不需要 WebSockets 库
//   4. 上报跑在独立任务里（Core 0），不阻塞主循环

#include "komari.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

// 直接遍历 lwIP 的 PCB 链表来数连接数（等价于 Linux 读 /proc/net/tcp）
// 预编译的 lwIP 未启用 LWIP_STATS/MIB2，只能走这条路。
// 用 __has_include 保护：头文件不存在时自动退化为 0。
#if __has_include("lwip/priv/tcp_priv.h")
  #define KOMARI_LWIP_PCB 1
  #include "lwip/priv/tcp_priv.h"
  #include "lwip/udp.h"
  #include "lwip/tcpip.h"
#endif

#if ARDUINOJSON_VERSION_MAJOR >= 7
  #define KOMARI_DOC JsonDocument
#else
  #define KOMARI_DOC StaticJsonDocument<1024>
#endif

static const char*    g_host  = nullptr;
static uint16_t       g_port  = 0;
static const char*    g_token = nullptr;
static bool           g_useTls = false;
static const char*    g_caCert = nullptr;

static WiFiClient       g_httpClient;
static WiFiClientSecure g_tlsClient;

static bool           g_ready = false;
static bool           g_taskStarted = false;
static uint32_t       g_heapTotal = 0;
static unsigned long  g_prevReport = 0;
static unsigned long  g_lastOk = 0;
static const unsigned long REPORT_INTERVAL = 3000;   // 上报间隔

static unsigned long  g_busyUs = 0;
static unsigned long  g_totalUs = 0;
static float          g_cpuLoad = 0.0f;

// 网络流量（应用层累计）
static uint32_t       g_txTotal = 0;
static uint32_t       g_rxTotal = 0;
static uint32_t       g_txLast = 0;
static uint32_t       g_rxLast = 0;
static unsigned long  g_trafficMs = 0;

static String rpcUrl() {
  return String(g_useTls ? "https://" : "http://") + g_host + ":" + String(g_port) +
         "/api/clients/v2/rpc?token=" + g_token;
}

// ---------------- 取 IPv6（优先公网，退而取链路本地） ----------------
static String localIPv6String() {
  String g = WiFi.globalIPv6().toString();
  if (g.length() > 2 && g != "::") return g;
  String l = WiFi.linkLocalIPv6().toString();
  if (l.length() > 2 && l != "::") return l;
  return "N/A";
}

// ---------------- 连接数统计 ----------------
static void countSockets(int* tcpN, int* udpN) {
  *tcpN = 0;
  *udpN = 0;
#ifdef KOMARI_LWIP_PCB
#ifdef LOCK_TCPIP_CORE
  LOCK_TCPIP_CORE();
#endif
  for (struct tcp_pcb* p = tcp_active_pcbs; p != NULL; p = p->next) (*tcpN)++;
  for (struct tcp_pcb* p = tcp_tw_pcbs; p != NULL; p = p->next) (*tcpN)++;
  for (struct tcp_pcb_listen* p = tcp_listen_pcbs.listen_pcbs; p != NULL; p = p->next) (*tcpN)++;
  for (struct udp_pcb* p = udp_pcbs; p != NULL; p = p->next) (*udpN)++;
#ifdef UNLOCK_TCPIP_CORE
  UNLOCK_TCPIP_CORE();
#endif
#endif
}

// ---------------- 真实 CPU 占用（FreeRTOS 运行时统计） ----------------
// ESP32 Arduino 核心已开启 CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS，
// 可用每个任务的 ulRunTimeCounter 算出「非空闲时间占比」。
static float readCpuPercent() {
  static TaskStatus_t tasks[24];
  static uint32_t prevTotal = 0, prevIdle = 0;
  static bool inited = false;

  UBaseType_t n = uxTaskGetSystemState(tasks, 24, nullptr);
  if (n == 0) return g_cpuLoad;

  uint32_t total = 0, idle = 0;
  for (UBaseType_t i = 0; i < n; i++) {
    uint32_t t = (uint32_t)tasks[i].ulRunTimeCounter;
    total += t;
    // 两个核各有一个空闲任务：IDLE0 / IDLE1
    if (strncmp(tasks[i].pcTaskName, "IDLE", 4) == 0) {
      idle += t;
    }
  }

  if (!inited) {
    prevTotal = total;
    prevIdle = idle;
    inited = true;
    return 0.0f;
  }

  uint32_t dTotal = total - prevTotal;
  uint32_t dIdle  = idle - prevIdle;
  prevTotal = total;
  prevIdle = idle;

  if (dTotal == 0) return g_cpuLoad;

  float load = (float)(dTotal - dIdle) / (float)dTotal * 100.0f;
  if (load < 0.0f) load = 0.0f;
  if (load > 100.0f) load = 100.0f;
  return load;
}

// ---------------- 通用 POST ----------------
static bool postJson(const String& body) {
  HTTPClient http;
  http.setConnectTimeout(5000);
  http.setTimeout(8000);

  bool started;
  if (g_useTls) {
    g_tlsClient.setHandshakeTimeout(15);   // TLS 握手慢，单独给 15 秒
    started = http.begin(g_tlsClient, rpcUrl());
  } else {
    started = http.begin(g_httpClient, rpcUrl());
  }
  if (!started) {
    return false;
  }
  http.addHeader("Content-Type", "application/json");
  g_txTotal += body.length();
  int code = http.POST(body);
  if (code > 0) {
    String resp = http.getString();   // 读掉响应，释放连接
    g_rxTotal += resp.length();
    http.end();
    return code == HTTP_CODE_OK;
  }
  http.end();
  return false;
}

// ---------------- 基础信息 ----------------
static bool sendBasicInfo() {
  if (WiFi.status() != WL_CONNECTED) return false;

  KOMARI_DOC doc;
  doc["jsonrpc"] = "2.0";
  doc["method"]  = "agent.basicInfo";

  doc["params"]["info"]["arch"]           = "xtensa";
  doc["params"]["info"]["cpu_cores"]      = 2;
  doc["params"]["info"]["cpu_name"]       = "ESP32-S3 dual-core Xtensa LX7 @ 240MHz";
  doc["params"]["info"]["disk_total"]     = (uint32_t)ESP.getFlashChipSize();
  doc["params"]["info"]["gpu_name"]       = "N/A";
  doc["params"]["info"]["ipv4"]           = WiFi.localIP().toString();
  doc["params"]["info"]["ipv6"]           = localIPv6String();
  doc["params"]["info"]["mem_total"]      = g_heapTotal;
  doc["params"]["info"]["os"]             = "Arduino/ESP32";
  doc["params"]["info"]["kernel_version"] = ESP.getSdkVersion();
  doc["params"]["info"]["swap_total"]     = 0;
  doc["params"]["info"]["version"]        = "esp32s3-1.0.0";
  doc["params"]["info"]["virtualization"] = "None";

  String body;
  serializeJson(doc, body);

  bool ok = postJson(body);
  Serial.println(ok ? "[Komari] 基础信息上报成功" : "[Komari] 基础信息上报失败");
  return ok;
}

// ---------------- 状态上报 ----------------
static bool sendReport() {
  KOMARI_DOC doc;
  doc["jsonrpc"] = "2.0";
  doc["method"]  = "agent.report";

  uint32_t freeHeap = ESP.getFreeHeap();
  uint32_t usedHeap = (g_heapTotal > freeHeap) ? (g_heapTotal - freeHeap) : 0;

  doc["params"]["report"]["cpu"]["usage"] = g_cpuLoad;

  doc["params"]["report"]["ram"]["total"] = g_heapTotal;
  doc["params"]["report"]["ram"]["used"]  = usedHeap;

  doc["params"]["report"]["swap"]["total"] = 0;
  doc["params"]["report"]["swap"]["used"]  = 0;

  doc["params"]["report"]["load"]["load1"]  = g_cpuLoad;
  doc["params"]["report"]["load"]["load5"]  = g_cpuLoad;
  doc["params"]["report"]["load"]["load15"] = g_cpuLoad;

  doc["params"]["report"]["disk"]["total"] = (uint32_t)ESP.getFlashChipSize();
  doc["params"]["report"]["disk"]["used"]  = (uint32_t)ESP.getSketchSize();

  // 网络：up/down 是字节/秒，total 是累计字节
  unsigned long nowMs = millis();
  unsigned long dt = (nowMs > g_trafficMs) ? (nowMs - g_trafficMs) : 1;
  if (dt < 1) dt = 1;
  uint32_t upSpeed   = (uint32_t)(((uint64_t)(g_txTotal - g_txLast)) * 1000ULL / dt);
  uint32_t downSpeed = (uint32_t)(((uint64_t)(g_rxTotal - g_rxLast)) * 1000ULL / dt);
  g_txLast = g_txTotal;
  g_rxLast = g_rxTotal;
  g_trafficMs = nowMs;

  doc["params"]["report"]["network"]["up"]        = upSpeed;
  doc["params"]["report"]["network"]["down"]      = downSpeed;
  doc["params"]["report"]["network"]["totalUp"]   = g_txTotal;
  doc["params"]["report"]["network"]["totalDown"] = g_rxTotal;

  int tcpCount = 0, udpCount = 0;
  countSockets(&tcpCount, &udpCount);
  doc["params"]["report"]["connections"]["tcp"] = tcpCount;
  doc["params"]["report"]["connections"]["udp"] = udpCount;

  doc["params"]["report"]["uptime"]  = millis() / 1000;
  doc["params"]["report"]["process"] = 1;
  doc["params"]["report"]["message"] = "";

  String body;
  serializeJson(doc, body);

  // 先清空采样窗口，避免把上报本身的耗时算进 CPU 占用
  g_busyUs = 0;
  g_totalUs = 0;

  bool ok = postJson(body);
  if (ok) {
    g_lastOk = millis();
  }
  return ok;
}

// ---------------- 独立上报任务（钉在 Core 0，不阻塞主循环） ----------------
static void komariTask(void* arg) {
  for (;;) {
    if (!g_ready) {
      if (g_host != nullptr && WiFi.status() == WL_CONNECTED) {
        if (sendBasicInfo()) {
          g_ready = true;
          Serial.println("[Komari] 初始化完成，开始周期上报");
        }
      }
    } else if (WiFi.status() == WL_CONNECTED) {
      g_cpuLoad = readCpuPercent();
      sendReport();
    }
    vTaskDelay(pdMS_TO_TICKS(REPORT_INTERVAL));
  }
}

// ---------------- 对外接口 ----------------
void komariSetCACert(const char* pem) {
  g_caCert = pem;
}

bool setupKomari(const char* host, uint16_t port, const char* token, bool useTls) {
  g_host   = host;
  g_port   = port;
  g_token  = token;
  g_useTls = useTls;

  g_heapTotal = ESP.getHeapSize();
  g_busyUs = 0;
  g_totalUs = 0;
  g_trafficMs = millis();
  g_txLast = g_txTotal;
  g_rxLast = g_rxTotal;

  if (g_useTls) {
    if (g_caCert != nullptr) {
      g_tlsClient.setCACert(g_caCert);
      Serial.println("[Komari] TLS: 使用指定 CA 校验");
    } else {
      g_tlsClient.setInsecure();     // 跳过证书校验，仅适合自签/内网
      Serial.println("[Komari] TLS: 跳过证书校验");
    }
  }

  Serial.printf("[Komari] 目标 %s://%s:%u, 堆总量 %u\n",
                g_useTls ? "https" : "http", g_host, g_port, g_heapTotal);

  // 启动独立任务，所有网络上报都在任务里做，主循环零阻塞
  if (!g_taskStarted) {
    BaseType_t ok = xTaskCreatePinnedToCore(
        komariTask, "komari", 10240, nullptr, 1, nullptr, 0);
    g_taskStarted = (ok == pdPASS);
    Serial.println(g_taskStarted ? "[Komari] 上报任务已启动（Core 0）"
                                 : "[Komari] 任务创建失败");
  }
  return g_taskStarted;
}

bool agentPostOnce() {
  // 上报已交给独立任务，这里只做一次兜底初始化
  if (!g_taskStarted && g_host != nullptr && WiFi.status() == WL_CONNECTED) {
    setupKomari(g_host, g_port, g_token, g_useTls);
  }
  return g_ready;
}

void komariAddBusy(unsigned long busy_us, unsigned long total_us) {
  g_busyUs += busy_us;
  g_totalUs += total_us;
}

void komariAddTraffic(uint32_t up_bytes, uint32_t down_bytes) {
  g_txTotal += up_bytes;
  g_rxTotal += down_bytes;
}

bool komariConnected() {
  return g_lastOk && (millis() - g_lastOk < 15000);
}
