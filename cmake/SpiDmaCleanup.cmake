get_target_property(SPI_DMA_SOURCE_DIR __idf_esp_driver_spi SOURCE_DIR)
set(SPI_DMA_ORIGINAL "${SPI_DMA_SOURCE_DIR}/src/gpspi/spi_master.c")
set(SPI_DMA_PATCH "${CMAKE_SOURCE_DIR}/patches/esp-idf-5.5.4-spi-dma-cleanup.patch")
set(SPI_DMA_COPY_DIR "${CMAKE_BINARY_DIR}/tater_spi_dma")
file(MAKE_DIRECTORY "${SPI_DMA_COPY_DIR}")
configure_file("${SPI_DMA_ORIGINAL}" "${SPI_DMA_COPY_DIR}/spi_master.c" COPYONLY)
execute_process(
    COMMAND "${CMAKE_COMMAND}"
        -DUSB_ETH_PROJECT_DIR=${CMAKE_BINARY_DIR}
        -DUSB_ETH_COMPONENT_DIR=${SPI_DMA_COPY_DIR}
        -DUSB_ETH_PATCH=${SPI_DMA_PATCH}
        -DUSB_ETH_PATCH_STAMP=${SPI_DMA_COPY_DIR}/patch.stamp
        -P "${CMAKE_SOURCE_DIR}/cmake/ApplyUsbEthernetPatch.cmake"
    RESULT_VARIABLE SPI_DMA_PATCH_RESULT
)
if(NOT SPI_DMA_PATCH_RESULT EQUAL 0)
    message(FATAL_ERROR "Unable to prepare SPI DMA allocation cleanup")
endif()
get_target_property(SPI_DMA_SOURCES __idf_esp_driver_spi SOURCES)
set(SPI_DMA_ORIGINAL_SOURCES "${SPI_DMA_SOURCES}")
list(FILTER SPI_DMA_ORIGINAL_SOURCES INCLUDE REGEX "(^|/)src/gpspi/spi_master[.]c$")
list(LENGTH SPI_DMA_ORIGINAL_SOURCES SPI_DMA_SOURCE_COUNT)
if(NOT SPI_DMA_SOURCE_COUNT EQUAL 1)
    message(FATAL_ERROR "Expected exactly one SDK SPI master source")
endif()
list(FILTER SPI_DMA_SOURCES EXCLUDE REGEX "(^|/)src/gpspi/spi_master[.]c$")
set_property(TARGET __idf_esp_driver_spi PROPERTY SOURCES
    ${SPI_DMA_SOURCES} "${SPI_DMA_COPY_DIR}/spi_master.c")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${SPI_DMA_ORIGINAL}" "${SPI_DMA_PATCH}"
    "${CMAKE_SOURCE_DIR}/cmake/ApplyUsbEthernetPatch.cmake")
