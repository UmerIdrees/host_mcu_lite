# ESP-IDF component wrapper for Host MCU Lite (hml) -- sender + RoCEv2 + control profile.
get_filename_component(HML_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../../.." ABSOLUTE)

idf_component_register(
  SRCS
    "${HML_ROOT}/ports/esp_idf/hml_port_esp.c"
    "${HML_ROOT}/ports/esp_idf/hml_port_esp_real.c"
    "${HML_ROOT}/src/protocol/hml_crc.c"
    "${HML_ROOT}/src/protocol/hml_protocol.c"
    "${HML_ROOT}/src/core/hml_stream.c"
    "${HML_ROOT}/src/core/hml_transport.c"
    "${HML_ROOT}/src/transports/udp/hml_udp.c"
    "${HML_ROOT}/src/transports/rocev2/hml_rocev2.c"
    "${HML_ROOT}/src/control/hml_ctrl_codec.c"
    "${HML_ROOT}/src/control/hml_discovery.c"
    "${HML_ROOT}/src/control/hml_control.c"
  INCLUDE_DIRS
    "${HML_ROOT}/include"
    "${HML_ROOT}/ports/esp_idf"
    "${HML_ROOT}/src/transports/udp"
    "${HML_ROOT}/src/transports/rocev2"
    "${HML_ROOT}/src/control"
  REQUIRES
    esp_timer
    lwip
)

target_compile_definitions(${COMPONENT_LIB} PUBLIC HML_NO_POSIX=1)
target_compile_definitions(${COMPONENT_LIB} PRIVATE HML_PORT_HAVE_ESP_IDF=1)
