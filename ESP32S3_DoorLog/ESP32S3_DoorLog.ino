#include <Arduino.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <WiFiMulti.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <time.h>

#include "secrets.h"
constexpr uint16_t MQTT_PORT = 8883;
const char MQTT_CLIENT_ID[] = "esp32s3-door";
const char HISTORY_TOPIC[] = "home/door/history";

constexpr uint8_t DOOR_GPIO = 4;
// 默认门关上时，磁铁靠近门磁，触点闭合，把 GPIO 拉到 GND。
constexpr int CLOSED_LEVEL = LOW;
constexpr uint32_t DEBOUNCE_MS = 80;
constexpr uint32_t HISTORY_CAPACITY = 30;
constexpr time_t CLOCK_MINIMUM = 1704067200;  // 2024-01-01 UTC
constexpr time_t CHINA_TIME_OFFSET = 8 * 60 * 60;
const char HISTORY_KEY[] = "cycles-v1";

struct DoorCycle {
  time_t openedAt;
  time_t closedAt;
};

struct DoorHistory {
  uint32_t total;
  DoorCycle cycles[HISTORY_CAPACITY];
};

Preferences storage;
DoorHistory history{};
bool storageReady = false;
QueueHandle_t historyQueue = nullptr;

bool lastDoorReading = false;
bool stableDoorClosed = false;
bool haveStableDoorState = false;
uint32_t readingChangedAt = 0;
bool openedSinceBoot = false;
time_t openedAt = 0;

time_t eventTime() {
  const time_t now = time(nullptr);
  return now >= CLOCK_MINIMUM ? now : 0;
}

void appendTime(String& message, time_t timestamp) {
  if (timestamp == 0) {
    message += "未校时";
    return;
  }

  const time_t chinaTime = timestamp + CHINA_TIME_OFFSET;
  struct tm clock;
  char text[20];
  gmtime_r(&chinaTime, &clock);
  strftime(text, sizeof(text), "%Y-%m-%d %H:%M:%S", &clock);
  message += text;
}

String formatHistory(const DoorHistory& snapshot) {
  const uint32_t count = snapshot.total < HISTORY_CAPACITY ? snapshot.total : HISTORY_CAPACITY;
  String message;
  message.reserve(3072);
  message += "开关门记录（北京时间 UTC+8）\n累计 ";
  message += snapshot.total;
  message += " 次，显示最近 ";
  message += count;
  message += " 次\n";

  for (uint32_t offset = 0; offset < count; ++offset) {
    const uint32_t number = snapshot.total - offset;
    const DoorCycle& cycle = snapshot.cycles[(number - 1) % HISTORY_CAPACITY];
    message += '#';
    message += number;
    message += "  开 ";
    appendTime(message, cycle.openedAt);
    message += "  关 ";
    appendTime(message, cycle.closedAt);
    message += '\n';
  }
  return message;
}

void networkTask(void*) {
  WiFiMulti networks;
  WiFiClientSecure tls;
  PubSubClient mqtt(tls);
  DoorHistory snapshot{};
  bool publishPending = true;
  bool timeSyncStarted = false;

  WiFi.mode(WIFI_STA);
  if (HOME_WIFI_SSID[0] != '\0') {
    networks.addAP(HOME_WIFI_SSID, HOME_WIFI_PASSWORD);
  }
  if (HOTSPOT_SSID[0] != '\0') {
    networks.addAP(HOTSPOT_SSID, HOTSPOT_PASSWORD);
  }
  tls.setCACert(MQTT_CA);
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  if (!mqtt.setBufferSize(4096)) {
    Serial.println("MQTT buffer allocation failed");
    vTaskDelete(nullptr);
    return;
  }

  for (;;) {
    if (WiFi.status() != WL_CONNECTED) {
      tls.stop();
      timeSyncStarted = false;
      if (networks.run(10000) != WL_CONNECTED) {
        Serial.println("Wi-Fi unavailable. Door logging continues.");
        delay(3000);
        continue;
      }
      Serial.printf("Wi-Fi connected: %s\n", WiFi.SSID().c_str());
    }
    if (!timeSyncStarted) {
      configTime(0, 0, "ntp.aliyun.com", "pool.ntp.org");
      timeSyncStarted = true;
    }

    if (!mqtt.connected()) {
      if (eventTime() == 0) {
        Serial.println("Waiting for network time...");
        delay(2000);
        continue;
      }
      if (!mqtt.connect(MQTT_CLIENT_ID, MQTT_USER, MQTT_PASSWORD)) {
        Serial.printf("MQTT connection failed, state=%d\n", mqtt.state());
        delay(3000);
        continue;
      }
      publishPending = true;
      Serial.println("MQTT connected");
    }

    if (xQueueReceive(historyQueue, &snapshot, 0) == pdTRUE) {
      publishPending = true;
    }
    if (publishPending) {
      const String message = formatHistory(snapshot);
      if (mqtt.publish(HISTORY_TOPIC, message.c_str(), true)) {
        publishPending = false;
        Serial.println("Door history sent");
      } else {
        Serial.println("Door history send failed. Will retry.");
        delay(1000);
      }
    }

    mqtt.loop();
    delay(20);
  }
}

void recordCycle() {
  history.cycles[history.total % HISTORY_CAPACITY] = {openedAt, eventTime()};
  ++history.total;
  if (!storageReady || storage.putBytes(HISTORY_KEY, &history, sizeof(history)) != sizeof(history)) {
    Serial.println("Door record in RAM only: flash write failed");
  }
  if (historyQueue != nullptr) {
    xQueueOverwrite(historyQueue, &history);
  }
  Serial.printf("Door cycle recorded: #%lu\n", static_cast<unsigned long>(history.total));
}

void setup() {
  Serial.begin(115200);
  pinMode(DOOR_GPIO, INPUT_PULLUP);
  lastDoorReading = digitalRead(DOOR_GPIO) == CLOSED_LEVEL;
  readingChangedAt = millis();

  storageReady = storage.begin("door-log");
  if (!storageReady) {
    Serial.println("Could not open door history in flash");
  } else if (storage.isKey(HISTORY_KEY)) {
    DoorHistory saved{};
    if (storage.getBytes(HISTORY_KEY, &saved, sizeof(saved)) == sizeof(saved)) {
      history = saved;
    }
  }

  historyQueue = xQueueCreate(1, sizeof(DoorHistory));
  if (historyQueue != nullptr) {
    xQueueOverwrite(historyQueue, &history);
    // MQTT 连接和 Wi-Fi 扫描在后台运行，门磁检测不必等待网络。
    if (xTaskCreate(networkTask, "door-mqtt", 10240, nullptr, 1, nullptr) != pdPASS) {
      Serial.println("Could not start MQTT task");
    }
  } else {
    Serial.println("Could not allocate history queue");
  }
}

void loop() {
  const uint32_t now = millis();
  const bool reading = digitalRead(DOOR_GPIO) == CLOSED_LEVEL;
  if (reading != lastDoorReading) {
    lastDoorReading = reading;
    readingChangedAt = now;
  }
  if (now - readingChangedAt < DEBOUNCE_MS) {
    delay(10);
    return;
  }

  if (!haveStableDoorState) {
    haveStableDoorState = true;
    stableDoorClosed = reading;
    Serial.println(reading ? "Door initially closed" : "Door initially open");
  } else if (reading != stableDoorClosed) {
    stableDoorClosed = reading;
    Serial.println(reading ? "Door closed" : "Door opened");
    if (!reading) {
      openedAt = eventTime();
      openedSinceBoot = true;
    } else if (openedSinceBoot) {
      openedSinceBoot = false;
      recordCycle();
    }
  }

  delay(10);
}
