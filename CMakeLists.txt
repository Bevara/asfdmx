cmake_minimum_required(VERSION 3.7)
project(Filters)

include(filters.cmake)

add_definitions(-fpic)

SET(ASFDMX_SRC
        ${CMAKE_CURRENT_SOURCE_DIR}/dmx_asf.c
)

SET(ASFDMX_INC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
)

add_filter(asfdmx
        "${ASFDMX_SRC}"
        ""
        []
        ""
        "${ASFDMX_INC}"
        ""
        "1")
