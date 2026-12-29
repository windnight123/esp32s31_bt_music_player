idf_component_register(SRCS "minimp3_impl.c"
                       INCLUDE_DIRS ".")
target_compile_definitions(${COMPONENT_LIB} PRIVATE MINIMP3_IMPLEMENTATION)
