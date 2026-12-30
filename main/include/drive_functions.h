#pragma once

#include <cmath>
#include "esp_err.h"
#include "web_server.h"

// defined in drive_functions.cpp
void auton(void);
void opcontrol(const joystick_data_t *js_data);

// defined in robot_main.cpp
void drive(int32_t left_percent, int32_t right_percent);
bool wait_ms(uint32_t millis);
