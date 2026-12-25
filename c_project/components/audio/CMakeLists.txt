idf_component_register(
    SRCS "audio_player.c" "yx5200.c" "sound_manager.c" "audio_scan.c"
    INCLUDE_DIRS "include"
    REQUIRES driver esp_driver_uart esp_driver_gpio esp_timer storage
)
