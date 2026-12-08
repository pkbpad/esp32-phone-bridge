/* Bluetooth hands-free events: turns what the phone reports into the assistant's call state.
 * Based on ESP-IDF's hfp_hf example. Phone numbers are never printed. */
#include <string.h>

#include "esp_hf_client_api.h"
#include "esp_hf_client_legacy_api.h"
#include "esp_log.h"

#include "bephone.h"
#include "bt_app_hf.h"

extern esp_bd_addr_t peer_addr;

void bt_app_hf_client_cb(esp_hf_client_cb_event_t event, esp_hf_client_cb_param_t *param)
{
    switch (event) {
    case ESP_HF_CLIENT_CONNECTION_STATE_EVT: {
        int st = param->conn_stat.state;
        memcpy(peer_addr, param->conn_stat.remote_bda, ESP_BD_ADDR_LEN);
        if (st == ESP_HF_CLIENT_CONNECTION_STATE_SLC_CONNECTED) {
            ESP_LOGI(BT_HF_TAG, "phone linked");
            bp_on_link(true, peer_addr);
        } else if (st == ESP_HF_CLIENT_CONNECTION_STATE_DISCONNECTED) {
            ESP_LOGI(BT_HF_TAG, "phone not linked");
            bp_on_link(false, peer_addr);
        }
        break;
    }
    case ESP_HF_CLIENT_AUDIO_STATE_EVT: {
        int st = param->audio_stat.state;
        if (st == ESP_HF_CLIENT_AUDIO_STATE_CONNECTED || st == ESP_HF_CLIENT_AUDIO_STATE_CONNECTED_MSBC) {
            bp_on_audio(st == ESP_HF_CLIENT_AUDIO_STATE_CONNECTED_MSBC ? 16000 : 8000);
            esp_hf_client_register_data_callback(bp_audio_in, bp_audio_out);
        } else if (st == ESP_HF_CLIENT_AUDIO_STATE_DISCONNECTED) {
            bp_on_audio(0);
        }
        break;
    }
    case ESP_HF_CLIENT_CIND_CALL_EVT:
        bp_on_call(param->call.status != 0);
        break;
    case ESP_HF_CLIENT_CIND_CALL_SETUP_EVT: {
        int st = param->call_setup.status;     /* 0 none, 1 incoming, 2 and 3 outgoing */
        if (st == 1) {
            ESP_LOGI(BT_HF_TAG, "incoming call");
        }
        bp_on_setup(st == 0 ? 0 : (st == 1 ? 1 : 2));
        break;
    }
    case ESP_HF_CLIENT_RING_IND_EVT:
        bp_on_ring();
        break;
    case ESP_HF_CLIENT_CLIP_EVT:
        bp_on_clip(param->clip.number);
        break;
    case ESP_HF_CLIENT_AT_RESPONSE_EVT:
        if (param->at_response.code != 0) {
            ESP_LOGW(BT_HF_TAG, "the phone refused a command (code %d, cme %d)", param->at_response.code,
                     param->at_response.cme);
        }
        break;
    default:                               /* signal, battery, roaming, operator, volume...: not needed */
        break;
    }
}
