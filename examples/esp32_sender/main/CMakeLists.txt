idf_component_register(
  SRCS "esp32_hml_sender.c"
  INCLUDE_DIRS "."
  REQUIRES hml esp_wifi esp_event nvs_flash esp_netif esp_timer lwip driver
)
