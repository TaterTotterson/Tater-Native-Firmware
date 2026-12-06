# The observer and the existing wake interpreters invoke ESP-NN from different
# tasks. Each convolution must retain its own interpreter's scratch pointers.
set(ROOM_ESP_NN_TARGET __idf_espressif__esp-nn)
get_target_property(ROOM_ESP_NN_DIR ${ROOM_ESP_NN_TARGET} SOURCE_DIR)
set(ROOM_CONV_ORIGINAL "${ROOM_ESP_NN_DIR}/src/convolution/esp_nn_conv_esp32s3.c")
file(READ "${ROOM_CONV_ORIGINAL}" ROOM_CONV_SOURCE)
foreach(declaration IN ITEMS
    "int16_t *scratch_buffer = NULL"
    "uint8_t *preferred_scratch_buffer = NULL"
    "size_t preferred_scratch_size = 0")
    string(FIND "${ROOM_CONV_SOURCE}" "static ${declaration};" declaration_position)
    if(declaration_position EQUAL -1)
        message(FATAL_ERROR "The ESP-NN convolution scratch declarations have changed")
    endif()
    string(REPLACE "static ${declaration};" "static _Thread_local ${declaration};"
        ROOM_CONV_SOURCE "${ROOM_CONV_SOURCE}")
endforeach()
set(ROOM_CONV_COPY "${CMAKE_BINARY_DIR}/tater_room_verifier/esp_nn_conv_esp32s3.c")
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/tater_room_verifier")
file(WRITE "${ROOM_CONV_COPY}" "${ROOM_CONV_SOURCE}")

get_target_property(ROOM_ESP_NN_SOURCES ${ROOM_ESP_NN_TARGET} SOURCES)
set(ROOM_CONV_SOURCE_MATCHES "${ROOM_ESP_NN_SOURCES}")
list(FILTER ROOM_CONV_SOURCE_MATCHES INCLUDE REGEX "(^|/)src/convolution/esp_nn_conv_esp32s3[.]c$")
list(LENGTH ROOM_CONV_SOURCE_MATCHES ROOM_CONV_COUNT)
if(NOT ROOM_CONV_COUNT EQUAL 1)
    message(FATAL_ERROR "Expected one ESP-NN convolution source")
endif()
list(REMOVE_ITEM ROOM_ESP_NN_SOURCES ${ROOM_CONV_SOURCE_MATCHES})
set_property(TARGET ${ROOM_ESP_NN_TARGET} PROPERTY SOURCES ${ROOM_ESP_NN_SOURCES} "${ROOM_CONV_COPY}")
target_include_directories(${ROOM_ESP_NN_TARGET} PRIVATE "${ROOM_ESP_NN_DIR}/src/convolution")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${ROOM_CONV_ORIGINAL}")
