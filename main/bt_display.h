#ifndef BT_DISPLAY_H
#define BT_DISPLAY_H

#include <stdint.h>
#include "driver/spi_master.h"
#include "driver/gpio.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define LCD_W 160
#define LCD_H 80

#define RGB(r,g,b) ((((r)&0xF8)<<8)|(((g)&0xFC)<<3)|((b)>>3))
#define C_BLACK  RGB(0,0,0)
#define C_WHITE  RGB(255,255,255)
#define C_GREEN  RGB(0,255,0)
#define C_RED    RGB(255,0,0)
#define C_YELLOW RGB(255,255,0)
#define C_CYAN   RGB(0,255,255)
#define C_BLUE   RGB(0,0,255)

void bt_disp_init(void);
void bt_disp_fill(uint16_t color);
void bt_disp_rect(int x, int y, int w, int h, uint16_t color);
int  bt_disp_text_utf8(const char* s, int x, int y, uint16_t color);
int  bt_disp_text_width_utf8(const char* s);
void bt_disp_show(void);

#endif
