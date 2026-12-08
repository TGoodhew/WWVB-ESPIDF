idf_component_register(
    SRCS "test_main.c" "main_under_test.c" "test_ntp.c" "../../main/wwvb_codec.c" "../../main/ntp_math.c" "../../main/ntp_client.c"
    INCLUDE_DIRS "."
    REQUIRES unity esp_netif esp_timer esp_driver_ledc esp_driver_gpio spi_flash esp_wifi nvs_flash lwip network_provisioning bt
    # Link every test file: nothing else references test_ntp.c, so the linker would drop its tests
    WHOLE_ARCHIVE
)
