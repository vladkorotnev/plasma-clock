#include <device_config.h>
#include <service/home_assistant_mqtt.h>

#if HAS(HOME_ASSISTANT_MQTT)

#include <Arduino.h>
#include <PubSubClient.h>
#include <WiFi.h>
#include <network/netmgr.h>
#include <os_config.h>
#include <service/prefs.h>
#include <service/alarm.h>
#include <string.h>
#include <time.h>

static char LOG_TAG[] = "HA_MQTT";

static constexpr TickType_t CHECK_INTERVAL = pdMS_TO_TICKS(100);
static constexpr TickType_t RETRY_INTERVAL = pdMS_TO_TICKS(10000);
static constexpr TickType_t NUMERIC_INTERVAL = pdMS_TO_TICKS(30000);
static constexpr TickType_t HEARTBEAT_INTERVAL = pdMS_TO_TICKS(300000);
static constexpr TickType_t ALARM_CHECK_INTERVAL = pdMS_TO_TICKS(10000);

#define HA_DEVICE_JSON "\"device\":{\"identifiers\":[\"%s\"],\"name\":\"%s %s\",\"manufacturer\":\"PIS-OS\"}"
#define HA_DEVICE_ARGS client_id, PRODUCT_NAME, client_id + 6

struct PublishedSensor {
    sensor_id_t id;
    const char * key;
    const char * component;
    const char * name;
    const char * discovery_fields;
    int change_threshold;
    TickType_t max_read_age;
    int last_value;
    TickType_t last_sent;
    bool sent;
};

static PublishedSensor published[] = {
    {
        .id = SENSOR_ID_AMBIENT_TEMPERATURE,
        .key = "temperature",
        .component = "sensor",
        .name = "Temperature",
        .discovery_fields = "\"device_class\":\"temperature\",\"state_class\":\"measurement\",\"unit_of_measurement\":\"°C\",",
        .change_threshold = 10,
        .max_read_age = pdMS_TO_TICKS(20000),
    },
    {
        .id = SENSOR_ID_AMBIENT_HUMIDITY,
        .key = "humidity",
        .component = "sensor",
        .name = "Humidity",
        .discovery_fields = "\"device_class\":\"humidity\",\"state_class\":\"measurement\",\"unit_of_measurement\":\"%\",",
        .change_threshold = 100,
        .max_read_age = pdMS_TO_TICKS(20000),
    },
    {
        .id = SENSOR_ID_AMBIENT_LIGHT,
        .key = "light_level",
        .component = "sensor",
        .name = "Light level (raw)",
        .discovery_fields = "\"state_class\":\"measurement\",",
        .change_threshold = 64,
        .max_read_age = pdMS_TO_TICKS(2000),
    },
    {
        .id = SENSOR_ID_MOTION,
        .key = "motion",
        .component = "binary_sensor",
        .name = "Motion",
        .discovery_fields = "\"device_class\":\"motion\",",
        .change_threshold = 1,
        .max_read_age = pdMS_TO_TICKS(2000),
    },
};

struct PublishedEvent {
    MqttEventKind kind;
    const char * key;
    const char * name;
    const char * event_type;
};

static constexpr PublishedEvent published_events[] = {
    { .kind = MqttEventKind::ALARM_TRIGGERED, .key = "alarm", .name = "Alarm Ringing", .event_type = "ringing" },
    { .kind = MqttEventKind::ALARM_CANCELLED, .key = "upcoming_alarm", .name = "Alarm Cancelled", .event_type = "cancelled"},
    { .kind = MqttEventKind::NEW_YEAR_FESTIVITIES, .key = "happy_new_year", .name = "Happy New Year", .event_type = "happy_new_year"}
};

static constexpr size_t PUBLISHED_EVENT_COUNT = sizeof(published_events) / sizeof(published_events[0]);

static constexpr bool events_match_enum_order(size_t index = 0) {
    return index == PUBLISHED_EVENT_COUNT ||
           (published_events[index].kind == static_cast<MqttEventKind>(index) &&
            events_match_enum_order(index + 1));
}

static_assert(PUBLISHED_EVENT_COUNT == static_cast<size_t>(MqttEventKind::MAX_INVALID),
              "Every MQTT event kind needs a mapping");
static_assert(events_match_enum_order(), "MQTT event mappings must follow enum order");

static const PublishedEvent * find_published_event(MqttEventKind kind) {
    const size_t index = static_cast<size_t>(kind);
    return index < PUBLISHED_EVENT_COUNT ? &published_events[index] : nullptr;
}

static SensorPool * sensor_pool;
static WiFiClient tcp;
static PubSubClient mqtt(tcp);
static String broker_host;
static String broker_user;
static String broker_pass;
static uint16_t broker_port;
static char client_id[24];
static char base_topic[40];
static char availability_topic[56];
static bool refresh_states;
static QueueHandle_t event_queue;
static TickType_t last_alarm_check;
static char last_next_alarm[32];
static bool next_alarm_available;

void home_assistant_mqtt_post_event(MqttEventKind kind) {
    if(event_queue == nullptr) return;
    xQueueSend(event_queue, &kind, 0);
}

static void discard_events() {
    if(event_queue == nullptr) return;
    MqttEventKind kind;
    while(xQueueReceive(event_queue, &kind, 0) == pdTRUE) { }
}

static bool publish_next_alarm_discovery() {
    char topic[100];
    char state_topic[80];
    char alarm_availability_topic[80];
    char payload[512];

    snprintf(topic, sizeof(topic), "homeassistant/sensor/%s_next_alarm/config", client_id);
    snprintf(state_topic, sizeof(state_topic), "%s/next_alarm", base_topic);
    snprintf(alarm_availability_topic, sizeof(alarm_availability_topic), "%s/next_alarm/availability", base_topic);
    int length = snprintf(payload, sizeof(payload),
        "{\"name\":\"Next alarm\",\"device_class\":\"timestamp\","
        "\"unique_id\":\"%s_next_alarm\",\"state_topic\":\"%s\","
        "\"availability\":[{\"topic\":\"%s\"},{\"topic\":\"%s\"}],"
        "\"availability_mode\":\"all\"," HA_DEVICE_JSON "}",
        client_id, state_topic, availability_topic, alarm_availability_topic,
        HA_DEVICE_ARGS);
    return length >= 0 && length < sizeof(payload) && mqtt.publish(topic, payload, true);
}

static bool publish_event_discovery(const PublishedEvent & event) {
    char topic[100];
    char state_topic[80];
    char payload[512];

    snprintf(topic, sizeof(topic), "homeassistant/event/%s_%s/config", client_id, event.key);
    snprintf(state_topic, sizeof(state_topic), "%s/%s/event", base_topic, event.key);
    const int length = snprintf(payload, sizeof(payload),
        "{\"name\":\"%s\",\"event_types\":[\"%s\"],"
        "\"unique_id\":\"%s_%s\",\"state_topic\":\"%s\","
        "\"availability_topic\":\"%s\"," HA_DEVICE_JSON "}",
        event.name, event.event_type, client_id, event.key,
        state_topic, availability_topic, HA_DEVICE_ARGS);
    return length >= 0 && length < sizeof(payload) && mqtt.publish(topic, payload, true);
}

static bool format_later_today_utc(const alarm_setting_t & alarm, char * destination, size_t capacity) {
    if(destination == nullptr || capacity == 0) return false;

    time_t now;
    time(&now);
    struct tm local_now;
    localtime_r(&now, &local_now);
    if(local_now.tm_year + 1900 < 2020) return false;

    local_now.tm_hour = alarm.hour;
    local_now.tm_min = alarm.minute;
    local_now.tm_sec = 0;
    local_now.tm_isdst = -1;
    const time_t candidate = mktime(&local_now);
    if(candidate <= now) return false;

    struct tm utc;
    gmtime_r(&candidate, &utc);
    return strftime(destination, capacity, "%Y-%m-%dT%H:%M:%SZ", &utc) != 0;
}

static bool publish_next_alarm(TickType_t now, bool force) {
    if(!force && now - last_alarm_check < ALARM_CHECK_INTERVAL) return true;
    last_alarm_check = now;

    char upcoming[32] = { 0 };
    const alarm_setting_t * alarm = get_upcoming_alarm();
    if(alarm != nullptr) {
        format_later_today_utc(*alarm, upcoming, sizeof(upcoming));
    }

    const bool available = upcoming[0] != 0;
    if(!force && available == next_alarm_available &&
       (!available || strcmp(upcoming, last_next_alarm) == 0)) return true;

    char topic[80];
    if(available) {
        snprintf(topic, sizeof(topic), "%s/next_alarm", base_topic);
        if(!mqtt.publish(topic, upcoming, false)) return false;
    }

    snprintf(topic, sizeof(topic), "%s/next_alarm/availability", base_topic);
    if(!mqtt.publish(topic, available ? "online" : "offline", true)) return false;
    next_alarm_available = available;
    snprintf(last_next_alarm, sizeof(last_next_alarm), "%s", upcoming);
    return true;
}

static bool publish_events() {
    if(event_queue == nullptr) return true;
    char topic[80];
    char payload[80];
    MqttEventKind kind;
    while(xQueueReceive(event_queue, &kind, 0) == pdTRUE) {
        const PublishedEvent * event = find_published_event(kind);
        if(event == nullptr) continue;
        snprintf(topic, sizeof(topic), "%s/%s/event", base_topic, event->key);
        const int length = snprintf(payload, sizeof(payload), "{\"event_type\":\"%s\"}", event->event_type);
        if(length < 0 || length >= sizeof(payload) || !mqtt.publish(topic, payload, false)) return false;
    }
    return true;
}

static bool publish_discovery(const PublishedSensor & sensor) {
    char topic[100];
    char state_topic[80];
    char payload[512];
    snprintf(topic, sizeof(topic), "homeassistant/%s/%s_%s/config", sensor.component, client_id, sensor.key);
    snprintf(state_topic, sizeof(state_topic), "%s/%s", base_topic, sensor.key);

    const int length = snprintf(payload, sizeof(payload),
        "{\"name\":\"%s\",%s\"unique_id\":\"%s_%s\","
        "\"state_topic\":\"%s\",\"availability_topic\":\"%s\","
        "\"expire_after\":600," HA_DEVICE_JSON "}",
        sensor.name, sensor.discovery_fields, client_id, sensor.key,
        state_topic, availability_topic, HA_DEVICE_ARGS);
    if(length < 0 || length >= sizeof(payload)) {
        ESP_LOGE(LOG_TAG, "Discovery payload too large for %s", sensor.key);
        return false;
    }
    return mqtt.publish(topic, payload, true);
}

static bool publish_reading(PublishedSensor & sensor, TickType_t now, bool force) {
    sensor_info_t * info = sensor_pool->get_info(sensor.id);
    if(info == nullptr || info->last_read == 0 || now - info->last_read > sensor.max_read_age) {
        return true; // HA's expire_after will invalidate the last published value.
    }

    const int value = info->last_result;
    const bool motion = sensor.id == SENSOR_ID_MOTION;
    if(!force && sensor.sent) {
        if(!motion && now - sensor.last_sent < NUMERIC_INTERVAL) return true;
        int difference = value - sensor.last_value;
        if(difference < 0) difference = -difference;
        if(difference < sensor.change_threshold && now - sensor.last_sent < HEARTBEAT_INTERVAL) return true;
    }

    char value_text[24];
    if(motion) {
        snprintf(value_text, sizeof(value_text), "%s", value ? "ON" : "OFF");
    } else if(sensor.id == SENSOR_ID_AMBIENT_LIGHT) {
        snprintf(value_text, sizeof(value_text), "%d", value);
    } else {
        // The pool stores temperature and humidity in hundredths.
        const unsigned magnitude = value < 0 ? -static_cast<int64_t>(value) : value;
        snprintf(value_text, sizeof(value_text), "%s%u.%02u", value < 0 ? "-" : "",
                 magnitude / 100, magnitude % 100);
    }

    char topic[80];
    snprintf(topic, sizeof(topic), "%s/%s", base_topic, sensor.key);
    if(!mqtt.publish(topic, value_text, false)) return false;
    sensor.last_value = value;
    sensor.last_sent = now;
    sensor.sent = true;
    return true;
}

static void mqtt_callback(char * topic, uint8_t * payload, unsigned int length) {
    if(strcmp(topic, "homeassistant/status") == 0 && length == 6 &&
       memcmp(payload, "online", 6) == 0) {
        refresh_states = true;
    }
}

static void HomeAssistantMqttTask(void *) {
    mqtt.setServer(broker_host.c_str(), broker_port);
    mqtt.setCallback(mqtt_callback);
    mqtt.setKeepAlive(60);
    mqtt.setSocketTimeout(2);
    if(!mqtt.setBufferSize(512)) {
        ESP_LOGE(LOG_TAG, "Could not allocate MQTT buffer");
        vTaskDelete(nullptr);
        return;
    }

    bool network_was_ready = false;
    while(true) {
        if(!NetworkManager::is_up() || NetworkManager::is_softAP()) {
            discard_events();
            if(network_was_ready) {
                tcp.stop();
                network_was_ready = false;
            }
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        network_was_ready = true;

        if(!mqtt.connected()) {
            discard_events();
            const char * user = broker_user.length() ? broker_user.c_str() : nullptr;
            const char * pass = broker_user.length() ? broker_pass.c_str() : nullptr;
            if(!mqtt.connect(client_id, user, pass, availability_topic, 0, true, "offline")) {
                ESP_LOGW(LOG_TAG, "Broker connection failed (%d)", mqtt.state());
                vTaskDelay(RETRY_INTERVAL);
                continue;
            }

            if(!mqtt.subscribe("homeassistant/status") ||
               !mqtt.publish(availability_topic, "online", true)) {
                mqtt.disconnect();
                vTaskDelay(RETRY_INTERVAL);
                continue;
            }

            bool discovered = true;
            for(auto & sensor : published) {
                if(sensor_pool->exists(sensor.id) && !publish_discovery(sensor)) {
                    discovered = false;
                    break;
                }
            }
            if(discovered) discovered = publish_next_alarm_discovery();
            for(uint8_t index = 0; discovered && index < static_cast<uint8_t>(MqttEventKind::MAX_INVALID); ++index) {
                const PublishedEvent * event = find_published_event(static_cast<MqttEventKind>(index));
                if(event != nullptr) discovered = publish_event_discovery(*event);
            }
            if(!discovered) {
                mqtt.disconnect();
                vTaskDelay(RETRY_INTERVAL);
                continue;
            }
            refresh_states = true;
            ESP_LOGI(LOG_TAG, "Connected to broker");
        }

        if(!mqtt.loop()) continue;
        const TickType_t now = xTaskGetTickCount();
        bool published_all = true;
        for(auto & sensor : published) {
            if(sensor_pool->exists(sensor.id) && !publish_reading(sensor, now, refresh_states)) {
                published_all = false;
                break;
            }
        }
        if(published_all) published_all = publish_next_alarm(now, refresh_states);
        if(published_all) published_all = publish_events();
        if(!published_all) {
            mqtt.disconnect();
            continue;
        }
        refresh_states = false;
        vTaskDelay(CHECK_INTERVAL);
    }
}

void home_assistant_mqtt_start(SensorPool * sensors) {
    broker_host = prefs_get_string(PREFS_KEY_MQTT_HOST);
    broker_host.trim();
    if(broker_host.isEmpty()) return;

    sensor_pool = sensors;
    event_queue = xQueueCreate(8, sizeof(MqttEventKind));
    if(event_queue == nullptr) ESP_LOGE(LOG_TAG, "MQTT event queue creation failed");
    broker_user = prefs_get_string(PREFS_KEY_MQTT_USER);
    broker_pass = prefs_get_string(PREFS_KEY_MQTT_PASS);
    const int saved_port = prefs_get_int(PREFS_KEY_MQTT_PORT);
    broker_port = saved_port > 0 && saved_port <= 65535 ? saved_port : 1883;

    snprintf(client_id, sizeof(client_id), "pisos_%012llx", ESP.getEfuseMac());
    snprintf(base_topic, sizeof(base_topic), "pisos/%s", client_id + 6);
    snprintf(availability_topic, sizeof(availability_topic), "%s/availability", base_topic);

    TaskHandle_t task;
    if(xTaskCreate(HomeAssistantMqttTask, "HA_MQTT", 6144, nullptr,
                   pisosTASK_PRIORITY_HOME_ASSISTANT_MQTT, &task) != pdPASS) {
        ESP_LOGE(LOG_TAG, "Task creation failed");
    }
}

#else

void home_assistant_mqtt_start(SensorPool *) { }
void home_assistant_mqtt_post_event(MqttEventKind) { }

#endif
