/**
 * 
 * @file drive_functions.h
 * @brief Header file for driving-related functions.
 * 
 * @defgroup web_server Web Server
 * @ingroup web_server
 * 
 * Header file for driving-related functions defined in `drive_functions.cpp` and `robot_main.cpp`.
 */


#pragma once

#include <cmath>
#include "esp_err.h"
#include "web_server.h"


// defined in drive_functions.cpp

// Code to run while in autonomous mode.
void auton(void);

// Code to run while in driver control mode.
void opcontrol(const joystick_data_t *js_data);


// defined in robot_main.cpp

/**
 * @brief Convenience method: Sets left and right motors to specified power percentages.
 * Sign denotes direction, magnitude denotes speed.
 * 
 * @param left_percent Power to supply to the left motor.
 * @param right_percent Power to supply to the left motor. 
 * 
 * @note Rewrite this method if you modify the motors, or motor driver, used. 
 */
void drive(int32_t left_percent, int32_t right_percent);

/**
 * @brief Brakes the motors.
 * 
 * @note Rewrite this method if you modify the motors, or motor driver, used.
 */
void brake(void);

/**
 * @brief FOR INTERNAL USE, see the note.
 * 
 * @note YOU SHOULD NOT BE USING THIS DIRECTLY. Use the `DELAY_MS()` macro declared in `drive_functions.cpp`
 * instead, else your `auton()` will be uninterruptible.
 * 
 * @returns True if `auton()` needs to restart, else false.
 */
bool wait_ms(uint32_t millis);
