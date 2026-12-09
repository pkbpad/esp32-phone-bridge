/* Settings kept in the board's flash (NVS), set over the serial console. Nothing secret is compiled in. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_console.h"
#include "esp_log.h"
#include "esp_system.h"
#include "nvs.h"
#include "nvs_flash.h"

#include "bephone.h"

static const char *TAG = "cfg";
#define NS "bephone"

bp_cfg_t g_cfg;

typedef struct {
    const char *name;
    void *ptr;
    size_t size;        /* 0 = int32 */
    bool secret;
    const char *def;
} item_t;

static const item_t ITEMS[] = {
    {"wifi_ssid",  g_cfg.wifi_ssid,  sizeof g_cfg.wifi_ssid,  false, ""},
    {"wifi_pass",  g_cfg.wifi_pass,  sizeof g_cfg.wifi_pass,  true,  ""},
    {"wifi_ssid2", g_cfg.wifi_ssid2, sizeof g_cfg.wifi_ssid2, false, ""},
    {"wifi_pass2", g_cfg.wifi_pass2, sizeof g_cfg.wifi_pass2, true,  ""},
    {"api_key",    g_cfg.api_key,    sizeof g_cfg.api_key,    true,  ""},
    {"owner",      g_cfg.owner,      sizeof g_cfg.owner,      false, "the owner"},
    {"place",      g_cfg.place,      sizeof g_cfg.place,      false, "India"},
    {"allow",      g_cfg.allow,      sizeof g_cfg.allow,      true,  ""},
    {"voice_en",   g_cfg.voice_en,   sizeof g_cfg.voice_en,   false, "voice_590"},
    {"voice_kn",   g_cfg.voice_kn,   sizeof g_cfg.voice_kn,   false, "voice_3139"},
    {"stt_model",  g_cfg.stt_model,  sizeof g_cfg.stt_model,  false, "voxtral-mini-transcribe-3"},
    {"chat_model", g_cfg.chat_model, sizeof g_cfg.chat_model, false, "deepseek-v4-1-flash-1017"},
    {"chat_fb",    g_cfg.chat_fb,    sizeof g_cfg.chat_fb,    false, "mistral-small-latest"},
    {"tts_model",  g_cfg.tts_model,  sizeof g_cfg.tts_model,  false, "voxtral-mini-tts-3-0"},
    {"rings",      &g_cfg.rings,      0, false, "2"},
    {"autoanswer", &g_cfg.autoanswer, 0, false, "0"},
    {"tg_token",   g_cfg.tg_token,   sizeof g_cfg.tg_token,   true,  ""},
    {"tg_chat",    g_cfg.tg_chat,    sizeof g_cfg.tg_chat,    true,  ""},
    {"tg_number",  &g_cfg.tg_number,  0, false, "0"},
};
#define N_ITEMS (sizeof ITEMS / sizeof ITEMS[0])

void cfg_load(void)
{
    nvs_handle_t h;
    bool have = nvs_open(NS, NVS_READONLY, &h) == ESP_OK;
    for (size_t i = 0; i < N_ITEMS; i++) {
        const item_t *it = &ITEMS[i];
        if (it->size == 0) {
            int32_t v = atoi(it->def);
            if (have) {
                nvs_get_i32(h, it->name, &v);
            }
            *(int32_t *)it->ptr = v;
        } else {
            size_t len = it->size;
            if (!have || nvs_get_str(h, it->name, it->ptr, &len) != ESP_OK) {
                strlcpy(it->ptr, it->def, it->size);
            }
        }
    }
    if (have) {
        nvs_close(h);
    }
}

static int cmd_show(int argc, char **argv)
{
    for (size_t i = 0; i < N_ITEMS; i++) {
        const item_t *it = &ITEMS[i];
        if (it->size == 0) {
            printf("  %-11s %d\n", it->name, (int)*(int32_t *)it->ptr);
        } else if (it->secret) {
            size_t n = strlen(it->ptr);
            printf("  %-11s %s\n", it->name, n ? "<set, hidden>" : "<empty>");
        } else {
            printf("  %-11s %s\n", it->name, (char *)it->ptr);
        }
    }
    return 0;
}

static int cmd_set(int argc, char **argv)
{
    if (argc < 2) {
        printf("usage: set <name> <value>   (see 'show' for the names)\n");
        return 1;
    }
    const item_t *it = NULL;
    for (size_t i = 0; i < N_ITEMS; i++) {
        if (strcmp(ITEMS[i].name, argv[1]) == 0) {
            it = &ITEMS[i];
        }
    }
    if (!it) {
        printf("ERR unknown setting\n");
        return 1;
    }
    char value[200] = "";
    for (int i = 2; i < argc; i++) {          /* the console splits on spaces; join them again */
        if (i > 2) {
            strlcat(value, " ", sizeof value);
        }
        strlcat(value, argv[i], sizeof value);
    }
    nvs_handle_t h;
    if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) {
        printf("ERR cannot open storage\n");
        return 1;
    }
    esp_err_t err;
    if (it->size == 0) {
        *(int32_t *)it->ptr = atoi(value);
        err = nvs_set_i32(h, it->name, *(int32_t *)it->ptr);
    } else {
        if (strlen(value) >= it->size) {
            nvs_close(h);
            printf("ERR value too long\n");
            return 1;
        }
        strlcpy(it->ptr, value, it->size);
        err = nvs_set_str(h, it->name, value);
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    printf(err == ESP_OK ? "OK %s\n" : "ERR saving %s\n", it->name);
    return err == ESP_OK ? 0 : 1;
}

static int cmd_restart(int argc, char **argv)
{
    ESP_LOGI(TAG, "restarting");
    esp_restart();
    return 0;
}

void cfg_register_commands(void)
{
    const esp_console_cmd_t cmds[] = {
        {.command = "show", .help = "show the settings (secrets hidden)", .func = cmd_show},
        {.command = "set", .help = "set <name> <value>: change a setting and save it", .func = cmd_set},
        {.command = "restart", .help = "restart the board", .func = cmd_restart},
    };
    for (size_t i = 0; i < sizeof cmds / sizeof cmds[0]; i++) {
        esp_console_cmd_register(&cmds[i]);
    }
}
