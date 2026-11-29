/*
 * SPDX-FileCopyrightText: 2025-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#include <stdio.h>
#include <string.h>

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
#if !CONFIG_EXAMPLE_A2DP_SINK_USE_EXTERNAL_CODEC
#include "a2dp_sink_int_codec_utils.h"
#include "audio_sink_service.h"
#else
#include "a2dp_sink_ext_codec_utils.h"
#endif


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

/* Find any dash-like separator regardless of App:
   ASCII '-' (0x2D), en/em dash U+2013/2014 (E2 80 93/94), fullwidth '－'
   (EF BC 8D). Returns pointer to first match and its byte length. */
static char* find_dash(char* str, int* seplen)
{
    size_t len = strlen(str);
    for (size_t i = 0; i < len; ) {
        unsigned char c = (unsigned char)str[i];
        if (c == '-') { *seplen = 1; return str + i; }
        if (i + 2 < len && c == 0xE2 && (unsigned char)str[i+1] == 0x80 &&
            ((unsigned char)str[i+2] == 0x93 || (unsigned char)str[i+2] == 0x94)) {
            *seplen = 3; return str + i;
        }
        if (i + 2 < len && c == 0xEF && (unsigned char)str[i+1] == 0xBC &&
            (unsigned char)str[i+2] == 0x8D) { *seplen = 3; return str + i; }
        if      (c < 0x80)           i += 1;
        else if ((c & 0xE0) == 0xC0) i += 2;
        else if ((c & 0xF0) == 0xE0) i += 3;
        else if ((c & 0xF8) == 0xF0) i += 4;
        else                         i += 1;
    }
    *seplen = 0;
    return NULL;
}

/* Trim leading/trailing ASCII spaces in place; return trimmed pointer. */
static char* trim_sp(char* s)
{
    while (*s == ' ') s++;
    char* e = s + strlen(s);
    while (e > s && *(e-1) == ' ') *(--e) = 0;
    return s;
}

static void commit_meta_pair(void)
{
    /* Only commit when both attributes have arrived; otherwise a lyric
       TITLE could be shown alone before its ARTIST partner arrives. */
    if (!pend_title[0] || !pend_artist[0]) return;

    /* Lyric frames pack "song/singer" into ARTIST (TITLE = lyric line).
       Universal split: find any dash, take both sides, strip spaces.
       Direction rule (covers all observed Apps):
         leading dash (" - singer - song", Salt) -> singer FIRST
         tight dash   ("singer-song", Kugou)     -> singer FIRST
         spaced dash  ("song - singer", NetEase) -> song FIRST
         em/en dash   ("song — singer", Qishui)  -> song FIRST
       Song/artist are rewritten only on track change -- never per lyric line. */
    int seplen = 0;
    char* sep = find_dash(pend_artist, &seplen);
    if (sep) {
        s_lyric_mode = 1;  /* from now TITLE alone is a lyric line */
        snprintf(s_lyric, sizeof(s_lyric), "%s", pend_title);
        g_lyric_reset = 1;
        if (song_pending || !s_title[0] || !s_artist[0]) {
            song_pending = 0;

            /* Leading dash? (everything before it is spaces) */
            int leading = 1;
            for (char* q = pend_artist; q < sep; q++)
                if (*q != ' ') { leading = 0; break; }

            char* a; char* b; int singer_first;
            if (leading) {
                /* Skip the leading dash, split at the NEXT one (Salt) */
                *sep = 0;
                int len2 = 0;
                char* rest = sep + seplen;
                char* sep2 = find_dash(rest, &len2);
                if (sep2) { *sep2 = 0; b = trim_sp(sep2 + len2); }
                else      { b = NULL; }
                a = trim_sp(rest);
                singer_first = 1;
            } else {
                /* Tight dash (no space on either side) => singer first */
                int tight = ((sep > pend_artist && *(sep-1) != ' ') ||
                             (*(sep+seplen) != ' ' && *(sep+seplen) != 0));
                *sep = 0;
                a = trim_sp(pend_artist);
                b = trim_sp(sep + seplen);
                singer_first = tight;
            }
            if (a[0] && b && b[0]) {
                if (singer_first) {
                    snprintf(s_artist, sizeof(s_artist), "%s", a);
                    snprintf(s_title,  sizeof(s_title),  "%s", b);
                } else {
                    snprintf(s_title,  sizeof(s_title),  "%s", a);
                    snprintf(s_artist, sizeof(s_artist), "%s", b);
                }
            }
        }
    } else {
        /* Normal frame: TITLE = song, ARTIST = singer. */
        s_lyric_mode = 0;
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
                if (g_lyric_reset) { lyric_off = 0; g_lyric_reset = 0; }
                int w = bt_disp_text_width_utf8(s_lyric);
                if (w > LCD_W - 4) {
                    /* Scroll left until the last char is right-aligned, then STOP.
                       Speed grows with length so long lines don't crawl. */
                    int off_max = w - (LCD_W - 4);
                    if (lyric_off > off_max) lyric_off = off_max;
                    int speed = 1 + w / 100;   /* ~3px @200, ~5px @400 */
                    bt_disp_text_utf8(s_lyric, 2 - lyric_off, ypos[2], cols[2]);
                    if (lyric_off < off_max) lyric_off += speed;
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
            /* Lyric mode: TITLE is the current lyric line. Display it NOW,
               do not wait for ARTIST -- that frame can be missing/garbled
               and would drop this line entirely. */
            snprintf(s_lyric, sizeof(s_lyric), "%s", buf);
            g_lyric_reset = 1;
            pend_title[0] = 0;
            return;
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

/********************************
 * STATIC FUNCTION DECLARATIONS
 *******************************/

/* Device callback function */
static void bt_app_dev_cb(esp_bt_dev_cb_event_t event, esp_bt_dev_cb_param_t *param);

/* GAP callback function */
static void bt_app_gap_cb(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param);

/* callback function for A2DP sink */
static void bt_app_a2d_cb(esp_a2d_cb_event_t event, esp_a2d_cb_param_t *param);

#if !CONFIG_EXAMPLE_A2DP_SINK_USE_EXTERNAL_CODEC
/* callback function for A2DP sink audio data stream */
static void bt_app_a2d_data_cb(const uint8_t *data, uint32_t len);
#else
/* callback function for A2DP sink undecoded audio data */
static void bt_app_a2d_audio_data_cb(esp_a2d_conn_hdl_t conn_hdl, esp_a2d_audio_buff_t *audio_buf);
#endif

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
#if CONFIG_EXAMPLE_A2DP_SINK_USE_EXTERNAL_CODEC
            esp_a2d_mcc_t mcc = {0};
            mcc.type = ESP_A2D_MCT_SBC;
            mcc.cie.sbc_info.samp_freq = ESP_A2D_SBC_CIE_SF_16K |
                                         ESP_A2D_SBC_CIE_SF_32K |
                                         ESP_A2D_SBC_CIE_SF_44K |
                                         ESP_A2D_SBC_CIE_SF_48K;
            mcc.cie.sbc_info.ch_mode = ESP_A2D_SBC_CIE_CH_MODE_MONO |
                                       ESP_A2D_SBC_CIE_CH_MODE_DUAL_CHANNEL |
                                       ESP_A2D_SBC_CIE_CH_MODE_STEREO |
                                       ESP_A2D_SBC_CIE_CH_MODE_JOINT_STEREO;
            mcc.cie.sbc_info.block_len = ESP_A2D_SBC_CIE_BLOCK_LEN_4 |
                                         ESP_A2D_SBC_CIE_BLOCK_LEN_8 |
                                         ESP_A2D_SBC_CIE_BLOCK_LEN_12 |
                                         ESP_A2D_SBC_CIE_BLOCK_LEN_16;
            mcc.cie.sbc_info.num_subbands = ESP_A2D_SBC_CIE_NUM_SUBBANDS_4 | ESP_A2D_SBC_CIE_NUM_SUBBANDS_8;
            mcc.cie.sbc_info.alloc_mthd = ESP_A2D_SBC_CIE_ALLOC_MTHD_SNR | ESP_A2D_SBC_CIE_ALLOC_MTHD_LOUDNESS;
            mcc.cie.sbc_info.max_bitpool = 250;
            mcc.cie.sbc_info.min_bitpool = 2;
            ESP_ERROR_CHECK(esp_a2d_sink_register_stream_endpoint(0, &mcc));
#endif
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
    case ESP_A2D_SEP_REG_STATE_EVT:
    case ESP_A2D_SNK_ACTIVE_DEVICE_EVT:
#if BT_APP_A2D_MAX_PEERS > 1
    {
        bt_app_work_dispatch(bt_app_a2d_multi_evt_hdl, event, param, sizeof(esp_a2d_cb_param_t), NULL, NULL);
        break;
    }
#else
    {
        if (event == ESP_A2D_SNK_ACTIVE_DEVICE_EVT) {
            break;
        }
#if !CONFIG_EXAMPLE_A2DP_SINK_USE_EXTERNAL_CODEC
        bt_app_work_dispatch(bt_a2d_evt_int_codec_hdl, event, param, sizeof(esp_a2d_cb_param_t), NULL, NULL);
#else
        bt_app_work_dispatch(bt_a2d_evt_ext_codec_hdl, event, param, sizeof(esp_a2d_cb_param_t), NULL, NULL);
#endif
        break;
    }
#endif
    default:
        ESP_LOGE(BT_AV_TAG, "Invalid A2DP event: %d", event);
        break;
    }
}

#if !CONFIG_EXAMPLE_A2DP_SINK_USE_EXTERNAL_CODEC
static void bt_app_a2d_data_cb(const uint8_t *data, uint32_t len)
{
    bt_a2d_data_hdl(data, len);
}
#else
static void bt_app_a2d_audio_data_cb(esp_a2d_conn_hdl_t conn_hdl, esp_a2d_audio_buff_t *audio_buf)
{
    bt_a2d_audio_data_hdl(conn_hdl, audio_buf);
}
#endif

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
            /* Drop previous song's info before asking for the new one */
            /* Keep previous song/artist on screen until new metadata arrives,
               otherwise the display falls back to "BT PLAY" for a moment. */
            s_lyric[0] = 0;
            s_lyric_mode = 0;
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
