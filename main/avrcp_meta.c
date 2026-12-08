#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <assert.h>
#include "esp_log.h"
#include "esp_avrc_api.h"
#include "bt_app_core_utils.h"
#include "avrcp_utils_tags.h"
#include "avrcp_common_utils.h"
#include "lcd_ui.h"
#include "audio_out.h"

static char s_title[160] = "";
static char s_artist[160] = "";
static char s_lyric[160] = "";
static char pend_title[160] = "";
static char pend_artist[160] = "";
static int song_pending = 0;
static volatile int g_lyric_reset = 0;
static int s_lyric_mode = 0;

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
    if (!sep) { sep = strrchr(a, '-');    sep_kind = sep ? 3 : 0; }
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
    lcd_ui_update_meta(s_title, s_artist, s_lyric, g_lyric_reset);
    g_lyric_reset = 0;
    pend_title[0] = pend_artist[0] = 0;
}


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
            lcd_ui_update_meta(s_title, s_artist, s_lyric, true);
        }
        snprintf(pend_title, sizeof(pend_title), "%s", buf);
        commit_meta_pair();
    } else if (id == ESP_AVRC_MD_ATTR_ARTIST) {
        snprintf(pend_artist, sizeof(pend_artist), "%s", buf);
        commit_meta_pair();
    }
    /* ALBUM (id=4) ignored: usually garbled on these phones. */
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


/* Handle AVRCP absolute volume ourselves: IDF's avrcp_common_utils only
   logs the command and never applies it, leaving I2S at full scale. */
static void bt_app_avrc_tg_vol_evt_hdl(uint16_t event, void *param)
{
    esp_avrc_tg_cb_param_t *rc = (esp_avrc_tg_cb_param_t *)param;

    switch (event) {
    case ESP_AVRC_TG_SET_ABSOLUTE_VOLUME_CMD_EVT: {
        uint8_t vol = rc->set_abs_vol.volume;
        audio_out_set_volume(vol);
        break;
    }
    case ESP_AVRC_TG_PASSTHROUGH_CMD_EVT: {
        /* Keep the IDF logging handler, then apply VOL_UP/VOL_DOWN locally
           for phones that use passthrough instead of absolute volume. */
        bt_avrc_common_tg_evt_def_hdl(event, param);
        uint8_t key = rc->psth_cmd.key_code;
        if (key == ESP_AVRC_PT_CMD_VOL_UP || key == ESP_AVRC_PT_CMD_VOL_DOWN) {
            int vol = (int)audio_out_get_volume();
            vol += (key == ESP_AVRC_PT_CMD_VOL_UP) ? 8 : -8;
            if (vol < 0) vol = 0;
            if (vol > 0x7f) vol = 0x7f;
            audio_out_set_volume((uint8_t)vol);
        }
        break;
    }
    case ESP_AVRC_TG_REGISTER_NOTIFICATION_EVT: {
        if (rc->reg_ntf.event_id == ESP_AVRC_RN_VOLUME_CHANGE) {
            esp_avrc_rn_param_t rn = {.volume = audio_out_get_volume()};
            esp_err_t err = esp_avrc_tg_send_rn_rsp(
                ESP_AVRC_RN_VOLUME_CHANGE, ESP_AVRC_RN_RSP_INTERIM, &rn);
            ESP_LOGI(BT_RC_TG_TAG, "volume notify interim, vol=%d, err=%d",
                     (int)rn.volume, (int)err);
        }
        break;
    }
    default:
        break;
    }
}

static void bt_app_rc_tg_cb(esp_avrc_tg_cb_event_t event, esp_avrc_tg_cb_param_t *param)
{
    switch (event) {
    case ESP_AVRC_TG_SET_ABSOLUTE_VOLUME_CMD_EVT:
    case ESP_AVRC_TG_REGISTER_NOTIFICATION_EVT:
    case ESP_AVRC_TG_PASSTHROUGH_CMD_EVT: {
        if (!bt_app_work_dispatch(bt_app_avrc_tg_vol_evt_hdl, event, param, sizeof(esp_avrc_tg_cb_param_t), NULL, NULL)) {
            ESP_LOGE(BT_RC_TG_TAG, "TG volume event %d dispatch failed", event);
        }
        break;
    }
    case ESP_AVRC_TG_CONNECTION_STATE_EVT:
    case ESP_AVRC_TG_REMOTE_FEATURES_EVT:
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

void avrcp_meta_init(void)
{
    esp_avrc_ct_register_callback(bt_app_rc_ct_cb);
    assert(esp_avrc_ct_init() == ESP_OK);
    esp_avrc_tg_register_callback(bt_app_rc_tg_cb);
    assert(esp_avrc_tg_init() == ESP_OK);

    esp_avrc_rn_evt_cap_mask_t evt_set = {0};
    esp_avrc_rn_evt_bit_mask_operation(ESP_AVRC_BIT_MASK_OP_SET, &evt_set, ESP_AVRC_RN_VOLUME_CHANGE);
    assert(esp_avrc_tg_set_rn_evt_cap(&evt_set) == ESP_OK);
}
