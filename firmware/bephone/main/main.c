/* bephone firmware: an ESP32 that pairs with the phone as a hands-free device, answers its calls and
 * lets an AI talk to the caller (speech to text, reply and voice from Mistral over Wi-Fi).
 * The Bluetooth start-up is taken from ESP-IDF's hfp_hf example. */
#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_bt.h"
#include "esp_bt_device.h"
#include "esp_bt_main.h"
#include "esp_console.h"
#include "esp_gap_bt_api.h"
#include "esp_hf_client_api.h"
#include "esp_log.h"
#include "esp_system.h"
#include "nvs_flash.h"

#include "bephone.h"
#include "bt_app_core.h"
#include "bt_app_hf.h"

esp_bd_addr_t peer_addr = {0};

static void gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    switch (event) {
    case ESP_BT_GAP_AUTH_CMPL_EVT:
        if (param->auth_cmpl.stat == ESP_BT_STATUS_SUCCESS) {
            ESP_LOGI(BT_HF_TAG, "paired with: %s", param->auth_cmpl.device_name);
            /* one phone is enough: stop being visible to others */
            esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
        } else {
            ESP_LOGE(BT_HF_TAG, "pairing failed, status %d", param->auth_cmpl.stat);
        }
        break;
    case ESP_BT_GAP_PIN_REQ_EVT: {
        esp_bt_pin_code_t pin = {'1', '2', '3', '4'};
        esp_bt_gap_pin_reply(param->pin_req.bda, true, 4, pin);
        break;
    }
    case ESP_BT_GAP_CFM_REQ_EVT:
        ESP_LOGI(BT_HF_TAG, "pairing request, code %06" PRIu32 ": accepted", param->cfm_req.num_val);
        esp_bt_gap_ssp_confirm_reply(param->cfm_req.bda, true);
        break;
    default:
        break;
    }
}

static void stack_up(uint16_t event, void *p_param)
{
    esp_bt_gap_set_device_name("bephone");

    /* present as a hands-free audio device, so the phone offers it call audio */
    esp_bt_cod_t cod = {0};
    cod.major = ESP_BT_COD_MAJOR_DEV_AV;
    cod.minor = 0x02;
    cod.service = ESP_BT_COD_SRVC_AUDIO | ESP_BT_COD_SRVC_TELEPHONY;
    esp_bt_gap_set_cod(cod, ESP_BT_INIT_COD);

    esp_bt_gap_register_callback(gap_cb);
    esp_hf_client_register_callback(bt_app_hf_client_cb);
    esp_hf_client_init();

    esp_bt_sp_param_t param_type = ESP_BT_SP_IOCAP_MODE;
    esp_bt_io_cap_t iocap = ESP_BT_IO_CAP_IO;
    esp_bt_gap_set_security_param(param_type, &iocap, sizeof(uint8_t));

    /* visible for pairing only while no phone is paired yet ('pair' makes it visible again) */
    bool paired = esp_bt_gap_get_bond_device_num() > 0;
    esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, paired ? ESP_BT_NON_DISCOVERABLE : ESP_BT_GENERAL_DISCOVERABLE);
    ESP_LOGI(BT_HF_TAG, "%s", paired ? "a phone is already paired; waiting for it" : "visible as 'bephone', waiting to be paired");
}

void app_main(void)
{
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);
    cfg_load();
    /* the serial log shows what happens to calls, and problems; the libraries' own chatter stays off */
    esp_log_level_set("bephone", ESP_LOG_INFO);
    esp_log_level_set("net", ESP_LOG_INFO);
    esp_log_level_set("cfg", ESP_LOG_INFO);
    esp_log_level_set(BT_HF_TAG, ESP_LOG_INFO);

    ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_BLE));
    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bt_controller_init(&bt_cfg));
    ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_CLASSIC_BT));
    esp_bluedroid_config_t bd_cfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bluedroid_init_with_cfg(&bd_cfg));
    ESP_ERROR_CHECK(esp_bluedroid_enable());

    bt_app_task_start_up();
    bt_app_work_dispatch(stack_up, 0, NULL, 0, NULL);

    net_start();
    assistant_start();

    esp_console_repl_t *repl = NULL;
    esp_console_repl_config_t repl_config = ESP_CONSOLE_REPL_CONFIG_DEFAULT();
    esp_console_dev_uart_config_t uart_config = ESP_CONSOLE_DEV_UART_CONFIG_DEFAULT();
    repl_config.prompt = "bephone>";
    ESP_ERROR_CHECK(esp_console_new_repl_uart(&uart_config, &repl_config, &repl));
    cfg_register_commands();
    assistant_register_commands();
    ESP_ERROR_CHECK(esp_console_start_repl(repl));
}
