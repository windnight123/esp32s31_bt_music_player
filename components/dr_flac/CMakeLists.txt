idf_component_register(SRCS "dr_flac_impl.c"
                       INCLUDE_DIRS ".")
target_compile_definitions(${COMPONENT_LIB} PRIVATE DR_FLAC_IMPLEMENTATION DR_FLAC_BUFFER_SIZE=4096)
