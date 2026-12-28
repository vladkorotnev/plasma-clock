#pragma once

#include <sensor/sensor.h>
#include <stdint.h>

enum class MqttEventKind : uint8_t {
    ALARM_TRIGGERED,
    ALARM_CANCELLED,
    NEW_YEAR_FESTIVITIES,

    MAX_INVALID
};

void home_assistant_mqtt_start(SensorPool * sensors);
void home_assistant_mqtt_post_event(MqttEventKind kind);
