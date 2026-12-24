idf_component_register(
    SRCS "tw_net.c"
    INCLUDE_DIRS "include"
)
target_compile_options(${COMPONENT_LIB} PRIVATE -O3 -ffast-math)
