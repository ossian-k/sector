# platformio.ini's build_src_filter has no effect on this mixed arduino+espidf
# build: the list below is the real (and only) source-file selection. Add new
# .cpp files here or they are silently left out of the firmware.
set(app_sources
    accel.cpp
    boot.cpp
    closed_file_catalog.cpp
    closed_file_catalog_store.cpp
    closed_file_id.cpp
    closed_file_integrity.cpp
    closed_file_upload_txn.cpp
    closed_file_wifi_queue.cpp
    display.cpp
    gps.cpp
    main.cpp
    metrics.cpp
    power.cpp
    provisioning.cpp
    runtime.cpp
    storage.cpp
    sync.cpp
    wifi_config.cpp
)

idf_component_register(SRCS ${app_sources}
                       INCLUDE_DIRS "."
                       EMBED_TXTFILES "../../data/cert/cacert.pem")
