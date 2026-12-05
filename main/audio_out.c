#include "audio_out.h"
#include "audio_sink_service.h"

void audio_out_open(void) { audio_sink_srv_open(); }
void audio_out_start(void) { audio_sink_srv_start(); }
void audio_out_stop(void) { audio_sink_srv_stop(); }
void audio_out_close(void) { audio_sink_srv_close(); }

void audio_out_apply_mcc(const esp_a2d_mcc_t *mcc)
{
    audio_sink_srv_codec_info_update((esp_a2d_mcc_t *)mcc);
}

size_t audio_out_write(const uint8_t *data, size_t size)
{
    return audio_sink_srv_data_output(data, size);
}
