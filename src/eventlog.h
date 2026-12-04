#pragma once
#include <Arduino.h>
#include <WiFi.h>
#include <time.h>
// ---------------------------------------------------------------- event log
// elog():  Serial + RAM ring (lost on power-off). The first BOOT_KEEP bytes after power-on are never
//          overwritten, so the startup sequence survives hours of later events.
// elogP(): the same, plus appended to /events.log in flash (survives power-off; capped, rotated to .old).
// Serial 'l' dumps both. Log only on change, not on every poll, so flash writes stay rare.
#include <LittleFS.h>
static const size_t BOOT_KEEP = 2048, RING_SIZE = 8192, FLASH_LOG_MAX = 32 * 1024;
static char bootLog[BOOT_KEEP]; static size_t bootLen = 0;
static char ringLog[RING_SIZE]; static size_t ringHead = 0; static bool ringWrapped = false;
static SemaphoreHandle_t logMutex;
static bool fsOk = false;

static void elogWrite(bool persist, const char *fmt, va_list ap) {
  char msg[200];
  vsnprintf(msg, sizeof(msg), fmt, ap);
  char line[240];
  time_t now = time(nullptr);
  if (now > 1700000000) {
    struct tm t; localtime_r(&now, &t);
    snprintf(line, sizeof(line), "%02d-%02d %02d:%02d:%02d %s\n", t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec, msg);
  } else {
    snprintf(line, sizeof(line), "+%lus %s\n", (unsigned long)(millis() / 1000), msg);
  }
  Serial.print(line);
  if (!logMutex) return;
  xSemaphoreTake(logMutex, portMAX_DELAY);
  size_t n = strlen(line);
  if (bootLen + n <= BOOT_KEEP) { memcpy(bootLog + bootLen, line, n); bootLen += n; }
  else for (size_t i = 0; i < n; i++) { ringLog[ringHead++] = line[i]; if (ringHead == RING_SIZE) { ringHead = 0; ringWrapped = true; } }
  if (persist && fsOk) {
    File f = LittleFS.open("/events.log", "a");
    if (f) {
      bool full = f.size() > FLASH_LOG_MAX;
      f.print(line); f.close();
      if (full) { LittleFS.remove("/events.old"); LittleFS.rename("/events.log", "/events.old"); }
    }
  }
  xSemaphoreGive(logMutex);
}
static void elog(const char *fmt, ...)  { va_list ap; va_start(ap, fmt); elogWrite(false, fmt, ap); va_end(ap); }
static void elogP(const char *fmt, ...) { va_list ap; va_start(ap, fmt); elogWrite(true, fmt, ap); va_end(ap); }

static void elogBegin() {
  logMutex = xSemaphoreCreateMutex();
  fsOk = LittleFS.begin(true);
  if (!fsOk) Serial.println("WARNING: LittleFS mount failed, flash log disabled");
}

static void dumpFile(const char *path) {
  if (!LittleFS.exists(path)) return;
  File f = LittleFS.open(path, "r");
  if (!f) return;
  Serial.printf("----- flash %s\n", path);
  uint8_t buf[256]; size_t n;
  while ((n = f.read(buf, sizeof(buf))) > 0) Serial.write(buf, n);
  f.close();
}

static void elogDump() {
  xSemaphoreTake(logMutex, portMAX_DELAY);
  if (fsOk) { dumpFile("/events.old"); dumpFile("/events.log"); }
  Serial.println("----- RAM: since power-on");
  Serial.write((uint8_t *)bootLog, bootLen);
  if (ringWrapped || ringHead) {
    Serial.println(ringWrapped ? "----- RAM: ... (older lines dropped) ..." : "----- RAM: later");
    if (ringWrapped) Serial.write((uint8_t *)ringLog + ringHead, RING_SIZE - ringHead);
    Serial.write((uint8_t *)ringLog, ringHead);
  }
  Serial.println("----- end of log");
  xSemaphoreGive(logMutex);
}

static const char *resetReasonStr() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON: return "power-on";
    case ESP_RST_SW: return "software";
    case ESP_RST_PANIC: return "crash";
    case ESP_RST_INT_WDT: case ESP_RST_TASK_WDT: case ESP_RST_WDT: return "watchdog";
    case ESP_RST_BROWNOUT: return "brownout";
    case ESP_RST_DEEPSLEEP: return "deep-sleep";
    case ESP_RST_EXT: return "reset-pin";
    default: return "other";
  }
}
static const char *wlStatusStr(int s) {
  switch (s) {
    case WL_NO_SSID_AVAIL: return "SSID not found";
    case WL_CONNECT_FAILED: return "connect failed (password?)";
    case WL_CONNECTION_LOST: return "connection lost";
    case WL_DISCONNECTED: return "disconnected / no answer";
    case WL_IDLE_STATUS: return "idle";
    default: return "?";
  }
}

