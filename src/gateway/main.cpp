#include <Arduino.h>
#include <WiFi.h>
#include <mqtt_client.h>
#include <sys/time.h>
#include "../common/wire.h"

namespace {
constexpr uint32_t direction = 21;
constexpr uint32_t pollInterval = 250;
constexpr uint32_t replyTimeout = 100;
constexpr char topic[] = "datn/node/telemetry";
HardwareSerial &bus = Serial2;
wire::Line fromNode;
wire::Line fromUsb;
char pending[wire::capacity] = {};
bool waiting = false;
bool idle = false;
bool linkDown = false;
uint8_t missedReplies = 0;
uint32_t lastRequest = 0;
uint32_t lastSequence = 0;
uint32_t lastNodeMs = 0;

char broker[160] = {};
esp_mqtt_client_handle_t mqtt = nullptr;

void setBroker(const char *uri) {
    if (strlen(uri) >= sizeof(broker) ||
        (strcmp(uri, "OFF") != 0 && strncmp(uri, "mqtt://", 7) != 0)) {
        Serial.println("# ERR MQTT expects mqtt://host:1883 or OFF");
        return;
    }
    if (mqtt) {
        esp_mqtt_client_destroy(mqtt);
        mqtt = nullptr;
    }
    if (strcmp(uri, "OFF") == 0) {
        broker[0] = '\0';
        Serial.println("# MQTT off");
        return;
    }
    strcpy(broker, uri);
    esp_mqtt_client_config_t config{};
    config.uri = broker;
    mqtt = esp_mqtt_client_init(&config);
    if (!mqtt || esp_mqtt_client_start(mqtt) != ESP_OK) {
        if (mqtt) esp_mqtt_client_destroy(mqtt);
        mqtt = nullptr;
        Serial.println("# ERR MQTT start");
        return;
    }
    Serial.println("# MQTT started, topic datn/node/telemetry");
}

void handleCommand(char *command) {
    if (strcmp(command, "HEADER") == 0) {
        Serial.print("gateway_rx_ms,gateway_rx_unix_ms,");
        Serial.println(wire::csvHeader);
    } else if (strcmp(command, "IDLE") == 0) {
        idle = true;
        Serial.println("# RS485 idle");
    } else if (strcmp(command, "RUN") == 0) {
        idle = false;
        Serial.println("# RS485 polling");
    } else if (strcmp(command, "BASE") == 0 || strncmp(command, "SET,", 4) == 0) {
        if (pending[0]) Serial.println("# ERR command queued");
        else strcpy(pending, command);
    } else if (strncmp(command, "WIFI ", 5) == 0) {
        char *ssid = command + 5;
        char *password = strchr(ssid, '|');
        if (!password || password == ssid) {
            Serial.println("# ERR WIFI expects WIFI ssid|password");
            return;
        }
        *password++ = '\0';
        WiFi.persistent(false);
        WiFi.mode(WIFI_STA);
        WiFi.setAutoReconnect(true);
        WiFi.begin(ssid, password);
        configTime(0, 0, "pool.ntp.org");
        Serial.println("# WiFi connecting");
    } else if (strncmp(command, "MQTT ", 5) == 0) {
        setBroker(command + 5);
    } else {
        Serial.println("# Commands: HEADER, IDLE, RUN, BASE, SET,gain_permille,mA,mV,vref_mV,bias_mV, WIFI ssid|password, MQTT mqtt://host:1883");
    }
}

void publish(const char *row, uint32_t uptime, uint64_t utcMs) {
    if (!mqtt) return;

    char json[768];
    size_t length = snprintf(json, sizeof(json), "{\"gateway_rx_ms\":%lu,\"gateway_rx_unix_ms\":%llu",
                             static_cast<unsigned long>(uptime),
                             static_cast<unsigned long long>(utcMs));
    const char *name = wire::csvHeader;
    const char *value = row;
    while (*name) {
        const size_t nameLength = strcspn(name, ",");
        const size_t valueLength = strcspn(value, ",");
        const int written = snprintf(json + length, sizeof(json) - length, ",\"%.*s\":%.*s",
                                     static_cast<int>(nameLength), name,
                                     static_cast<int>(valueLength), value);
        if (written < 0 || static_cast<size_t>(written) + 1 >= sizeof(json) - length) return;
        length += written;
        name += nameLength + (name[nameLength] == ',');
        value += valueLength + (value[valueLength] == ',');
    }
    json[length++] = '}';
    json[length] = '\0';
    if (esp_mqtt_client_get_outbox_size(mqtt) > 32768 ||
        esp_mqtt_client_enqueue(mqtt, topic, json, length, 1, 0, true) < 0) {
        Serial.println("# ERR MQTT outbox full or enqueue failed");
    }
}

void handleData(const char *row) {
    unsigned fields = 1;
    bool digit = false;
    for (const char *p = row; *p; ++p) {
        if (*p >= '0' && *p <= '9') {
            digit = true;
        } else if (*p == ',' && digit) {
            ++fields;
            digit = false;
        } else {
            digit = false;
            break;
        }
    }
    if (fields != 20 || !digit) {
        Serial.println("# ERR DATA field count or format");
        return;
    }

    char *end = nullptr;
    const uint32_t sequence = strtoul(row, &end, 10);
    const uint32_t nodeMs = strtoul(end + 1, nullptr, 10);
    if (sequence == lastSequence && nodeMs == lastNodeMs) return;
    if (lastSequence && sequence != lastSequence + 1) {
        Serial.printf("# DATA sequence changed from %lu to %lu\n",
                      static_cast<unsigned long>(lastSequence), static_cast<unsigned long>(sequence));
    }
    lastSequence = sequence;
    lastNodeMs = nodeMs;

    const uint32_t receivedAt = millis();
    timeval wall{};
    gettimeofday(&wall, nullptr);
    const uint64_t utcMs = wall.tv_sec >= 1700000000 ?
        static_cast<uint64_t>(wall.tv_sec) * 1000 + wall.tv_usec / 1000 : 0;
    Serial.printf("%lu,%llu,%s\n", static_cast<unsigned long>(receivedAt),
                  static_cast<unsigned long long>(utcMs), row);
    publish(row, receivedAt, utcMs);
}

void readNode() {
    while (bus.available()) {
        if (!fromNode.push(bus.read()) || !waiting) continue;
        if (!fromNode.check()) {
            Serial.println("# ERR RS485 CRC");
            continue;
        }
        waiting = false;
        missedReplies = 0;
        if (linkDown) {
            Serial.println("# RS485 link restored");
            linkDown = false;
        }
        const char *reply = fromNode.text;
        if (strncmp(reply, "DATA,", 5) == 0) handleData(reply + 5);
        else if (strcmp(reply, "WAIT") != 0) Serial.printf("# NODE %s\n", reply);
    }
}

void pollNode() {
    const uint32_t now = millis();
    if (waiting && now - lastRequest >= replyTimeout) {
        waiting = false;
        if (!linkDown && ++missedReplies >= 4) {
            Serial.println("# ERR RS485 no reply; check Node power, A/B/GND and EN");
            linkDown = true;
        }
    }
    if (waiting || now - lastRequest < pollInterval || (idle && !pending[0])) return;
    wire::send(bus, direction, pending[0] ? pending : "POLL");
    pending[0] = '\0';
    lastRequest = millis();
    waiting = true;
}
} // namespace

void setup() {
    pinMode(direction, OUTPUT);
    digitalWrite(direction, LOW);
    Serial.begin(wire::baud);
    bus.begin(wire::baud, SERIAL_8N1, 16, 17);
    Serial.println("# Gateway ready");
    char header[] = "HEADER";
    handleCommand(header);
}

void loop() {
    readNode();
    while (Serial.available()) {
        if (fromUsb.push(Serial.read())) handleCommand(fromUsb.text);
    }
    pollNode();
    delay(1);
}
