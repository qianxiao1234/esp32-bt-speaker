#include "audio_out.h"
#include "audio_sink_service.h"
#include "lcd_ui.h"
#include "esp_log.h"

/* AVRCP absolute volume is 0..127. K40 never sends absolute volume and
   outputs near full-scale PCM (one volume notch already very loud), so the
   fallback default is -6 dB. Change to 0x7f to restore full scale, or let
   a phone that supports AVRCP absolute volume override it at runtime. */
#ifndef DEFAULT_VOLUME_7BIT
#define DEFAULT_VOLUME_7BIT 0x5a
#endif

static volatile uint8_t s_volume = DEFAULT_VOLUME_7BIT;

static uint32_t volume_factor_q16(void)
{
    uint32_t v = s_volume;
    /* Squared curve: finer low-end control, exactly 1.0 at 0x7f. */
    return (v * v * 65536u) / (0x7f * 0x7f);
}

void audio_out_set_volume(uint8_t vol)
{
    if (vol > 0x7f) vol = 0x7f;
    s_volume = vol;
    int pct = (int)vol * 100 / 0x7f;
    lcd_ui_set_volume((uint8_t)pct);
    ESP_LOGI("VOL", "volume set to %d%% (AVRCP %d)", pct, (int)vol);
}

uint8_t audio_out_get_volume(void) { return s_volume; }

void audio_out_open(void)
{
    lcd_ui_set_volume((uint8_t)((uint32_t)s_volume * 100 / 0x7f));
    audio_sink_srv_open();
}
void audio_out_start(void) { audio_sink_srv_start(); }
void audio_out_stop(void) { audio_sink_srv_stop(); }
void audio_out_close(void) { audio_sink_srv_close(); }

void audio_out_apply_mcc(const esp_a2d_mcc_t *mcc)
{
    audio_sink_srv_codec_info_update((esp_a2d_mcc_t *)mcc);
}

size_t audio_out_write(const uint8_t *data, size_t size)
{
    /* Decoder output is 16-bit signed little-endian PCM. Apply software
       volume in place before handing it to the I2S ring buffer. */
    if (data != NULL && s_volume < 0x7f && size >= 2) {
        uint32_t factor = volume_factor_q16();
        int16_t *pcm = (int16_t *)data;
        size_t samples = size / sizeof(int16_t);
        for (size_t i = 0; i < samples; i++) {
            pcm[i] = (int16_t)(((int32_t)pcm[i] * (int32_t)factor) >> 16);
        }
    }
    return audio_sink_srv_data_output(data, size);
}
