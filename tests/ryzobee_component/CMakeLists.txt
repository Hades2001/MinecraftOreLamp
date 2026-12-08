idf_component_register(SRCS "validation.c" INCLUDE_DIRS "."
                       REQUIRES components app_update)
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=app_main")
idf_component_get_property(cloud_library components COMPONENT_LIB)
target_compile_definitions(${cloud_library} PRIVATE RYZOBEE_SELFTEST=1)
