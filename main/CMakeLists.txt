idf_component_register(
    SRCS "main.cpp" "audio.cpp" "device.cpp" "realtime.cpp" "voice_tools.cpp"
    INCLUDE_DIRS "."
    PRIV_REQUIRES esp_timer esp_wifi esp_netif esp_event nvs_flash json mbedtls
                  esp_driver_i2s esp_driver_usb_serial_jtag tcp_transport lwip)
target_compile_features(${COMPONENT_LIB} PUBLIC cxx_std_17)
