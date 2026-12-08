#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_a2dp_api.h"

void audio_out_open(void);
void audio_out_start(void);
void audio_out_stop(void);
void audio_out_close(void);
void audio_out_apply_mcc(const esp_a2d_mcc_t *mcc);
size_t audio_out_write(const uint8_t *data, size_t size);

/* AVRCP absolute volume: 0 = mute, 127 = full scale. */
void audio_out_set_volume(uint8_t vol);
uint8_t audio_out_get_volume(void);
