idf_component_register(SRCS main.c REQUIRES ulp)
if(CONFIG_ULP_COPROC_ENABLED)
    ulp_add_project("lp_part" "${CMAKE_SOURCE_DIR}/lp/")
endif()
