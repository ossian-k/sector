# [env:gateway] (platformio.ini) is meant to build a separate firmware image —
# gateway_main.cpp's own setup()/loop(), replacing the car's
# main.cpp/boot.cpp/runtime.cpp entirely (wiki/ESP_NOW_Sync_Plan.md §5, §8
# Phase E). platformio.ini's build_src_filter option has NO effect on this
# mixed arduino+espidf framework build, though — idf_component_register below
# is the real (and only) source-file selection mechanism, so without this
# split every environment, gateway included, was compiling+linking the car's
# main.cpp (never gateway_main.cpp, which wasn't even listed here), silently
# producing car firmware out of "pio run -e gateway". CMake doesn't get the
# active PlatformIO environment name directly (PIOENV isn't forwarded into
# this build's process environment), but the build directory path always
# contains it (.pio/build/<env>/...), consistently across ESP-IDF's CMake
# configure passes.
# The suffix wildcard covers gateway variant envs — any "gateway*" bench build
# that is the same firmware plus a diagnostic flag. There is no such env right
# now (the heap-trace variant it was originally widened for is gone), so today
# it matches only env:gateway and a bare "/gateway(/|$)" would behave
# identically. Keep the wildcard anyway: when that variant existed, the bare
# pattern silently gave it the car branch below — measured: car firmware, +29KB
# of static RAM, and no gateway_main.cpp at all, in a build whose only job was
# measuring heap. Narrowing this re-arms that trap for the next variant.
if(CMAKE_BINARY_DIR MATCHES "/gateway[^/]*(/|$)")
    set(app_sources
        closed_file_catalog.cpp
        closed_file_catalog_store.cpp
        closed_file_id.cpp
        closed_file_integrity.cpp
        closed_file_transfer.cpp
        closed_file_upload_txn.cpp
        closed_file_wifi_queue.cpp
        espnow_link.cpp
        gateway_main.cpp
        gateway_store.cpp
        power.cpp
        provisioning.cpp
        storage.cpp
        sync.cpp
        wifi_config.cpp
    )
else()
    set(app_sources
        accel.cpp
        boot.cpp
        closed_file_catalog.cpp
        closed_file_catalog_store.cpp
        closed_file_id.cpp
        closed_file_integrity.cpp
        closed_file_transfer.cpp
        closed_file_upload_txn.cpp
        closed_file_wifi_queue.cpp
        display.cpp
        espnow_link.cpp
        espnow_sync.cpp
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
endif()

idf_component_register(SRCS ${app_sources}
                       INCLUDE_DIRS "."
                       EMBED_TXTFILES "../../data/cert/cacert.pem")
