// ESP32 / ESP32-S3 Komari 上报最小示例
//
// 依赖：ArduinoJson（库管理器安装）
// 板子：ESP32S3 Dev Module（其他 ESP32 型号也适用）

#include <WiFi.h>
#include <komari.h>

const char*    WIFI_SSID    = "YOUR_WIFI_SSID";
const char*    WIFI_PASS    = "YOUR_WIFI_PASSWORD";

const char*    KOMARI_HOST  = "192.168.1.100";    // 面板地址，不要带 http:// 或 https://
const uint16_t KOMARI_PORT  = 25774;              // HTTP 默认 25774，HTTPS 通常是 443
const char*    KOMARI_TOKEN = "YOUR_AGENT_TOKEN"; // 面板添加节点后获得
const bool     KOMARI_TLS   = false;              // 面板是 https 就改成 true

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("\n=== ESP32 Komari Agent ===");

  WiFi.mode(WIFI_STA);
  WiFi.begin(WIFI_SSID, WIFI_PASS);
  Serial.print("连接 WiFi");
  for (int i = 0; i < 40 && WiFi.status() != WL_CONNECTED; i++) {
    delay(500);
    Serial.print(".");
  }
  Serial.println();

  if (WiFi.status() != WL_CONNECTED) {
    Serial.println("WiFi 连接失败，5 秒后重启");
    delay(5000);
    ESP.restart();
  }

  Serial.print("已连接，IP: ");
  Serial.println(WiFi.localIP());

  if (setupKomari(KOMARI_HOST, KOMARI_PORT, KOMARI_TOKEN, KOMARI_TLS)) {
    Serial.println("[Komari] 初始化成功，开始上报");
  } else {
    Serial.println("[Komari] 初始化失败，检查地址和 token");
  }
}

void loop() {
  agentPostOnce();   // 上报在独立任务中执行，这里只是兜底
  delay(10);
}
