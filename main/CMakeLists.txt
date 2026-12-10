idf_component_register(
    SRCS
        "main.c"
        "wifi.c"
        "web_server.c"
        "camera.c"
        "motion.c"
        "capture.c"
        "illum.c"
        "classify.cpp"
        "daystat.c"
        "cloud_util.c"
        "claude.c"
        "gemini.c"
        "inat.c"
        "cloud.c"
        "ha.c"
        "night.c"
        "settings.c"
        "storage.c"
        "stats.c"
        "species_i18n.c"
        "target_species.c"
        "update_check.c"
        "csv_field.c"        # pure, unit-tested in test/host
        "best_core.c"        # best visits per species, pure, unit-tested in test/host
        "stats_core.c"
        "release_core.c"
        "capture_name.c"
        "count_table.c"
        "focus_core.c"       # manual-focus sharpness score, pure, unit-tested in test/host
        "thermal_core.c"     # chip temperature levels with hysteresis, pure, unit-tested (v3.85)
        "wifi_pick_core.c"   # boot order + switch decision for the two WiFi networks, pure, unit-tested (v3.87)
        "tar_core.c"         # SD backup archive headers, pure, unit-tested in test/host
    INCLUDE_DIRS "."
    EMBED_TXTFILES
        "inat_roots.pem"   # pinned iNat root CAs (v2.64) — see inat.c
        "i18n.txt"         # UI language x-ref, EN master + NO (v2.72) — served at /i18n.txt
    REQUIRES
        esp_wifi
        esp_event
        esp_netif
        nvs_flash
        esp_driver_gpio
        esp_driver_tsens
        esp_http_server
        esp_timer
        app_update
        esp_https_ota
        espcoredump      # esp_core_dump_image_get/erase: keeps a panic dump (GET /api/coredump, 1.4.5)
        esp_http_client
        mqtt             # esp-mqtt, a managed component since IDF v6 (Home Assistant, v3.03)
        mbedtls
        log
        fatfs
        sdmmc
        esp_driver_sdmmc
        spi_flash        # esp_flash_get_size/read_id — Debug hardware card (v2.76)
        esp_psram        # esp_psram_get_size/is_initialized — same
)
