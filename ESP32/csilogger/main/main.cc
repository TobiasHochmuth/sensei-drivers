// main.cc - Fully Edited and Improved

// CONFIG START --> /////////////////////////////
// choose uart, cdc or both
//#define USE_UART //data over usb port marked "uart"
#define USE_CDC  //data over usb port marked "usb"

// UART parameters
// #define _BAUDRATE 115200 // safe for most boards
#define _BAUDRATE 921600 // max for CP2102 bridge
//#define _BAUDRATE 3000000 // max for CP2102N bridge
// <-- CONFIG END /////////////////////////////

#include <sdkconfig.h>
#ifdef CONFIG_IDF_TARGET_ESP32 
#undef USE_UART
#undef USE_CDC
#define USE_UART
#endif

#ifndef CONFIG_ESP_WIFI_CSI_ENABLED
#error "CONFIG_ESP_WIFI_CSI_ENABLED must be enabled in sdkconfig"
#endif

#include <cstring>
#include <cstdio> 
#include <algorithm>
#include <vector> 
#include <array>  

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_system.h"
#include "esp_event.h" 
#include "esp_wifi.h"
#include "esp_log.h"
#include "nvs_flash.h"

#include "csilogger_types.h" 

// Adjust paths as per your project structure
#include "../../_components/nvs_component.h"    // For nvs_init
#include "../../_components/time_component.h"    // For get_time, set_time
#include "../../_components/input_component.h"  // For Command enum, check_for_incoming_command, ack_command, MAX_COMMAND_DATA_SIZE
#include "../../_components/csi_component.h"    // For MacWhitelist, mac_pair_check_whitelist, init_csi, deinit_csi, pause_acquisition, csi_queue, csi_queue_packet_size

#ifdef USE_CDC
#include "../../_components/comms_cdc_component.h" 
#endif
#ifdef USE_UART
#include "../../_components/comms_uart_component.h" 
#endif


static const char *TAG = "app_main";

constexpr int MAX_SERIAL_TX_BUFFER_SIZE = 4000; 

// Global variables
MacWhitelist csi_mac_pair_whitelist;
extern bool pause_acquisition;      
extern QueueHandle_t csi_queue;     
extern int csi_queue_packet_size;   

TaskHandle_t wifi_tx_task_handle = NULL;     
TaskHandle_t serial_send_task_handle = NULL; 

CsiLoggerConfig cfg; // Global active configuration


void config_print(const CsiLoggerConfig& current_cfg) {
    ESP_LOGI(TAG, "ESP32 CSI Tool Configuration:");
    ESP_LOGI(TAG, "------------------------------------");
    ESP_LOGI(TAG, "IDF Version: %s", esp_get_idf_version());
    ESP_LOGI(TAG, "Operating Mode: %d (%s)", static_cast<int>(current_cfg.mode),
        current_cfg.mode == CsiLoggerConfig::Passive ? "Passive" :
        current_cfg.mode == CsiLoggerConfig::ActiveFREE ? "ActiveFREE (Transmit)" :
        current_cfg.mode == CsiLoggerConfig::ActiveSTA ? "ActiveSTA" :
        current_cfg.mode == CsiLoggerConfig::ActiveAP ? "ActiveAP" : "Unknown");
    ESP_LOGI(TAG, "WiFi Channel: %d", current_cfg.wifi_channel);
    ESP_LOGI(TAG, "WiFi Bandwidth: %s", (current_cfg.wifi_bandwidth == WIFI_BW_HT20) ? "20MHz" : "40MHz");
    if (current_cfg.wifi_bandwidth == WIFI_BW_HT40) {
        ESP_LOGI(TAG, "WiFi Secondary Channel: %d (%s)", static_cast<int>(current_cfg.wifi_channel_secondary),
            current_cfg.wifi_channel_secondary == WIFI_SECOND_CHAN_NONE ? "None" :
            current_cfg.wifi_channel_secondary == WIFI_SECOND_CHAN_ABOVE ? "Above" : "Below");
    }
    ESP_LOGI(TAG, "CSI Selection: %s", (current_cfg.csi_selection == CsiLoggerConfig::WIFI_CSI_L_LTF) ? "L-LTF" : "HT-LTF");
    ESP_LOGI(TAG, "CSI Scaling (Experimental): %d", current_cfg.experimental_csi_scaling);
    ESP_LOGI(TAG, "------------------------------------");
}

// Helper function to convert Command enum to string for logging
const char* command_to_str(Command cmd) {
    switch (cmd) {
        case Command::NOP: return "NOP";
        case Command::ChangeWifiChannel: return "ChangeWifiChannel";
        case Command::WhitelistAddMacPair: return "WhitelistAddMacPair";
        case Command::WhitelistClear: return "WhitelistClear";
        case Command::PauseAcquisition: return "PauseAcquisition";     // Ensure spelling matches your Command enum
        case Command::UnpauseAcquisition: return "UnpauseAcquisition"; // Ensure spelling matches your Command enum
        case Command::ApplyDeviceConfig: return "ApplyDeviceConfig";
        case Command::PauseWifiTransmit: return "PauseWifiTransmit";
        case Command::UnpauseWifiTransmit: return "UnpauseWifiTransmit";
        case Command::WifiTransmitCustomFrame: return "WifiTransmitCustomFrame";
        case Command::SynchronizeTimeInit: return "SynchronizeTimeInit";
        case Command::SynchronizeTimeApply: return "SynchronizeTimeApply";
        default: return "UnknownCmd";
    }
}

void wifi_send_task(void* params) {
    ESP_LOGI(TAG, "wifi_send_task (continuous spam) started.");
    while (true) {
        // This task is suspended/resumed. When resumed, it will transmit.
        esp_wifi_80211_tx(WIFI_IF_STA, dummy_packet, sizeof(dummy_packet), true);
        vTaskDelay(pdMS_TO_TICKS(10)); // Adjust rate; prevents CPU starve & watchdog.
    }
}

void serial_send_task(void* params) {
    ESP_LOGI(TAG, "serial_send_task started.");
    std::vector<int8_t> csi_packet_from_queue; 
    std::vector<int8_t> serial_tx_batch_buffer; 
    serial_tx_batch_buffer.reserve(MAX_SERIAL_TX_BUFFER_SIZE + 512); 

    while (true) {
        if (csi_queue == NULL || csi_queue_packet_size <= 0) {
            ESP_LOGE(TAG, "serial_send_task: csi_queue or csi_queue_packet_size (%d) invalid. Delaying.", csi_queue_packet_size);
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }
        
        if (csi_packet_from_queue.size() != (size_t)csi_queue_packet_size) {
             csi_packet_from_queue.resize(csi_queue_packet_size);
        }
        serial_tx_batch_buffer.clear();

        while (serial_tx_batch_buffer.size() < MAX_SERIAL_TX_BUFFER_SIZE) {
            if (xQueueReceive(csi_queue, csi_packet_from_queue.data(), 0) == pdTRUE) {
                CsiDataHeader* header_ptr = reinterpret_cast<CsiDataHeader*>(csi_packet_from_queue.data());
                
                bool allow_packet = true;
                if (!csi_mac_pair_whitelist.empty()) {
                    if (!mac_pair_check_whitelist(header_ptr->smac, header_ptr->dmac, csi_mac_pair_whitelist)) {
                        allow_packet = false;
                    }
                }

                if (allow_packet) {
                    // Assuming csi_header.packet_len was correctly set in _wifi_csi_cb
                    // to sizeof(CsiDataHeader) + actual_csi_sample_length
                    uint16_t current_packet_total_len = static_cast<uint16_t>(header_ptr->packet_len); 

                    if (current_packet_total_len > 0 && current_packet_total_len <= csi_packet_from_queue.size()) {
                        if (serial_tx_batch_buffer.size() + current_packet_total_len <= serial_tx_batch_buffer.capacity()) {
                             serial_tx_batch_buffer.insert(serial_tx_batch_buffer.end(),
                                                          csi_packet_from_queue.begin(),
                                                          csi_packet_from_queue.begin() + current_packet_total_len);
                        } else {
                            // Batch buffer full, try to put packet back and send current batch
                            if (xQueueSendToFront(csi_queue, csi_packet_from_queue.data(), 0) != pdPASS) {
                                ESP_LOGW(TAG, "serial_send_task: Failed to re-queue packet (front). Packet lost.");
                            }
                            break; 
                        }
                    } else {
                        ESP_LOGE(TAG, "Invalid packet_len (%d) in CSI data header from queue (buffer size %d). Discarding.", 
                                 header_ptr->packet_len, csi_packet_from_queue.size());
                    }
                }
            } else {
                break; // Queue is empty
            }
        }

        if (!serial_tx_batch_buffer.empty()) {
            ESP_LOGD(TAG, "Sending batch of %u bytes of CSI data over serial.", serial_tx_batch_buffer.size());
#ifdef USE_UART
            send_uart(serial_tx_batch_buffer.data(), serial_tx_batch_buffer.size());
#endif
#ifdef USE_CDC
            send_cdc(serial_tx_batch_buffer.data(), serial_tx_batch_buffer.size());
#endif
        }
        vTaskDelay(pdMS_TO_TICKS(10)); // Yield/short delay. Adjust as needed for responsiveness vs CPU load.
    }
}

void apply_config(const CsiLoggerConfig& new_config_requested, bool hot_start) {
    ESP_LOGI(TAG, "Applying configuration (hot_start: %s). New mode: %d", 
             hot_start ? "true" : "false", static_cast<int>(new_config_requested.mode));

    if (hot_start) {
        ESP_LOGI(TAG, "Hot start: Halting existing WiFi/CSI activities.");
        pause_acquisition = true; 

        if (serial_send_task_handle != NULL && eTaskGetState(serial_send_task_handle) != eSuspended) {
            ESP_LOGD(TAG, "Suspending serial_send_task.");
            vTaskSuspend(serial_send_task_handle);
        }

        if (wifi_tx_task_handle != NULL) {
            ESP_LOGD(TAG, "Deleting wifi_tx_task_handle.");
            vTaskDelete(wifi_tx_task_handle); 
            wifi_tx_task_handle = NULL;       
        }
        
        ESP_LOGD(TAG, "Stopping WiFi interface.");
        ESP_ERROR_CHECK(esp_wifi_stop()); 
        deinit_csi(); // This should delete the csi_queue if it exists
    }

    cfg = new_config_requested; // Update global active configuration

    ESP_LOGI(TAG, "Initializing WiFi stack.");
    wifi_init_config_t wifi_init_cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wifi_init_cfg));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM)); 
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE)); 

    wifi_interface_t wifi_if = WIFI_IF_STA; 
    if (cfg.mode == CsiLoggerConfig::OperatingMode::ActiveAP) {
        wifi_if = WIFI_IF_AP;
        ESP_LOGI(TAG, "Setting WiFi mode to AP.");
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    } else { // Passive, ActiveFREE, ActiveSTA all use STA interface as base for promiscuous or tx
        ESP_LOGI(TAG, "Setting WiFi mode to STA.");
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    }

    ESP_LOGD(TAG, "Starting WiFi hardware interface.");
    ESP_ERROR_CHECK(esp_wifi_start());

    ESP_LOGI(TAG, "Setting WiFi bandwidth to %s.", cfg.wifi_bandwidth == WIFI_BW_HT20 ? "20MHz" : "40MHz");
    ESP_ERROR_CHECK(esp_wifi_set_bandwidth(wifi_if, cfg.wifi_bandwidth));

    if (cfg.mode != CsiLoggerConfig::OperatingMode::ActiveFREE) { // CSI Collection modes
        ESP_LOGI(TAG, "Enabling promiscuous mode for CSI collection.");
        const wifi_promiscuous_filter_t promiscuous_filter = { .filter_mask = WIFI_PROMIS_FILTER_MASK_DATA };
        ESP_ERROR_CHECK(esp_wifi_set_promiscuous(true));
        ESP_ERROR_CHECK(esp_wifi_set_promiscuous_filter(&promiscuous_filter));
    } else { // ActiveFREE (Transmit/Spam) mode
        ESP_LOGI(TAG, "ActiveFREE mode: Disabling promiscuous mode and ensuring CSI is off.");
        ESP_ERROR_CHECK(esp_wifi_set_csi(false));
        ESP_ERROR_CHECK(esp_wifi_set_promiscuous(false));
    }

    ESP_LOGI(TAG, "Setting WiFi channel to %d, secondary: %d.", cfg.wifi_channel, static_cast<int>(cfg.wifi_channel_secondary));
    if (cfg.wifi_bandwidth == WIFI_BW_HT40) {
        wifi_second_chan_t sec_chan = cfg.wifi_channel_secondary;
        if (sec_chan == WIFI_SECOND_CHAN_NONE) { 
            ESP_LOGW(TAG, "HT40 selected but secondary channel is NONE. Defaulting based on primary channel %d.", cfg.wifi_channel);
            // Heuristic: channels 1-4 often use +1 (Above), 5-9 center, 10-14 often use -1 (Below).
            // This can be region-dependent. For simplicity, a common approach:
            if (cfg.wifi_channel <= 7) { // Channels 1-7 typically use HT40+ (Above)
                sec_chan = WIFI_SECOND_CHAN_ABOVE;
            } else { // Channels 8-11(or 13/14) typically use HT40- (Below)
                sec_chan = WIFI_SECOND_CHAN_BELOW;
            }
            ESP_LOGI(TAG, "Defaulted secondary channel to: %s", sec_chan == WIFI_SECOND_CHAN_ABOVE ? "Above" : "Below");
        }
        ESP_ERROR_CHECK(esp_wifi_set_channel(cfg.wifi_channel, sec_chan));
    } else { 
        ESP_ERROR_CHECK(esp_wifi_set_channel(cfg.wifi_channel, WIFI_SECOND_CHAN_NONE));
    }

    ESP_LOGD(TAG, "Attempting to set WiFi TX rate to MCS7_SGI.");
    esp_err_t rate_err = esp_wifi_config_80211_tx_rate(wifi_if, WIFI_PHY_RATE_MCS7_SGI);
    if (rate_err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to set WiFi TX rate to MCS7_SGI: %s (%d). Using default.", esp_err_to_name(rate_err), rate_err);
    }

    if (cfg.mode == CsiLoggerConfig::OperatingMode::ActiveSTA) {
        ESP_LOGI(TAG, "ActiveSTA mode features (e.g., connect to AP) are placeholders.");
    } else if (cfg.mode == CsiLoggerConfig::OperatingMode::ActiveAP) {
        ESP_LOGI(TAG, "ActiveAP mode features (e.g., setup softAP) are placeholders.");
    }
    
    ESP_LOGD(TAG, "apply_config: Post WiFi setup. Current mode: %d", static_cast<int>(cfg.mode));

    if (cfg.mode == CsiLoggerConfig::OperatingMode::ActiveFREE) {
        ESP_LOGI(TAG, "apply_config: Entered ActiveFREE specific task setup.");
        if (wifi_tx_task_handle == NULL) { 
            ESP_LOGI(TAG, "apply_config: Attempting to create wifi_send_task.");
            if (xTaskCreate(&wifi_send_task, "wifiSendContinuous", 3072, NULL, tskIDLE_PRIORITY + 1, &wifi_tx_task_handle) == pdPASS) {
                ESP_LOGI(TAG, "apply_config: wifi_send_task created. Attempting to suspend."); 
                vTaskSuspend(wifi_tx_task_handle); // Re-enabled this assuming event loop fix stabilized it.
                ESP_LOGI(TAG, "apply_config: wifi_send_task created and suspended."); 
            } else {
                ESP_LOGE(TAG, "Failed to create wifi_send_task!");
                wifi_tx_task_handle = NULL; 
            }
        } else {
             // If handle exists, it was from a previous ActiveFREE that wasn't cleaned up by a mode change.
             // This path should ideally not be hit if hot_start correctly deletes the old task.
             // However, ensure it's suspended if it exists.
            ESP_LOGW(TAG, "apply_config: wifi_tx_task_handle was not NULL when trying to create for ActiveFREE. Ensuring it's suspended.");
            if (eTaskGetState(wifi_tx_task_handle) != eSuspended) {
                 vTaskSuspend(wifi_tx_task_handle);
            }
        }
        ESP_LOGI(TAG, "apply_config: Finished ActiveFREE specific task setup.");
    }
    
    if (cfg.mode != CsiLoggerConfig::OperatingMode::ActiveFREE) { // CSI Collection Modes
        ESP_LOGI(TAG, "Initializing CSI components for collection modes.");
        init_csi(cfg); // This creates/recreates csi_queue and sets csi_queue_packet_size
        pause_acquisition = true; // Start paused; host will explicitly unpause via command.

        if (serial_send_task_handle == NULL) {
            ESP_LOGI(TAG, "Creating serial_send_task.");
            if(xTaskCreate(&serial_send_task, "serialSendCSI", 4096, NULL, tskIDLE_PRIORITY + 2, &serial_send_task_handle) != pdPASS) {
                 ESP_LOGE(TAG, "Failed to create serial_send_task!");
                 serial_send_task_handle = NULL; // Ensure handle is NULL on failure
            }
        } else if (eTaskGetState(serial_send_task_handle) == eSuspended) {
            ESP_LOGI(TAG, "Resuming serial_send_task for CSI mode.");
            vTaskResume(serial_send_task_handle);
        }
    } else { // ActiveFREE mode (Transmit)
        // Ensure serial_send_task is suspended if it exists and we are now in ActiveFREE
        if (serial_send_task_handle != NULL && eTaskGetState(serial_send_task_handle) != eSuspended) {
            ESP_LOGI(TAG, "Suspending serial_send_task for ActiveFREE mode.");
            vTaskSuspend(serial_send_task_handle);
        }
    }
    config_print(cfg); // Log the configuration that was just applied
    ESP_LOGI(TAG, "New configuration successfully applied from apply_config.");
}

// Task for transmitting a specific number of custom frames
void wifi_transmit_frame_n_times_task(void* pvParameters) {
    n_transmit_task_config* task_cfg_ptr = static_cast<n_transmit_task_config*>(pvParameters);
    if (!task_cfg_ptr) {
        ESP_LOGE(TAG, "wifi_transmit_frame_n_times_task: Received NULL parameters! Task exiting.");
        vTaskDelete(NULL); 
        return;
    }
    
    // Copy config to stack then free the passed pointer.
    n_transmit_task_config current_task_cfg = *task_cfg_ptr; 
    delete task_cfg_ptr; 
    task_cfg_ptr = nullptr; 

    ESP_LOGI(TAG, "wifi_transmit_frame_n_times_task started: %d reps, %dms pause.", current_task_cfg.n_reps, current_task_cfg.pause_ms);
    
    uint8_t packet[sizeof(dummy_packet)]; 
    std::memcpy(packet, dummy_packet, sizeof(dummy_packet));
    
    std::memcpy(packet + 4,  current_task_cfg.mac_dst.data(), 6); 
    std::memcpy(packet + 10, current_task_cfg.mac_src.data(), 6); 
    std::memcpy(packet + 16, current_task_cfg.mac_src.data(), 6); // BSSID typically SA in ad-hoc/monitor or a specific AP

    for (int i = 0; i < current_task_cfg.n_reps; ++i) {
        // Check if the global mode is still ActiveFREE before each transmission
        if (cfg.mode != CsiLoggerConfig::OperatingMode::ActiveFREE) {
             ESP_LOGW(TAG, "Custom TX burst: ESP32 no longer in ActiveFREE mode (current mode: %d). Stopping burst.", static_cast<int>(cfg.mode));
             break; 
        }
        esp_err_t tx_err = esp_wifi_80211_tx(WIFI_IF_STA, packet, sizeof(packet), false); // false: no WiFi layer ACK needed for these packets
        if (tx_err != ESP_OK) {
            ESP_LOGW(TAG, "esp_wifi_80211_tx error during custom burst: %s (%d)", esp_err_to_name(tx_err), tx_err);
            // Depending on error, might break or continue
            if (tx_err == ESP_ERR_WIFI_NOT_STARTED || tx_err == ESP_ERR_WIFI_IF) {
                ESP_LOGE(TAG, "Custom TX burst: WiFi interface error. Stopping burst.");
                break;
            }
        }
        if (current_task_cfg.pause_ms > 0) {
            vTaskDelay(pdMS_TO_TICKS(current_task_cfg.pause_ms));
        } else {
            taskYIELD(); // If no pause, yield to allow other tasks (like command processing)
        }
    }
    ESP_LOGI(TAG, "wifi_transmit_frame_n_times_task finished.");
    vTaskDelete(NULL); // Delete self
}

extern "C" void app_main(void) {
    ESP_LOGI(TAG, "Application Startup. Initializing NVS...");
    nvs_init(); 

    ESP_LOGI(TAG, "Creating default event loop...");
    esp_err_t event_loop_ret = esp_event_loop_create_default();
    if (event_loop_ret != ESP_OK && event_loop_ret != ESP_ERR_INVALID_STATE) { // ESP_ERR_INVALID_STATE means already created
        ESP_LOGE(TAG, "Failed to create default event loop: %s (%d). Critical error, halting.", esp_err_to_name(event_loop_ret), event_loop_ret);
        // Consider a more graceful shutdown or restart if possible, but for now, just return.
        return; 
    } else {
        ESP_LOGI(TAG, "Default event loop initialized or already running.");
    }

    ESP_LOGI(TAG, "Setting up host communications...");
#ifdef USE_CDC
    setup_cdc(); // Assumed to be defined in comms_cdc_component.h
    ESP_LOGI(TAG, "CDC (USB JTAG Serial) Communications enabled.");
#endif
#ifdef USE_UART
    setup_uart(); // Assumed to be defined in comms_uart_component.h
    ESP_LOGI(TAG, "UART Communications enabled at %lu baud.", (unsigned long)_BAUDRATE);
#endif

    // Initialize global `cfg` with CsiLoggerConfig defaults
    // CsiLoggerConfig cfg; // Already global
    ESP_LOGI(TAG, "Applying initial default device configuration...");
    apply_config(cfg, false); // false: not a hot_start

    uint64_t time_sync_rtt_start_us = 0; 

    Command command = Command::NOP; 
    uint8_t commandData[MAX_COMMAND_DATA_SIZE]; // From input_component.h (ensure defined)

    ESP_LOGI(TAG, "Starting main command processing loop.");
    while (true) {
        check_for_incoming_command(command, commandData); // This function populates `command` and `commandData`

        if (command != Command::NOP) { // Log only if it's not a NOP (to reduce noise if check_for_incoming_command sets NOP frequently)
             ESP_LOGD(TAG, "Received command: 0x%02X (%s)", static_cast<unsigned int>(command), command_to_str(command)); // Assumes command_to_str exists
        }

        switch (command) {
            case Command::NOP:
                break; 
            case Command::ChangeWifiChannel: {
                uint8_t newChannel = commandData[0];
                ESP_LOGI(TAG, "Cmd: ChangeWifiChannel to %d", newChannel);
                if (newChannel >= 1 && newChannel <= 14) { 
                    if (cfg.wifi_channel != newChannel) { 
                        CsiLoggerConfig temp_cfg = cfg; 
                        temp_cfg.wifi_channel = newChannel;
                        // Propagate other relevant settings for consistency if channel change implies them.
                        // For HT40, ensure secondary channel is also appropriate for the new primary.
                        if (temp_cfg.wifi_bandwidth == WIFI_BW_HT40 && temp_cfg.wifi_channel_secondary == WIFI_SECOND_CHAN_NONE) {
                            temp_cfg.wifi_channel_secondary = (newChannel <= 7) ? WIFI_SECOND_CHAN_ABOVE : WIFI_SECOND_CHAN_BELOW;
                        }
                        apply_config(temp_cfg, true); 
                    } else {
                        ESP_LOGI(TAG, "Channel already set to %d.", newChannel);
                    }
                } else {
                    ESP_LOGW(TAG, "Invalid channel %d received for ChangeWifiChannel.", newChannel);
                }
                ack_command(command, commandData);
                break;
            }
            case Command::WhitelistAddMacPair: {
                ESP_LOGI(TAG, "Cmd: WhitelistAddMacPair");
                MacAddr newSrcMac; 
                MacAddr newDstMac;
                std::memcpy(newSrcMac.data(), commandData, sizeof(MacAddr));
                std::memcpy(newDstMac.data(), commandData + sizeof(MacAddr), sizeof(MacAddr));
                csi_mac_pair_whitelist.push_back({newSrcMac, newDstMac});
                ESP_LOGI(TAG, "Added MAC pair. Whitelist size: %u", csi_mac_pair_whitelist.size());
                ack_command(command, commandData);
                break;
            }
            case Command::WhitelistClear:
                ESP_LOGI(TAG, "Cmd: WhitelistClear");
                csi_mac_pair_whitelist.clear();
                ack_command(command, commandData);
                break;
            case Command::PauseAcquisition: 
                ESP_LOGI(TAG, "Cmd: PauseAcquisition");
                pause_acquisition = true;
                ack_command(command, commandData);
                break;
            case Command::UnpauseAcquisition:
                ESP_LOGI(TAG, "Cmd: UnpauseAcquisition");
                pause_acquisition = false;
                ack_command(command, commandData);
                break;
            case Command::PauseWifiTransmit: {
                ESP_LOGI(TAG, "Cmd: PauseWifiTransmit");
                if (wifi_tx_task_handle != NULL) {
                    // Only suspend if it's not already suspended to avoid issues and for cleaner logs
                    if (eTaskGetState(wifi_tx_task_handle) != eSuspended) { 
                        vTaskSuspend(wifi_tx_task_handle);
                        ESP_LOGD(TAG, "Suspended wifi_tx_task_handle (continuous spam task).");
                    } else {
                        ESP_LOGD(TAG, "wifi_tx_task_handle was already suspended.");
                    }
                } else {
                    ESP_LOGW(TAG, "PauseWifiTransmit: wifi_tx_task_handle is NULL. Task likely not active/created.");
                }
                ack_command(command, commandData);
                break;
            }
            case Command::UnpauseWifiTransmit: { 
                ESP_LOGI(TAG, "Cmd: ResumeWifiTransmit (via UnpauseWifiTransmit 0x%02X)", static_cast<unsigned int>(command));
                if (wifi_tx_task_handle != NULL) {
                    if (cfg.mode == CsiLoggerConfig::OperatingMode::ActiveFREE) {
                        if (eTaskGetState(wifi_tx_task_handle) == eSuspended) { 
                           vTaskResume(wifi_tx_task_handle);
                           ESP_LOGD(TAG, "Resumed wifi_tx_task_handle (continuous spam task).");
                        } else {
                            ESP_LOGD(TAG, "wifi_tx_task_handle was not in a suspended state (already running or invalid state?).");
                        }
                    } else {
                        ESP_LOGW(TAG, "ResumeWifiTransmit: Not in ActiveFREE mode (current mode: %d). Task not resumed.", static_cast<int>(cfg.mode));
                    }
                } else {
                    ESP_LOGW(TAG, "ResumeWifiTransmit: wifi_tx_task_handle is NULL. Task not created/valid for current mode.");
                }
                ack_command(command, commandData);
                break;
            }
            case Command::ApplyDeviceConfig: {
                ESP_LOGI(TAG, "Cmd: ApplyDeviceConfig processing.");
                CsiLoggerConfig temp_cfg_from_cmd = cfg; // Start with current global config

                // Safely extract data, assuming commandData is large enough
                // This should be ensured by host sending fixed size or by checking length if variable
                temp_cfg_from_cmd.mode = static_cast<CsiLoggerConfig::OperatingMode>(commandData[0]);
                
                uint8_t bw_val = commandData[1];
                uint8_t sec_chan_val = commandData[2];
                uint8_t csi_type_val = commandData[3];
                temp_cfg_from_cmd.experimental_csi_scaling = commandData[4];

                ESP_LOGD(TAG, "ApplyDeviceConfig - Mode: %d, BW: %d, SecChan: %d, CSIType: %d, Scaling: %d",
                    (int)temp_cfg_from_cmd.mode, (int)bw_val, (int)sec_chan_val, (int)csi_type_val, (int)temp_cfg_from_cmd.experimental_csi_scaling);

                if (bw_val == 0x00) { 
                    temp_cfg_from_cmd.wifi_bandwidth = WIFI_BW_HT20;
                    temp_cfg_from_cmd.wifi_channel_secondary = WIFI_SECOND_CHAN_NONE; // Crucial for HT20
                } else if (bw_val == 0x01) { 
                    temp_cfg_from_cmd.wifi_bandwidth = WIFI_BW_HT40;
                    if (sec_chan_val == 0x00) temp_cfg_from_cmd.wifi_channel_secondary = WIFI_SECOND_CHAN_NONE; 
                    else if (sec_chan_val == 0x01) temp_cfg_from_cmd.wifi_channel_secondary = WIFI_SECOND_CHAN_BELOW;
                    else if (sec_chan_val == 0x02) temp_cfg_from_cmd.wifi_channel_secondary = WIFI_SECOND_CHAN_ABOVE;
                    else { ESP_LOGW(TAG, "ApplyDeviceConfig: Invalid secondary channel value for HT40: 0x%02X", sec_chan_val); }
                    
                    // The apply_config function will also warn and potentially correct if HT40 + SEC_NONE is passed
                } else { ESP_LOGW(TAG, "ApplyDeviceConfig: Invalid bandwidth value: 0x%02X. Retaining old: %d", bw_val, (int)cfg.wifi_bandwidth); }

                if (csi_type_val == 0x00) temp_cfg_from_cmd.csi_selection = CsiLoggerConfig::WIFI_CSI_L_LTF;
                else if (csi_type_val == 0x01) temp_cfg_from_cmd.csi_selection = CsiLoggerConfig::WIFI_CSI_HT_LTF;
                else { ESP_LOGW(TAG, "ApplyDeviceConfig: Invalid CSI type value: 0x%02X. Retaining old: %d", csi_type_val, (int)cfg.csi_selection); }
                
                apply_config(temp_cfg_from_cmd, true); 
                ack_command(command, commandData);
                break;
            }
            case Command::WifiTransmitCustomFrame: {
                ESP_LOGI(TAG, "Cmd: WifiTransmitCustomFrame");
                
                if (cfg.mode == CsiLoggerConfig::OperatingMode::ActiveFREE) {
                    n_transmit_task_config* task_cfg_ptr = new (std::nothrow) n_transmit_task_config();
                    if (!task_cfg_ptr) {
                        ESP_LOGE(TAG, "Failed to allocate memory for n_transmit_task_config!");
                    } else {
                        // Assuming commandData contains enough bytes for the struct
                        std::memcpy(task_cfg_ptr->mac_dst.data(), commandData + 0,  6);
                        std::memcpy(task_cfg_ptr->mac_src.data(), commandData + 6,  6);
                        std::memcpy(&task_cfg_ptr->n_reps,       commandData + 12, 4);
                        std::memcpy(&task_cfg_ptr->pause_ms,     commandData + 16, 4);

                        // ESP_LOGD(TAG, "Custom TX: %d reps, %dms pause. Dst: %02x:%02x:%02x Src: %02x:%02x:%02x", 
                        //     task_cfg_ptr->n_reps, task_cfg_ptr->pause_ms,
                        //     task_cfg_ptr->mac_dst[0], task_cfg_ptr->mac_dst[1], task_cfg_ptr->mac_dst[2],
                        //     task_cfg_ptr->mac_src[0], task_cfg_ptr->mac_src[1], task_cfg_ptr->mac_src[2]);

                        if (xTaskCreate(&wifi_transmit_frame_n_times_task, "customTxBurst", 4096, (void*)task_cfg_ptr, tskIDLE_PRIORITY + 3, NULL) != pdPASS) {
                            ESP_LOGE(TAG, "Failed to create wifi_transmit_frame_n_times_task");
                            delete task_cfg_ptr; // Clean up memory if task creation fails
                        }
                        // If task creation is successful, the task itself is responsible for deleting task_cfg_ptr
                    }
                } else {
                    ESP_LOGW(TAG, "WifiTransmitCustomFrame: Not in ActiveFREE (Transmit) mode. Command ignored.");
                }
                ack_command(command, commandData);
                break;
            }
            case Command::SynchronizeTimeInit:
                ESP_LOGD(TAG, "Cmd: SynchronizeTimeInit");
                time_sync_rtt_start_us = get_time();
                ack_command(command, commandData);
                break;
            case Command::SynchronizeTimeApply: {
                ESP_LOGD(TAG, "Cmd: SynchronizeTimeApply");
                if (time_sync_rtt_start_us != 0) { 
                    uint64_t reply_received_time_esp = get_time();
                    uint64_t server_time_from_host;
                    std::memcpy(&server_time_from_host, commandData, sizeof(uint64_t));
                    
                    if (reply_received_time_esp >= time_sync_rtt_start_us) { 
                        uint64_t rtt_us = reply_received_time_esp - time_sync_rtt_start_us;
                        set_time(server_time_from_host + (rtt_us / 2)); 
                        ESP_LOGI(TAG, "Time synchronized. Host time: %llu, RTT approx: %llu us.", server_time_from_host, rtt_us);
                    } else {
                        ESP_LOGW(TAG, "Time sync RTT calculation error (end_time < start_time). Setting to host time without RTT correction.");
                        set_time(server_time_from_host); 
                    }
                    time_sync_rtt_start_us = 0; 
                } else {
                    ESP_LOGW(TAG, "SynchronizeTimeApply: init_time not set (SynchronizeTimeInit not called or already applied).");
                }
                ack_command(command, commandData);
                break;
            }
            default:
                ESP_LOGW(TAG, "Received unknown/unhandled command code: 0x%02X", static_cast<unsigned int>(command));
                ack_command(command, commandData); // ACK to prevent host timeout
                break;
        }
        
        if (command != Command::NOP) { // Only reset if it was a non-NOP command that was processed
             command = Command::NOP; 
        }

        vTaskDelay(pdMS_TO_TICKS(10)); // Yield to other tasks
    }
}

