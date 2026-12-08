#include "bt_display.h"
#include "esp_partition.h"
#include "esp_log.h"
#include <string.h>
#include <stdio.h>

/* ST7735S 160x80, same pins as previous clock project */
#define PIN_SCK  18
#define PIN_MOSI 23
#define PIN_DC   21
#define PIN_RST  19
#define PIN_CS   5
#define PIN_BL   22
#define XOFF 1
#define YOFF 26
#define MADCTL 0x68

static const char* TAG = "DISP";
static spi_device_handle_t spi;
static uint16_t* fb;
static uint16_t* txfb;
static const esp_partition_t* hzk_part;

static void cmd(uint8_t c, const uint8_t* data, size_t len)
{
    spi_transaction_t t;
    gpio_set_level(PIN_DC, 0); gpio_set_level(PIN_CS, 0);
    memset(&t, 0, sizeof(t)); t.length = 8; t.tx_buffer = &c;
    spi_device_transmit(spi, &t);
    if (data && len) {
        gpio_set_level(PIN_DC, 1);
        memset(&t, 0, sizeof(t)); t.length = len * 8; t.tx_buffer = data;
        spi_device_transmit(spi, &t);
    }
    gpio_set_level(PIN_CS, 1);
}
static void ms(int n) { vTaskDelay(pdMS_TO_TICKS(n)); }

void bt_disp_init(void)
{
    fb = heap_caps_malloc(LCD_W * LCD_H * 2, MALLOC_CAP_DMA);
    if (!fb) fb = heap_caps_malloc(LCD_W * LCD_H * 2, MALLOC_CAP_8BIT);
    txfb = heap_caps_malloc(LCD_W * LCD_H * 2, MALLOC_CAP_DMA);
    if (!txfb) txfb = heap_caps_malloc(LCD_W * LCD_H * 2, MALLOC_CAP_8BIT);
    memset(fb, 0, LCD_W * LCD_H * 2);

    gpio_config_t io = {
        .pin_bit_mask = (1ULL<<PIN_DC)|(1ULL<<PIN_RST)|(1ULL<<PIN_CS)|(1ULL<<PIN_BL),
        .mode = GPIO_MODE_OUTPUT, .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE, .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io);

    spi_bus_config_t bus = {
        .mosi_io_num = PIN_MOSI, .miso_io_num = -1, .sclk_io_num = PIN_SCK,
        .quadwp_io_num = -1, .quadhd_io_num = -1,
        .max_transfer_sz = LCD_W * LCD_H * 2 + 16,
    };
    spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO);
    spi_device_interface_config_t dev = {
        .clock_speed_hz = 20*1000*1000, .mode = 0, .spics_io_num = -1, .queue_size = 4,
    };
    spi_bus_add_device(SPI2_HOST, &dev, &spi);

    hzk_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x50, "hzk");
    if (!hzk_part) ESP_LOGE(TAG, "HZK partition not found");
    else ESP_LOGI(TAG, "HZK partition: size=%d", (int)hzk_part->size);

    gpio_set_level(PIN_BL, 1);
    gpio_set_level(PIN_RST, 1); ms(20);
    gpio_set_level(PIN_RST, 0); ms(20);
    gpio_set_level(PIN_RST, 1); ms(120);

    cmd(0x01, NULL, 0); ms(120);
    cmd(0x11, NULL, 0); ms(120);
    const uint8_t b1[]={0x01,0x2c,0x2d}; cmd(0xB1,b1,3);
    const uint8_t b2[]={0x01,0x2c,0x2d}; cmd(0xB2,b2,3);
    const uint8_t b3[]={0x01,0x2c,0x2d,0x01,0x2c,0x2d}; cmd(0xB3,b3,6);
    const uint8_t b4[]={0x07}; cmd(0xB4,b4,1);
    const uint8_t c0[]={0xa2,0x02,0x84}; cmd(0xC0,c0,3);
    const uint8_t c1[]={0xc5}; cmd(0xC1,c1,1);
    const uint8_t c2[]={0x0a,0x00}; cmd(0xC2,c2,2);
    const uint8_t c3[]={0x8a,0x2a}; cmd(0xC3,c3,2);
    const uint8_t c4[]={0x8a,0xee}; cmd(0xC4,c4,2);
    const uint8_t c5[]={0x0e}; cmd(0xC5,c5,1);
    cmd(0x21,NULL,0);   /* INVON：这块 0.96 屏需要颜色反转 */
    const uint8_t mad[]={MADCTL}; cmd(0x36,mad,1);
    const uint8_t col[]={0x05}; cmd(0x3A,col,1);
    const uint8_t e0[]={0x02,0x1c,0x07,0x12,0x37,0x32,0x29,0x2d,0x29,0x25,0x2b,0x39,0x00,0x01,0x03,0x10}; cmd(0xE0,e0,16);
    const uint8_t e1[]={0x03,0x1d,0x07,0x06,0x2e,0x2c,0x29,0x2d,0x2e,0x2e,0x37,0x3f,0x00,0x00,0x02,0x10}; cmd(0xE1,e1,16);
    cmd(0x13,NULL,0); ms(10);
    cmd(0x29,NULL,0); ms(100);
}

void bt_disp_fill(uint16_t color)
{
    for (int i = 0; i < LCD_W*LCD_H; i++) fb[i] = color;
}
static void pixel(int x, int y, uint16_t c)
{
    if (x<0||x>=LCD_W||y<0||y>=LCD_H) return;
    fb[y*LCD_W+x] = c;
}

void bt_disp_rect(int x, int y, int w, int h, uint16_t color)
{
    for (int yy = y; yy < y + h; yy++) {
        for (int xx = x; xx < x + w; xx++) pixel(xx, yy, color);
    }
}

/* Advance width: narrow (ASCII/Latin/punctuation) = 8px, CJK = 16px.
   Unifont renders both in a 16px-tall cell, so text stays equal height. */
static int cp_advance(uint32_t cp)
{
    return (cp >= 0x20 && cp < 0x2E80) ? 8 : 16;
}

/* Draw one 16x16 glyph by Unicode codepoint directly from the font
   partition. Offset = codepoint * 32; coverage U+0000..U+FFFF (full BMP). */
static int draw_cp(uint32_t cp, int x, int y, uint16_t color)
{
    int adv = cp_advance(cp);
    if (!hzk_part || cp < 0x20 || cp >= 0x10000) return adv;  /* blank advance */
    uint8_t buf[32];
    if (esp_partition_read(hzk_part, cp * 32, buf, 32) != ESP_OK) return adv;
    for (int row=0; row<16; row++) {
        uint8_t hi=buf[row*2], lo=buf[row*2+1];
        for (int col=0; col<8; col++) {
            if (hi & (1<<(7-col))) pixel(x+col, y+row, color);
            if (lo & (1<<(7-col))) pixel(x+8+col, y+row, color);
        }
    }
    return adv;
}

/* Decode UTF-8 -> Unicode and draw each glyph. Fixed 16px advance keeps all
   characters (ASCII, CJK, 《》（）—… etc.) on the same baseline and height. */
int bt_disp_text_utf8(const char* s, int x, int y, uint16_t color)
{
    const uint8_t* p = (const uint8_t*)s;
    int cx = x;
    while (*p) {
        uint32_t cp = 0; int len = 0;
        if      (*p < 0x80)        { cp = *p;                                         len=1; }
        else if ((*p&0xE0)==0xC0)  { cp = ((*p&0x1F)<<6)|(p[1]&0x3F);                 len=2; }
        else if ((*p&0xF0)==0xE0)  { cp = ((*p&0x0F)<<12)|((p[1]&0x3F)<<6)|(p[2]&0x3F); len=3; }
        else if ((*p&0xF8)==0xF0)  { cp = ((*p&0x07)<<18)|((p[1]&0x3F)<<12)|
                                           ((p[2]&0x3F)<<6)|(p[3]&0x3F);             len=4; }
        else { p++; continue; }
        cx += draw_cp(cp, cx, y, color);
        p += len;
        if (cx > LCD_W + 8) break;  /* allow last glyph to reach right edge */
    }
    return cx-x;
}

/* Pixel width: advance depends on codepoint (narrow 8px / wide 16px). */
int bt_disp_text_width_utf8(const char* s)
{
    const uint8_t* p = (const uint8_t*)s;
    int w = 0;
    while (*p) {
        uint32_t cp = 0; int len = 1;
        if      (*p < 0x80)       { cp = *p;                                          len=1; }
        else if ((*p&0xE0)==0xC0) { cp = ((*p&0x1F)<<6)|(p[1]&0x3F);                  len=2; }
        else if ((*p&0xF0)==0xE0) { cp = ((*p&0x0F)<<12)|((p[1]&0x3F)<<6)|(p[2]&0x3F); len=3; }
        else if ((*p&0xF8)==0xF0) { cp = ((*p&0x07)<<18)|((p[1]&0x3F)<<12)|
                                          ((p[2]&0x3F)<<6)|(p[3]&0x3F);              len=4; }
        w += cp_advance(cp);
        p += len;
    }
    return w;
}

void bt_disp_show(void)
{
    for (int i=0;i<LCD_W*LCD_H;i++) {
        uint16_t c=fb[i];
        txfb[i]=(c>>8)|(c<<8);
    }
    cmd(0x2A,(const uint8_t[]){0,XOFF,0,XOFF+LCD_W-1},4);
    cmd(0x2B,(const uint8_t[]){0,YOFF,0,YOFF+LCD_H-1},4);
    cmd(0x2C,NULL,0);
    gpio_set_level(PIN_DC,1); gpio_set_level(PIN_CS,0);
    spi_transaction_t t; memset(&t,0,sizeof(t));
    t.length=LCD_W*LCD_H*16; t.tx_buffer=txfb;
    spi_device_transmit(spi,&t);
    gpio_set_level(PIN_CS,1);
}
