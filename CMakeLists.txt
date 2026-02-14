cmake_minimum_required(VERSION 3.13)

include(pico_sdk_import.cmake)

project(Speech_Generation C CXX ASM)
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)

pico_sdk_init()

add_executable(Speech_Generation
    speech_generation.c
)

target_link_libraries(Speech_Generation
    pico_stdlib
    pico_multicore
    hardware_i2c
    hardware_gpio
    hardware_irq
    hardware_clocks
    m
)

pico_enable_stdio_usb(Speech_Generation 1)
pico_enable_stdio_uart(Speech_Generation 0)

pico_add_extra_outputs(Speech_Generation)
