#pragma once
#include <stdbool.h>
#include <stdint.h>

void lcd_ui_init(void);
void lcd_ui_set_bt_state(const char *state);
void lcd_ui_update_meta(const char *title, const char *artist,
                        const char *lyric, bool reset_scroll);
void lcd_ui_set_volume(uint8_t volume_percent);
