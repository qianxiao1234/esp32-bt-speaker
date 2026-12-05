/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_audio_dec.h"
#include "esp_aac_dec.h"
#include "esp_sbc_dec.h"
#include "esp_audio_dec_reg.h"

#include "esp_log.h"
#include "esp_bt_device.h"
#include "esp_gap_bt_api.h"
#include "esp_a2dp_api.h"
#include "esp_avrc_api.h"
#include "bt_display.h"

#include "bt_app_core_utils.h"
#include "bredr_app_common_utils.h"
#include "a2dp_sink_common_utils.h"
#include "a2dp_utils_tags.h"
#include "avrcp_utils_tags.h"
#include "avrcp_common_utils.h"
#include "a2dp_sink_int_codec_utils.h"
#include "audio_sink_service.h"
#include "a2dp_sink_ext_codec_utils.h"


/* ---------------- LCD lyrics display ---------------- */
#define BT_STATE_WAIT   "BT WAIT"
#define BT_STATE_LINKED "BT LINKED"
#define BT_STATE_PLAY   "BT PLAY"
static char s_title[160] = "";
static char s_artist[160] = "";
static char s_lyric[160] = "";
static const char* s_bt_state = BT_STATE_WAIT;  /* updated by A2DP callbacks */
/* AVRCP metadata arrives one attribute per event. Buffer TITLE+ARTIST and
   commit them together so a lyric line never lands in the title row alone. */
static char pend_title[160] = "";
static char pend_artist[160] = "";
static int song_pending = 0;  /* set on track change, allow one song refresh */
static volatile int g_lyric_reset = 0;  /* set when a new lyric line arrives */
static int s_lyric_mode = 0;  /* 1 = ARTIST frames carry "song - singer"; TITLE is lyric */

/* Find " — " (em dash U+2014, UTF-8 E2 80 94) used by Qishui Music. */
static char* find_emdash_sep(char* str)
{
    size_t len = strlen(str);
    for (size_t i = 0; i + 4 < len; i++) {
        if ((unsigned char)str[i]   == 0x20 &&
            (unsigned char)str[i+1] == 0xE2 &&
            (unsigned char)str[i+2] == 0x80 &&
            (unsigned char)str[i+3] == 0x94 &&
            (unsigned char)str[i+4] == 0x20)
            return str + i;
    }
    return NULL;
}

static void commit_meta_pair(void)
{
    /* Only commit when both attributes have arrived; otherwise a lyric
       TITLE could be shown alone before its ARTIST partner arrives. */
    if (!pend_title[0] || !pend_artist[0]) return;

    /* Lyric frames from music apps pack "song/singer" into ARTIST while
       TITLE holds the current lyric line. Two observed formats:
         NetEase : "song - singer"  (spaced dash, song FIRST)
         Kugou   : "singer-song"    (tight dash,  singer FIRST)
       Only the lyric changes line by line -- NEVER rewrite song/artist unless
       still empty (prevents flicker/garble and position swaps). */
    /* sep_kind: 1=NetEase "song - singer", 2=Qishui "song — singer",
                 3=Kugou "singer-song" */
    /* Salt Player (椒盐音乐): ARTIST = " - singer - song" (leading " - ",
       singer FIRST). Strip the leading separator and flag singer-first order. */
    char* a = pend_artist;
    int salt = 0;
    if (strncmp(a, " - ", 3) == 0) { a += 3; salt = 1; }

    char* sep = strstr(a, " - ");
    int sep_kind = sep ? 1 : 0;
    if (!sep) { sep = find_emdash_sep(a); sep_kind = sep ? 2 : 0; }
    if (!sep) { sep = strchr(a, '-');     sep_kind = sep ? 3 : 0; }
    if (sep) {
        s_lyric_mode = 1;  /* remember: from now on TITLE alone is a lyric line */
        snprintf(s_lyric, sizeof(s_lyric), "%s", pend_title);
        g_lyric_reset = 1;
        if (song_pending || !s_title[0] || !s_artist[0]) {
            song_pending = 0;
            *sep = 0;
            if (salt || sep_kind == 3) {      /* Salt/Kugou: singer - song */
                snprintf(s_artist, sizeof(s_artist), "%s", a);
                snprintf(s_title,  sizeof(s_title),  "%s", sep + (sep_kind == 3 ? 1 : 3));
            } else {                          /* NetEase/Qishui: song - singer */
                snprintf(s_title,  sizeof(s_title),  "%s", a);
                snprintf(s_artist, sizeof(s_artist), "%s",
                         sep + (sep_kind == 2 ? 5 : 3));  /* skip " — " / " - " */
            }
        }
    } else {
        /* Normal frame: TITLE = song, ARTIST = singer => REAL song change.
           Clear the previous song's lyric now (deferred from TRACK_CHANGE). */
        s_lyric_mode = 0;
        s_lyric[0] = 0;
        if (strcmp(s_title, pend_title) != 0)
            snprintf(s_title, sizeof(s_title), "%s", pend_title);
        if (strcmp(s_artist, pend_artist) != 0)
            snprintf(s_artist, sizeof(s_artist), "%s", pend_artist);
    }
    ESP_LOGI("LYRIC", "RESULT title=[%s] artist=[%s] lyric=[%s]", s_title, s_artist, s_lyric);
    pend_title[0] = pend_artist[0] = 0;
}

/* Reject garbled AVRCP text: some phones send invalid UTF-8 in artist/album. */
static int valid_utf8(const char* str, int n)
{
    int i = 0;
    while (i < n) {
        unsigned char c = (unsigned char)str[i];
        if (c < 0x80) { i++; continue; }
        int need;
        if      ((c & 0xE0) == 0xC0) need = 1;
        else if ((c & 0xF0) == 0xE0) need = 2;
        else if ((c & 0xF8) == 0xF0) need = 3;
        else return 0;
        if (i + need >= n) return 0;
        for (int k = 1; k <= need; k++)
            if (((unsigned char)str[i+k] & 0xC0) != 0x80) return 0;
        i += need + 1;
    }
    return 1;
}

static void disp_task(void* arg)
{
    int lyric_off = 0;                 /* marquee offset, lyric row only */
    int lyric_hold = 0;                /* ticks to pause before scrolling new lyric */
    const int ypos[3] = {4, 30, 56};   /* title / artist / lyric */
    const uint16_t cols[3] = {C_WHITE, C_CYAN, C_GREEN};

    while (1) {
        bt_disp_fill(C_BLACK);
        int has_song = s_title[0] || s_artist[0] || s_lyric[0];
        if (has_song) {
            /* Row 1: title (static, truncate if too long -- no scrolling). */
            if (s_title[0])  bt_disp_text_utf8(s_title,  2, ypos[0], cols[0]);
            /* Row 2: artist (static). */
            if (s_artist[0]) bt_disp_text_utf8(s_artist, 2, ypos[1], cols[1]);
            /* Row 3: lyric -- scroll only this row when it overflows. */
            if (s_lyric[0]) {
                if (g_lyric_reset) { lyric_off = 0; g_lyric_reset = 0; lyric_hold = 5; }
                int w = bt_disp_text_width_utf8(s_lyric);
                if (w > LCD_W - 4) {
                    /* Scroll left until the last char is right-aligned, then STOP.
                       Speed grows with length so long lines don't crawl. */
                    int off_max = w - (LCD_W - 4);
                    if (lyric_off > off_max) lyric_off = off_max;
                    int speed = 1 + w / 80;   /* ~4px @200, ~6px @400 */
                    bt_disp_text_utf8(s_lyric, 2 - lyric_off, ypos[2], cols[2]);
                    /* Hold the start of a new lyric for 500ms (5 ticks) before
                       scrolling; speed itself unchanged. */
                    if (lyric_hold > 0) {
                        lyric_hold--;
                    } else if (lyric_off < off_max) {
                        lyric_off += speed;
                    }
                    /* else: stay at off_max (right-aligned, stopped) */
                } else {
                    bt_disp_text_utf8(s_lyric, 2, ypos[2], cols[2]);
                    lyric_off = 0;
                }
            }
        } else {
            /* No metadata yet: show BT link state centered. */
            uint16_t c = C_YELLOW;
            if (!strcmp(s_bt_state, BT_STATE_LINKED)) c = C_CYAN;
            else if (!strcmp(s_bt_state, BT_STATE_PLAY)) c = C_GREEN;
            bt_disp_text_utf8(s_bt_state, 2, 32, c);
        }
        bt_disp_show();
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}


/* Request title/artist/album from the phone so the screen can show them. */
static void request_track_metadata(void)
{
    uint8_t attr_mask = ESP_AVRC_MD_ATTR_TITLE | ESP_AVRC_MD_ATTR_ARTIST |
                        ESP_AVRC_MD_ATTR_ALBUM;
    esp_a2d_conn_hdl_t hdl = bt_avrc_common_ct_get_conn_hdl();
    esp_err_t er = esp_avrc_ct_send_metadata_cmd_by_handle(
        hdl, bt_avrc_common_alloc_tl(), attr_mask);
    ESP_LOGI("LYRIC", "metadata req hdl=%p err=%d mask=0x%x", (void*)(intptr_t)hdl, er, attr_mask);
}

static void store_metadata(uint8_t id, const uint8_t* text, int len)
{
    if (!text || len <= 0) return;
    char buf[160];
    int n = len < (int)sizeof(buf)-1 ? len : (int)sizeof(buf)-1;
    memcpy(buf, text, n); buf[n] = 0;
    if (n >= 3 && (uint8_t)buf[0]==0xEF && (uint8_t)buf[1]==0xBB && (uint8_t)buf[2]==0xBF)
        memmove(buf, buf+3, strlen(buf)-2);
    if (!valid_utf8(buf, (int)strlen(buf))) {
        ESP_LOGW("LYRIC", "meta id=%d garbled UTF-8, skipped", id);
        return;
    }
    ESP_LOGI("LYRIC", "meta id=%d text=%s", id, buf);
    if (id == ESP_AVRC_MD_ATTR_TITLE) {
        if (s_lyric_mode && s_title[0]) {
            /* Lyric mode: show TITLE immediately (ARTIST may be missing).
               Keep pend_title so a following ARTIST still reaches
               commit_meta_pair: a lyric frame (dash) keeps song/artist,
               a normal frame (no dash, e.g. after App switch) updates them. */
            snprintf(s_lyric, sizeof(s_lyric), "%s", buf);
            g_lyric_reset = 1;
        }
        snprintf(pend_title, sizeof(pend_title), "%s", buf);
        commit_meta_pair();
    } else if (id == ESP_AVRC_MD_ATTR_ARTIST) {
        snprintf(pend_artist, sizeof(pend_artist), "%s", buf);
        commit_meta_pair();
    }
    /* ALBUM (id=4) ignored: usually garbled on these phones. */
}

/* device name */
static const char local_device_name[] = CONFIG_EXAMPLE_LOCAL_DEVICE_NAME;

/* event for stack up */
enum {
    BT_APP_EVT_STACK_UP = 0,
};

#ifdef CONFIG_BT_A2DP_SINK_MAX_CONN
#define BT_APP_A2D_MAX_PEERS    CONFIG_BT_A2DP_SINK_MAX_CONN
#else
#define BT_APP_A2D_MAX_PEERS    1
#endif

#if BT_APP_A2D_MAX_PEERS > 1
/* One entry per connected source. The stack keeps the decoder configuration
 * internally and does not report it again when the rendered device changes, so
 * the negotiated mcc is cached here for the shared I2S output. */
typedef struct {
    esp_a2d_conn_hdl_t conn_hdl;
    esp_bd_addr_t bda;
    esp_a2d_mcc_t mcc;
    bool mcc_valid;
} bt_app_a2d_peer_t;

static bt_app_a2d_peer_t s_a2d_peers[BT_APP_A2D_MAX_PEERS];
static int s_a2d_peer_num;
static esp_a2d_conn_hdl_t s_a2d_active_hdl;
#endif


/* ---------------- A2DP external codec: software SBC/AAC decode ---------------- */
#define BT_A2DP_RAW_Q_DEPTH          24
#define BT_A2DP_DECODE_TASK_STACK    4096
#define BT_A2DP_DECODE_TASK_PRIO     (tskIDLE_PRIORITY + 5)

static QueueHandle_t s_a2dp_raw_q;
static SemaphoreHandle_t s_a2dp_raw_mux;
static bool s_a2dp_raw_started;
static uint32_t s_a2dp_raw_pkt_cnt;
static esp_audio_dec_handle_t s_dec_hdl;
static bool s_dec_opened;
static esp_a2d_mcc_t s_cur_mcc;
static bool s_cur_mcc_valid;
static esp_a2d_conn_hdl_t s_a2d_active_hdl;

static int bt_app_mcc_get_sample_rate(const esp_a2d_mcc_t *mcc)
{
    if (mcc->type == ESP_A2D_MCT_SBC) {
        const esp_a2d_cie_sbc_t *sbc = &mcc->cie.sbc_info;
        if (sbc->samp_freq & ESP_A2D_SBC_CIE_SF_48K) return 48000;
        if (sbc->samp_freq & ESP_A2D_SBC_CIE_SF_44K) return 44100;
        if (sbc->samp_freq & ESP_A2D_SBC_CIE_SF_32K) return 32000;
        if (sbc->samp_freq & ESP_A2D_SBC_CIE_SF_16K) return 16000;
        return 44100;
    }
    if (mcc->type == ESP_A2D_MCT_M24) {
        const esp_a2d_cie_m24_t *m24 = &mcc->cie.m24_info;
        if (m24->samp_freq2 & ESP_A2D_M24_CIE_SF2_96K) return 96000;
        if (m24->samp_freq2 & ESP_A2D_M24_CIE_SF2_88K) return 88200;
        if (m24->samp_freq2 & ESP_A2D_M24_CIE_SF2_64K) return 64000;
        if (m24->samp_freq2 & ESP_A2D_M24_CIE_SF2_48K) return 48000;
        if (m24->samp_freq1 & ESP_A2D_M24_CIE_SF1_44K) return 44100;
        if (m24->samp_freq1 & ESP_A2D_M24_CIE_SF1_32K) return 32000;
        if (m24->samp_freq1 & ESP_A2D_M24_CIE_SF1_24K) return 24000;
        if (m24->samp_freq1 & ESP_A2D_M24_CIE_SF1_22K) return 22050;
        if (m24->samp_freq1 & ESP_A2D_M24_CIE_SF1_16K) return 16000;
        if (m24->samp_freq1 & ESP_A2D_M24_CIE_SF1_12K) return 12000;
        if (m24->samp_freq1 & ESP_A2D_M24_CIE_SF1_11K) return 11025;
        if (m24->samp_freq1 & ESP_A2D_M24_CIE_SF1_8K) return 8000;
        return 44100;
    }
    return 44100;
}

static int bt_app_mcc_get_channel_count(const esp_a2d_mcc_t *mcc)
{
    if (mcc->type == ESP_A2D_MCT_SBC) {
        if (mcc->cie.sbc_info.ch_mode & ESP_A2D_SBC_CIE_CH_MODE_MONO) return 1;
        return 2;
    }
    if (mcc->type == ESP_A2D_MCT_M24) {
        if (mcc->cie.m24_info.ch & ESP_A2D_M24_CIE_CH_1) return 1;
        return 2;
    }
    return 2;
}

static void bt_app_audio_decoder_close(void)
{
    if (!s_dec_opened) return;
    esp_audio_dec_close(s_dec_hdl);
    s_dec_hdl = NULL;
    s_dec_opened = false;
}

static esp_audio_err_t bt_app_audio_decoder_apply_mcc(const esp_a2d_mcc_t *mcc)
{
    if (mcc == NULL) return ESP_AUDIO_ERR_INVALID_PARAMETER;
    if (mcc->type != ESP_A2D_MCT_SBC && mcc->type != ESP_A2D_MCT_M24) {
        ESP_LOGW(BT_AV_TAG, "Unsupported A2DP codec type: %d", mcc->type);
        return ESP_AUDIO_ERR_FAIL;
    }
    bt_app_audio_decoder_close();

    if (mcc->type == ESP_A2D_MCT_SBC) {
        esp_sbc_dec_cfg_t sbc_cfg = ESP_SBC_DEC_CONFIG_DEFAULT();
        sbc_cfg.sbc_mode = ESP_SBC_MODE_STD;
        sbc_cfg.ch_num = bt_app_mcc_get_channel_count(mcc);
        sbc_cfg.enable_plc = true;
        esp_audio_dec_cfg_t dec_cfg = {
            .type = ESP_AUDIO_TYPE_SBC,
            .cfg = &sbc_cfg,
            .cfg_sz = sizeof(esp_sbc_dec_cfg_t),
        };
        esp_sbc_dec_register();
        esp_audio_err_t ret = esp_audio_dec_open(&dec_cfg, &s_dec_hdl);
        if (ret != ESP_AUDIO_ERR_OK) {
            ESP_LOGE(BT_AV_TAG, "esp_audio_dec_open (SBC) failed: %d", ret);
            return ret;
        }
        ESP_LOGI(BT_AV_TAG, "SBC decoder open: %" PRIu32 " Hz, %d ch",
                 (uint32_t)bt_app_mcc_get_sample_rate(mcc), sbc_cfg.ch_num);
    } else {
        const esp_a2d_cie_m24_t *m24 = &mcc->cie.m24_info;
        esp_aac_dec_cfg_t aac_cfg = ESP_AAC_DEC_CONFIG_DEFAULT();
        aac_cfg.sample_rate = bt_app_mcc_get_sample_rate(mcc);
        aac_cfg.channel = bt_app_mcc_get_channel_count(mcc);
        aac_cfg.bits_per_sample = ESP_AUDIO_BIT16;
        aac_cfg.no_adts_header = true;
        aac_cfg.aac_plus_enable = (m24->obj_type & (ESP_A2D_M24_CIE_OBJ_TYPE_4_HE_AAC |
                                                    ESP_A2D_M24_CIE_OBJ_TYPE_4_HE_AAC_V2)) != 0;
        esp_audio_dec_cfg_t dec_cfg = {
            .type = ESP_AUDIO_TYPE_AAC,
            .cfg = &aac_cfg,
            .cfg_sz = sizeof(esp_aac_dec_cfg_t),
        };
        esp_aac_dec_register();
        esp_audio_err_t ret = esp_audio_dec_open(&dec_cfg, &s_dec_hdl);
        if (ret != ESP_AUDIO_ERR_OK) {
            ESP_LOGE(BT_AV_TAG, "esp_audio_dec_open (AAC) failed: %d", ret);
            return ret;
        }
        ESP_LOGI(BT_AV_TAG, "AAC decoder open: %" PRIu32 " Hz, %d ch, aac_plus=%d",
                 (uint32_t)aac_cfg.sample_rate, aac_cfg.channel, aac_cfg.aac_plus_enable);
    }
    s_dec_opened = true;
    return ESP_AUDIO_ERR_OK;
}

static void bt_app_a2d_raw_audio_task(void *arg)
{
    esp_a2d_audio_buff_t *audio_buf;
    uint32_t max_out_size = 4096;
    uint8_t *out_buf = (uint8_t *)malloc((size_t)max_out_size);
    if (out_buf == NULL) {
        ESP_LOGE(BT_AV_TAG, "raw dec: out buffer alloc failed");
        vTaskDelete(NULL);
        return;
    }
    for (;;) {
        xQueueReceive(s_a2dp_raw_q, &audio_buf, portMAX_DELAY);
        if (s_a2dp_raw_mux == NULL ||
                xSemaphoreTake(s_a2dp_raw_mux, portMAX_DELAY) != pdTRUE) {
            esp_a2d_audio_buff_free(audio_buf);
            continue;
        }
        if (s_dec_opened) {
            esp_audio_dec_in_raw_t in_raw = {
                .buffer = audio_buf->data,
                .len = audio_buf->data_len,
            };
            esp_audio_dec_out_frame_t out_frame = {
                .buffer = out_buf,
                .len = max_out_size,
            };
            while (in_raw.len > 0) {
                esp_audio_err_t dec_ret = esp_audio_dec_process(s_dec_hdl, &in_raw, &out_frame);
                if (dec_ret != ESP_AUDIO_ERR_OK && dec_ret != ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                    ESP_LOGW(BT_AV_TAG, "esp_audio_dec_process failed: %d", dec_ret);
                    break;
                }
                if (dec_ret == ESP_AUDIO_ERR_BUFF_NOT_ENOUGH) {
                    uint8_t *new_dec_buff = (uint8_t *)realloc(out_frame.buffer, (size_t)max_out_size * 2u);
                    if (new_dec_buff == NULL) break;
                    max_out_size *= 2;
                    out_buf = new_dec_buff;
                    out_frame.buffer = new_dec_buff;
                    out_frame.len = max_out_size;
                    continue;
                }
                audio_sink_srv_data_output(out_frame.buffer, out_frame.decoded_size);
                in_raw.buffer += in_raw.consumed;
                in_raw.len -= in_raw.consumed;
            }
        }
        xSemaphoreGive(s_a2dp_raw_mux);
        esp_a2d_audio_buff_free(audio_buf);
    }
}

static void bt_a2d_sink_ext_codec_postproc_start(void)
{
    if (s_a2dp_raw_mux == NULL) {
        s_a2dp_raw_mux = xSemaphoreCreateMutex();
        if (s_a2dp_raw_mux == NULL) return;
    }
    if (xSemaphoreTake(s_a2dp_raw_mux, portMAX_DELAY) != pdTRUE) return;
    if (s_a2dp_raw_started) {
        xSemaphoreGive(s_a2dp_raw_mux);
        return;
    }
    s_a2dp_raw_q = xQueueCreate(BT_A2DP_RAW_Q_DEPTH, sizeof(esp_a2d_audio_buff_t *));
    if (s_a2dp_raw_q == NULL) {
        xSemaphoreGive(s_a2dp_raw_mux);
        ESP_LOGE(BT_AV_TAG, "A2DP raw queue create failed");
        return;
    }
    if (xTaskCreate(bt_app_a2d_raw_audio_task, "a2dp_raw_dec", BT_A2DP_DECODE_TASK_STACK,
                    NULL, BT_A2DP_DECODE_TASK_PRIO, NULL) != pdPASS) {
        vQueueDelete(s_a2dp_raw_q);
        s_a2dp_raw_q = NULL;
        xSemaphoreGive(s_a2dp_raw_mux);
        ESP_LOGE(BT_AV_TAG, "A2DP raw decoder task create failed");
        return;
    }
    s_a2dp_raw_started = true;
    xSemaphoreGive(s_a2dp_raw_mux);
    ESP_LOGI(BT_AV_TAG, "A2DP raw postproc (queue %d) started", BT_A2DP_RAW_Q_DEPTH);
}

/* Caller must hold s_a2dp_raw_mux. */
static void bt_a2d_sink_ext_codec_flush_queue_locked(void)
{
    esp_a2d_audio_buff_t *audio_buf;
    if (s_a2dp_raw_q != NULL) {
        while (xQueueReceive(s_a2dp_raw_q, &audio_buf, 0) == pdTRUE) {
            esp_a2d_audio_buff_free(audio_buf);
        }
    }
}

static void bt_a2d_sink_ext_codec_postproc_flush_ex(bool close_decoder)
{
    if (s_a2dp_raw_mux == NULL) {
        if (close_decoder) bt_app_audio_decoder_close();
        return;
    }
    if (xSemaphoreTake(s_a2dp_raw_mux, portMAX_DELAY) != pdTRUE) return;
    bt_a2d_sink_ext_codec_flush_queue_locked();
    if (close_decoder) bt_app_audio_decoder_close();
    xSemaphoreGive(s_a2dp_raw_mux);
}

static void bt_a2d_sink_ext_codec_postproc_flush(void)
{
    bt_a2d_sink_ext_codec_postproc_flush_ex(true);
}

static void bt_app_render_apply(const esp_a2d_mcc_t *mcc)
{
    if (mcc == NULL) return;
    if (s_a2dp_raw_mux != NULL && xSemaphoreTake(s_a2dp_raw_mux, portMAX_DELAY) == pdTRUE) {
        bt_a2d_sink_ext_codec_flush_queue_locked();
        bt_app_audio_decoder_apply_mcc(mcc);
        audio_sink_srv_codec_info_update((esp_a2d_mcc_t *)mcc);
        audio_sink_srv_start();
        xSemaphoreGive(s_a2dp_raw_mux);
    } else {
        bt_app_audio_decoder_apply_mcc(mcc);
        audio_sink_srv_codec_info_update((esp_a2d_mcc_t *)mcc);
        audio_sink_srv_start();
    }
}

static void bt_app_register_a2dp_sink_seps(void)
{
    esp_a2d_mcc_t mcc_aac = {0};
    mcc_aac.type = ESP_A2D_MCT_M24;
    mcc_aac.cie.m24_info.drc = ESP_A2D_M24_CIE_DRC_NS;
    mcc_aac.cie.m24_info.obj_type = ESP_A2D_M24_CIE_OBJ_TYPE_2_AAC_LC |
                                    ESP_A2D_M24_CIE_OBJ_TYPE_4_AAC_LC |
                                    ESP_A2D_M24_CIE_OBJ_TYPE_4_HE_AAC |
                                    ESP_A2D_M24_CIE_OBJ_TYPE_4_HE_AAC_V2;
    mcc_aac.cie.m24_info.samp_freq1 = ESP_A2D_M24_CIE_SF1_8K |
                                      ESP_A2D_M24_CIE_SF1_11K |
                                      ESP_A2D_M24_CIE_SF1_12K |
                                      ESP_A2D_M24_CIE_SF1_16K |
                                      ESP_A2D_M24_CIE_SF1_22K |
                                      ESP_A2D_M24_CIE_SF1_24K |
                                      ESP_A2D_M24_CIE_SF1_32K |
                                      ESP_A2D_M24_CIE_SF1_44K;
    mcc_aac.cie.m24_info.samp_freq2 = ESP_A2D_M24_CIE_SF2_48K |
                                      ESP_A2D_M24_CIE_SF2_64K |
                                      ESP_A2D_M24_CIE_SF2_88K |
                                      ESP_A2D_M24_CIE_SF2_96K;
    mcc_aac.cie.m24_info.ch = ESP_A2D_M24_CIE_CH_1 | ESP_A2D_M24_CIE_CH_2;
    mcc_aac.cie.m24_info.vbr = ESP_A2D_M24_CIE_VBR_SUPPORT;
    mcc_aac.cie.m24_info.br1 = 0x7F & ESP_A2D_M24_CIE_BR1_MSK;
    mcc_aac.cie.m24_info.br2 = 0xFF & ESP_A2D_M24_CIE_BR2_MSK;
    mcc_aac.cie.m24_info.br3 = 0xFF & ESP_A2D_M24_CIE_BR3_MSK;
    ESP_ERROR_CHECK(esp_a2d_sink_register_stream_endpoint(0, &mcc_aac));

    esp_a2d_mcc_t mcc_sbc = {0};
    mcc_sbc.type = ESP_A2D_MCT_SBC;
    mcc_sbc.cie.sbc_info.samp_freq = ESP_A2D_SBC_CIE_SF_16K |
                                     ESP_A2D_SBC_CIE_SF_32K |
                                     ESP_A2D_SBC_CIE_SF_44K |
                                     ESP_A2D_SBC_CIE_SF_48K;
    mcc_sbc.cie.sbc_info.ch_mode = ESP_A2D_SBC_CIE_CH_MODE_MONO |
                                   ESP_A2D_SBC_CIE_CH_MODE_DUAL_CHANNEL |
                                   ESP_A2D_SBC_CIE_CH_MODE_STEREO |
                                   ESP_A2D_SBC_CIE_CH_MODE_JOINT_STEREO;
    mcc_sbc.cie.sbc_info.block_len = ESP_A2D_SBC_CIE_BLOCK_LEN_4 |
                                     ESP_A2D_SBC_CIE_BLOCK_LEN_8 |
                                     ESP_A2D_SBC_CIE_BLOCK_LEN_12 |
                                     ESP_A2D_SBC_CIE_BLOCK_LEN_16;
    mcc_sbc.cie.sbc_info.num_subbands = ESP_A2D_SBC_CIE_NUM_SUBBANDS_4 |
                                        ESP_A2D_SBC_CIE_NUM_SUBBANDS_8;
    mcc_sbc.cie.sbc_info.alloc_mthd = ESP_A2D_SBC_CIE_ALLOC_MTHD_SNR |
                                      ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS;
    mcc_sbc.cie.sbc_info.min_bitpool = 2;
    mcc_sbc.cie.sbc_info.max_bitpool = 250;
    ESP_ERROR_CHECK(esp_a2d_sink_register_stream_endpoint(1, &mcc_sbc));
}

static void bt_app_a2d_ext_hdl(uint16_t event, void *param)
{
    esp_a2d_cb_param_t *a2d = (esp_a2d_cb_param_t *)param;
    switch (event) {
    case ESP_A2D_CONNECTION_STATE_EVT: {
        if (a2d->conn_stat.state == ESP_A2D_CONNECTION_STATE_CONNECTED) {
            s_a2d_active_hdl = a2d->conn_stat.conn_hdl;
            bt_a2d_evt_int_codec_hdl(event, param);
        } else if (a2d->conn_stat.state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
            bt_a2d_sink_ext_codec_postproc_flush();
            s_cur_mcc_valid = false;
            s_a2d_active_hdl = 0;
            bt_a2d_evt_int_codec_hdl(event, param);
        } else {
            bt_a2d_evt_int_codec_hdl(event, param);
        }
        break;
    }
    case ESP_A2D_AUDIO_STATE_EVT: {
        if (a2d->audio_stat.state == ESP_A2D_AUDIO_STATE_STARTED) {
            bt_a2d_sink_ext_codec_postproc_start();
            if (!s_dec_opened && s_cur_mcc_valid) {
                bt_app_render_apply(&s_cur_mcc);
            }
        } else if (a2d->audio_stat.state == ESP_A2D_AUDIO_STATE_SUSPEND) {
            bt_a2d_sink_ext_codec_postproc_flush_ex(false);
        }
        bt_a2d_evt_int_codec_hdl(event, param);
        break;
    }
    case ESP_A2D_AUDIO_CFG_EVT: {
        s_cur_mcc = a2d->audio_cfg.mcc;
        s_cur_mcc_valid = true;
        bt_app_render_apply(&s_cur_mcc);
        break;
    }
    case ESP_A2D_SEP_REG_STATE_EVT: {
        bt_a2d_evt_ext_codec_hdl(event, param);
        break;
    }
    default:
        break;
    }
}

/********************************
 * STATIC FUNCTION DECLARATIONS
 *******************************/

/* Device callback function */
static void bt_app_dev_cb(esp_bt_dev_cb_event_t event, esp_bt_dev_cb_param_t *param);

/* GAP callback function */
static void bt_app_gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param);

/* callback function for A2DP sink */
static void bt_app_a2d_cb(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param);

/* callback function for A2DP sink undecoded audio data */
static void bt_app_a2d_audio_data_cb(esp_a2d_conn_hdl_t conn_hdl, esp_a2d_audio_buff_t *audio_buf);

/* handler for AVRCP controller events */
static void bt_app_avrc_ct_evt_hdl(uint16_t event, void *param);

/* callback function for AVRCP controller */
static void bt_app_rc_ct_cb(esp_avrc_ct_cb_event_t event, esp_avrc_ct_cb_param_t *param);

/* callback function for AVRCP target */
static void bt_app_rc_tg_cb(esp_avrc_tg_cb_event_t event, esp_avrc_tg_cb_param_t *param);

/* handler for bluetooth stack enabled events */
static void bt_av_hdl_stack_evt(uint16_t event, void *p_param);

/*******************************
 * STATIC FUNCTION DEFINITIONS
 ******************************/

static void bt_app_dev_cb(esp_bt_dev_cb_event_t event, esp_bt_dev_cb_param_t *param)
{
    bredr_app_dev_evt_def_hdl(event, param);
}

static void bt_app_gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    bredr_app_gap_evt_def_hdl(event, param);
}

#if BT_APP_A2D_MAX_PEERS > 1
static int bt_app_a2d_peer_find_by_bda(const esp_bd_addr_t bda)
{
    for (int i = 0; i < s_a2d_peer_num; i++) {
        if (memcmp(s_a2d_peers[i].bda, bda, sizeof(esp_bd_addr_t)) == 0) {
            return i;
        }
    }
    return -1;
}

static int bt_app_a2d_peer_find_by_hdl(esp_a2d_conn_hdl_t conn_hdl)
{
    if (conn_hdl == ESP_A2D_INVALID_CONN_HDL) {
        return -1;
    }
    for (int i = 0; i < s_a2d_peer_num; i++) {
        if (s_a2d_peers[i].conn_hdl == conn_hdl) {
            return i;
        }
    }
    return -1;
}

static bt_app_a2d_peer_t *bt_app_a2d_peer_get_or_add(esp_a2d_conn_hdl_t conn_hdl, const esp_bd_addr_t bda)
{
    int idx = bt_app_a2d_peer_find_by_hdl(conn_hdl);

    if (idx < 0) {
        idx = bt_app_a2d_peer_find_by_bda(bda);
    }
    if (idx < 0) {
        if (s_a2d_peer_num >= BT_APP_A2D_MAX_PEERS) {
            return NULL;
        }
        idx = s_a2d_peer_num++;
        memset(&s_a2d_peers[idx], 0, sizeof(bt_app_a2d_peer_t));
    }
    s_a2d_peers[idx].conn_hdl = conn_hdl;
    memcpy(s_a2d_peers[idx].bda, bda, sizeof(esp_bd_addr_t));
    return &s_a2d_peers[idx];
}

static void bt_app_a2d_peer_remove(const esp_bd_addr_t bda)
{
    int idx = bt_app_a2d_peer_find_by_bda(bda);

    if (idx < 0) {
        return;
    }
    if (s_a2d_peers[idx].conn_hdl == s_a2d_active_hdl) {
        s_a2d_active_hdl = ESP_A2D_INVALID_CONN_HDL;
    }
    s_a2d_peer_num--;
    if (idx != s_a2d_peer_num) {
        s_a2d_peers[idx] = s_a2d_peers[s_a2d_peer_num];
    }
    memset(&s_a2d_peers[s_a2d_peer_num], 0, sizeof(bt_app_a2d_peer_t));
}

#if !CONFIG_EXAMPLE_A2DP_SINK_USE_EXTERNAL_CODEC
static void bt_app_a2d_apply_render_mcc(esp_a2d_mcc_t *mcc)
{
    audio_sink_srv_codec_info_update(mcc);
    /* codec_info_update() disables I2S and does not enable it again. */
    audio_sink_srv_start();
}
#endif

/* Track how many sources are connected so that the device stays visible until
 * every slot is taken, and so that the audio output is only torn down when the
 * last source goes away. */
static void bt_app_a2d_multi_evt_hdl(uint16_t event, void *param)
{
    esp_a2d_cb_param_t *a2d = (esp_a2d_cb_param_t *)(param);

    if (event == ESP_A2D_SNK_ACTIVE_DEVICE_EVT) {
        uint8_t *bda = a2d->a2d_snk_active_device.remote_bda;

        if (a2d->a2d_snk_active_device.status != ESP_BT_STATUS_SUCCESS) {
            ESP_LOGW(BT_AV_TAG, "A2DP set active failed, status %d, [%02x:%02x:%02x:%02x:%02x:%02x]",
                     a2d->a2d_snk_active_device.status,
                     bda[0], bda[1], bda[2], bda[3], bda[4], bda[5]);
            return;
        }
        if (a2d->a2d_snk_active_device.active) {
#if !CONFIG_EXAMPLE_A2DP_SINK_USE_EXTERNAL_CODEC
            esp_a2d_conn_hdl_t prev_hdl = s_a2d_active_hdl;
#endif
            s_a2d_active_hdl = a2d->a2d_snk_active_device.conn_hdl;
            ESP_LOGI(BT_AV_TAG, "A2DP rendering [%02x:%02x:%02x:%02x:%02x:%02x], other sources suspended",
                     bda[0], bda[1], bda[2], bda[3], bda[4], bda[5]);
#if !CONFIG_EXAMPLE_A2DP_SINK_USE_EXTERNAL_CODEC
            /* Retune only when the rendered peer changes. The same peer's AUDIO_CFG
             * already configured I2S, and repeating it disables the channel. */
            if (prev_hdl != s_a2d_active_hdl) {
                int idx = bt_app_a2d_peer_find_by_hdl(s_a2d_active_hdl);

                if (idx < 0) {
                    idx = bt_app_a2d_peer_find_by_bda(bda);
                }
                if (idx >= 0 && s_a2d_peers[idx].mcc_valid) {
                    bt_app_a2d_apply_render_mcc(&s_a2d_peers[idx].mcc);
                }
            }
#endif
        } else {
            ESP_LOGI(BT_AV_TAG, "A2DP no source is being rendered");
            s_a2d_active_hdl = ESP_A2D_INVALID_CONN_HDL;
        }
        return;
    }

    if (event == ESP_A2D_AUDIO_CFG_EVT) {
        bt_app_a2d_peer_t *peer = bt_app_a2d_peer_get_or_add(a2d->audio_cfg.conn_hdl,
                                                            a2d->audio_cfg.remote_bda);

        if (peer != NULL) {
            peer->mcc = a2d->audio_cfg.mcc;
            peer->mcc_valid = true;
        }
#if !CONFIG_EXAMPLE_A2DP_SINK_USE_EXTERNAL_CODEC
        /* A single connection never reports SNK_ACTIVE_DEVICE, so the first
         * configuration claims the output. A later peer only caches its mcc. */
        if (s_a2d_active_hdl != ESP_A2D_INVALID_CONN_HDL &&
                a2d->audio_cfg.conn_hdl != s_a2d_active_hdl) {
            ESP_LOGI(BT_AV_TAG, "A2DP audio cfg cached for conn %u, codec %d (not rendered)",
                     (unsigned)a2d->audio_cfg.conn_hdl, a2d->audio_cfg.mcc.type);
            return;
        }
        if (s_a2d_active_hdl == ESP_A2D_INVALID_CONN_HDL) {
            s_a2d_active_hdl = a2d->audio_cfg.conn_hdl;
        }
        bt_app_a2d_apply_render_mcc(&a2d->audio_cfg.mcc);
        return;
#endif
    }

    if (event == ESP_A2D_CONNECTION_STATE_EVT) {
        if (a2d->conn_stat.state == ESP_A2D_CONNECTION_STATE_CONNECTED) {
            bt_app_a2d_peer_get_or_add(a2d->conn_stat.conn_hdl, a2d->conn_stat.remote_bda);
        } else if (a2d->conn_stat.state == ESP_A2D_CONNECTION_STATE_DISCONNECTED) {
#if !CONFIG_EXAMPLE_A2DP_SINK_USE_EXTERNAL_CODEC
            int gone = bt_app_a2d_peer_find_by_bda(a2d->conn_stat.remote_bda);
            /* peer_remove clears the rendered handle, so remember it first. */
            bool rendered_left = (gone >= 0 &&
                                  s_a2d_peers[gone].conn_hdl == s_a2d_active_hdl);
#endif
            bt_app_a2d_peer_remove(a2d->conn_stat.remote_bda);
            if (s_a2d_peer_num > 0) {
#if !CONFIG_EXAMPLE_A2DP_SINK_USE_EXTERNAL_CODEC
                /* The rendered peer left. One link stays up, so the stack
                 * reports neither SNK_ACTIVE_DEVICE nor a new AUDIO_CFG, and
                 * I2S would keep the departed peer's clock. Retune from the
                 * survivor's cached configuration. Disconnecting a peer that
                 * is not rendered must not retune: codec_info_update()
                 * disables the channel that is still playing. */
                if (rendered_left) {
                    for (int i = 0; i < s_a2d_peer_num; i++) {
                        if (!s_a2d_peers[i].mcc_valid) {
                            continue;
                        }
                        s_a2d_active_hdl = s_a2d_peers[i].conn_hdl;
                        bt_app_a2d_apply_render_mcc(&s_a2d_peers[i].mcc);
                        break;
                    }
                }
#endif
                esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
                return;
            }
        }
    }

#if !CONFIG_EXAMPLE_A2DP_SINK_USE_EXTERNAL_CODEC
    bt_a2d_evt_int_codec_hdl(event, param);
#else
    bt_a2d_evt_ext_codec_hdl(event, param);
#endif

    /* the codec handler turns the device invisible on every connection, stay
     * visible as long as a slot is free */
    if (event == ESP_A2D_CONNECTION_STATE_EVT && s_a2d_peer_num < BT_APP_A2D_MAX_PEERS) {
        esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
    }
}
#endif /* BT_APP_A2D_MAX_PEERS > 1 */

static void bt_app_a2d_evt_hdl(uint16_t event, void *param)
{
    esp_a2d_cb_param_t *a2d = (esp_a2d_cb_param_t *)(param);

    switch (event) {
    /* when a2dp init or deinit completed, this event comes */
    case ESP_A2D_PROF_STATE_EVT: {
        if (ESP_A2D_INIT_SUCCESS == a2d->a2d_prof_stat.init_state) {
            ESP_LOGI(BT_AV_TAG, "A2DP PROF STATE: Init Complete");
            bt_app_register_a2dp_sink_seps();
            /* Get the default value of the delay value */
            esp_a2d_sink_get_delay_value();
        } else {
            ESP_LOGI(BT_AV_TAG, "A2DP PROF STATE: Deinit Complete");
        }
        break;
    }
    /* others */
    default:
        ESP_LOGE(BT_AV_TAG, "%s unhandled event: %d", __func__, event);
        break;
    }
}

static void bt_app_a2d_cb(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param)
{
    /* Keep the LCD status in sync with the real BT link / audio state. */
    if (event == ESP_A2D_CONNECTION_STATE_EVT) {
        if (param->conn_stat.state == ESP_A2D_CONNECTION_STATE_CONNECTED)
            s_bt_state = BT_STATE_LINKED;
        else if (param->conn_stat.state == ESP_A2D_CONNECTION_STATE_DISCONNECTED)
            s_bt_state = BT_STATE_WAIT;
    } else if (event == ESP_A2D_AUDIO_STATE_EVT) {
        if (param->audio_stat.state == ESP_A2D_AUDIO_STATE_STARTED)
            s_bt_state = BT_STATE_PLAY;
        else if (param->audio_stat.state == ESP_A2D_AUDIO_STATE_SUSPEND)
            s_bt_state = BT_STATE_LINKED;
    }

    switch (event) {
    case ESP_A2D_PROF_STATE_EVT: {
        bt_app_work_dispatch(bt_app_a2d_evt_hdl, event, param, sizeof(esp_a2d_cb_param_t), NULL, NULL);
        break;
    }
    case ESP_A2D_SNK_PSC_CFG_EVT:
    case ESP_A2D_SNK_SET_DELAY_VALUE_EVT:
    case ESP_A2D_SNK_GET_DELAY_VALUE_EVT: {
        bt_app_work_dispatch(bt_a2d_evt_def_hdl, event, param, sizeof(esp_a2d_cb_param_t), NULL, NULL);
        break;
    }
    case ESP_A2D_CONNECTION_STATE_EVT:
    case ESP_A2D_AUDIO_STATE_EVT:
    case ESP_A2D_AUDIO_CFG_EVT:
    case ESP_A2D_SEP_REG_STATE_EVT: {
        bt_app_work_dispatch(bt_app_a2d_ext_hdl, event, param, sizeof(esp_a2d_cb_param_t), NULL, NULL);
        break;
    }
    default:
        ESP_LOGE(BT_AV_TAG, "Invalid A2DP event: %d", event);
        break;
    }
}

static void bt_app_a2d_audio_data_cb(esp_a2d_conn_hdl_t conn_hdl, esp_a2d_audio_buff_t *audio_buf)
{
    if (audio_buf == NULL || audio_buf->data == NULL || audio_buf->data_len == 0) {
        if (audio_buf != NULL) esp_a2d_audio_buff_free(audio_buf);
        return;
    }
    if (s_a2d_active_hdl != 0 && conn_hdl != s_a2d_active_hdl) {
        esp_a2d_audio_buff_free(audio_buf);
        return;
    }
    if (!s_a2dp_raw_started) {
        esp_a2d_audio_buff_free(audio_buf);
        return;
    }
    if (++s_a2dp_raw_pkt_cnt % 100 == 0) {
        ESP_LOGI(BT_AV_TAG, "Undecoded audio package count: %" PRIu32, s_a2dp_raw_pkt_cnt);
    }
    if (xQueueSend(s_a2dp_raw_q, &audio_buf, 0) != pdTRUE) {
        ESP_LOGW(BT_AV_TAG, "raw queue full, drop packet");
        esp_a2d_audio_buff_free(audio_buf);
    }
}

static void bt_app_avrc_ct_evt_hdl(uint16_t event, void *param)
{
    esp_avrc_ct_cb_param_t *rc = (esp_avrc_ct_cb_param_t *)(param);

    switch (event) {
    case ESP_AVRC_CT_CONNECTION_STATE_EVT: {
        bt_avrc_common_ct_evt_def_hdl(event, param);
        if (rc->conn_stat.connected) {
            bt_avrc_common_ct_get_peer_rn_cap();
            request_track_metadata();
        } else {
            bt_avrc_common_ct_set_peer_rn_cap(0);
        }
        break;
    }
    case ESP_AVRC_CT_GET_RN_CAPABILITIES_RSP_EVT: {
        bt_avrc_common_ct_evt_def_hdl(event, param);
        bt_avrc_common_ct_set_peer_rn_cap(rc->get_rn_caps_rsp.evt_set.bits);
        bt_avrc_common_ct_rn_track_changed();
        bt_avrc_common_ct_rn_play_status_changed();
        bt_avrc_common_ct_rn_play_pos_changed();
        break;
    }
    case ESP_AVRC_CT_CHANGE_NOTIFY_EVT: {
        bt_avrc_common_ct_evt_def_hdl(event, param);
        bt_avrc_common_ct_notify_evt_handler(rc->change_ntf.event_id, &rc->change_ntf.event_parameter);
        if (rc->change_ntf.event_id == ESP_AVRC_RN_TRACK_CHANGE) {
            /* Deferred clear: many Apps emit TRACK_CHANGE for EVERY lyric line.
               Never clear s_lyric / s_lyric_mode here -- a TITLE-only lyric
               line would be dropped. A REAL song change is detected in
               commit_meta_pair's normal-frame branch, which clears the lyric. */
            g_lyric_reset = 1;
            pend_title[0] = pend_artist[0] = 0;
            song_pending = 1;
            request_track_metadata();
        }
        break;
    }
    case ESP_AVRC_CT_METADATA_RSP_EVT: {
        store_metadata(rc->meta_rsp.attr_id, rc->meta_rsp.attr_text, rc->meta_rsp.attr_length);
        bt_avrc_common_ct_evt_def_hdl(event, param);
        break;
    }
    default:
        bt_avrc_common_ct_evt_def_hdl(event, param);
        break;
    }
}

static void bt_app_rc_ct_cb(esp_avrc_ct_cb_event_t event, esp_avrc_ct_cb_param_t *param)
{
    switch (event) {
    case ESP_AVRC_CT_CONNECTION_STATE_EVT:
    case ESP_AVRC_CT_PASSTHROUGH_RSP_EVT:
    case ESP_AVRC_CT_CHANGE_NOTIFY_EVT:
    case ESP_AVRC_CT_METADATA_RSP_EVT:
    case ESP_AVRC_CT_REMOTE_FEATURES_EVT:
    case ESP_AVRC_CT_GET_RN_CAPABILITIES_RSP_EVT:
    case ESP_AVRC_CT_PROF_STATE_EVT: {
        if (!bt_app_work_dispatch(bt_app_avrc_ct_evt_hdl, event, param, sizeof(esp_avrc_ct_cb_param_t), NULL, NULL)) {
            ESP_LOGE(BT_RC_CT_TAG, "CT event %d dispatch failed", event);
        }
        break;
    }
    default:
        ESP_LOGE(BT_RC_CT_TAG, "Invalid AVRC event: %d", event);
        break;
    }
}

static void bt_app_rc_tg_cb(esp_avrc_tg_cb_event_t event, esp_avrc_tg_cb_param_t *param)
{
    switch (event) {
    case ESP_AVRC_TG_CONNECTION_STATE_EVT:
    case ESP_AVRC_TG_REMOTE_FEATURES_EVT:
    case ESP_AVRC_TG_PASSTHROUGH_CMD_EVT:
    case ESP_AVRC_TG_SET_ABSOLUTE_VOLUME_CMD_EVT:
    case ESP_AVRC_TG_REGISTER_NOTIFICATION_EVT:
    case ESP_AVRC_TG_SET_PLAYER_APP_VALUE_EVT:
    case ESP_AVRC_TG_PROF_STATE_EVT: {
        if (!bt_app_work_dispatch(bt_avrc_common_tg_evt_def_hdl, event, param, sizeof(esp_avrc_tg_cb_param_t), NULL, NULL)) {
            ESP_LOGE(BT_RC_TG_TAG, "TG event %d dispatch failed", event);
        }
        break;
    }
    default:
        ESP_LOGE(BT_RC_TG_TAG, "Invalid AVRC event: %d", event);
        break;
    }
}

static void bt_av_hdl_stack_evt(uint16_t event, void *p_param)
{
    ESP_LOGD(BT_AV_TAG, "%s event: %d", __func__, event);

    switch (event) {
    /* when do the stack up, this event comes */
    case BT_APP_EVT_STACK_UP: {
        bt_disp_init();
        xTaskCreate(disp_task, "disp", 4096, NULL, 1, NULL);
        esp_bt_gap_set_device_name(local_device_name);
        esp_bt_dev_register_callback(bt_app_dev_cb);
        esp_bt_gap_register_callback(bt_app_gap_cb);

        /* AVRCP must be initialized before A2DP, otherwise the stack
         * enables A2DP without AVRCP and rejects the peer's AVCTP (PSM 23). */
        esp_avrc_ct_register_callback(bt_app_rc_ct_cb);
        assert(esp_avrc_ct_init() == ESP_OK);
        esp_avrc_tg_register_callback(bt_app_rc_tg_cb);
        assert(esp_avrc_tg_init() == ESP_OK);

        esp_avrc_rn_evt_cap_mask_t evt_set = {0};
        esp_avrc_rn_evt_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_SET, &evt_set, ESP_AVRC_RN_VOLUME_CHANGE);
        assert(esp_avrc_tg_set_rn_evt_cap(&evt_set) == ESP_OK);

        esp_a2d_register_callback(&bt_app_a2d_cb);
        assert(esp_a2d_sink_init() == ESP_OK);

#if !CONFIG_EXAMPLE_A2DP_SINK_USE_EXTERNAL_CODEC
        esp_a2d_sink_register_data_callback(bt_app_a2d_data_cb);
#else
        esp_a2d_sink_register_audio_data_callback(bt_app_a2d_audio_data_cb);
#endif

        /* Get local device name */
        esp_bt_gap_get_device_name();

        /* set discoverable and connectable mode, wait to be connected */
        esp_bt_gap_set_scan_mode(ESP_BT_CONNECTABLE, ESP_BT_GENERAL_DISCOVERABLE);
        break;
    }
    /* others */
    default:
        ESP_LOGE(BT_AV_TAG, "%s unhandled event: %d", __func__, event);
        break;
    }
}

/*******************************
 * MAIN ENTRY POINT
 ******************************/

void app_main(void)
{
    ESP_ERROR_CHECK(bredr_app_common_init());

    bt_app_task_start_up();
    /* bluetooth device name, connection mode and profile set up */
    bt_app_work_dispatch(bt_av_hdl_stack_evt, BT_APP_EVT_STACK_UP, NULL, 0, NULL, NULL);
}
