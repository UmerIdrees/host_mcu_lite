# FreeRTOS + lwIP port.
# Selects the real backend when HML_PORT_HAVE_FREERTOS is defined, and the
# portable host stub otherwise so tests/m5_ports/test_ports_api.c can link all
# three port libraries into one binary.
if(HML_PORT_HAVE_FREERTOS)
  add_library(hml_port_freertos STATIC
    hml_port_freertos.c
    hml_port_freertos_real.c
  )
else()
  add_library(hml_port_freertos STATIC
    hml_port_freertos.c
    hml_port_freertos_stub.c
  )
endif()
target_link_libraries(hml_port_freertos PUBLIC hml_protocol hml_port_posix)
