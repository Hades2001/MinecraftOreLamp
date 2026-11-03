idf_component_register(SRCS "policy_test.c" REQUIRES components)
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=app_main")
