idf_component_register(SRCS "diagnostics.c" INCLUDE_DIRS "."
                       REQUIRES esp_driver_uart esp_timer ryzobeezero__yoke_rgbw)
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=app_main")
