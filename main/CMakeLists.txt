idf_component_register(SRCS "main.c" "bt_display.c"
                    PRIV_REQUIRES bt bt_app_core_utils bredr_app_common_utils a2dp_sink_common_utils esp_driver_spi esp_driver_gpio esp_partition
                    PRIV_REQUIRES a2dp_sink_int_codec_utils a2dp_sink_ext_codec_utils avrcp_common_utils
                    INCLUDE_DIRS ".")
