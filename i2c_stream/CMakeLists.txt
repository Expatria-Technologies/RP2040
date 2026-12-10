add_library(i2c_stream INTERFACE)

target_sources(i2c_stream INTERFACE
 ${CMAKE_CURRENT_LIST_DIR}/i2c_stream.c
)

target_include_directories(i2c_stream INTERFACE ${CMAKE_CURRENT_LIST_DIR})
