message(CHECK_START "\tSources")


if(TELEMETRIA_BUILD_SENDER)
    set(firmware_sources ${PROJECT_SOURCE_DIR}/sender-main.cpp)
else()
    set(firmware_sources main.c i2c_lcd.c)
endif()

add_executable(${CMAKE_PROJECT_NAME} ${firmware_sources} delay.c)
target_compile_features(${CMAKE_PROJECT_NAME} PRIVATE cxx_std_17)

target_include_directories(${CMAKE_PROJECT_NAME}
    PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_options(${CMAKE_PROJECT_NAME} PRIVATE
    -specs=nosys.specs
)

# Папки библиотек должны включаться в основной сценарии заранее
target_link_libraries(${CMAKE_PROJECT_NAME}
    PRIVATE
    libopencm3
)

set_target_properties(${CMAKE_PROJECT_NAME}
        PROPERTIES
        C_STANDARD 11
        C_STANDARD_REQUIRED YES
        C_EXTENSIONS NO
)

# Копирование готовой прошивки в папку сборки проекта для отладчика cortex-debug
add_custom_command(TARGET ${CMAKE_PROJECT_NAME}
POST_BUILD
COMMAND cmake -E copy ${CMAKE_CURRENT_BINARY_DIR}/${CMAKE_PROJECT_NAME} ${CMAKE_BINARY_DIR}/firmware
)

#Дистрибьюция
add_custom_command(TARGET ${CMAKE_PROJECT_NAME}
POST_BUILD
COMMAND arm-none-eabi-objdump -D ${CMAKE_BINARY_DIR}/firmware > ${CMAKE_BINARY_DIR}/firmware.lst
)


message(CHECK_PASS "Done")
