/* bephone: an AI that answers the phone's calls, running on an ESP32 as the Bluetooth hands-free device. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* ---------------------------------------------------------------- settings (cfg.c) */
typedef struct {
    char wifi_ssid[33];
    char wifi_pass[65];
    char wifi_ssid2[33];     /* a second network, used when the first cannot be reached (may be empty) */
    char wifi_pass2[65];
    char api_key[80];
    char owner[32];
    char place[48];
    char allow[160];         /* comma separated numbers (last 10 digits) that get the full assistant */
    char voice_en[24];
    char voice_kn[24];
    char stt_model[40];
    char chat_model[40];
    char chat_fb[40];
    char tts_model[32];
    int32_t rings;           /* rings before the board answers */
    int32_t autoanswer;      /* 1 = answer calls by itself after every boot */
    char tg_token[64];       /* Telegram bot token; empty = call reports are not posted */
    char tg_chat[24];        /* Telegram chat the reports go to */
    int32_t tg_number;       /* 1 = the report shows the caller's whole number, 0 = its last 4 digits */
} bp_cfg_t;

extern bp_cfg_t g_cfg;
void cfg_load(void);
void cfg_register_commands(void);

/* ---------------------------------------------------------------- Wi-Fi and HTTPS (net.c) */
void net_start(void);
bool net_wifi_up(void);
const char *net_wifi_name(void);         /* the network in use, or being tried */

void http_use(const char *host);         /* another server (a string constant), or NULL for Mistral again */
bool http_connect(void);                 /* opens (or keeps) the connection to api.mistral.ai */
void http_close(void);
void http_idle_check(void);              /* drops the connection if the server closed it meanwhile */
bool http_start(const char *method, const char *path, const char *ctype, long content_len /* -1 = chunked */);
bool http_write(const void *data, size_t len);
bool http_chunk(const void *data, size_t len);
bool http_end_chunks(void);
int  http_read_status(void);             /* HTTP status, or -1 */
int  http_body_read(uint8_t *buf, int max);   /* >0 bytes, 0 end of body, <0 error */
int  http_read_all(char *buf, int max);       /* whole body as text (cut at max-1), or -1 */
void http_finish(void);
int  http_post_json(const char *path, const char *body, size_t len);   /* status, or -1 */

/* ---------------------------------------------------------------- the assistant (assistant.c) */
void assistant_start(void);
void assistant_register_commands(void);

/* called from the Bluetooth hands-free callbacks */
void bp_on_link(bool up, const uint8_t *bda);
void bp_on_audio(int rate);              /* 0 = no call audio, else 8000 or 16000 */
void bp_on_call(bool active);
void bp_on_setup(int setup);             /* 0 none, 1 incoming, 2 outgoing */
void bp_on_ring(void);
void bp_on_clip(const char *number);
void bp_audio_in(const uint8_t *buf, uint32_t len);
uint32_t bp_audio_out(uint8_t *buf, uint32_t len);
