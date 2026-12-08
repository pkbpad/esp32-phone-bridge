idf_component_register(SRCS "assistant.c"
                            "bt_app_core.c"
                            "bt_app_hf.c"
                            "cfg.c"
                            "main.c"
                            "net.c"
                    PRIV_REQUIRES bt nvs_flash console esp_ringbuf esp_wifi esp_netif esp_event
                                  esp-tls mbedtls json lwip esp_timer helix_mp3
                    INCLUDE_DIRS ".")
