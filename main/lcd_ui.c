#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "bt_display.h"
#include "lcd_ui.h"

static const char *TAG = "lcd_ui";
static char s_title[160];
static char s_artist[160];
static char s_lyric[160];
static char s_bt_state[32] = "BT WAIT";
static volatile uint8_t s_volume = 100;
static TaskHandle_t s_task;
static volatile bool s_reset_scroll;

static void notify_ui(void)
{
    if (s_task) xTaskNotifyGive(s_task);
}

void lcd_ui_set_bt_state(const char *state)
{
    if (!state) return;
    strlcpy(s_bt_state, state, sizeof(s_bt_state));
    notify_ui();
}

void lcd_ui_set_volume(uint8_t volume_percent)
{
    if (volume_percent > 100) volume_percent = 100;
    s_volume = volume_percent;
    notify_ui();
}

void lcd_ui_update_meta(const char *title, const char *artist,
                        const char *lyric, bool reset_scroll)
{
    if (title) strlcpy(s_title, title, sizeof(s_title));
    if (artist) strlcpy(s_artist, artist, sizeof(s_artist));
    if (lyric) strlcpy(s_lyric, lyric, sizeof(s_lyric));
    if (reset_scroll) s_reset_scroll = true;
    notify_ui();
}

static bool draw_once(int *off, int *hold)
{
    const int ypos[3] = {4, 30, 56};
    const uint16_t cols[3] = {C_WHITE, C_CYAN, C_GREEN};
    bool scrolling = false;

    bt_disp_fill(C_BLACK);
    if (s_reset_scroll) {
        *off = 0;
        *hold = 5;
        s_reset_scroll = false;
    }

    if (s_title[0] || s_artist[0] || s_lyric[0]) {
        if (s_title[0]) bt_disp_text_utf8(s_title, 2, ypos[0], cols[0]);
        if (s_artist[0]) bt_disp_text_utf8(s_artist, 2, ypos[1], cols[1]);
        if (s_lyric[0]) {
            int w = bt_disp_text_width_utf8(s_lyric);
            if (w > LCD_W - 4) {
                int off_max = w - (LCD_W - 4);
                if (*off > off_max) *off = off_max;
                int speed = 1 + w / 80;
                bt_disp_text_utf8(s_lyric, 2 - *off, ypos[2], cols[2]);
                if (*hold > 0) {
                    (*hold)--;
                } else if (*off < off_max) {
                    *off += speed;
                }
                scrolling = (*off < off_max);
            } else {
                bt_disp_text_utf8(s_lyric, 2, ypos[2], cols[2]);
                *off = 0;
            }
        }
    } else {
        uint16_t c = C_YELLOW;
        if (!strcmp(s_bt_state, "BT LINKED")) c = C_CYAN;
        else if (!strcmp(s_bt_state, "BT PLAY")) c = C_GREEN;
        bt_disp_text_utf8(s_bt_state, 2, 32, c);
    }

    /* Bottom 2px cyan volume bar, left-aligned, full width = 100%. */
    if (s_volume > 0) {
        int w = (int)((uint32_t)LCD_W * s_volume / 100u);
        bt_disp_rect(0, LCD_H - 2, w, 2, C_CYAN);
    }

    bt_disp_show();
    return scrolling;
}

static void lcd_ui_task(void *arg)
{
    int off = 0;
    int hold = 0;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        bool scrolling = draw_once(&off, &hold);
        while (scrolling) {
            vTaskDelay(pdMS_TO_TICKS(100));
            scrolling = draw_once(&off, &hold);
        }
    }
}

void lcd_ui_init(void)
{
    bt_disp_init();
    xTaskCreate(lcd_ui_task, "lcd_ui", 4096, NULL, 1, &s_task);
    notify_ui();
    ESP_LOGI(TAG, "event-driven UI started");
}
