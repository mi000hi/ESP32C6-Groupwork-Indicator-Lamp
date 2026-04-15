idf_component_register(SRCS "main.c"
                    INCLUDE_DIRS "."
                    REQUIRES led_strip esp_driver_gpio log freertos nvs_flash)
