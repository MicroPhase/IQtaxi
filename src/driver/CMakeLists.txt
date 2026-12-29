if(ENABLE_WIN)
    set(TRANSPORT_SOURCES
        device.cpp
        IQTAXI/iqtaxi_udp_impl.cpp
        IQTAXI/iqtaxi_udp_discover.cpp
        E100/e100_impl.cpp
        E200/e200_impl.cpp
        E206/e206_impl.cpp
        transport/local_ctrl.cpp
    )
    add_library(sdr_driver STATIC ${TRANSPORT_SOURCES})
else()
    file(GLOB_RECURSE TRANSPORT_SOURCES CONFIGURE_DEPENDS
        ${CMAKE_CURRENT_SOURCE_DIR}/*.cpp
    )
    list(FILTER TRANSPORT_SOURCES EXCLUDE REGEX "/u230_windows_control\\.cpp$")
    list(FILTER TRANSPORT_SOURCES EXCLUDE REGEX "/u230_pcie_transport_windows\\.cpp$")
    if(NOT ENABLE_U230_PCIE)
        list(FILTER TRANSPORT_SOURCES EXCLUDE REGEX "/U230/")
    endif()
    add_library(sdr_driver SHARED ${TRANSPORT_SOURCES})
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        # Older IQTAXI UHD modules export weak copies of inline transport methods.
        # Keep the inline implementations local to their matching stream layouts.
        set_target_properties(sdr_driver PROPERTIES VISIBILITY_INLINES_HIDDEN ON)
    endif()
    set_target_properties(sdr_driver PROPERTIES
        VERSION 1.0.0
        SOVERSION 1
    )
endif()

set(M300_NOOS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/M300/noos_ad9361)
set(M300_AD9361_DIR ${M300_NOOS_DIR}/vendor/ad9361)
set(M300_NOOS_COMMON_DIR ${M300_NOOS_DIR}/vendor/no_os)

set(M300_AD9361_SOURCES
    ${M300_AD9361_DIR}/ad9361.c
    ${M300_AD9361_DIR}/ad9361_api.c
    ${M300_AD9361_DIR}/ad9361_conv.c
    ${M300_AD9361_DIR}/ad9361_util.c
    ${M300_AD9361_DIR}/delay.c
    ${M300_NOOS_COMMON_DIR}/no_os_gpio.c
    ${M300_NOOS_COMMON_DIR}/no_os_util.c
    ${M300_NOOS_DIR}/m300_axi_adc_core.c
    ${M300_NOOS_DIR}/m300_axi_dac_core.c
    ${M300_NOOS_DIR}/m300_ad9361_defaults.c
)

if(WIN32 AND ENABLE_WIN AND ENABLE_U230_PCIE)
    add_library(u230_windows_radio STATIC
        ${M300_AD9361_SOURCES}
        ad9361/noos_platform.cpp
        U230/u230_ad9361_defaults.c
        U230/u230_ad9361_controller.cpp
        U230/u230_noos_platform.cpp)
    target_include_directories(u230_windows_radio
        PUBLIC ${SDR_INCLUDE_DIR}/include ${M300_NOOS_COMMON_DIR}
        PRIVATE ${M300_NOOS_DIR} ${M300_AD9361_DIR})
    target_compile_features(u230_windows_radio PRIVATE c_std_17 cxx_std_17)
    if(ANT_PCIE_WINDOWS_INCLUDE_DIR)
        target_sources(sdr_driver PRIVATE
            U230/u230_control_device.cpp U230/u230_device_impl.cpp U230/u230_device_capabilities.cpp U230/u230_discovery.cpp
            U230/u230_rx_streamer.cpp U230/u230_tx_streamer.cpp
            U230/u230_windows_control.cpp U230/u230_pcie_transport_windows.cpp)
        target_include_directories(sdr_driver PRIVATE "${ANT_PCIE_WINDOWS_INCLUDE_DIR}")
        target_compile_definitions(sdr_driver PRIVATE IQTAXI_HAS_U230_PCIE=1
            IQTAXI_HAS_U230_CANCEL=1 IQTAXI_HAS_U230_RX_STOP=1 IQTAXI_HAS_U230_RX_RECOVERY=1 NOMINMAX)
        target_link_libraries(sdr_driver PRIVATE u230_windows_radio cfgmgr32)
    endif()
endif()

if(NOT ENABLE_WIN)
    target_sources(sdr_driver PRIVATE ${M300_AD9361_SOURCES})
    if(ENABLE_U230_PCIE)
        target_sources(sdr_driver PRIVATE U230/u230_ad9361_defaults.c)
    endif()
endif()

target_link_libraries(sdr_driver PUBLIC 
                    sdr_core
)

if(NOT ENABLE_WIN)
    target_link_libraries(sdr_driver PRIVATE pthread)
    if(ENABLE_U230_PCIE)
        find_path(ANT_PCIE_INCLUDE_DIR NAMES ant_pcie.h)
        find_library(ANT_PCIE_LIBRARY NAMES ant_pcie)
        if(NOT ANT_PCIE_INCLUDE_DIR OR NOT ANT_PCIE_LIBRARY)
            message(FATAL_ERROR "ENABLE_U230_PCIE requires ant_pcie.h and libant_pcie; install the custom PCIe user library or set CMAKE_PREFIX_PATH")
        endif()
        include(CheckCXXSourceCompiles)
        include(CMakePushCheckState)
        cmake_push_check_state(RESET)
        set(CMAKE_REQUIRED_INCLUDES ${ANT_PCIE_INCLUDE_DIR})
        set(CMAKE_REQUIRED_LIBRARIES ${ANT_PCIE_LIBRARY})
        unset(U230_ANT_PCIE_HAS_MAPPED_DMA CACHE)
        check_cxx_source_compiles("#include <ant_pcie.h>
            int main() { fpga_dma_buffer_map(nullptr, 1, 2);
                fpga_rx_ring_req completion{};
                fpga_rx_ring_setup(nullptr, 1, 8, 262144);
                fpga_rx_ring_submit(nullptr, 0, 65536);
                fpga_rx_ring_reap(nullptr, &completion, 1);
                fpga_rx_ring_buffer(nullptr, 0);
                fpga_rx_ring_close(nullptr);
                fpga_tx_ring_setup(nullptr, 1, 8, 262144);
                fpga_tx_ring_submit(nullptr, 0, 65536);
                fpga_tx_ring_reap(nullptr, &completion, 1);
                fpga_tx_ring_buffer(nullptr, 0);
                fpga_tx_ring_close(nullptr);
                return fpga_dma_ch_mapped(nullptr, 1, 2, 4, 1); }"
            U230_ANT_PCIE_HAS_MAPPED_DMA)
        unset(U230_ANT_PCIE_HAS_CANCEL CACHE)
        check_cxx_source_compiles("#include <ant_pcie.h>
            int main() { fpga_ring_cancel_req r{};
                fpga_ring_cancel_query(nullptr, 0, &r);
                return fpga_ring_cancel_all(nullptr, 0, 1, 1, &r); }"
            U230_ANT_PCIE_HAS_CANCEL)
        unset(U230_ANT_PCIE_HAS_RX_STOP CACHE)
        check_cxx_source_compiles("#include <ant_pcie.h>
            int main() { fpga_ring_cancel_req r{};
                fpga_rx_ring_stop_query(nullptr, &r);
                return fpga_rx_ring_stop(nullptr, 1, 1, &r); }"
            U230_ANT_PCIE_HAS_RX_STOP)
        unset(U230_ANT_PCIE_HAS_RX_RECOVERY CACHE)
        check_cxx_source_compiles("#include <ant_pcie.h>
            int main() { return fpga_rx_recovery_guard(nullptr, 1); }"
            U230_ANT_PCIE_HAS_RX_RECOVERY)
        cmake_pop_check_state()
        if(U230_ANT_PCIE_HAS_RX_RECOVERY AND U230_ANT_PCIE_HAS_CANCEL)
            target_compile_definitions(sdr_driver PRIVATE IQTAXI_HAS_U230_RX_RECOVERY=1)
        endif()
        # RX STOP recovery also needs generation-matched DMA cancellation.
        if(U230_ANT_PCIE_HAS_RX_STOP AND U230_ANT_PCIE_HAS_CANCEL)
            target_compile_definitions(sdr_driver PRIVATE IQTAXI_HAS_U230_RX_STOP=1)
        endif()
        if(U230_ANT_PCIE_HAS_CANCEL)
            target_compile_definitions(sdr_driver PRIVATE IQTAXI_HAS_U230_CANCEL=1)
        endif()
        if(NOT U230_ANT_PCIE_HAS_MAPPED_DMA)
            message(FATAL_ERROR "U230 IQ requires current ant_pcie headers/library with mapped DMA and independent queued RX/TX ABI v1. Set ANT_PCIE_INCLUDE_DIR and ANT_PCIE_LIBRARY to matching builds from the PCIe driver repository.")
        endif()
        target_include_directories(sdr_driver PRIVATE ${ANT_PCIE_INCLUDE_DIR})
        # Build-tree consumers must resolve the same libant_pcie used by the ABI
        # checks, even if the system linker cache has an older library.
        target_link_libraries(sdr_driver PRIVATE ${ANT_PCIE_LIBRARY}
            INTERFACE "$<BUILD_INTERFACE:${ANT_PCIE_LIBRARY}>")
        target_compile_definitions(sdr_driver PRIVATE IQTAXI_HAS_U230_PCIE=1)
    endif()
    enable_testing()
    find_package(Threads REQUIRED)
    add_executable(ad9361_noos_context_test ../../tests/ad9361_noos_context_test.cpp)
    target_include_directories(ad9361_noos_context_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(ad9361_noos_context_test PRIVATE sdr_driver Threads::Threads)
    add_test(NAME ad9361_noos_context COMMAND ad9361_noos_context_test)
    set_tests_properties(ad9361_noos_context PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=$<TARGET_FILE_DIR:sdr_driver>:$<TARGET_FILE_DIR:sdr_core>:$ENV{LD_LIBRARY_PATH}")
endif()

if(NOT ENABLE_WIN OR ENABLE_U230_PCIE)
    find_package(Threads REQUIRED)
    add_executable(iqtaxi_clock_reference_test ../../tests/clock_reference_test.cpp)
    target_include_directories(iqtaxi_clock_reference_test PRIVATE ${SDR_INCLUDE_DIR})
    target_link_libraries(iqtaxi_clock_reference_test PRIVATE Threads::Threads)
    add_test(NAME iqtaxi_clock_reference COMMAND iqtaxi_clock_reference_test)

    add_executable(u230_iq_protocol_test ../../tests/u230_iq_protocol_test.cpp)
    add_test(NAME u230_iq_protocol COMMAND u230_iq_protocol_test)

    add_executable(u230_rx_streamer_test ../../tests/u230_rx_streamer_test.cpp U230/u230_rx_streamer.cpp)
    target_include_directories(u230_rx_streamer_test PRIVATE ${SDR_INCLUDE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(u230_rx_streamer_test PRIVATE Threads::Threads)
    add_test(NAME u230_rx_streamer COMMAND u230_rx_streamer_test)
    set_tests_properties(u230_rx_streamer PROPERTIES TIMEOUT 15)
    add_test(NAME u230_rx_gap_metrics COMMAND u230_rx_streamer_test --gap-metrics)
    set_tests_properties(u230_rx_gap_metrics PROPERTIES TIMEOUT 15
        ENVIRONMENT "IQTAXI_U230_LATENCY=1"
        FAIL_REGULAR_EXPRESSION "rx_delivered .*gaps=[2-9];rx_delivered .*gaps=[1-9][0-9]"
        PASS_REGULAR_EXPRESSION "rx_delivered first=8589934656 useful=1038 gaps=1 dropped_packets=1 dropped_samples=1020")

    add_executable(u230_tx_streamer_test ../../tests/u230_tx_streamer_test.cpp U230/u230_tx_streamer.cpp)
    target_include_directories(u230_tx_streamer_test PRIVATE ${SDR_INCLUDE_DIR}/include ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(u230_tx_streamer_test PRIVATE Threads::Threads)
    add_test(NAME u230_tx_streamer COMMAND u230_tx_streamer_test)
    set_tests_properties(u230_tx_streamer PROPERTIES TIMEOUT 15)

    add_executable(u230_capture_metadata_test ../../tests/u230_capture_metadata_test.cpp)
    target_include_directories(u230_capture_metadata_test PRIVATE ${SDR_INCLUDE_DIR}/include)
    add_test(NAME u230_capture_metadata COMMAND u230_capture_metadata_test)

    add_executable(u230_channel_mode_test ../../tests/u230_channel_mode_test.cpp)
    target_include_directories(u230_channel_mode_test PRIVATE ${SDR_INCLUDE_DIR}/include)
    add_test(NAME u230_channel_mode COMMAND u230_channel_mode_test)
    add_executable(u230_tx_queued_pump_test ../../tests/u230_tx_queued_pump_test.cpp)
    target_include_directories(u230_tx_queued_pump_test PRIVATE ${SDR_INCLUDE_DIR}/include)
    target_compile_options(u230_tx_queued_pump_test PRIVATE
        $<IF:$<CXX_COMPILER_ID:MSVC>,/UNDEBUG,-UNDEBUG>)
    add_test(NAME u230_tx_queued_pump COMMAND u230_tx_queued_pump_test)
    add_executable(u230_rx_queued_pump_test ../../tests/u230_rx_queued_pump_test.cpp)
    target_include_directories(u230_rx_queued_pump_test PRIVATE ${SDR_INCLUDE_DIR}/include)
    target_link_libraries(u230_rx_queued_pump_test PRIVATE Threads::Threads)
    add_test(NAME u230_rx_queued_pump COMMAND u230_rx_queued_pump_test)
    add_executable(u230_stream_lifecycle_test ../../tests/u230_stream_lifecycle_test.cpp)
    target_include_directories(u230_stream_lifecycle_test PRIVATE ${SDR_INCLUDE_DIR}/include)
    target_link_libraries(u230_stream_lifecycle_test PRIVATE Threads::Threads)
    add_test(NAME u230_stream_lifecycle COMMAND u230_stream_lifecycle_test)
    set_tests_properties(u230_stream_lifecycle PROPERTIES TIMEOUT 15)
    add_executable(u230_rx_dma_pump_test ../../tests/u230_rx_dma_pump_test.cpp)
    target_include_directories(u230_rx_dma_pump_test PRIVATE ${SDR_INCLUDE_DIR}/include)
    target_link_libraries(u230_rx_dma_pump_test PRIVATE Threads::Threads)
    add_test(NAME u230_rx_dma_pump COMMAND u230_rx_dma_pump_test)

    add_executable(u230_control_protocol_test ../../tests/u230_control_protocol_test.cpp)
    target_include_directories(u230_control_protocol_test PRIVATE ${SDR_INCLUDE_DIR})
    add_test(NAME u230_control_protocol COMMAND u230_control_protocol_test)
endif()

if(NOT ENABLE_WIN)
    add_executable(u230_device_factory_test ../../tests/u230_device_factory_test.cpp)
    target_link_libraries(u230_device_factory_test PRIVATE sdr_driver)
    target_compile_definitions(u230_device_factory_test PRIVATE
        IQTAXI_TEST_U230_ENABLED=$<BOOL:${ENABLE_U230_PCIE}>)
    if(ENABLE_U230_PCIE)
        target_include_directories(u230_device_factory_test PRIVATE ${ANT_PCIE_INCLUDE_DIR})
    endif()
    set_target_properties(u230_device_factory_test PROPERTIES ENABLE_EXPORTS ON)
    add_test(NAME u230_device_factory COMMAND u230_device_factory_test)
    set_tests_properties(u230_device_factory PROPERTIES
        TIMEOUT 20
        ENVIRONMENT "LD_LIBRARY_PATH=$<TARGET_FILE_DIR:sdr_driver>:$<TARGET_FILE_DIR:sdr_core>:$ENV{LD_LIBRARY_PATH}")

    if(ENABLE_U230_PCIE)
        add_executable(u230_r1_native_rates EXCLUDE_FROM_ALL ../../tests/u230_r1_native_rates.cpp)
        target_link_libraries(u230_r1_native_rates PRIVATE sdr_driver sdr_core)
        target_link_options(u230_r1_native_rates PRIVATE -Wl,--disable-new-dtags -Wl,--no-as-needed)
        add_executable(u230_reactive_duplex_hw EXCLUDE_FROM_ALL ../../tests/u230_reactive_duplex_hw.cpp)
        target_link_libraries(u230_reactive_duplex_hw PRIVATE sdr_driver Threads::Threads)
        add_executable(u230_device_capabilities_test ../../tests/u230_device_capabilities_test.cpp)
        if(U230_ANT_PCIE_HAS_RX_STOP AND U230_ANT_PCIE_HAS_CANCEL)
            target_compile_definitions(u230_device_capabilities_test PRIVATE IQTAXI_TEST_U230_RX_STOP)
        endif()
        if(U230_ANT_PCIE_HAS_CANCEL)
            target_compile_definitions(u230_device_capabilities_test PRIVATE IQTAXI_TEST_U230_CANCEL)
        endif()
        target_include_directories(u230_device_capabilities_test PRIVATE ${ANT_PCIE_INCLUDE_DIR})
        target_link_libraries(u230_device_capabilities_test PRIVATE sdr_driver Threads::Threads)
        set_target_properties(u230_device_capabilities_test PROPERTIES ENABLE_EXPORTS ON)
        add_test(NAME u230_device_capabilities COMMAND u230_device_capabilities_test)
        set_tests_properties(u230_device_capabilities PROPERTIES TIMEOUT 20
            ENVIRONMENT "LD_LIBRARY_PATH=$<TARGET_FILE_DIR:sdr_driver>:$<TARGET_FILE_DIR:sdr_core>:$ENV{LD_LIBRARY_PATH}")
        add_executable(u230_rf_path_test ../../tests/u230_rf_path_test.cpp)
        target_include_directories(u230_rf_path_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        target_link_libraries(u230_rf_path_test PRIVATE sdr_driver)
        add_test(NAME u230_rf_path COMMAND u230_rf_path_test)

        add_executable(u230_ad9361_init_test ../../tests/u230_ad9361_init_test.cpp)
        target_include_directories(u230_ad9361_init_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        target_link_libraries(u230_ad9361_init_test PRIVATE sdr_driver)
        add_test(NAME u230_ad9361_init COMMAND u230_ad9361_init_test)

        add_executable(u230_noos_platform_test ../../tests/u230_noos_platform_test.cpp)
        target_include_directories(u230_noos_platform_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        target_link_libraries(u230_noos_platform_test PRIVATE sdr_driver)
        add_test(NAME u230_noos_platform COMMAND u230_noos_platform_test)
        add_executable(u230_ad9361_clock_test ../../tests/u230_ad9361_clock_test.c)
        target_link_libraries(u230_ad9361_clock_test PRIVATE sdr_driver)
        set_target_properties(u230_ad9361_clock_test PROPERTIES ENABLE_EXPORTS ON)
        add_test(NAME u230_ad9361_clock COMMAND u230_ad9361_clock_test)
        set_tests_properties(u230_rf_path u230_ad9361_init u230_noos_platform u230_ad9361_clock PROPERTIES
            ENVIRONMENT "LD_LIBRARY_PATH=$<TARGET_FILE_DIR:sdr_driver>:$<TARGET_FILE_DIR:sdr_core>:$ENV{LD_LIBRARY_PATH}")

        # Real U230 implementation, with ant_pcie symbols supplied only by the test.
        add_executable(u230_peripheral_control_test
            ../../tests/u230_peripheral_control_test.cpp
            U230/u230_control_device.cpp
            U230/u230_pcie_transport_linux.cpp)
        target_compile_definitions(u230_peripheral_control_test PRIVATE U230_CONTROL_ONLY_TEST)
        if(U230_ANT_PCIE_HAS_CANCEL)
            target_compile_definitions(u230_peripheral_control_test PRIVATE IQTAXI_HAS_U230_CANCEL=1)
        endif()
        if(U230_ANT_PCIE_HAS_RX_RECOVERY AND U230_ANT_PCIE_HAS_CANCEL)
            target_compile_definitions(u230_peripheral_control_test PRIVATE IQTAXI_HAS_U230_RX_RECOVERY=1)
        endif()
        target_include_directories(u230_peripheral_control_test PRIVATE
            ${SDR_INCLUDE_DIR}/include ${ANT_PCIE_INCLUDE_DIR})
        target_link_libraries(u230_peripheral_control_test PRIVATE Threads::Threads)
        add_test(NAME u230_peripheral_control COMMAND u230_peripheral_control_test)
        set_tests_properties(u230_peripheral_control PROPERTIES TIMEOUT 30)
    endif()

endif()

target_compile_definitions(sdr_driver PRIVATE
        $<$<COMPILE_LANGUAGE:CXX>:__STDC_VERSION__=199901L>
)
                    
target_include_directories(sdr_driver PUBLIC
        ${SDR_INCLUDE_DIR}
        ${SDR_INCLUDE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/M300
        ${M300_NOOS_DIR}
        ${M300_AD9361_DIR}
        ${M300_NOOS_COMMON_DIR}
)

if(ENABLE_WIN)

else()
    install(TARGETS sdr_driver
        LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
        COMPONENT RuntimeAPI
    )
    install(DIRECTORY ../../include/
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/iq_taxi
        COMPONENT RuntimeAPI)
    # External programs include iq_taxi/src/driver/*.hpp. Those headers use
    # ../../../include/sdr/..., which resolves when iq_taxi/include points at
    # the installed iq_taxi tree (where the public headers live).
    set(IQTAXI_DRIVER_HEADER_DIRS E100 E200 E206 IQTAXI transport)
    if(ENABLE_U230_PCIE)
        list(APPEND IQTAXI_DRIVER_HEADER_DIRS U230)
    endif()
    install(DIRECTORY
            ${IQTAXI_DRIVER_HEADER_DIRS}
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/iq_taxi/src/driver
        COMPONENT RuntimeAPI
        FILES_MATCHING
            PATTERN "*.hpp"
            PATTERN "*.h"
            PATTERN "u230_noos_platform.hpp" EXCLUDE
            PATTERN "u230_ad9361_controller.hpp" EXCLUDE
            PATTERN "u230_rf_path.hpp" EXCLUDE
            PATTERN "u230_ad9361_defaults.h" EXCLUDE)
    install(CODE "
        set(_iqtaxi_include \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_INCLUDEDIR}/iq_taxi/include\")
        if(NOT EXISTS \"\${_iqtaxi_include}\")
            execute_process(
                COMMAND \"${CMAKE_COMMAND}\" -E create_symlink . \"\${_iqtaxi_include}\"
                RESULT_VARIABLE _iqtaxi_include_link_result)
            if(NOT _iqtaxi_include_link_result EQUAL 0)
                message(FATAL_ERROR \"Failed to create \${_iqtaxi_include}\")
            endif()
        endif()
    " COMPONENT RuntimeAPI)
endif()
