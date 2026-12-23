# ESP-IDF port.
# - Under idf.py (ESP_PLATFORM=1): registers a real ESP-IDF component bundling
#   the ESP32 socket/clock port together with the zero-#ifdef HML protocol,
#   core, T0 UDP transport, and Path-A control plane.
# - Under a host CMake build: builds the portable stub library for API tests.
if(ESP_PLATFORM)
  get_filename_component(HML_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
  idf_component_register(
    SRCS
      "${CMAKE_CURRENT_LIST_DIR}/hml_port_esp.c"
      "${HML_ROOT}/src/protocol/hml_crc.c"
      "${HML_ROOT}/src/protocol/hml_protocol.c"
      "${HML_ROOT}/src/core/hml_stream.c"
      "${HML_ROOT}/src/core/hml_reasm.c"
      "${HML_ROOT}/src/core/hml_transport.c"
      "${HML_ROOT}/src/core/hml_latency.c"
      "${HML_ROOT}/src/transports/udp/hml_udp.c"
      "${HML_ROOT}/src/control/hml_ctrl_codec.c"
      "${HML_ROOT}/src/control/hml_discovery.c"
      "${HML_ROOT}/src/control/hml_control.c"
    INCLUDE_DIRS
      "${HML_ROOT}/include"
      "${HML_ROOT}/src/transports/udp"
      "${HML_ROOT}/src/control"
    REQUIRES
      esp_timer
      lwip
  )
  target_compile_definitions(${COMPONENT_LIB} PUBLIC HML_NO_POSIX=1)
  target_compile_definitions(${COMPONENT_LIB} PRIVATE HML_PORT_HAVE_ESP_IDF=1)
else()
  file(GLOB HML_PORT_ESP_SRCS CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/*.c)
  add_library(hml_port_esp STATIC ${HML_PORT_ESP_SRCS})
  target_link_libraries(hml_port_esp PUBLIC hml_protocol hml_port_posix)
endif()
