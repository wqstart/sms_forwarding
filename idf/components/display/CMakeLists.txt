idf_component_register(
    SRCS "src/display.c"
    INCLUDE_DIRS "include"
    REQUIRES core modem net forwarder esp_driver_i2c esp_driver_gpio esp_timer
)
