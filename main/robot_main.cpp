/**
 * @file robot_main.cpp 
 * 
 * Contains the entry point for the code running on the ESP32. Modify this file to control the logic during
 * autonomous and driver control.
 * 
 * @note Requires "WebSocket server support" (`CONFIG_HTTPD_WS_SUPPORT`) to be enabled in sdkconfig.
 */

#include <atomic>
#include <cmath>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_err.h"
#include "esp_timer.h"

#include "web_server.h"
#include "l298n_motor.h"

// Component-specific tag for logging
static const char *TAG = "robot_main";

// GPIO pin numbers
#define LEFT_IN1_GPIO 13
#define LEFT_IN2_GPIO 14
#define RIGHT_IN1_GPIO 11
#define RIGHT_IN2_GPIO 12
#define ENA_GPIO 10
#define ENB_GPIO 9

#define LEFT_MOTOR_REVERSED_DEFAULT 0 // Whether left motor is reversed
#define RIGHT_MOTOR_REVERSED_DEFAULT 0 // Whether right motor is reversed

// Control loop timing constants
// Not recommended to change these; will be exposed nonetheless
#define CONTROL_LOOP_PERIOD_MS  20  // Approx. 50 Hz
#define CONTROL_TIMEOUT_MS      4000 // Coast motors if web page does not respond for these many millis 

// Logging frequency for joystick data 
#define JS_LOG_PERIOD_US 2 * 1000000 // 2 * 1000000 (1 million) us = 1 log every 2 seconds 

// Default stack depth (in bytes) for driving mode tasks
#define TASK_DEPTH_BYTES 4096 

// Config params for driving mode tasks
#define DRIVE_TASK_CORE 1
#define DRIVE_TASK_PRIORITY 10
#define OPCONTROL_TASK_NAME "opcontrol_task"
#define AUTON_TASK_NAME "auton_task"

// Macro for delaying 
#define DELAY_MS(ms) vTaskDelay(pdMS_TO_TICKS(ms))

// Handles for our motors
static l298n_motor_handle_t left_motor;
static l298n_motor_handle_t right_motor;

// Enum for robot driving modes
enum class DriveMode { DISABLED, AUTON, OPCONTROL };

// Current polarities of motors
static bool left_motor_reversed = LEFT_MOTOR_REVERSED_DEFAULT;
static bool right_motor_reversed = RIGHT_MOTOR_REVERSED_DEFAULT;

// Current driving mode; atomic is to ensure only one thread can mutate it at a time
// Defaults to DriveMode::DISABLED until changed by app_main
static std::atomic<DriveMode> active_mode{DriveMode::DISABLED};


// ----------- Method definitions -----------

// Convenience method: sets left & right motors to specified percentage values.
// Sign denotes direction, magnitude denotes speed.
static void drive(int32_t left_percent, int32_t right_percent) {
    l298n_motor_set_signed_speed(left_motor, ((left_motor_reversed) ? -1 : 1) * left_percent);
    l298n_motor_set_signed_speed(right_motor, ((right_motor_reversed) ? -1 : 1) * right_percent);
}


// Current method of active_mode-aware delays during the auton task
// Effectively delays one tick at a time and checks if DriveMode is still set to AUTON
// If not, suspends the current task
// Hence this should only be called from auton_task_function until a better method is found that fixes the current issues
/**
 * @returns True if `auton()` needs to restart, else false.
 */
static bool auton_delay_ms(uint32_t millis) {
    // The main control task on CPU0 doesn't require checks for active_mode
    // This should never run on CPU0, but it's a precaution all the same
    if (esp_cpu_get_core_id() == 0) {
        DELAY_MS(millis);
    }

    else {
        // Convert delay time in milliseconds to CPU ticks, then count down by each tick
        for (TickType_t ticks = pdMS_TO_TICKS(millis); ticks > 0; ticks--) {
            if (active_mode != DriveMode::AUTON) return true; // Suspend if no longer in auton mode
            vTaskDelay(1); // Else delay one tick and check again
        }   
    }

    // Additional check to prevent rest of auton() after a delay from executing
    // in case DriveMode suddenly changed
    return active_mode != DriveMode::AUTON;
}

// Code to run while in autonomous mode.
static void auton(void) {
    // Basic autonomous: linear motion test & turning test

    ESP_LOGI(TAG, "Moving forward");
    drive(100, 100);
    if(auton_delay_ms(1500)) return;

    ESP_LOGI(TAG, "Coasting");
    drive(0, 0);
    if(auton_delay_ms(500)) return;

    ESP_LOGI(TAG, "Reverse");
    drive(-100, -100);
    if(auton_delay_ms(1500)) return;

    ESP_LOGI(TAG, "Coast");
    drive(0, 0);
    if(auton_delay_ms(1000)) return;

    ESP_LOGI(TAG, "Spin turn right");
    drive(100, -100);
    if(auton_delay_ms(800)) return;

    ESP_LOGI(TAG, "Spin turn left");
    drive(-100, 100);
    if(auton_delay_ms(800)) return;

    ESP_LOGI(TAG, "Coast, pause before repeating demo");
    drive(0, 0);
    if(auton_delay_ms(2000)) return;
}

// Code to run while in driver control mode.
static void opcontrol(const joystick_data_t *js_data) {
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

// Function executed by auton_task; ignores any args passed
static void auton_task_function(void *arg) {
    // For task-specific logs
    const char *TASK_TAG = AUTON_TASK_NAME;

    // Run auton indefinitely until suspended
    while (1) {
        while (active_mode != DriveMode::AUTON) vTaskSuspend(NULL);

        // Health check to see if auton_task is still alive and responsive
        // This is a debug log, as you shouldn't need to see this during normal operations
        ESP_LOGD(TASK_TAG, "Alive! Current ticks elapsed: %d", xTaskGetTickCount());
        auton();
    }
}

static void opcontrol_task_function(void *arg) {
    // For task-specific logs
    const char *TASK_TAG = OPCONTROL_TASK_NAME;
    
    TickType_t last_wake;
    // Run the opcontrol loop indefinitely until suspended
    while (1) {
        // Suspend task if a different drive mode is selected
        if (active_mode != DriveMode::OPCONTROL) vTaskSuspend(NULL);

        // Find current tick count
        last_wake = xTaskGetTickCount(); 
        // Health check to see if opcontrol_task is still alive and responsive
        // This is a debug log, as you shouldn't need to see this during normal operations
        ESP_LOGD(TASK_TAG, "Alive! Current ticks elapsed: %d", last_wake);

        // Load new joystick data
        joystick_data_t js;
        web_server_get_latest_joystick(&js);
        opcontrol(&js);

        // Run the opcontrol loop every 20ms
        // accounting for the time taken to run by opcontrol() and previous functions
        xTaskDelayUntil(&last_wake, pdMS_TO_TICKS(CONTROL_LOOP_PERIOD_MS));
    }
    
}

// ----------- Main entry point -----------
// NOTE: DO NOT REMOVE EXTERN "C", ELSE THE PROGRAM WILL FAIL TO LOAD PROPERLY
extern "C" void app_main(void)
{
    // Initialize motors
    left_motor = create_motor("Left motor", LEFT_IN1_GPIO, LEFT_IN2_GPIO, ENA_GPIO);
    right_motor = create_motor("Right motor", RIGHT_IN1_GPIO, RIGHT_IN2_GPIO, ENB_GPIO);
    ESP_LOGI(TAG, "Motors successfully initialized");

    // Start web server
    ESP_ERROR_CHECK(web_server_start());

    int64_t last_status_log_us = 0;

    // Start and immediately suspend driving mode tasks

    // Initialize handles for both tasks + a status variable
    TaskHandle_t opcontrol_task;
    TaskHandle_t auton_task;
    BaseType_t task_creation_status;

    // Create the opcontrol task, pin it to CPU1
    task_creation_status = xTaskCreatePinnedToCore(
        opcontrol_task_function, "opcontrol_task", TASK_DEPTH_BYTES, NULL,
        DRIVE_TASK_PRIORITY, &opcontrol_task, DRIVE_TASK_CORE
    );

    // Print an error log and immediately abort if creating task failed for some reason
    if (task_creation_status != pdPASS) {
        ESP_LOGE(TAG, "Creating opcontrol task failed! FreeRTOS error code: %s", (int)task_creation_status);
        ESP_LOGE(TAG, "Refer to github.com/espressif/esp-idf/.../FreeRTOS-Kernel/include/freertos/projdefs.h to find the error name");
        ESP_LOGE(TAG, "Aborting the program");
        abort();
    } 
    
    
    // Create the auton task, pin it to CPU1
    task_creation_status = xTaskCreatePinnedToCore(
        auton_task_function, "auton_task", TASK_DEPTH_BYTES, NULL,
        DRIVE_TASK_PRIORITY, &auton_task, DRIVE_TASK_CORE
    );

    // Print an error log and immediately abort if creating task failed for some reason
    if (task_creation_status != pdPASS) {
        ESP_LOGE(TAG, "Creating auton task failed! Error code: %d", (int)task_creation_status);
        ESP_LOGE(TAG, "Refer to github.com/espressif/esp-idf/.../FreeRTOS-Kernel/include/freertos/projdefs.h to find the error name");
        ESP_LOGE(TAG, "Aborting the program");
        abort();
    } 


    // Enter main loop
    while (1) {
        // Initialize joystick data struct
        joystick_data_t js;
        // Loads joystick data into js and stores return value in disconnected
        // Note: detection logic for disconnected is currently bugged
        // TODO: fix or remove the disconnected detection logic
        bool disconnected = web_server_get_latest_joystick(&js);
        bool stale = web_server_ms_since_latest_joystick() > CONTROL_TIMEOUT_MS;

        // update polarities
        left_motor_reversed = js.left_motor_reversed;
        right_motor_reversed = js.right_motor_reversed;

        // Set DriveMode to DISABLED as a precaution if connection dropped or is stale
        if (disconnected || stale) active_mode = DriveMode::DISABLED;
            
        // Switch DriveMode to AUTON if autonomous enabled from the controller webpage
        else if (js.is_auton) active_mode = DriveMode::AUTON;

        // Switch DriveMode to OPCONTROL if driver control enabled from the controller webpage
        else active_mode = DriveMode::OPCONTROL;

        // Resume the correct task and suspend the other, based on the driving mode
        switch(active_mode) {
        case DriveMode::AUTON:
            ESP_LOGD(TAG, "DriveMode is AUTON; suspending opcontrol task and resuming auton task");
            vTaskResume(auton_task);
            break;

        case DriveMode::OPCONTROL:
            ESP_LOGD(TAG, "DriveMode is OPCONTROL; suspending auton task and resuming opcontrol task");
            vTaskResume(opcontrol_task);
            break;
        
        // Suspend both tasks if bot is disabled: only executes when connection is stale/disconnected
        case DriveMode::DISABLED:
            ESP_LOGD(TAG, "DriveMode is DISABLED; auton and opcontrol tasks will suspend themselves");
            ESP_LOGD(TAG, "DriveMode is DISABLED; braking motors");
            l298n_motor_brake(left_motor);
            l298n_motor_brake(right_motor);
            break;
        
        // Failsafe for when active_mode is somehow not set to one of the three DriveMode's
        default:
            ESP_LOGW(TAG, "Invalid driving mode state!");
            ESP_LOGW(TAG, "Disabling as a failsafe...");
            active_mode = DriveMode::DISABLED;
            break;
        }

        int64_t now_us = esp_timer_get_time(); // Current time in microseconds

        // Write current joystick data to console
        // Logging frequency controlled by JS_LOG_PERIOD_US
        if (now_us - last_status_log_us > JS_LOG_PERIOD_US) { 
            last_status_log_us = now_us;
            ESP_LOGI(TAG, "disconnected=%d stale=%d auton=%d steer_x=%.2f steer_y=%.2f throttle_x=%.2f throttle_y=%.2f left_reversed=%s right_reversed=%s",
                     disconnected, stale, js.is_auton, js.steer_x, js.steer_y,
                     js.throttle_x, js.throttle_y, (left_motor_reversed) ? "TRUE" : "FALSE",
                     (right_motor_reversed) ? "TRUE" : "FALSE");
            
            // neither of these should run
            // contact the developer if you somehow receive these; save all logs, provide as much information as you can
            if (left_motor_reversed != js.left_motor_reversed) {
                ESP_LOGW(TAG, "local left motor polarity mismatch with received polarity from controller: should be %d, is %d", js.left_motor_reversed, left_motor_reversed);
            }
            if (right_motor_reversed != js.right_motor_reversed) {
                ESP_LOGW(TAG, "local right motor polarity mismatch with received polarity from controller: should be %d, is %d", js.right_motor_reversed, right_motor_reversed);
            }
        }
        // Sleep to prevent resource starvation
        DELAY_MS(CONTROL_LOOP_PERIOD_MS);
        
    }
}
