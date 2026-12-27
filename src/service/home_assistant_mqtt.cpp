#include <device_config.h>
#include <service/home_assistant_mqtt.h>

#if HAS(HOME_ASSISTANT_MQTT)

#include <Arduino.h>
#include <PubSubClient.h>
#include <WiFi.h>
#include <network/netmgr.h>
#include <os_config.h>
#include <service/prefs.h>
#include <string.h>

static char LOG_TAG[] = "HA_MQTT";

static constexpr TickType_t CHECK_INTERVAL = pdMS_TO_TICKS(100);
static constexpr TickType_t RETRY_INTERVAL = pdMS_TO_TICKS(10000);
static constexpr TickType_t NUMERIC_INTERVAL = pdMS_TO_TICKS(30000);
static constexpr TickType_t HEARTBEAT_INTERVAL = pdMS_TO_TICKS(300000);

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

static bool publish_discovery(const PublishedSensor & sensor) {
    char topic[100];
    char state_topic[80];
    char payload[512];
    snprintf(topic, sizeof(topic), "homeassistant/%s/%s_%s/config", sensor.component, client_id, sensor.key);
    snprintf(state_topic, sizeof(state_topic), "%s/%s", base_topic, sensor.key);

    const int length = snprintf(payload, sizeof(payload),
        "{\"name\":\"%s\",%s\"unique_id\":\"%s_%s\","
        "\"state_topic\":\"%s\",\"availability_topic\":\"%s\","
        "\"expire_after\":600,\"device\":{\"identifiers\":[\"%s\"],"
        "\"name\":\"%s %s\",\"manufacturer\":\"PIS-OS\"}}",
        sensor.name, sensor.discovery_fields, client_id, sensor.key,
        state_topic, availability_topic, client_id, PRODUCT_NAME, client_id + 6);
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
            if(network_was_ready) {
                tcp.stop();
                network_was_ready = false;
            }
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        network_was_ready = true;

        if(!mqtt.connected()) {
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

#endif
