/*
 * ESP32-S3 环境监测 + WiFi API（Arduino 版）
 * 开发板：ESP32S3 Dev Module
 *
 * 功能：
 *   1. AHT20 温湿度 + BMP280 气压
 *   2. WiFi 自动选网 / 断线重连 / 热点兜底
 *   3. HTTP API：/api/sensor、/api/history
 *   4. mDNS：http://<设备名>.local/
 *   5. NTP 对时（东八区）
 *   6. 配置存 NVS，网页 /config 可改
 *   7. 历史数据环形缓冲（内存，重启丢失）
 *   8. Komari 监控上报（独立任务）
 */

#include <WiFi.h>
#include <WiFiMulti.h>
#include <WebServer.h>
#include <Wire.h>
#include <ESPmDNS.h>
#include <Preferences.h>
#include <time.h>
#include "esp_wifi.h"
#include "komari.h"

// ==================== 固定参数 ====================
const char* AP_SSID = "ESP32-S3-Env";
const char* AP_PASS = "";

const bool USE_STA        = true;   // 连路由器
const bool AP_ALWAYS_ON   = false;  // 连上就关热点

// ---------- Komari 上报（改成你自己的） ----------
const bool     KOMARI_ENABLE = true;
const char*    KOMARI_HOST   = "192.168.1.100";   // 面板地址，不要带 http://
const uint16_t KOMARI_PORT   = 25774;             // Komari 默认端口
const char*    KOMARI_TOKEN  = "YOUR_AGENT_TOKEN";// 面板里添加节点后拿到的 token

#define PIN_SDA     8
#define PIN_SCL     9
#define AHT20_ADDR  0x38
#define BMP280_ADDR 0x77

// 历史缓冲：180 点，默认 30 秒一个点 = 90 分钟
#define HIST_SIZE 180

// ==================== 可持久化配置 ====================
#define WIFI_SLOTS 4

struct WifiSlot {
  char ssid[33];
  char pass[65];
};

struct Config {
  char     name[24];
  WifiSlot wifi[WIFI_SLOTS];
  float    tMin, tMax;
  float    hMin, hMax;
  uint16_t sampleSec;
} cfg;

Preferences prefs;

const char* DEF_NAME   = "esp32s3-env";
const char* DEF_SSID[WIFI_SLOTS] = {"YOUR_WIFI_SSID", "", "", ""};
const char* DEF_PASS[WIFI_SLOTS] = {"YOUR_WIFI_PASSWORD", "", "", ""};
const float DEF_TMIN   = 5.0f;
const float DEF_TMAX   = 40.0f;
const float DEF_HMIN   = 20.0f;
const float DEF_HMAX   = 85.0f;
const uint16_t DEF_SAMP = 30;

void loadConfig() {
  prefs.begin("env", true);
  prefs.getString("name", DEF_NAME).toCharArray(cfg.name, sizeof(cfg.name));

  for (int i = 0; i < WIFI_SLOTS; i++) {
    String ks = String("ssid") + i;
    String kp = String("pass") + i;
    prefs.getString(ks.c_str(), DEF_SSID[i]).toCharArray(cfg.wifi[i].ssid, sizeof(cfg.wifi[i].ssid));
    prefs.getString(kp.c_str(), DEF_PASS[i]).toCharArray(cfg.wifi[i].pass, sizeof(cfg.wifi[i].pass));
  }

  cfg.tMin = prefs.getFloat("tmin", DEF_TMIN);
  cfg.tMax = prefs.getFloat("tmax", DEF_TMAX);
  cfg.hMin = prefs.getFloat("hmin", DEF_HMIN);
  cfg.hMax = prefs.getFloat("hmax", DEF_HMAX);
  cfg.sampleSec = prefs.getUShort("samp", DEF_SAMP);

  // 兼容旧版本只存一个 WiFi 的键
  if (prefs.isKey("ssid")) {
    String oldS = prefs.getString("ssid", "");
    String oldP = prefs.getString("pass", "");
    if (oldS.length() > 0) {
      oldS.toCharArray(cfg.wifi[0].ssid, sizeof(cfg.wifi[0].ssid));
      oldP.toCharArray(cfg.wifi[0].pass, sizeof(cfg.wifi[0].pass));
    }
  }

  prefs.end();
  if (cfg.sampleSec < 5) cfg.sampleSec = 5;
}

void saveConfig() {
  prefs.begin("env", false);
  prefs.putString("name", cfg.name);
  for (int i = 0; i < WIFI_SLOTS; i++) {
    String ks = String("ssid") + i;
    String kp = String("pass") + i;
    prefs.putString(ks.c_str(), cfg.wifi[i].ssid);
    prefs.putString(kp.c_str(), cfg.wifi[i].pass);
  }
  prefs.putFloat("tmin", cfg.tMin);
  prefs.putFloat("tmax", cfg.tMax);
  prefs.putFloat("hmin", cfg.hMin);
  prefs.putFloat("hmax", cfg.hMax);
  prefs.putUShort("samp", cfg.sampleSec);
  prefs.end();
}

// ==================== 全局对象 ====================
WebServer server(80);
WiFiMulti wifiMulti;
bool apOn = false;

// ==================== 历史缓冲 ====================
struct Sample {
  uint32_t ts;
  float t, h, p;
};
Sample hist[HIST_SIZE];
int histHead = 0;
int histCount = 0;
unsigned long lastSampleMs = 0;

// 设置 AP beacon 间隔（TU，1 TU = 1024us）
bool setApBeaconInterval(uint16_t tu) {
  wifi_config_t c;
  if (esp_wifi_get_config(WIFI_IF_AP, &c) != ESP_OK) return false;
  c.ap.beacon_interval = tu;
  return esp_wifi_set_config(WIFI_IF_AP, &c) == ESP_OK;
}

// ==================== AHT20 ====================
bool aht20_init() {
  Wire.beginTransmission(AHT20_ADDR);
  Wire.write(0xBE); Wire.write(0x08); Wire.write(0x00);
  return Wire.endTransmission() == 0;
}

bool aht20_read(float* temp, float* hum) {
  Wire.beginTransmission(AHT20_ADDR);
  Wire.write(0xAC); Wire.write(0x33); Wire.write(0x00);
  if (Wire.endTransmission() != 0) return false;
  delay(80);
  if (Wire.requestFrom((uint8_t)AHT20_ADDR, (uint8_t)6) != 6) return false;
  uint8_t d[6];
  for (int i = 0; i < 6; i++) d[i] = Wire.read();
  if (d[0] & 0x80) return false;
  uint32_t h = ((uint32_t)d[1] << 12) | ((uint32_t)d[2] << 4) | (d[3] >> 4);
  uint32_t t = (((uint32_t)(d[3] & 0x0F)) << 16) | ((uint32_t)d[4] << 8) | d[5];
  *hum  = h * 100.0f / 1048576.0f;
  *temp = t * 200.0f / 1048576.0f - 50.0f;
  return true;
}

// ==================== BMP280 ====================
uint16_t dig_T1;
int16_t  dig_T2, dig_T3;
uint16_t dig_P1;
int16_t  dig_P2, dig_P3, dig_P4, dig_P5, dig_P6, dig_P7, dig_P8, dig_P9;
int32_t  t_fine = 0;

int16_t readS16(const uint8_t* c, int i) { return (int16_t)((c[i + 1] << 8) | c[i]); }
uint16_t readU16(const uint8_t* c, int i) { return (uint16_t)((c[i + 1] << 8) | c[i]); }

bool bmp280_init() {
  Wire.beginTransmission(BMP280_ADDR);
  Wire.write(0xD0);
  if (Wire.endTransmission() != 0) return false;
  Wire.requestFrom((uint8_t)BMP280_ADDR, (uint8_t)1);
  uint8_t id = Wire.read();
  if (id != 0x58) {
    Serial.printf("BMP280 ID 异常: 0x%02X\n", id);
    return false;
  }
  Wire.beginTransmission(BMP280_ADDR);
  Wire.write(0x88);
  Wire.endTransmission();
  Wire.requestFrom((uint8_t)BMP280_ADDR, (uint8_t)24);
  uint8_t c[24];
  for (int i = 0; i < 24; i++) c[i] = Wire.read();

  dig_T1 = readU16(c, 0);
  dig_T2 = readS16(c, 2);
  dig_T3 = readS16(c, 4);
  dig_P1 = readU16(c, 6);
  dig_P2 = readS16(c, 8);
  dig_P3 = readS16(c, 10);
  dig_P4 = readS16(c, 12);
  dig_P5 = readS16(c, 14);
  dig_P6 = readS16(c, 16);
  dig_P7 = readS16(c, 18);
  dig_P8 = readS16(c, 20);
  dig_P9 = readS16(c, 22);

  Wire.beginTransmission(BMP280_ADDR); Wire.write(0xF4); Wire.write(0x27); Wire.endTransmission();
  Wire.beginTransmission(BMP280_ADDR); Wire.write(0xF5); Wire.write(0x00); Wire.endTransmission();
  return true;
}

bool bmp280_read(float* temp, float* press) {
  Wire.beginTransmission(BMP280_ADDR);
  Wire.write(0xF7);
  if (Wire.endTransmission() != 0) return false;
  if (Wire.requestFrom((uint8_t)BMP280_ADDR, (uint8_t)8) != 8) return false;
  uint8_t d[8];
  for (int i = 0; i < 8; i++) d[i] = Wire.read();

  int32_t p_raw = ((int32_t)d[0] << 12) | ((int32_t)d[1] << 4) | (d[2] >> 4);
  int32_t t_raw = ((int32_t)d[3] << 12) | ((int32_t)d[4] << 4) | (d[5] >> 4);

  double v1 = ((double)t_raw / 16384.0 - (double)dig_T1 / 1024.0) * (double)dig_T2;
  double v2 = ((double)t_raw / 131072.0 - (double)dig_T1 / 8192.0);
  v2 = v2 * v2 * (double)dig_T3;
  t_fine = (int32_t)(v1 + v2);
  *temp = (float)((v1 + v2) / 5120.0);

  v1 = (double)t_fine / 2.0 - 64000.0;
  v2 = v1 * v1 * (double)dig_P6 / 32768.0 + v1 * (double)dig_P5 * 2.0;
  v2 = v2 / 4.0 + (double)dig_P4 * 65536.0;
  v1 = ((double)dig_P3 * v1 * v1 / 524288.0 + (double)dig_P2 * v1) / 524288.0;
  v1 = (1.0 + v1 / 32768.0) * (double)dig_P1;
  if (v1 == 0.0) { *press = 0; return true; }

  double p = 1048576.0 - (double)p_raw;
  p = (p - v2 / 4096.0) * 6250.0 / v1;
  p = p + ((double)dig_P9 * p * p / 2147483648.0
           + p * (double)dig_P8 / 32768.0
           + (double)dig_P7) / 16.0;
  *press = (float)(p / 100.0);
  return true;
}

// ==================== 传感器缓存 ====================
float cacheT = NAN, cacheH = NAN, cacheT2 = NAN, cacheP = NAN;
unsigned long cacheTime = 0;

void updateSensorCache(bool force = false) {
  if (!force && millis() - cacheTime < 1000) return;
  cacheTime = millis();
  float t1 = NAN, h1 = NAN, t2 = NAN, p2 = NAN;
  aht20_read(&t1, &h1);
  bmp280_read(&t2, &p2);
  cacheT = t1; cacheH = h1; cacheT2 = t2; cacheP = p2;
}

// ==================== 时间 ====================
bool timeSynced() {
  return time(nullptr) > 1600000000;
}

uint32_t nowTs() {
  if (timeSynced()) return (uint32_t)time(nullptr);
  return (uint32_t)(millis() / 1000);   // 未同步时用开机秒数
}

void setupTime() {
  configTime(8 * 3600, 0, "ntp.aliyun.com", "cn.pool.ntp.org", "pool.ntp.org");
  Serial.print("NTP 对时");
  for (int i = 0; i < 20; i++) {
    if (timeSynced()) break;
    delay(250);
    Serial.print(".");
  }
  Serial.println();
  if (timeSynced()) {
    time_t now = time(nullptr);
    struct tm tmv;
    localtime_r(&now, &tmv);
    Serial.printf("时间已同步: %04d-%02d-%02d %02d:%02d:%02d\n",
                  tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday,
                  tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
  } else {
    Serial.println("NTP 未同步（可能没有外网），时间戳用开机秒数");
  }
}

// ==================== 历史采样 ====================
void pushSample() {
  if (isnan(cacheT) && isnan(cacheP)) return;
  Sample& s = hist[histHead];
  s.ts = nowTs();
  s.t = isnan(cacheT) ? 0 : cacheT;
  s.h = isnan(cacheH) ? 0 : cacheH;
  s.p = isnan(cacheP) ? 0 : cacheP;
  histHead = (histHead + 1) % HIST_SIZE;
  if (histCount < HIST_SIZE) histCount++;
}

// ==================== 网页 ====================
const char PAGE[] PROGMEM = R"=====(
<!DOCTYPE html><html><head><meta charset="utf-8">
<title>ESP32-S3 环境监测</title>
<meta name="viewport" content="width=device-width,initial-scale=1">
<style>
body{font-family:-apple-system,sans-serif;background:#f5f6f8;margin:0;padding:20px;color:#222}
.card{max-width:440px;margin:0 auto 16px;background:#fff;border-radius:14px;padding:22px;box-shadow:0 2px 12px rgba(0,0,0,.08)}
h1{font-size:17px;margin:0 0 4px}
.sub{font-size:12px;color:#888;margin-bottom:16px}
.row{display:flex;justify-content:space-between;padding:9px 0;border-bottom:1px solid #eee}
.row:last-child{border:0}
.v{font-weight:600;color:#0f6e56}
.warn{color:#a32d2d}
a{color:#185fa5;font-size:13px;text-decoration:none}
.foot{display:flex;justify-content:space-between;font-size:12px;margin-top:10px}
</style></head><body>
<div class="card">
  <h1>环境监测</h1>
  <div class="sub" id="clock">--:--:--</div>
  <div class="row"><span>温度</span><span class="v" id="t">--</span></div>
  <div class="row"><span>湿度</span><span class="v" id="h">--</span></div>
  <div class="row"><span>气压</span><span class="v" id="p">--</span></div>
  <div class="row"><span>WiFi</span><span class="v" id="s">--</span></div>
  <div class="row"><span>IP 地址</span><span class="v" id="ip">--</span></div>
  <div class="foot"><span></span><a href="/config">设置</a></div>
</div>
<script>
function load(){
  fetch('/api/sensor').then(r=>r.json()).then(d=>{
    const t=d.temperature,h=d.humidity;
    const te=document.getElementById('t'),he=document.getElementById('h');
    te.textContent=t+' °C'; he.textContent=h+' %';
    te.className='v'+((t<d.tmin||t>d.tmax)?' warn':'');
    he.className='v'+((h<d.hmin||h>d.hmax)?' warn':'');
    document.getElementById('p').textContent=d.pressure+' hPa';
    document.getElementById('s').textContent=d.ssid||'--';
    document.getElementById('ip').textContent=d.ip||'--';
    document.getElementById('clock').textContent=d.synced?new Date(d.time*1000).toLocaleString():'未对时（开机 '+d.uptime_s+' 秒）';
  }).catch(()=>{});
}
load();setInterval(load,1000);
</script></body></html>
)=====";

void handleRoot() {
  server.client().setNoDelay(true);
  server.send_P(200, "text/html; charset=utf-8", PAGE);
  if (KOMARI_ENABLE) komariAddTraffic(strlen(PAGE), 200);
}

void handleApi() {
  server.client().setNoDelay(true);
  updateSensorCache();

  String ip, ssid;
  if (WiFi.status() == WL_CONNECTED) {
    ip = WiFi.localIP().toString();
    ssid = WiFi.SSID();
  } else {
    ip = WiFi.softAPIP().toString();
    ssid = String(AP_SSID) + " (热点)";
  }
  wifi_ps_type_t ps;
  esp_wifi_get_ps(&ps);

  // IPv6：优先公网地址，没有就取链路本地
  String ipv6 = "N/A";
  if (WiFi.status() == WL_CONNECTED) {
    String g = WiFi.globalIPv6().toString();
    if (g.length() > 2 && g != "::") {
      ipv6 = g;
    } else {
      String l = WiFi.linkLocalIPv6().toString();
      if (l.length() > 2 && l != "::") ipv6 = l;
    }
  }

  // 换行缩进格式，方便浏览器/curl 直接阅读
  String json = "{\n";
  json += "  \"temperature\": "     + (isnan(cacheT) ? String("null") : String(cacheT, 1)) + ",\n";
  json += "  \"humidity\": "        + (isnan(cacheH) ? String("null") : String(cacheH, 1)) + ",\n";
  json += "  \"pressure\": "        + (isnan(cacheP) ? String("null") : String(cacheP, 1)) + ",\n";
  json += "  \"bmp_temperature\": " + (isnan(cacheT2) ? String("null") : String(cacheT2, 1)) + ",\n";
  json += "  \"ssid\": \"" + ssid + "\",\n";
  json += "  \"ip\": \"" + ip + "\",\n";
  json += "  \"ipv6\": \"" + ipv6 + "\",\n";
  json += "  \"dev\": \"" + String(cfg.name) + "\",\n";
  json += "  \"rssi\": " + String(WiFi.status() == WL_CONNECTED ? WiFi.RSSI() : 0) + ",\n";
  json += "  \"ps\": " + String((int)ps) + ",\n";
  json += "  \"ap_on\": " + String(apOn ? 1 : 0) + ",\n";
  json += "  \"time\": " + String(nowTs()) + ",\n";
  json += "  \"synced\": " + String(timeSynced() ? 1 : 0) + ",\n";
  json += "  \"tmin\": " + String(cfg.tMin, 1) + ",\n";
  json += "  \"tmax\": " + String(cfg.tMax, 1) + ",\n";
  json += "  \"hmin\": " + String(cfg.hMin, 1) + ",\n";
  json += "  \"hmax\": " + String(cfg.hMax, 1) + ",\n";
  json += "  \"uptime_s\": " + String(millis() / 1000) + "\n";
  json += "}\n";

  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "application/json", json);
  if (KOMARI_ENABLE) komariAddTraffic(json.length(), 200);
}

void handleHistory() {
  server.client().setNoDelay(true);
  String out = "{\"interval\":" + String(cfg.sampleSec) + ",\"points\":[";
  int start = (histCount < HIST_SIZE) ? 0 : histHead;
  for (int i = 0; i < histCount; i++) {
    int idx = (start + i) % HIST_SIZE;
    if (i) out += ",";
    out += "[" + String(hist[idx].ts) + "," +
           String(hist[idx].t, 1) + "," +
           String(hist[idx].h, 1) + "," +
           String(hist[idx].p, 1) + "]";
  }
  out += "]}";
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.send(200, "application/json", out);
  if (KOMARI_ENABLE) komariAddTraffic(out.length(), 200);
}

void handleConfigGet() {
  server.client().setNoDelay(true);
  String h = "<!DOCTYPE html><html><head><meta charset='utf-8'>";
  h += "<meta name='viewport' content='width=device-width,initial-scale=1'>";
  h += "<title>设置</title><style>";
  h += "body{font-family:-apple-system,sans-serif;background:#f5f6f8;margin:0;padding:20px}";
  h += ".card{max-width:440px;margin:0 auto;background:#fff;border-radius:14px;padding:22px}";
  h += "label{display:block;font-size:13px;color:#555;margin:12px 0 4px}";
  h += "input{width:100%;box-sizing:border-box;padding:9px;border:1px solid #ddd;border-radius:8px;font-size:14px}";
  h += "button{margin-top:18px;width:100%;padding:11px;background:#0f6e56;color:#fff;border:0;border-radius:8px;font-size:15px}";
  h += ".tip{font-size:12px;color:#a32d2d;margin-top:14px}";
  h += "</style></head><body><div class='card'><h3>设备设置</h3>";
  h += "<form method='POST' action='/config'>";
  h += "<label>设备名（mDNS 用，访问 http://名字.local）</label>";
  h += "<input name='name' value='" + String(cfg.name) + "'>";

  for (int i = 0; i < WIFI_SLOTS; i++) {
    h += "<label>WiFi " + String(i + 1) + " 名称（留空=不用）</label>";
    h += "<input name='ssid" + String(i) + "' value='" + String(cfg.wifi[i].ssid) + "'>";
    h += "<input name='pass" + String(i) + "' placeholder='密码' value='" + String(cfg.wifi[i].pass) + "'>";
  }

  h += "<label>温度下限 / 上限（°C，仅用于网页标红）</label>";
  h += "<input name='tmin' value='" + String(cfg.tMin, 1) + "'>";
  h += "<input name='tmax' value='" + String(cfg.tMax, 1) + "'>";
  h += "<label>湿度下限 / 上限（%）</label>";
  h += "<input name='hmin' value='" + String(cfg.hMin, 1) + "'>";
  h += "<input name='hmax' value='" + String(cfg.hMax, 1) + "'>";
  h += "<label>采样间隔（秒，5-3600）</label>";
  h += "<input name='samp' value='" + String(cfg.sampleSec) + "'>";
  h += "<button type='submit'>保存并重启</button>";
  h += "</form><div class='tip'>保存后设备会重启，历史曲线清空。</div>";
  h += "<p><a href='/'>返回</a></p></div></body></html>";
  server.send(200, "text/html; charset=utf-8", h);
}

void handleConfigPost() {
  if (server.hasArg("name")) strlcpy(cfg.name, server.arg("name").c_str(), sizeof(cfg.name));

  int filled = 0;
  for (int i = 0; i < WIFI_SLOTS; i++) {
    String ks = "ssid" + String(i);
    String kp = "pass" + String(i);
    if (server.hasArg(ks)) {
      server.arg(ks).trim();
      strlcpy(cfg.wifi[i].ssid, server.arg(ks).c_str(), sizeof(cfg.wifi[i].ssid));
    }
    if (server.hasArg(kp)) {
      strlcpy(cfg.wifi[i].pass, server.arg(kp).c_str(), sizeof(cfg.wifi[i].pass));
    }
    if (strlen(cfg.wifi[i].ssid) > 0) filled++;
  }

  // 一个都没填就恢复默认，避免失联
  if (filled == 0) {
    strlcpy(cfg.wifi[0].ssid, DEF_SSID[0], sizeof(cfg.wifi[0].ssid));
    strlcpy(cfg.wifi[0].pass, DEF_PASS[0], sizeof(cfg.wifi[0].pass));
  }

  if (server.hasArg("tmin")) cfg.tMin = server.arg("tmin").toFloat();
  if (server.hasArg("tmax")) cfg.tMax = server.arg("tmax").toFloat();
  if (server.hasArg("hmin")) cfg.hMin = server.arg("hmin").toFloat();
  if (server.hasArg("hmax")) cfg.hMax = server.arg("hmax").toFloat();
  if (server.hasArg("samp")) {
    long v = server.arg("samp").toInt();
    if (v < 5) v = 5;
    if (v > 3600) v = 3600;
    cfg.sampleSec = (uint16_t)v;
  }
  if (strlen(cfg.name) == 0) strlcpy(cfg.name, DEF_NAME, sizeof(cfg.name));

  saveConfig();
  Serial.println("[Config] 已保存，准备重启");

  server.send(200, "text/html; charset=utf-8",
              "<meta charset='utf-8'><body style='font-family:sans-serif;padding:40px'>"
              "<h3>已保存，正在重启...</h3></body>");
  delay(600);
  ESP.restart();
}

// ==================== WiFi ====================
void startAP() {
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(AP_SSID, AP_PASS);
  setApBeaconInterval(200);
  apOn = true;
  Serial.print("热点 IP: ");
  Serial.println(WiFi.softAPIP());
}

bool connectSTA() {
  WiFi.mode(WIFI_STA);

  int added = 0;
  for (int i = 0; i < WIFI_SLOTS; i++) {
    if (strlen(cfg.wifi[i].ssid) == 0) continue;
    wifiMulti.addAP(cfg.wifi[i].ssid, cfg.wifi[i].pass);
    Serial.printf("候选 WiFi %d: %s\n", ++added, cfg.wifi[i].ssid);
  }
  if (added == 0) {
    Serial.println("未配置任何 WiFi");
    return false;
  }

  Serial.println("连接 WiFi（自动选信号最强的）...");
  if (wifiMulti.run(15000) == WL_CONNECTED) {
    Serial.printf("已连接: %s  信号 %d dBm  IP %s\n",
                  WiFi.SSID().c_str(), WiFi.RSSI(), WiFi.localIP().toString().c_str());
    return true;
  }
  Serial.println("连接失败");
  return false;
}

// ==================== setup / loop ====================
void setup() {
  Serial.begin(115200);
  delay(300);

  loadConfig();
  Serial.println();
  Serial.println("=== ESP32-S3 环境监测启动 ===");
  Serial.printf("设备名: %s  采样: %u 秒\n", cfg.name, cfg.sampleSec);

  Wire.begin(PIN_SDA, PIN_SCL);
  Wire.setClock(100000);

  if (aht20_init()) Serial.println("AHT20  初始化成功");
  else             Serial.println("AHT20  初始化失败");
  if (bmp280_init()) Serial.println("BMP280 初始化成功");
  else              Serial.println("BMP280 初始化失败");

  WiFi.setTxPower(WIFI_POWER_19_5dBm);

  bool staOk = false;
  if (USE_STA) staOk = connectSTA();

  if (!staOk || AP_ALWAYS_ON) startAP();
  else {
    apOn = false;
    Serial.println("已连路由器，热点关闭（纯 STA）");
  }

  WiFi.setSleep(false);
  esp_wifi_set_ps(WIFI_PS_NONE);
  Serial.println("WiFi 省电: 已关闭");

  // mDNS
  if (staOk && MDNS.begin(cfg.name)) {
    MDNS.addService("http", "tcp", 80);
    Serial.printf("mDNS: http://%s.local/\n", cfg.name);
  }

  // NTP
  if (staOk) setupTime();

  // Komari
  if (KOMARI_ENABLE) {
    if (setupKomari(KOMARI_HOST, KOMARI_PORT, KOMARI_TOKEN)) Serial.println("[Komari] 已启动");
    else Serial.println("[Komari] 启动失败，稍后自动重试");
  }

  server.on("/", handleRoot);
  server.on("/api/sensor", handleApi);
  server.on("/api/history", handleHistory);
  server.on("/config", HTTP_GET, handleConfigGet);
  server.on("/config", HTTP_POST, handleConfigPost);
  server.on("/favicon.ico", []() { server.send(204); });
  server.onNotFound(handleRoot);
  server.begin();

  updateSensorCache(true);
  lastSampleMs = millis();

  Serial.println("--- 服务已启动 ---");
  Serial.printf("网页: http://%s/\n", staOk ? WiFi.localIP().toString().c_str() : WiFi.softAPIP().toString().c_str());
  if (staOk) Serial.printf("或:   http://%s.local/\n", cfg.name);
  Serial.println("API:  /api/sensor  /api/history");
}

void loop() {
  server.handleClient();

  // 每 15 秒：压制省电 + 掉线重连 + 热点自动开关
  static unsigned long lastCheck = 0;
  if (millis() - lastCheck > 15000) {
    lastCheck = millis();
    esp_wifi_set_ps(WIFI_PS_NONE);

    if (USE_STA) {
      if (WiFi.status() != WL_CONNECTED) {
        Serial.println("WiFi 已断开，重连中...");
        wifiMulti.run(3000);
      }
      bool connected = (WiFi.status() == WL_CONNECTED);
      if (!connected && !apOn) {
        startAP();
        Serial.println("无 WiFi，热点已开启（AP+STA）");
      } else if (connected && apOn && !AP_ALWAYS_ON) {
        WiFi.mode(WIFI_STA);
        apOn = false;
        Serial.println("已连上 WiFi，热点已关闭（纯 STA）");
      }
      esp_wifi_set_ps(WIFI_PS_NONE);
    }
  }

  // 历史采样
  if (millis() - lastSampleMs >= (unsigned long)cfg.sampleSec * 1000UL) {
    lastSampleMs = millis();
    updateSensorCache(true);
    pushSample();
  }

  if (KOMARI_ENABLE) agentPostOnce();

  delay(3);
}
