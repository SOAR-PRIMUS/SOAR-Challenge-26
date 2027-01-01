/**
 * @file web_server.c
 * @brief Component code to manage the web server
 * 
 * @ingroup web_server
 * 
 * Source code for the web server used for delivering the controller page over the ESP's SoftAP, as well as
 * fetching joystick data from the user controller page via WebSocket.
 */

#include "web_server.h"

// Component-specific tag for logging
static const char *TAG = "web_server";

// Maximum size expected for a message from the WebSocket connection
// Assuming a longest plausible message of 11 characters ("-1.00,-1.00"),
// giving it some extra leeway before rejecting the message.
#define WEBSOCKET_RX_BUFFER_SIZE 32

// Size for MAC address array buffer, in terms of no. of uint8_t values
#define MAC_ADDR_SIZE 6
// Number of retry attempts for initializing Soft-AP when retrieving MAC address
#define RETRY_ATTEMPTS 3
// Max size for WiFi SSID
#define SSID_LEN 50
// Max size for WiFi password
#define PASSWORD_LEN 50

// WiFi AP configuration

#define DEFAULT_WIFI_AP_SSID       "RobotControl_DEFAULT"
#define DEFAULT_WIFI_AP_PASSWORD   "robot1234"
#define WIFI_AP_CHANNEL    1    // Soft-AP channel
#define WIFI_AP_MAX_CONN   1    // maximum connections to the Soft-AP


// Embedded copy of webpage/index.html
// injected during linking by CMake via EMBED_TXTFILES

extern const uint8_t index_html_start[]   asm("_binary_index_html_start");
extern const uint8_t index_html_end[]     asm("_binary_index_html_end");

// HTTP server handle
static httpd_handle_t s_server = NULL;
// Semaphore to gate access to WebSocket state
static SemaphoreHandle_t s_lock = NULL;


// Shared state protected by s_lock. Written to by the WebSocket handler
// Read from whatever task uses the getter methods below

// Latest joystick data fetched from the WebSocket
static joystick_data_t s_latest = {0};
// Whether the socket is connected or not
static bool s_connected = false;
// Socket file descriptor for the current client
static int s_websocket_fd = -1;
// Timestamp (in microseconds) of when the joystick data was last updated
static int64_t s_last_updated_us = 0;


// Factory MAC address of the ESP32
static uint8_t mac[MAC_ADDR_SIZE];


// ----------- Miscellaneous functions -----------
// Load the factory MAC address burnt into the chip 
static esp_err_t load_mac_address(void) {
    esp_err_t ret = esp_read_mac(mac, ESP_MAC_EFUSE_FACTORY);
    ESP_LOGI("MAC address", "MAC address: %02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return ret;
}

// ----------- WebSocket functions -----------

// Handler code to establish a WebSocket connection between the server and client,
// then receive joystick data from the client's controller page.
static esp_err_t websocket_handler(httpd_req_t *req) {
    // One-off call to create WebSocket handshake when
    // a GET request is made for index.html
    if (req->method == HTTP_GET) {
        // Retrieve the socket descriptor for the connection to the controller from the HTTP server

        int fd = httpd_req_to_sockfd(req);
        ESP_LOGI(TAG, "WebSocket client connected: fd=%d", fd);

        // Obtain mutex, then save socket file descriptor to shared state
        if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
            s_websocket_fd = fd;
            s_connected = true;
            xSemaphoreGive(s_lock);
        }

        return ESP_OK;
    }

    
    // WebSocket packet frame struct
    httpd_ws_frame_t ws_packet;

    // Initialize memory for WebSocket packet, and declare it as text type
    memset(&ws_packet, 0, sizeof(ws_packet));
    ws_packet.type = HTTPD_WS_TYPE_TEXT;

    // First httpd_ws_recv_frame() call with max_len=0 reports the payload size in ws_packet.len
    
    esp_err_t return_val = httpd_ws_recv_frame(req, &ws_packet, 0);

    // If receiving the frame was unsuccessful, print a log and report back to WebSocket URI
    if (return_val != ESP_OK) {
        ESP_LOGW(TAG, "Failed to get frame length: %d", return_val);
        return return_val;
    }

    // Empty frame (e.g. a ping) or something bigger than "x,y" should be;
    // ignore instead of updating size & risking buffer overrun
    if (ws_packet.len == 0 || ws_packet.len >= WEBSOCKET_RX_BUFFER_SIZE) return ESP_OK;
    
    // Char buffer to store WebSocket packet payload
    char ws_packet_buffer[WEBSOCKET_RX_BUFFER_SIZE] = {0};
    ws_packet.payload = (uint8_t *)ws_packet_buffer;

    // Second call to receive the actual frame from the controller
    return_val = httpd_ws_recv_frame(req, &ws_packet, ws_packet.len);
    if (return_val != ESP_OK) {
        ESP_LOGW(TAG, "Failed to receive frame: %d", return_val);
        return return_val;
    }

    // httpd_ws_recv_frame doesn't null-terminate, so we add a null character at the end ourselves
    ws_packet_buffer[ws_packet.len] = '\0';

    // Handler code for when joystick data is received from the HTML page
    // The only data ever sent from the controller is joystick data, so a type check is sufficient
    if (ws_packet.type == HTTPD_WS_TYPE_TEXT) {
        // Declare variables to store joystick data

        float steer_x, steer_y, throttle_x, throttle_y;
        int is_auton, left_motor_reversed, right_motor_reversed;



        // Retrieve x,y values as floats from the string data received via WebSocket
        if (sscanf(ws_packet_buffer, "%f,%f,%f,%f,%d,%d,%d", &steer_x, &steer_y, &throttle_x, &throttle_y, &is_auton, &left_motor_reversed, &right_motor_reversed) == 7) {
            // Obtain mutex before saving joystick data to shared state
            if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
                s_latest.steer_x = steer_x;
                s_latest.steer_y = steer_y;
                s_latest.throttle_x = throttle_x;
                s_latest.throttle_y = throttle_y;
                s_latest.is_auton = (is_auton != 0); // is_auton == 0 -> is_auton = false, true otherwise
                s_latest.left_motor_reversed = (left_motor_reversed == 1) ? true : false; 
                s_latest.right_motor_reversed = (right_motor_reversed == 1) ? true : false;
                s_last_updated_us = esp_timer_get_time();
                xSemaphoreGive(s_lock);
            }
        }

        // Fallback for malformed messages: print a log and move on
        else ESP_LOGW(TAG, "Ignoring unparseable WebSocket message: %s", ws_packet_buffer);
    }

    return ESP_OK;
}

// URI endpoint for the WebSocket connection
static const httpd_uri_t websocket_uri = {
    .uri          = "/ws",
    .method       = HTTP_GET,
    .handler      = websocket_handler,
    .is_websocket = true,
};

// Called by httpd when a client socket closes, either
// via a clean closing handshake or abrupt drop.
static void on_client_close(httpd_handle_t hd, int socket_fd) {
    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        if (socket_fd == s_websocket_fd) {
            ESP_LOGI(TAG, "WebSocket client disconnected (fd=%d)", socket_fd);
            s_connected = false; // This does not work as intended; still looking for an alternative
                                 // to detect a stale connection vs being disconnected
            s_websocket_fd = -1;
        }
        xSemaphoreGive(s_lock);
    }

    // Close the socket connection
    close(socket_fd);
}

// ----------- HTTP server functions -----------

// Handler code to serve the index page upon receiving a `GET /` request.
static esp_err_t index_get_handler(httpd_req_t *req) {
    size_t len = index_html_end - index_html_start;
    // Explicitly set MIME type of the response to text/HTML
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req, (const char*)index_html_start, len);
}

// URI of webpage/index.html
static const httpd_uri_t index_uri = {
    .uri      = "/",
    .method   = HTTP_GET,
    .handler  = index_get_handler,
};

// Starts the Wifi access point the control page connects to.
// Must be called before web_server_start() or httpd doesn't have a network interface to bind to.
static void wifi_initialize_softap(void)
{
    // Initialize NVS flash
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_ap();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    // Set up WiFi SSID and password

    // WiFi SSID/name
    char ssid[SSID_LEN] = {0};
    // WiFi password
    char password[PASSWORD_LEN] = {0};

    // Attempt to load MAC address

    ret = load_mac_address();
    uint8_t attempts = 0;

    // Update Wifi SSID & password with MAC address digits if loading was successful
    if (ret == ESP_OK) {
        snprintf(ssid, sizeof(ssid), "%s_%02X%02X", "RobotControl", mac[0], mac[1]);
        snprintf(password, sizeof(password), "%02X%02X_%02X%02X", mac[0], mac[1], mac[0], mac[1]);
    }
    // Attempt to reinitialize the Soft-AP if received ERR_WIFI_NOT_INIT
    else if (ret == ESP_ERR_WIFI_NOT_INIT) {
        ESP_LOGW(TAG, "Failed to load MAC address: Soft-AP not initialized");

        // Fallback if MAC address could not be loaded after RETRY_ATTEMPTS attempts 
        if (attempts > RETRY_ATTEMPTS) {
            ESP_LOGW(TAG, "Failed to load MAC address after %d attempts", RETRY_ATTEMPTS);
            ESP_LOGI(TAG, "Loading default SSID: %s", DEFAULT_WIFI_AP_SSID);
            strlcpy(ssid, DEFAULT_WIFI_AP_SSID, sizeof(ssid));
            strlcpy(password, DEFAULT_WIFI_AP_PASSWORD, sizeof(password));
        }

        // If haven't reached the maximum attempt count yet, try again
        attempts += 1;
        ESP_LOGW(TAG, "Retry initialize Soft-AP again: attempt %d", attempts);
    }

    // Fallback for miscellaneous errors when loading MAC address
    else {
        ESP_LOGW(TAG, "Failed to load MAC address: %d", ret);
        ESP_LOGI(TAG, "Loading default SSID: %s", DEFAULT_WIFI_AP_SSID);
        strlcpy(ssid, DEFAULT_WIFI_AP_SSID, sizeof(ssid));
        strlcpy(password, DEFAULT_WIFI_AP_PASSWORD, sizeof(password));
    }

    // Set the Wifi configuration

    // Struct to hold WiFi configuration
    wifi_config_t wifi_config = {0};
    wifi_config.ap.channel = WIFI_AP_CHANNEL;
    wifi_config.ap.max_connection = WIFI_AP_MAX_CONN;
    wifi_config.ap.authmode = WIFI_AUTH_WPA2_PSK;

    // Copy the SSID and password from local variables to the wifi_config struct
    strlcpy((char *)wifi_config.ap.ssid, ssid, sizeof(wifi_config.ap.ssid));
    strlcpy((char *)wifi_config.ap.password, password, sizeof(wifi_config.ap.password));
    wifi_config.ap.ssid_len = strlen((char *)wifi_config.ap.ssid);

    // Fallback: if there is no password, set the network authentication method to open
    if (strlen(DEFAULT_WIFI_AP_PASSWORD) == 0) {
        wifi_config.ap.authmode = WIFI_AUTH_OPEN;
    }

    // Configure and start WiFi
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "WiFi Soft-AP started; SSID:%s password:%s channel:%d",
             wifi_config.ap.ssid, wifi_config.ap.password, WIFI_AP_CHANNEL);
}

// ---------------- Public API functions ----------------

esp_err_t web_server_start(void)
{
    // Initialize the wifi access point before starting HTTP server
    wifi_initialize_softap();

    // Uses mutex to ensure thread-safe mutations
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        ESP_LOGE(TAG, "Failed to create mutex");
        return ESP_FAIL;
    }

    // HTTP server configuration struct
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.close_fn = on_client_close;

    // Attempt to start the server with the server handle and config
    esp_err_t ret = httpd_start(&s_server, &config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start HTTP server: %d", ret);
        return ret;
    }

    // Register URI handlers for the WebSocket and index page
    httpd_register_uri_handler(s_server, &index_uri);
    httpd_register_uri_handler(s_server, &websocket_uri);

    // If all successful, print a log and exit
    ESP_LOGI(TAG, "Web server started");
    return ESP_OK;
}


esp_err_t web_server_stop(void) {
    // Only attempt to stop the server if the handle exists
    if (s_server) {
        httpd_stop(s_server);
        s_server = NULL;

        ESP_LOGI(TAG, "Web server stopped");
    }

    return ESP_OK;
}

bool web_server_get_latest_joystick(joystick_data_t *out) {
    bool connected = false;
    // Load new joystick data if lock was successfully obtained
    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        *out = s_latest;
        connected = s_connected; // NOTE: inaccurate; need to find an alternative to detect connection status
        xSemaphoreGive(s_lock);
    }
    return connected;
}

int64_t web_server_ms_since_latest_joystick(void)
{
    int64_t last = 0;
    // Updates timestamp of last update only if mutex is successfully obtained
    if (xSemaphoreTake(s_lock, portMAX_DELAY) == pdTRUE) {
        last = s_last_updated_us;
        xSemaphoreGive(s_lock);
    }

    // Fallback: assume no message was received yet, thus set timestamp to max int64_t value
    if (last == 0) {
        
        return INT64_MAX;
    }

    // Convert from microseconds to milliseconds before returning
    return (esp_timer_get_time() - last) / 1000;
}