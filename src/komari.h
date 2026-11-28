#ifndef KOMARI_H
#define KOMARI_H

#include <Arduino.h>

// Komari 监控上报（v2 JSON-RPC，HTTP POST 轮询）
//
// 用法：
//   WiFi 连上之后调用 setupKomari()，之后每轮 loop() 调一次 agentPostOnce()。
//   上报动作在独立的 FreeRTOS 任务里执行（钉在 Core 0），不会阻塞主循环。
//
// 参数：
//   host  : Komari 面板地址，IP 或域名，不要带 http://
//   port  : 面板端口，默认 25774
//   token : 面板里添加节点后拿到的 agent token
//
// 返回：任务是否成功创建
bool setupKomari(const char* host, uint16_t port, const char* token);

// 每轮 loop() 调用一次。仅做兜底初始化，真正的上报在独立任务中。
// 返回值表示当前是否已完成初始化。
bool agentPostOnce();

// 可选：累加网络流量（应用层统计，单位字节）
// 在你的 HTTP 收发处调用，上报时按时间差换算成字节/秒。
void komariAddTraffic(uint32_t up_bytes, uint32_t down_bytes);

// 可选：历史接口，保留兼容；当前 CPU 占用来自 FreeRTOS 运行时统计，不依赖此函数
void komariAddBusy(unsigned long busy_us, unsigned long total_us);

// 最近 15 秒内是否成功上报过（大致等价于"在线"）
bool komariConnected();

#endif
