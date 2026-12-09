/* The call assistant: answers the call, listens, asks Mistral, and speaks the reply into the call.
 *
 * Ported from bephone/ai.py (and an earlier phone-based assistant), reshaped for a board with ~100 KB of
 * free memory: nothing is ever held whole. The caller's speech is uploaded while it is still being
 * spoken, and the reply's voice is played while it is still being downloaded.
 *
 * Audio inside the board is 8-bit mu-law: the caller's voice at 8 kHz, the assistant's at the call's
 * own rate (16 kHz wideband, or 8 kHz). The assistant's voice arrives from Mistral as MP3. */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "cJSON.h"
#include "esp_attr.h"
#include "esp_bt_device.h"
#include "esp_console.h"
#include "esp_gap_bt_api.h"
#include "esp_hf_client_api.h"
#include "esp_hf_client_legacy_api.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "mp3dec.h"

#include "bephone.h"

static const char *TAG = "bephone";
extern esp_bd_addr_t peer_addr;

#define NOT_SUPPORTED "Sorry, I can only understand English and Kannada. " \
                      "ಕ್ಷಮಿಸಿ, ನನಗೆ ಇಂಗ್ಲಿಷ್ ಮತ್ತು ಕನ್ನಡ ಮಾತ್ರ ಅರ್ಥವಾಗುತ್ತದೆ."
#define ALSO_KANNADA  "ನೀವು ಕನ್ನಡದಲ್ಲೂ ಮಾತನಾಡಬಹುದು."
#define GOODBYE       "Thank you for calling. Goodbye!"
#define SAY_AGAIN     "ಕ್ಷಮಿಸಿ, ಸರಿಯಾಗಿ ಕೇಳಿಸಲಿಲ್ಲ. ದಯವಿಟ್ಟು ಇನ್ನೊಮ್ಮೆ ಹೇಳಿ. Sorry, could you say that once more?"

static int64_t ms(void)
{
    return esp_timer_get_time() / 1000;
}

/* ================================================================== call state (set by Bluetooth) */
static TaskHandle_t s_task;
static volatile bool s_link, s_call, s_answered, s_armed, s_req_selftest;
static volatile int s_rate, s_setup, s_rings, s_req_tg;
static char s_clip[24];

static void poke(void)
{
    if (s_task) {
        xTaskNotifyGive(s_task);
    }
}

void bp_on_link(bool up, const uint8_t *bda)
{
    s_link = up;
    if (!up) {
        s_rate = 0;
        s_call = false;
        s_setup = 0;
    }
    poke();
}

void bp_on_audio(int rate)
{
    s_rate = rate;
    poke();
}

void bp_on_call(bool active)
{
    s_call = active;
    if (!active) {
        s_rings = 0;
        s_clip[0] = 0;
    }
    poke();
}

void bp_on_setup(int setup)
{
    s_setup = setup;
    if (setup == 0 && !s_call) {
        s_rings = 0;
        s_clip[0] = 0;
    }
    poke();
}

void bp_on_ring(void)
{
    s_rings++;
    poke();
}

void bp_on_clip(const char *number)
{
    strlcpy(s_clip, number ? number : "", sizeof s_clip);
}

static bool call_alive(void)
{
    return s_call && s_rate != 0;
}

/* ================================================================== mu-law */
static int16_t s_ulaw[256];

static uint8_t lin2ulaw(int pcm)
{
    int sign = 0;
    if (pcm < 0) {
        pcm = -pcm;
        sign = 0x80;
    }
    if (pcm > 32635) {
        pcm = 32635;
    }
    pcm += 0x84;
    int exp = 7;
    for (int mask = 0x4000; (pcm & mask) == 0 && exp > 0; exp--, mask >>= 1) {
    }
    return (uint8_t)~(sign | (exp << 4) | ((pcm >> (exp + 3)) & 0x0F));
}

static void ulaw_init(void)
{
    for (int i = 0; i < 256; i++) {
        int u = ~i & 0xFF;
        int t = (((u & 0x0F) << 3) + 0x84) << ((u & 0x70) >> 4);
        s_ulaw[i] = (int16_t)((u & 0x80) ? (0x84 - t) : (t - 0x84));
    }
}

/* ================================================================== audio rings (one writer, one reader) */
typedef struct {
    uint8_t *buf;
    size_t size;
    volatile size_t head, tail;        /* head: next write, tail: next read */
} ring_t;

#define RX_RING 8192                   /* caller's voice, about 1 s at 8 kHz */
#define TX_RING 10240                  /* assistant's voice, about 0.6 s at 16 kHz */
static ring_t s_rx, s_tx;              /* memory comes from the heap at start-up: the fixed data area is too small */
static volatile bool s_tx_gate, s_tx_eof, s_tx_flush;
static volatile uint32_t s_rx_drop, s_tx_under;
static size_t s_gate_thresh = 4800;

static size_t ring_used(const ring_t *r)
{
    size_t hd = r->head, tl = r->tail;
    return hd >= tl ? hd - tl : r->size - tl + hd;
}

static size_t ring_put(ring_t *r, const uint8_t *d, size_t n)
{
    size_t room = r->size - 1 - ring_used(r);
    if (n > room) {
        n = room;
    }
    size_t hd = r->head, first = r->size - hd;
    if (first > n) {
        first = n;
    }
    memcpy(r->buf + hd, d, first);
    memcpy(r->buf, d + first, n - first);
    r->head = (hd + n) % r->size;
    return n;
}

static size_t ring_get(ring_t *r, uint8_t *d, size_t n)
{
    size_t have = ring_used(r);
    if (n > have) {
        n = have;
    }
    size_t tl = r->tail, first = r->size - tl;
    if (first > n) {
        first = n;
    }
    memcpy(d, r->buf + tl, first);
    memcpy(d + first, r->buf, n - first);
    r->tail = (tl + n) % r->size;
    return n;
}

/* Bluetooth task: the caller's audio arrives as 16-bit samples, about every 7.5 ms.
 * It is always kept at 8 kHz (IN_RATE): half the upload of a wideband call, and the recogniser hears it just as well. */
#define IN_RATE 8000
void bp_audio_in(const uint8_t *buf, uint32_t len)
{
    static int last;                   /* the sample before this packet, for the smoothing */
    uint8_t tmp[128];
    uint32_t n = len / 2, i = 0, k = 0;
    bool halve = s_rate == 16000;
    while (i + (halve ? 1 : 0) < n) {
        int a = (int16_t)(buf[2 * i] | (buf[2 * i + 1] << 8)), v = a;
        if (halve) {
            int b = (int16_t)(buf[2 * i + 2] | (buf[2 * i + 3] << 8));
            v = (last + 2 * a + b) / 4;
            last = b;
            i += 2;
        } else {
            i++;
        }
        tmp[k++] = lin2ulaw(v);
        if (k == sizeof tmp) {
            if (ring_put(&s_rx, tmp, k) < k) {
                s_rx_drop++;
            }
            k = 0;
        }
    }
    if (k && ring_put(&s_rx, tmp, k) < k) {
        s_rx_drop++;
    }
    esp_hf_client_outgoing_data_ready();
}

/* Bluetooth task: asks for the next piece of audio to send to the caller. Silence when there is none. */
uint32_t bp_audio_out(uint8_t *buf, uint32_t len)
{
    uint32_t n = len / 2, got = 0;
    if (s_tx_flush) {
        s_tx.tail = s_tx.head;
        s_tx_flush = false;
    }
    if (s_tx_gate) {
        uint8_t tmp[128];
        while (got < n) {
            uint32_t k = n - got > sizeof tmp ? sizeof tmp : n - got;
            uint32_t r = ring_get(&s_tx, tmp, k);
            for (uint32_t j = 0; j < r; j++) {
                int16_t v = s_ulaw[tmp[j]];
                buf[2 * (got + j)] = (uint8_t)(v & 0xFF);
                buf[2 * (got + j) + 1] = (uint8_t)((v >> 8) & 0xFF);
            }
            got += r;
            if (r < k) {
                break;
            }
        }
        if (got < n && !s_tx_eof) {       /* ran dry mid-sentence: collect a little before going on */
            s_tx_under++;
            s_tx_gate = false;
        }
    }
    memset(buf + 2 * got, 0, len - 2 * got);
    return len;
}

/* ================================================================== where synthesised speech goes */
typedef enum { SINK_NULL, SINK_CALL, SINK_CAPTURE } sink_t;
static sink_t s_sink = SINK_NULL;
static int s_out_rate = 16000;
static uint8_t *s_cap;
static size_t s_cap_len, s_cap_max;
static uint32_t s_sink_total;

static bool sink_write(const uint8_t *d, size_t n)
{
    s_sink_total += n;
    if (s_sink == SINK_CAPTURE) {
        size_t k = s_cap_max - s_cap_len;
        if (k > n) {
            k = n;
        }
        memcpy(s_cap + s_cap_len, d, k);
        s_cap_len += k;
        return true;
    }
    if (s_sink != SINK_CALL) {
        return true;
    }
    while (n) {
        size_t w = ring_put(&s_tx, d, n);
        d += w;
        n -= w;
        if (ring_used(&s_tx) >= s_gate_thresh) {
            s_tx_gate = true;
        }
        if (n) {                           /* ring full: wait for the call to play some of it */
            if (!call_alive()) {
                return false;
            }
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    return true;
}

/* ================================================================== small string builder */
typedef struct {
    char *p;
    size_t len, cap;
    bool fail;
} sb_t;

static void sb_init(sb_t *s, size_t cap)
{
    s->p = malloc(cap);
    s->cap = s->p ? cap : 0;
    s->len = 0;
    s->fail = !s->p;
    if (s->p) {
        s->p[0] = 0;
    }
}

static void sb_addn(sb_t *s, const char *d, size_t n)
{
    if (s->fail) {
        return;
    }
    if (s->len + n + 1 > s->cap) {
        size_t nc = (s->len + n + 1) * 3 / 2 + 64;
        char *np = realloc(s->p, nc);
        if (!np) {
            s->fail = true;
            return;
        }
        s->p = np;
        s->cap = nc;
    }
    memcpy(s->p + s->len, d, n);
    s->len += n;
    s->p[s->len] = 0;
}

static void sb_add(sb_t *s, const char *d)
{
    sb_addn(s, d, strlen(d));
}

/* Adds `d` as a JSON string, quotes included. */
static void sb_json(sb_t *s, const char *d)
{
    sb_addn(s, "\"", 1);
    const char *run = d;
    for (const char *p = d;; p++) {
        unsigned char c = (unsigned char)*p;
        if (c >= 0x20 && c != '"' && c != '\\') {
            continue;
        }
        sb_addn(s, run, p - run);
        run = p + 1;
        if (c == 0) {
            break;
        } else if (c == '"') {
            sb_add(s, "\\\"");
        } else if (c == '\\') {
            sb_add(s, "\\\\");
        } else if (c == '\n') {
            sb_add(s, "\\n");
        } else {
            sb_add(s, " ");
        }
    }
    sb_addn(s, "\"", 1);
}

/* ================================================================== text helpers */
static bool is_kannada(const unsigned char *p)
{
    return p[0] == 0xE0 && (p[1] == 0xB2 || p[1] == 0xB3) && p[2];
}

/* true if a piece of text is (mostly) Kannada script */
static bool text_is_kn(const char *s, size_t n)
{
    int kn = 0, latin = 0;
    for (size_t i = 0; i < n; i++) {
        if (i + 2 < n && is_kannada((const unsigned char *)s + i)) {
            kn++;
            i += 2;
        } else if (isalpha((unsigned char)s[i])) {
            latin++;
        }
    }
    return kn > 0 && kn * 2 >= latin;
}

/* 1 if the text is mostly Kannada script, 2 if mostly Devanagari (Hindi, Marathi...), 0 otherwise */
static int script_of(const char *s)
{
    int kn = 0, dv = 0, latin = 0;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (p[0] == 0xE0 && p[1] && p[2]) {
            if (p[1] == 0xB2 || p[1] == 0xB3) {
                kn++;
            } else if (p[1] == 0xA4 || p[1] == 0xA5) {
                dv++;
            }
            p += 2;
        } else if (isalpha(*p)) {
            latin++;
        }
    }
    if (kn > 0 && kn >= dv && kn * 2 >= latin) {
        return 1;
    }
    return dv > 0 && dv * 2 >= latin ? 2 : 0;
}

static void trim(char *s)
{
    size_t n = strlen(s), a = 0;
    while (n && isspace((unsigned char)s[n - 1])) {
        s[--n] = 0;
    }
    while (s[a] && isspace((unsigned char)s[a])) {
        a++;
    }
    memmove(s, s + a, n - a + 1);
}

/* Removes "<think>…</think>" and every "[[tag]]" in place. */
static void strip_marks(char *s)
{
    char *a, *b;
    while ((a = strstr(s, "<think>")) && (b = strstr(a, "</think>"))) {
        memmove(a, b + 8, strlen(b + 8) + 1);
    }
    while ((a = strstr(s, "[[")) && (b = strstr(a, "]]"))) {
        memmove(a, b + 2, strlen(b + 2) + 1);
    }
    trim(s);
}

/* ================================================================== conversation memory for one call */
#define MAX_HIST 12
typedef struct {
    bool user;
    char *text;
} msg_t;
static msg_t s_hist[MAX_HIST];
static int s_nhist;

static void hist_clear(void)
{
    for (int i = 0; i < s_nhist; i++) {
        free(s_hist[i].text);
    }
    s_nhist = 0;
}

static void hist_add(bool user, const char *text)
{
    if (s_nhist == MAX_HIST) {             /* drop the oldest question and its answer */
        free(s_hist[0].text);
        free(s_hist[1].text);
        memmove(&s_hist[0], &s_hist[2], sizeof(msg_t) * (MAX_HIST - 2));
        s_nhist -= 2;
    }
    char *copy = strdup(text);
    if (copy) {
        s_hist[s_nhist].user = user;
        s_hist[s_nhist].text = copy;
        s_nhist++;
    }
}

/* ================================================================== the reply (chat) */
static void sys_prompt(sb_t *b, bool screening)
{
    static const char common[] =
        "You are speaking on a phone call that the caller made and you picked up, so never say that you "
        "are calling. Answer in one to three short spoken sentences. "
        "No markdown, lists, emojis, URLs or special symbols; say numbers the way people speak them. "
        "You understand and speak English and Kannada only. Reply in the language of the caller's last "
        "message: if it is in Kannada, reply only in Kannada written in Kannada script, with numbers and "
        "times as Kannada words; if it is in English, reply in English. "
        "If the caller uses any other language, reply exactly: \"" NOT_SUPPORTED "\" "
        "The caller's words come from speech recognition and may be garbled: work out the most likely "
        "meaning; only ask them to repeat if you truly cannot guess. Judge the language by the words, "
        "not by the letters: the recogniser sometimes writes English words in Kannada or Devanagari "
        "letters, and Kannada words in Devanagari letters. Read such text by its sound. English words in "
        "any letters are English, so reply in English; Kannada words in any letters are Kannada. "
        "When the caller tells you their name, add [[name: their name]] at the very end. "
        "When the caller says goodbye or wants to end the call, say a short goodbye and add [[done]] at "
        "the very end. ";
    const char *o = g_cfg.owner;
    if (screening) {
        sb_add(b, "You are ");
        sb_add(b, o);
        sb_add(b, "'s AI assistant answering a call from a number you do not know. ");
        sb_add(b, o);
        sb_add(b, " cannot take the call. Your only job is to find out politely who is calling and what "
                  "the call is about, one short question at a time. Do not answer general questions and "
                  "never share anything about ");
        sb_add(b, o);
        sb_add(b, ". Never ask again for something the caller has already told you: a name given as "
                  "\"this is ...\" or \"naanu ...\" counts, even inside a long or garbled sentence"
                  ". As soon as you know their name and the reason, or they decline to say, thank them, "
                  "say you will pass the message to ");
        sb_add(b, o);
        sb_add(b, ", say goodbye, and add [[done]] at the very end. ");
        sb_add(b, common);
    } else {
        sb_add(b, "You are a friendly AI voice assistant answering ");
        sb_add(b, o);
        sb_add(b, "'s phone in ");
        sb_add(b, g_cfg.place);
        sb_add(b, ". ");
        sb_add(b, common);
        sb_add(b, "You cannot look anything up during the call. ");
    }
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    if (tm.tm_year + 1900 >= 2025) {       /* only once the clock has been set from the network */
        char when[80];
        strftime(when, sizeof when, "Current local time: %A %d %B %Y, %I:%M %p (IST).", &tm);
        sb_add(b, when);
    }
}

/* One chat request. Returns the reply (caller frees it) or NULL. */
static char *chat_req(const char *sys, const char *final_user, int max_tokens)
{
    const char *models[2] = {g_cfg.chat_model, g_cfg.chat_fb};
    for (int m = 0; m < 2; m++) {
        if (!models[m][0]) {
            continue;
        }
        size_t need = 400 + strlen(sys) + (final_user ? strlen(final_user) : 0);
        for (int i = 0; i < s_nhist; i++) {
            need += strlen(s_hist[i].text) + 48;
        }
        sb_t b;
        sb_init(&b, need + need / 16);         /* one block of the right size: growing it would need twice the room */
        char num[80];
        sb_add(&b, "{\"model\":");
        sb_json(&b, models[m]);
        snprintf(num, sizeof num, ",\"max_tokens\":%d,\"temperature\":0.5,\"messages\":[", max_tokens);
        sb_add(&b, num);
        sb_add(&b, "{\"role\":\"system\",\"content\":");
        sb_json(&b, sys);
        sb_add(&b, "}");
        for (int i = 0; i < s_nhist; i++) {
            sb_add(&b, s_hist[i].user ? ",{\"role\":\"user\",\"content\":" : ",{\"role\":\"assistant\",\"content\":");
            sb_json(&b, s_hist[i].text);
            sb_add(&b, "}");
        }
        if (final_user) {
            sb_add(&b, ",{\"role\":\"user\",\"content\":");
            sb_json(&b, final_user);
            sb_add(&b, "}");
        }
        sb_add(&b, "]}");
        if (b.fail) {
            free(b.p);
            ESP_LOGE(TAG, "out of memory building the chat request");
            return NULL;
        }
        int st = http_post_json("/v1/chat/completions", b.p, b.len);
        free(b.p);
        if (st < 0) {
            ESP_LOGW(TAG, "chat %s: no answer", models[m]);
            continue;
        }
        char *body = malloc(4096), *out = NULL;
        if (!body) {
            http_close();
            return NULL;
        }
        int n = http_read_all(body, 4096);
        http_finish();
        if (st == 200 && n > 0) {
            cJSON *j = cJSON_Parse(body);
            cJSON *c = cJSON_GetObjectItem(cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(j, "choices"), 0), "message"), "content");
            if (cJSON_IsString(c)) {
                out = strdup(c->valuestring);
            } else if (cJSON_IsArray(c)) {             /* some models answer in parts */
                sb_t t;
                sb_init(&t, 256);
                cJSON *part;
                cJSON_ArrayForEach(part, c) {
                    cJSON *tx = cJSON_GetObjectItem(part, "text");
                    if (cJSON_IsString(tx)) {
                        sb_add(&t, tx->valuestring);
                    }
                }
                out = t.fail ? NULL : t.p;
            }
            cJSON_Delete(j);
        } else {
            ESP_LOGW(TAG, "chat %s failed: %d %.200s", models[m], st, n > 0 ? body : "");
        }
        free(body);
        if (out) {
            trim(out);
            if (out[0]) {
                return out;
            }
            free(out);
        }
    }
    return NULL;
}

static char *chat(bool screening)
{
    sb_t sys;
    sb_init(&sys, 3072);
    sys_prompt(&sys, screening);
    if (sys.fail) {
        free(sys.p);
        return NULL;
    }
    char *r = chat_req(sys.p, NULL, 300);
    free(sys.p);
    return r;
}

/* ================================================================== the voice (streamed speech) */
/* Mistral sends the voice as MP3 inside a stream of text events. MP3 is asked for because it is about
 * eight times smaller than plain samples: while a call is on, Wi-Fi shares the radio with Bluetooth
 * and only gets through slowly. The decoder (mono only, about 24 KB with its buffers) is held just
 * while a sentence is spoken, so that a fresh TLS handshake, which needs over 20 KB, always has room. */
#define MP3_IN 1536                    /* longer than the longest MP3 frame (1441 bytes) */
static struct {
    HMP3Decoder dec;
    uint8_t *in;                 /* MP3 bytes not decoded yet */
    short *pcm;                  /* one decoded frame */
    int pcm_cap;
} V;

static bool s_voice_cut;               /* the last sentence lost its end to a network error */

static void voice_close(void)
{
    if (V.dec) {
        MP3FreeDecoder(V.dec);
    }
    free(V.in);
    free(V.pcm);
    memset(&V, 0, sizeof V);
}

static bool voice_open(void)
{
    if (V.dec) {
        return true;
    }
    V.dec = MP3InitDecoder();
    V.in = malloc(MP3_IN);
    V.pcm_cap = 1152;                      /* the longest mono frame */
    V.pcm = malloc(V.pcm_cap * sizeof(short));
    if (!V.dec || !V.in || !V.pcm) {
        ESP_LOGE(TAG, "no memory for the voice decoder");
        voice_close();
        return false;
    }
    return true;
}

typedef struct {
    int key, st;                 /* matching "audio_data" : " in the event stream */
    uint32_t acc;
    int nacc;                    /* base64 */
    int n;                       /* MP3 bytes waiting in V.in */
    bool stereo;                 /* a stereo frame was seen (and skipped) */
    int in_rate, t, prev, x1, x2, x3, x4;      /* from the decoder's sample rate to the call's */
    bool primed;
    uint8_t ub[160];
    int un;
} tts_t;
static tts_t T;

static bool tts_emit(int v)
{
    T.ub[T.un++] = lin2ulaw(v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
    if (T.un == (int)sizeof T.ub) {
        T.un = 0;
        return sink_write(T.ub, sizeof T.ub);
    }
    return true;
}

/* One decoded sample in; samples at the call's rate come out (smoothed first when the rate goes down). */
static bool tts_sample(int s)
{
    if (!T.primed) {
        T.primed = true;
        T.x1 = T.x2 = T.x3 = T.x4 = T.prev = s;
        T.t = 0;
    }
    int y = s;
    if (T.in_rate > s_out_rate) {
        y = s_out_rate >= 16000 ? (T.x2 + 6 * T.x1 + s) / 8 : (T.x4 + 4 * T.x3 + 6 * T.x2 + 4 * T.x1 + s) / 16;
        T.x4 = T.x3;
        T.x3 = T.x2;
        T.x2 = T.x1;
        T.x1 = s;
    }
    bool ok = true;
    while (ok && T.t < s_out_rate) {       /* the output samples that fall between the last input sample and this one */
        ok = tts_emit(T.prev + (y - T.prev) * T.t / s_out_rate);
        T.t += T.in_rate;
    }
    T.t -= s_out_rate;
    T.prev = y;
    return ok;
}

/* Length in bytes of the MP3 (layer III) frame whose 4-byte header is at p; 0 if this is not a header. */
static int mp3_frame_len(const uint8_t *p, int *chans, int *samps)
{
    static const uint16_t kb1[15] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320};
    static const uint8_t kb2[15] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160};
    static const uint16_t hz[3] = {44100, 48000, 32000};
    if (p[0] != 0xFF || (p[1] & 0xE0) != 0xE0) {
        return 0;
    }
    int ver = (p[1] >> 3) & 3;             /* 3 = MPEG-1, 2 = MPEG-2, 0 = MPEG-2.5 */
    int layer = (p[1] >> 1) & 3;           /* 1 = layer III */
    int br = p[2] >> 4, sr = (p[2] >> 2) & 3, pad = (p[2] >> 1) & 1;
    if (ver == 1 || layer != 1 || br == 0 || br == 15 || sr == 3) {
        return 0;
    }
    int rate = hz[sr] >> (ver == 3 ? 0 : (ver == 2 ? 1 : 2));
    if (chans) {
        *chans = (p[3] >> 6) == 3 ? 1 : 2;
    }
    if (samps) {
        *samps = ver == 3 ? 1152 : 576;
    }
    return (ver == 3 ? 144000 : 72000) * (ver == 3 ? kb1[br] : kb2[br]) / rate + pad;
}

/* Decodes every whole MP3 frame that has arrived and passes its samples on. */
static bool mp3_drain(void)
{
    int pos = 0;
    bool ok = true;
    while (ok && T.n - pos >= 4) {
        int chans = 1, samps = 576;
        int flen = mp3_frame_len(V.in + pos, &chans, &samps);
        if (!flen || (T.n - pos >= flen + 4 && !mp3_frame_len(V.in + pos + flen, NULL, NULL))) {
            pos++;                         /* not the start of a frame */
            continue;
        }
        if (T.n - pos < flen) {
            break;                         /* the rest of this frame has not arrived yet */
        }
        if (chans != 1 || samps > V.pcm_cap) {
            /* The decoder in components/helix_mp3 is built for mono only (it saves 10 KB): a stereo
             * frame would overrun its buffers, so it must never be passed in. Mistral's voices are mono. */
            if (!T.stereo) {
                T.stereo = true;
                ESP_LOGE(TAG, "the voice arrived in stereo, which this build cannot decode");
            }
            pos += flen;
            continue;
        }
        const unsigned char *p = V.in + pos;
        int left = flen;
        int err = MP3Decode(V.dec, &p, &left, V.pcm, 0);
        pos += flen;
        if (err == ERR_MP3_NONE) {
            MP3FrameInfo fi;
            MP3GetLastFrameInfo(V.dec, &fi);
            if (fi.samprate <= 0 || fi.nChans != 1 || fi.outputSamps > V.pcm_cap) {
                continue;
            }
            T.in_rate = fi.samprate;
            for (int i = 0; ok && i < fi.outputSamps; i++) {
                ok = tts_sample(V.pcm[i]);
            }
        }
    }
    if (pos == 0 && T.n >= MP3_IN) {
        pos = 1;                           /* cannot happen with real frames; never let the buffer stay full */
    }
    memmove(V.in, V.in + pos, T.n - pos);
    T.n -= pos;
    return ok;
}

static bool tts_byte(uint8_t c)
{
    V.in[T.n++] = c;
    return T.n < MP3_IN || mp3_drain();
}

static int b64v(int c)
{
    if (c >= 'A' && c <= 'Z') {
        return c - 'A';
    }
    if (c >= 'a' && c <= 'z') {
        return c - 'a' + 26;
    }
    if (c >= '0' && c <= '9') {
        return c - '0' + 52;
    }
    return c == '+' ? 62 : (c == '/' ? 63 : -1);
}

/* One byte of the event stream in. Audio is the base64 text after each "audio_data": " */
static bool tts_feed(uint8_t c)
{
    static const char KEY[] = "\"audio_data\"";
    switch (T.st) {
    case 0:
        if (c == (uint8_t)KEY[T.key]) {
            if (KEY[++T.key] == 0) {
                T.st = 1;
                T.key = 0;
            }
        } else {
            T.key = c == '"' ? 1 : 0;
        }
        return true;
    case 1:
        T.st = c == ':' ? 2 : (c == ' ' ? 1 : 0);
        return true;
    case 2:
        if (c == '"') {
            T.st = 3;
            T.acc = 0;
            T.nacc = 0;
        } else if (c != ' ') {
            T.st = 0;
        }
        return true;
    default:
        if (c == '"') {                    /* end of this event's audio */
            bool ok = true;
            if (T.nacc == 2) {
                ok = tts_byte((T.acc >> 4) & 0xFF);
            } else if (T.nacc == 3) {
                ok = tts_byte((T.acc >> 10) & 0xFF) && tts_byte((T.acc >> 2) & 0xFF);
            }
            T.st = 0;
            T.nacc = 0;
            return ok && mp3_drain();
        }
        int v = b64v(c);
        if (v < 0) {
            return true;
        }
        T.acc = (T.acc << 6) | (uint32_t)v;
        if (++T.nacc == 4) {
            uint32_t a = T.acc;
            T.nacc = 0;
            T.acc = 0;
            return tts_byte((a >> 16) & 0xFF) && tts_byte((a >> 8) & 0xFF) && tts_byte(a & 0xFF);
        }
        return true;
    }
}

/* Speaks one piece of text in one voice. Returns false if nothing was spoken or the call ended. */
static bool tts_play(const char *text, const char *voice)
{
    static uint8_t buf[1024];
    sb_t b;
    sb_init(&b, strlen(text) + 200);
    sb_add(&b, "{\"model\":");
    sb_json(&b, g_cfg.tts_model);
    sb_add(&b, ",\"input\":");
    sb_json(&b, text);
    sb_add(&b, ",\"voice_id\":");
    sb_json(&b, voice);
    sb_add(&b, ",\"response_format\":\"mp3\",\"stream\":true}");
    if (b.fail) {
        free(b.p);
        return false;
    }
    int st = http_post_json("/v1/audio/speech", b.p, b.len);
    free(b.p);
    if (st != 200) {
        char err[240] = "";
        if (st > 0) {
            http_read_all(err, sizeof err);
            http_finish();
        }
        ESP_LOGW(TAG, "speech request failed: %d %s", st, err);
        return false;
    }
    memset(&T, 0, sizeof T);
    bool mine = !V.dec;
    if (!voice_open()) {
        http_close();
        return false;
    }
    uint32_t before = s_sink_total;
    bool ok = true;
    int n = 0;
    while (ok && (n = http_body_read(buf, sizeof buf)) > 0) {
        for (int i = 0; i < n && ok; i++) {
            ok = tts_feed(buf[i]);
        }
    }
    bool cut = ok && n < 0;                /* the connection failed part-way: what arrived is still spoken */
    s_voice_cut = cut;
    ok = ok && mp3_drain();
    if (ok && T.un) {
        ok = sink_write(T.ub, T.un);
    }
    if (mine) {
        voice_close();
    }
    if (!ok) {                             /* the call ended while speaking: drop the rest */
        http_close();
        return false;
    }
    http_finish();
    if (cut) {
        ESP_LOGW(TAG, "a sentence was cut short by a network error");
    }
    return s_sink_total != before;
}

/* Speaks text that may mix English and Kannada: each stretch goes to the voice for its language. */
static bool speak(const char *text)
{
    ESP_LOGI(TAG, "AI: %s", text);
    bool ok = true, one_voice = strcmp(g_cfg.voice_en, g_cfg.voice_kn) == 0;
    s_tx_eof = false;
    s_tx_gate = false;
    s_tx_under = 0;
    size_t len = strlen(text), run = 0, sent = 0;
    int run_kn = -1;
    for (size_t i = 0; i <= len && ok; i++) {
        bool end = i == len || ((text[i] == '.' || text[i] == '?' || text[i] == '!') && (text[i + 1] == ' ' || text[i + 1] == 0));
        if (!end) {
            continue;
        }
        size_t stop = i < len ? i + 1 : len;                 /* the sentence is text[sent..stop) */
        if (stop > sent) {
            int kn = !one_voice && text_is_kn(text + sent, stop - sent);
            if (run_kn >= 0 && kn != run_kn) {               /* language changed: speak what came before */
                char *part = strndup(text + run, sent - run);
                if (part) {
                    trim(part);
                    ok = !part[0] || tts_play(part, run_kn ? g_cfg.voice_kn : g_cfg.voice_en);
                    free(part);
                }
                run = sent;
            }
            run_kn = kn;
            sent = stop;
        }
    }
    if (ok && len > run) {
        char *part = strdup(text + run);
        if (part) {
            trim(part);
            ok = !part[0] || tts_play(part, run_kn > 0 ? g_cfg.voice_kn : g_cfg.voice_en);
            free(part);
        }
    }
    s_tx_eof = true;
    s_tx_gate = true;
    while (s_sink == SINK_CALL && ring_used(&s_tx) > 0 && call_alive()) {      /* let the call play it out */
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (s_sink == SINK_CALL) {
        vTaskDelay(pdMS_TO_TICKS(150));
        if (s_tx_under) {
            ESP_LOGW(TAG, "the voice paused %u time(s) waiting for the network", (unsigned)s_tx_under);
        }
    }
    s_tx_gate = false;
    return ok;
}

/* ================================================================== listening (speech to text) */
#define BOUNDARY "bephone-7d3a91c2"
typedef enum { L_TEXT, L_SILENCE, L_ENDED, L_ERROR } listen_t;
#define PRE_ROLL (IN_RATE * 3 / 10)
static uint8_t *s_pre;                 /* the 0.3 s before speech was noticed */
static uint8_t s_batch[1920];
static float s_floor = 80;
static bool s_stt_kn;                  /* this caller speaks Kannada: tell the recogniser so */

static bool stt_begin(int rate)
{
    if (!http_start("POST", "/v1/audio/transcriptions", "multipart/form-data; boundary=" BOUNDARY, -1)) {
        return false;
    }
    char pre[520];
    int n = snprintf(pre, sizeof pre - 44,
                     "--" BOUNDARY "\r\nContent-Disposition: form-data; name=\"model\"\r\n\r\n%s\r\n%s"
                     "--" BOUNDARY "\r\nContent-Disposition: form-data; name=\"file\"; filename=\"a.wav\"\r\n"
                     "Content-Type: audio/wav\r\n\r\n", g_cfg.stt_model,
                     s_stt_kn ? "--" BOUNDARY "\r\nContent-Disposition: form-data; name=\"language\"\r\n\r\nkn\r\n" : "");
    if (n < 0 || n >= (int)sizeof pre - 44) {
        http_close();
        return false;
    }
    const uint8_t wav[44] = {                       /* mu-law WAV of unknown length */
        'R', 'I', 'F', 'F', 0xFF, 0xFF, 0xFF, 0xFF, 'W', 'A', 'V', 'E', 'f', 'm', 't', ' ', 16, 0, 0, 0, 7, 0, 1, 0,
        rate & 0xFF, (rate >> 8) & 0xFF, 0, 0, rate & 0xFF, (rate >> 8) & 0xFF, 0, 0, 1, 0, 8, 0,
        'd', 'a', 't', 'a', 0xFF, 0xFF, 0xFF, 0xFF};
    memcpy(pre + n, wav, sizeof wav);
    return http_chunk(pre, n + sizeof wav);
}

static bool stt_send(const uint8_t *d, size_t n)
{
    while (n) {
        size_t k = n > 1900 ? 1900 : n;
        if (!http_chunk(d, k)) {
            return false;
        }
        d += k;
        n -= k;
    }
    return true;
}

static bool stt_end(char *text, size_t tsz)
{
    static const char tail[] = "\r\n--" BOUNDARY "--\r\n";
    text[0] = 0;
    if (!http_chunk(tail, sizeof tail - 1) || !http_end_chunks()) {
        return false;
    }
    int st = http_read_status();
    if (st < 0) {
        return false;
    }
    char *body = malloc(2560);
    if (!body) {
        http_close();
        return false;
    }
    int n = http_read_all(body, 2560);
    http_finish();
    bool ok = false;
    if (st == 200 && n > 0) {
        cJSON *j = cJSON_Parse(body);
        cJSON *t = cJSON_GetObjectItem(j, "text");
        if (cJSON_IsString(t)) {
            strlcpy(text, t->valuestring, tsz);
            trim(text);
            ok = true;
        }
        cJSON_Delete(j);
    }
    if (!ok) {
        ESP_LOGW(TAG, "transcription failed: %d %.160s", st, n > 0 ? body : "");
    }
    free(body);
    return ok;
}

static int energy(const uint8_t *f, int n)
{
    int sum = 0;
    for (int i = 0; i < n; i++) {
        int v = s_ulaw[f[i]];
        sum += v < 0 ? -v : v;
    }
    return sum / n;
}

/* Waits for the caller to say something and returns its text. The audio is uploaded while they speak. */
static listen_t listen_once(char *text, size_t tsz, int max_silence_ms)
{
    const int rate = IN_RATE;
    const int fn = rate / 50;                      /* one 20 ms frame */
    const int pre_len = PRE_ROLL;
    uint8_t f[IN_RATE / 50];
    int pre_pos = 0, pre_cnt = 0, score = 0, quiet = 0, voiced_total = 0, bn = 0;
    bool started = false;
    float floor = s_floor;
    int64_t t0 = ms(), t_start = 0, t_house = t0;
    text[0] = 0;
    s_rx.tail = s_rx.head;
    s_rx_drop = 0;
    for (;;) {
        if (!call_alive()) {
            if (started) {
                http_close();
            }
            return L_ENDED;
        }
        if (ring_used(&s_rx) < (size_t)fn) {
            int64_t now = ms();
            if (!started) {
                if (now - t0 > max_silence_ms) {
                    return L_SILENCE;
                }
                if (now - t_house > 1000) {        /* keep the connection ready for the next sentence */
                    t_house = now;
                    http_idle_check();
                    http_connect();
                }
            }
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        ring_get(&s_rx, f, fn);
        int e = energy(f, fn);
        float thr = floor * 4 > 250 ? floor * 4 : 250;
        bool voiced = e > thr;
        if (!started) {
            floor = e < floor ? floor * 0.9f + e * 0.1f : floor * 0.995f + e * 0.005f;
            memcpy(s_pre + pre_pos, f, fn);
            pre_pos = (pre_pos + fn) % pre_len;
            if (pre_cnt < pre_len) {
                pre_cnt += fn;
            }
            score = voiced ? score + 1 : (score > 0 ? score - 1 : 0);
            if (score < 8) {
                continue;
            }
            if (!stt_begin(rate)) {
                ESP_LOGW(TAG, "cannot start the upload");
                vTaskDelay(pdMS_TO_TICKS(500));
                return L_ERROR;
            }
            bool ok = pre_cnt < pre_len ? stt_send(s_pre, pre_cnt)
                      : (stt_send(s_pre + pre_pos, pre_len - pre_pos) && stt_send(s_pre, pre_pos));
            if (!ok) {
                return L_ERROR;
            }
            started = true;
            quiet = 0;
            voiced_total = score;
            t_start = ms();
            continue;
        }
        memcpy(s_batch + bn, f, fn);
        bn += fn;
        if (bn + fn > (int)sizeof s_batch) {
            if (!http_chunk(s_batch, bn)) {
                return L_ERROR;
            }
            bn = 0;
        }
        if (voiced) {
            quiet = 0;
            voiced_total++;
        } else {
            quiet++;
        }
        if (quiet >= 40 || ms() - t_start > 30000) {          /* 800 ms of quiet, or a very long sentence */
            if (bn && !http_chunk(s_batch, bn)) {
                return L_ERROR;
            }
            s_floor = floor;
            if (!stt_end(text, tsz)) {
                return L_ERROR;
            }
            if (s_rx_drop) {
                ESP_LOGW(TAG, "the network was too slow: %u pieces of the caller's speech were lost", (unsigned)s_rx_drop);
            }
            if (voiced_total < 12) {
                text[0] = 0;                       /* a click or a cough, not speech */
            }
            return L_TEXT;
        }
    }
}

/* ================================================================== the call report (Telegram) */
/* What is said on a call is kept as text while the call runs, and posted to the owner's Telegram chat
 * once it is over, when memory is free again and a second server can be reached. The text sits in the
 * chip's 8 KB of clock memory: nothing else uses it, and it is not part of the memory a call is short of. */
#define TR_CAP 7000
static RTC_NOINIT_ATTR char s_tr[TR_CAP];
static size_t s_tr_len;
static bool s_tr_cut;                  /* the call was longer than the room there is */

static void tr_clear(void)
{
    s_tr_len = 0;
    s_tr_cut = false;
}

/* How much of text[0..len) fits in `max` bytes without splitting a UTF-8 character. */
static size_t utf8_fit(const char *text, size_t len, size_t max)
{
    if (len <= max) {
        return len;
    }
    size_t n = max;
    while (n > 0 && ((unsigned char)text[n] & 0xC0) == 0x80) {
        n--;
    }
    return n;
}

static void tr_add(const char *who, const char *text)
{
    size_t wn = strlen(who), tn = strlen(text);
    if (s_tr_cut || s_tr_len + wn + 3 >= TR_CAP) {
        s_tr_cut = true;
        return;
    }
    memcpy(s_tr + s_tr_len, who, wn);
    memcpy(s_tr + s_tr_len + wn, ": ", 2);
    s_tr_len += wn + 2;
    size_t n = utf8_fit(text, tn, TR_CAP - s_tr_len - 1);      /* one byte is kept for the line end */
    if (n < tn) {
        s_tr_cut = true;
    }
    memcpy(s_tr + s_tr_len, text, n);
    s_tr_len += n;
    s_tr[s_tr_len++] = '\n';
}

#define TG_HOST "api.telegram.org"
#define TG_MAX 3600                    /* bytes of text in one message; Telegram takes 4096 characters */

static size_t json_len(const char *d, size_t n)
{
    size_t out = n;
    for (size_t i = 0; i < n; i++) {
        if (d[i] == '"' || d[i] == '\\' || d[i] == '\n') {
            out++;
        }
    }
    return out;
}

/* Sends d[0..n) as the inside of a JSON string, a piece at a time: no escaped copy is ever held. */
static bool json_write(const char *d, size_t n)
{
    char buf[512];
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)d[i];
        if (c == '"' || c == '\\') {
            buf[k++] = '\\';
            buf[k++] = (char)c;
        } else if (c == '\n') {
            buf[k++] = '\\';
            buf[k++] = 'n';
        } else {
            buf[k++] = c < 0x20 ? ' ' : (char)c;
        }
        if (k >= sizeof buf - 2) {
            if (!http_write(buf, k)) {
                return false;
            }
            k = 0;
        }
    }
    return k == 0 || http_write(buf, k);
}

/* One Telegram message whose text is `a` followed by `b`. The connection must point at Telegram. */
static bool tg_post(const char *a, size_t an, const char *b, size_t bn)
{
    char path[96], head[64];
    snprintf(path, sizeof path, "/bot%s/sendMessage", g_cfg.tg_token);
    int hn = snprintf(head, sizeof head, "{\"chat_id\":\"%s\",\"text\":\"", g_cfg.tg_chat);
    long total = hn + (long)json_len(a, an) + (long)json_len(b, bn) + 2;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (http_start("POST", path, "application/json", total) && http_write(head, hn) && json_write(a, an) &&
            json_write(b, bn) && http_write("\"}", 2)) {
            int st = http_read_status();
            if (st > 0) {
                char ans[200];
                int n = http_read_all(ans, sizeof ans);
                http_finish();
                if (st == 200) {
                    return true;
                }
                ESP_LOGW(TAG, "telegram refused the message: %d %s", st, n > 0 ? ans : "");
                return false;
            }
        }
        http_close();                      /* no answer: once more on a fresh connection */
    }
    ESP_LOGW(TAG, "telegram did not answer");
    return false;
}

static bool tg_ready(void)
{
    return g_cfg.tg_token[0] && g_cfg.tg_chat[0];
}

/* Posts `head` and then the kept transcript, in as many messages as it takes. */
static bool tg_report(const char *head)
{
    if (!tg_ready() || !net_wifi_up()) {
        return false;
    }
    size_t hn = utf8_fit(head, strlen(head), 1500), pos = 0;
    int sent = 0;
    bool ok;
    http_use(TG_HOST);
    do {
        size_t room = TG_MAX - hn, n = utf8_fit(s_tr + pos, s_tr_len - pos, room);
        if (pos + n < s_tr_len) {          /* more to come: end this message at the end of a line if it can */
            for (size_t k = n; k > room / 2; k--) {
                if (s_tr[pos + k - 1] == '\n') {
                    n = k;
                    break;
                }
            }
        }
        ok = (hn + n > 0) && tg_post(head, hn, s_tr + pos, n);
        pos += n;
        hn = 0;
        sent += ok;
    } while (ok && pos < s_tr_len);
    http_use(NULL);                        /* back to Mistral for the next call */
    if (ok) {
        ESP_LOGI(TAG, "report posted to Telegram in %d message(s)", sent);
    } else {
        ESP_LOGW(TAG, "the report could not be posted to Telegram");
    }
    return ok;
}

/* The report of a finished call: when, how long, who (as far as it is known), the summary, the transcript. */
static void call_report(bool screening, time_t started, int secs, const char *clip, const char *sum)
{
    if (!tg_ready()) {
        return;
    }
    sb_t b;
    sb_init(&b, 1024);
    char line[96];
    struct tm tm;
    localtime_r(&started, &tm);
    sb_add(&b, screening ? "Call screened" : "Call from a known number");
    if (tm.tm_year + 1900 >= 2025) {
        strftime(line, sizeof line, ", %d %b %H:%M", &tm);
        sb_add(&b, line);
    }
    snprintf(line, sizeof line, ", %d s\nFrom: ", secs);
    sb_add(&b, line);
    size_t cn = strlen(clip);
    int digits = 0;
    for (size_t i = 0; i < cn; i++) {
        digits += isdigit((unsigned char)clip[i]) != 0;
    }
    if (digits < 4) {
        sb_add(&b, "number not shown");
    } else if (g_cfg.tg_number) {
        sb_add(&b, clip);
    } else {
        sb_add(&b, "number ending ");
        sb_add(&b, clip + cn - 4);
    }
    sb_add(&b, "\n");
    const char *brace = sum ? strchr(sum, '{') : NULL;
    cJSON *j = brace ? cJSON_Parse(brace) : NULL;
    cJSON *name = cJSON_GetObjectItem(j, "name"), *msg = cJSON_GetObjectItem(j, "message");
    if (cJSON_IsString(name) || cJSON_IsString(msg)) {
        if (cJSON_IsString(name)) {
            sb_add(&b, "Name: ");
            sb_add(&b, name->valuestring);
            sb_add(&b, "\n");
        }
        if (cJSON_IsString(msg)) {
            sb_add(&b, "Message: ");
            sb_add(&b, msg->valuestring);
            sb_add(&b, "\n");
        }
    } else if (sum) {
        sb_add(&b, "Summary: ");
        sb_add(&b, sum);
        sb_add(&b, "\n");
    }
    cJSON_Delete(j);
    if (s_tr_cut) {
        sb_add(&b, "(The call was long: the end of the transcript below is missing.)\n");
    }
    sb_add(&b, "\n");
    if (!b.fail) {
        tg_report(b.p);
    }
    free(b.p);
}

/* Test without a call: a made-up transcript of `lines` lines goes the same way a real one does. */
static void tg_test(int lines)
{
    if (!tg_ready()) {
        ESP_LOGE(TAG, "telegram is not set up: 'set tg_token ..' and 'set tg_chat ..'");
        return;
    }
    tr_clear();
    for (int i = 0; i < lines; i++) {
        tr_add(i % 2 ? "AI" : "Caller",
               i % 2 ? "ಧನ್ಯವಾದ, ನಿಮ್ಮ ವಿಷಯ ನಾನು ತಿಳಿಸುತ್ತೇನೆ. Thank you, I will pass the \"message\" on."
                     : "Hello, this is a test of the call report. ನಮಸ್ಕಾರ, ಇದು ಪರೀಕ್ಷೆ. A \\ and a\ttab.");
    }
    bool ok = tg_report("bephone test report (not a real call)\n\n");
    tr_clear();
    ESP_LOGI(TAG, "telegram test %s", ok ? "PASSED" : "FAILED");
}

/* ================================================================== one call */
static bool number_allowed(const char *clip)
{
    char d[24], e[24];
    int n = 0, k = 0;
    for (const char *p = clip; *p && n < 23; p++) {
        if (isdigit((unsigned char)*p)) {
            d[n++] = *p;
        }
    }
    d[n] = 0;
    const char *last = n > 10 ? d + n - 10 : d;
    if (strlen(last) < 6) {
        return false;
    }
    for (const char *p = g_cfg.allow;; p++) {
        if (*p && *p != ',') {
            if (isdigit((unsigned char)*p) && k < 23) {
                e[k++] = *p;
            }
            continue;
        }
        e[k] = 0;
        if (k >= 6 && strcmp(k > 10 ? e + k - 10 : e, last) == 0) {
            return true;
        }
        k = 0;
        if (!*p) {
            return false;
        }
    }
}

/* Speaks into the call and keeps the words for the report. */
static bool say(const char *text)
{
    tr_add("AI", text);
    return speak(text);
}

static void run_session(void)
{
    bool screening = !number_allowed(s_clip), hang = false;
    int turns = 0, errors = 0;
    int64_t t0 = ms();
    time_t started = time(NULL);
    char clip[sizeof s_clip];              /* the number is forgotten when the call ends: keep it for the report */
    strlcpy(clip, s_clip, sizeof clip);
    static char text[700], greet[420];
    ESP_LOGI(TAG, "call answered: %s", screening ? "screening an unknown caller" : "full assistant");
    hist_clear();
    tr_clear();
    s_stt_kn = false;
    s_out_rate = s_rate == 8000 ? 8000 : 16000;
    s_gate_thresh = s_out_rate / 4;
    s_tx_flush = true;
    s_sink = SINK_CALL;
    vTaskDelay(pdMS_TO_TICKS(400));
    if (screening) {
        snprintf(greet, sizeof greet, "Hello, this is %s's AI assistant. %s cannot take your call right now. "
                 "May I know who is calling, and what it is about? " ALSO_KANNADA, g_cfg.owner, g_cfg.owner);
    } else {
        snprintf(greet, sizeof greet, "Hello, I am an AI assistant. How can I help you? " ALSO_KANNADA);
    }
    if (!say(greet)) {
        hang = call_alive();               /* could not speak: do not leave the caller in silence */
    }
    while (!hang && call_alive()) {
        listen_t r = listen_once(text, sizeof text, 120000);
        if (r == L_ENDED) {
            break;
        }
        if (r == L_SILENCE) {
            say(GOODBYE);
            hang = true;
            break;
        }
        if (r == L_ERROR) {
            if (++errors >= 3) {
                hang = true;
            }
            continue;
        }
        if (!text[0]) {
            continue;
        }
        ESP_LOGI(TAG, "CALLER: %s", text);
        tr_add("Caller", text);
        int script = script_of(text);
        if (script == 2 && !s_stt_kn) {
            /* Kannada is sometimes heard as Hindi. The audio is gone by now, so ask once more, and tell the
             * recogniser to expect Kannada for the rest of this call (English still comes out as English). */
            s_stt_kn = true;
            if (!say(SAY_AGAIN)) {
                hang = call_alive();
            }
            continue;
        }
        if (script == 1) {
            s_stt_kn = true;
        }
        hist_add(true, text);
        char *reply = chat(screening);
        if (!reply) {
            say("Sorry, I am having trouble right now. Please call again later.");
            hang = true;
            break;
        }
        bool done = strstr(reply, "[[done") != NULL;
        strip_marks(reply);
        hist_add(false, reply);
        bool ok = reply[0] ? say(reply) : true;
        free(reply);
        turns++;
        if (!ok) {
            hang = call_alive();
        } else if (done) {
            hang = true;
        } else if ((screening && (turns >= 5 || ms() - t0 > 180000)) || ms() - t0 > 900000) {
            say(GOODBYE);
            hang = true;
        }
    }
    s_sink = SINK_NULL;
    s_tx_flush = true;
    voice_close();
    if (hang && s_call) {
        ESP_LOGI(TAG, "hanging up");
        esp_hf_client_reject_call();
    }
    int secs = (int)((ms() - t0) / 1000);
    ESP_LOGI(TAG, "call over after %d s and %d turn(s)", secs, turns);
    char *sum = NULL;
    if (screening && s_nhist > 0) {
        sum = chat_req("You are given a phone call between a caller and an AI assistant that screened the call "
                       "for its owner. Reply with JSON only, with two keys: name (the caller's name, or unknown) "
                       "and message (one or two sentences on why they called).",
                       "Give the JSON summary of this call now.", 200);
        if (sum) {
            ESP_LOGI(TAG, "SUMMARY: %s", sum);
        }
    }
    hist_clear();
    call_report(screening, started, secs, clip, sum);
    free(sum);
    tr_clear();
}

/* ================================================================== self-test without a call */
static void selftest(void)
{
    static char text[400];
    if (!net_wifi_up() || !g_cfg.api_key[0]) {
        ESP_LOGE(TAG, "self-test needs wifi and the api key");
        return;
    }
    s_cap_max = 9600;                      /* 1.2 s at 8 kHz: memory is shared with the voice decoder */
    s_cap = malloc(s_cap_max);
    if (!s_cap) {
        ESP_LOGE(TAG, "self-test: no memory");
        return;
    }
    s_cap_len = 0;
    s_out_rate = 8000;
    s_sink = SINK_CAPTURE;
    bool ok = tts_play("What day is it?", g_cfg.voice_en) && !s_voice_cut && s_cap_len >= 4000;
    s_sink = SINK_NULL;
    ESP_LOGI(TAG, "self-test 1/4 voice: %s", ok ? "ok" : "FAILED");
    if (ok) {
        ok = stt_begin(8000) && stt_send(s_cap, s_cap_len) && stt_end(text, sizeof text) && text[0];
        ESP_LOGI(TAG, "self-test 2/4 hearing: %s: \"%s\"", ok ? "ok" : "FAILED", text);
    }
    free(s_cap);
    s_cap = NULL;
    if (ok) {
        hist_clear();
        hist_add(true, text);
        char *reply = chat(false);
        ok = reply != NULL;
        if (reply) {
            strip_marks(reply);
        }
        ESP_LOGI(TAG, "self-test 3/4 reply: %s: \"%s\"", ok ? "ok" : "FAILED", reply ? reply : "");
        if (ok) {
            s_out_rate = 16000;
            ok = tts_play(reply, g_cfg.voice_en) && !s_voice_cut &&
                 tts_play("ನಮಸ್ಕಾರ, " ALSO_KANNADA, g_cfg.voice_kn) && !s_voice_cut;
            ESP_LOGI(TAG, "self-test 4/4 speaking the reply, then Kannada: %s", ok ? "ok" : "FAILED");
        }
        free(reply);
        hist_clear();
    }
    ESP_LOGI(TAG, "self-test %s", ok ? "PASSED" : "FAILED");
}

/* ================================================================== the task */
static void connect_paired_phone(void)
{
    int n = esp_bt_gap_get_bond_device_num();
    if (n <= 0) {
        return;
    }
    esp_bd_addr_t list[4];
    int cnt = n > 4 ? 4 : n;
    if (esp_bt_gap_get_bond_device_list(&cnt, list) == ESP_OK && cnt > 0) {
        memcpy(peer_addr, list[0], sizeof(esp_bd_addr_t));
        esp_hf_client_connect(peer_addr);
    }
}

static void assistant_task(void *arg)
{
    int64_t last_try = -16000, answer_ms = 0;      /* first attempt about 4 s after start */
    bool released = false, audio_asked = false, session_done = false;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(250));
        int64_t now = ms();
        if (s_req_selftest) {
            s_req_selftest = false;
            if (!s_call) {
                selftest();
            }
        }
        if (s_req_tg) {
            int lines = s_req_tg;
            s_req_tg = 0;
            if (!s_call) {
                tg_test(lines);
            }
        }
        if (!s_link) {
            if (now - last_try > 20000) {              /* reach for the paired phone after a restart */
                last_try = now;
                connect_paired_phone();
            }
            continue;
        }
        if (!s_call && s_setup != 1) {                 /* idle */
            s_answered = false;
            released = audio_asked = session_done = false;
            continue;
        }
        if (s_setup == 1 && !s_call) {                 /* ringing */
            if (s_armed && !s_answered && net_wifi_up() && g_cfg.api_key[0]) {
                bool ready = http_connect();           /* use the ringing time to get the connection up */
                if (ready && s_rings >= g_cfg.rings && s_setup == 1 && !s_call) {
                    ESP_LOGI(TAG, "answering after %d ring(s)", (int)s_rings);
                    esp_hf_client_answer_call();
                    s_answered = true;
                    answer_ms = ms();
                }
            }
            continue;
        }
        if (s_call && s_answered && !session_done) {
            if (s_rate) {
                run_session();
                session_done = true;
            } else if (!audio_asked && now - answer_ms > 2000) {
                ESP_LOGI(TAG, "asking the phone for the call audio");
                esp_hf_client_connect_audio(peer_addr);
                audio_asked = true;
            }
        } else if (!s_answered && s_rate && !released) {
            /* a call the owner made or answered on the phone: hand the audio back to the phone */
            ESP_LOGI(TAG, "not the assistant's call: giving the audio back to the phone");
            esp_hf_client_disconnect_audio(peer_addr);
            released = true;
        }
    }
}

/* ================================================================== console */
static int cmd_auto(int argc, char **argv)
{
    if (argc >= 2) {
        s_armed = strcmp(argv[1], "on") == 0;
    }
    printf("auto-answer is %s (until restart; 'set autoanswer 1' keeps it)\n", s_armed ? "ON" : "OFF");
    return 0;
}

static int cmd_selftest(int argc, char **argv)
{
    s_req_selftest = true;
    poke();
    return 0;
}

static int cmd_tgtest(int argc, char **argv)
{
    int lines = argc >= 2 ? atoi(argv[1]) : 4;
    s_req_tg = lines > 0 ? lines : 4;
    poke();
    return 0;
}

static int cmd_status(int argc, char **argv)
{
    char when[40];
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(when, sizeof when, "%d %b %Y %H:%M", &tm);
    printf("wifi %s (%s), phone %s, auto-answer %s (after %d rings), telegram %s, clock %s; "
           "memory free %u, lowest %u, stack unused %u\n",
           net_wifi_up() ? "up" : "down", net_wifi_name(), s_link ? "linked" : "not linked", s_armed ? "on" : "off", (int)g_cfg.rings,
           tg_ready() ? "set" : "not set", when, (unsigned)esp_get_free_heap_size(),
           (unsigned)esp_get_minimum_free_heap_size(), (unsigned)(s_task ? uxTaskGetStackHighWaterMark(s_task) : 0));
    return 0;
}

static int cmd_pair(int argc, char **argv)
{
    esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
    printf("visible as 'bephone' for pairing until the next restart\n");
    return 0;
}

void assistant_register_commands(void)
{
    const esp_console_cmd_t cmds[] = {
        {.command = "auto", .help = "auto on|off: let the board answer calls by itself", .func = cmd_auto},
        {.command = "selftest", .help = "try voice, hearing and reply over wifi, without a call", .func = cmd_selftest},
        {.command = "tgtest", .help = "tgtest [lines]: post a made-up call report to Telegram", .func = cmd_tgtest},
        {.command = "status", .help = "wifi, phone link, auto-answer, clock and free memory", .func = cmd_status},
        {.command = "pair", .help = "make the board visible for Bluetooth pairing", .func = cmd_pair},
    };
    for (size_t i = 0; i < sizeof cmds / sizeof cmds[0]; i++) {
        esp_console_cmd_register(&cmds[i]);
    }
}

void assistant_start(void)
{
    ulaw_init();
    s_rx.buf = malloc(RX_RING);
    s_rx.size = RX_RING;
    s_tx.buf = malloc(TX_RING);
    s_tx.size = TX_RING;
    s_pre = malloc(PRE_ROLL);
    if (!s_rx.buf || !s_tx.buf || !s_pre) {
        ESP_LOGE(TAG, "not enough memory for the audio buffers");
        abort();
    }
    s_armed = g_cfg.autoanswer != 0;
    /* stack: 4.2 KB was the most ever used in tests ('status' shows what was never touched) */
    xTaskCreatePinnedToCore(assistant_task, "assistant", 8192, NULL, 5, &s_task, 1);
}
