set(app_sources
    accel.cpp
    boot.cpp
    display.cpp
    gps.cpp
    main.cpp
    metrics.cpp
    power.cpp
    runtime.cpp
    storage.cpp
    sync.cpp
    wifi_config.cpp
)

idf_component_register(SRCS ${app_sources}
                       INCLUDE_DIRS "."
                       EMBED_TXTFILES "../../data/cert/cacert.pem")
