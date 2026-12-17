idf_component_register(
    SRCS "main.c" "bridge_transport.c" "bridge_protocol.c" "ekf_service.c" "app_ekf.c"
         "v3_io.c" "v3_motor.c" "v3_sensor.c" "v3_gas.c"
         "../ThirdParty/mul_core/mul_telemetry.c"
         "../ThirdParty/mul_core/mul_ekf.c" "../ThirdParty/mul_core/mul_ekf_stream.c"
         "../ThirdParty/mul_core/mul_pose.c" "../ThirdParty/mul_core/mul_schedule.c"
         "../ThirdParty/mul_core/mul_common.c"
    INCLUDE_DIRS "." "../ThirdParty/mul_core")

find_package(Python3 REQUIRED COMPONENTS Interpreter)
execute_process(COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/../ThirdParty/mul_core/verify.py RESULT_VARIABLE verify_result)
if(NOT verify_result EQUAL 0)
 message(FATAL_ERROR "MUL core verification failed")
endif()
add_custom_target(verify_mul_core ALL COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_LIST_DIR}/../ThirdParty/mul_core/verify.py)
add_dependencies(${COMPONENT_LIB} verify_mul_core)

set(BRIDGE_UART_BAUD "921600" CACHE STRING "ESP UART1 baud; match STM32 APP_ESP_BAUD")
if(NOT BRIDGE_UART_BAUD MATCHES "^(115200|921600)$")
 message(FATAL_ERROR "Use115200 or921600 baud")
endif()
target_compile_definitions(${COMPONENT_LIB} PRIVATE BRIDGE_UART_BAUD=${BRIDGE_UART_BAUD}U)

option(BRIDGE_EPUCK_V3 "Build E-puck V3 split STM32/dsPIC bridge" OFF)
set(BRIDGE_DSPIC_TX "-1" CACHE STRING "Verified ESP32 TX pad to dsPIC UART2")
set(BRIDGE_DSPIC_RX "-1" CACHE STRING "Verified ESP32 RX pad from dsPIC UART2")
if(BRIDGE_EPUCK_V3)
    if(NOT BRIDGE_UART_BAUD STREQUAL "921600")
        message(FATAL_ERROR "E-puck V3 requires UART1 at 921600 baud")
    endif()
    set(dspic_pads "${BRIDGE_DSPIC_TX}:${BRIDGE_DSPIC_RX}")
    if(NOT dspic_pads MATCHES "^(-1:-1|17:18|18:17)$")
        message(FATAL_ERROR "Set both dsPIC pads to -1, or specify verified TX/RX on GPIO17/18")
    endif()
    target_compile_definitions(${COMPONENT_LIB} PRIVATE BRIDGE_EPUCK_V3=1
        BRIDGE_DSPIC_TX=${BRIDGE_DSPIC_TX} BRIDGE_DSPIC_RX=${BRIDGE_DSPIC_RX})
endif()

set(BRIDGE_MOX_GPIO "-1" CACHE STRING "Verified ESP32-S3 V3 MOX ADC GPIO; defaults to disabled")
if(NOT BRIDGE_MOX_GPIO STREQUAL "-1")
    if(NOT BRIDGE_EPUCK_V3 OR NOT BRIDGE_MOX_GPIO STREQUAL "4")
        message(FATAL_ERROR "Only verified E-puck V3 GPIO4 or the disabled MOX setting is supported")
    endif()
    target_compile_definitions(${COMPONENT_LIB} PRIVATE BRIDGE_MOX_GPIO=${BRIDGE_MOX_GPIO})
endif()
