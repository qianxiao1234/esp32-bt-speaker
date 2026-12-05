#include "esp_log.h"
#include "bt_app_core_utils.h"
#include "bredr_app_common_utils.h"
#include "lcd_ui.h"
#include "avrcp_meta.h"
#include "bt_a2dp.h"

void app_main(void)
{
    ESP_ERROR_CHECK(bredr_app_common_init());
    bt_app_task_start_up();
    lcd_ui_init();
    avrcp_meta_init();
    bt_a2dp_init();
}
