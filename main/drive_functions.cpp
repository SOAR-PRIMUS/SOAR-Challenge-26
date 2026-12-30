/**
 * @file drive_functions.cpp
 * 
 * Contains the driving mode functions. Modify this file to control the logic during
 * autonomous and driver control.
 */

#include "esp_log.h"
#include "drive_functions.h"

// File-specific tag for logging
static const char *TAG = "drive_functions";

// Macro for delaying a set amount of milliseconds.
// NOTE: USE THIS ONLY. IF YOU USE A BARE `wait_ms(ms)`, YOUR AUTON WILL BE UNABLE TO EXIT EARLY
// WHEN SWITCHING TO OPCONTROL.
#define DELAY_MS(ms) if(wait_ms(ms)) return


void auton(void) {
    // Basic autonomous: linear motion test & turning test

    ESP_LOGI(TAG, "[AUTON] Moving forward");
    drive(100, 100);
    DELAY_MS(1500);

    ESP_LOGI(TAG, "[AUTON] Coast");
    drive(0, 0);
    DELAY_MS(500);

    ESP_LOGI(TAG, "[AUTON] Reverse");
    drive(-100, -100);
    DELAY_MS(1500);

    ESP_LOGI(TAG, "[AUTON] Coast");
    drive(0, 0);
    DELAY_MS(1000);

    ESP_LOGI(TAG, "[AUTON] Spin turn right");
    drive(100, -100);
    DELAY_MS(800);

    ESP_LOGI(TAG, "[AUTON] Spin turn left");
    drive(-100, 100);
    DELAY_MS(800);

    ESP_LOGI(TAG, "[AUTON] Coast, pause before repeating demo");
    drive(0, 0);
    DELAY_MS(2000);
}

void opcontrol(const joystick_data_t *js_data) {
    // Basic implementation of arcade drive

    float throttle = -js_data->throttle_y;
    float steer = js_data->steer_x;

    float left_norm = throttle + steer;
    float right_norm = throttle - steer;

    // Preserve steer:throttle ratio when clamping
    // to avoid loss of one when the other hits max values
    float max_magnitude = fmaxf(fabsf(left_norm), fabsf(right_norm));
    if (max_magnitude > 1.0f) {
        left_norm = left_norm / max_magnitude;
        right_norm = right_norm / max_magnitude;
    }

    // Multiply by 100 + cast to signed int32 before sending to drive() as percentages
    drive((int32_t)(left_norm * 100), (int32_t)(right_norm * 100));
}