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
    if(NOT ENABLE_U230_PCIE)
        list(FILTER TRANSPORT_SOURCES EXCLUDE REGEX "/U230/")
    endif()
    add_library(sdr_driver SHARED ${TRANSPORT_SOURCES})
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
        find_path(V3PCIE_INCLUDE_DIR NAMES v3pcie.h)
        find_library(V3PCIE_LIBRARY NAMES v3pcie)
        if(NOT V3PCIE_INCLUDE_DIR OR NOT V3PCIE_LIBRARY)
            message(FATAL_ERROR "ENABLE_U230_PCIE requires v3pcie.h and libv3pcie; install the custom PCIe user library or set CMAKE_PREFIX_PATH")
        endif()
        include(CheckCXXSourceCompiles)
        include(CMakePushCheckState)
        cmake_push_check_state(RESET)
        set(CMAKE_REQUIRED_INCLUDES ${V3PCIE_INCLUDE_DIR})
        set(CMAKE_REQUIRED_LIBRARIES ${V3PCIE_LIBRARY})
        unset(U230_V3PCIE_HAS_MAPPED_DMA CACHE)
        check_cxx_source_compiles("#include <v3pcie.h>
            int main() { fpga_dma_buffer_map(nullptr, 1, 2);
                return fpga_dma_ch_mapped(nullptr, 1, 2, 4, 1); }"
            U230_V3PCIE_HAS_MAPPED_DMA)
        cmake_pop_check_state()
        if(NOT U230_V3PCIE_HAS_MAPPED_DMA)
            message(FATAL_ERROR "U230 IQ requires current v3pcie headers/library with mapped DMA. Set V3PCIE_INCLUDE_DIR and V3PCIE_LIBRARY to matching builds from the PCIe driver repository.")
        endif()
        target_include_directories(sdr_driver PRIVATE ${V3PCIE_INCLUDE_DIR})
        target_link_libraries(sdr_driver PRIVATE ${V3PCIE_LIBRARY})
    endif()
    enable_testing()
    find_package(Threads REQUIRED)
    add_executable(ad9361_noos_context_test ../../tests/ad9361_noos_context_test.cpp)
    target_include_directories(ad9361_noos_context_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(ad9361_noos_context_test PRIVATE sdr_driver Threads::Threads)
    add_test(NAME ad9361_noos_context COMMAND ad9361_noos_context_test)
    set_tests_properties(ad9361_noos_context PROPERTIES
        ENVIRONMENT "LD_LIBRARY_PATH=$<TARGET_FILE_DIR:sdr_driver>:$<TARGET_FILE_DIR:sdr_core>:$ENV{LD_LIBRARY_PATH}")

    add_executable(iqtaxi_clock_reference_test ../../tests/clock_reference_test.cpp)
    target_include_directories(iqtaxi_clock_reference_test PRIVATE ${SDR_INCLUDE_DIR})
    target_link_libraries(iqtaxi_clock_reference_test PRIVATE Threads::Threads)
    add_test(NAME iqtaxi_clock_reference COMMAND iqtaxi_clock_reference_test)

    add_executable(u230_iq_protocol_test ../../tests/u230_iq_protocol_test.cpp)
    add_test(NAME u230_iq_protocol COMMAND u230_iq_protocol_test)

    add_executable(u230_rx_dma_pump_test ../../tests/u230_rx_dma_pump_test.cpp)
    target_include_directories(u230_rx_dma_pump_test PRIVATE ${SDR_INCLUDE_DIR}/include)
    target_link_libraries(u230_rx_dma_pump_test PRIVATE Threads::Threads)
    add_test(NAME u230_rx_dma_pump COMMAND u230_rx_dma_pump_test)

    add_executable(u230_control_protocol_test ../../tests/u230_control_protocol_test.cpp)
    target_include_directories(u230_control_protocol_test PRIVATE ${SDR_INCLUDE_DIR})
    add_test(NAME u230_control_protocol COMMAND u230_control_protocol_test)

    if(ENABLE_U230_PCIE)
        add_executable(u230_ad9361_init_test ../../tests/u230_ad9361_init_test.cpp)
        target_include_directories(u230_ad9361_init_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        target_link_libraries(u230_ad9361_init_test PRIVATE sdr_driver)
        add_test(NAME u230_ad9361_init COMMAND u230_ad9361_init_test)

        add_executable(u230_noos_platform_test ../../tests/u230_noos_platform_test.cpp)
        target_include_directories(u230_noos_platform_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        target_link_libraries(u230_noos_platform_test PRIVATE sdr_driver)
        add_test(NAME u230_noos_platform COMMAND u230_noos_platform_test)
        set_tests_properties(u230_ad9361_init u230_noos_platform PROPERTIES
            ENVIRONMENT "LD_LIBRARY_PATH=$<TARGET_FILE_DIR:sdr_driver>:$<TARGET_FILE_DIR:sdr_core>:$ENV{LD_LIBRARY_PATH}")

        # Real U230 implementation, with v3pcie symbols supplied only by the test.
        add_executable(u230_peripheral_control_test
            ../../tests/u230_peripheral_control_test.cpp
            U230/u230_control_device.cpp)
        target_compile_definitions(u230_peripheral_control_test PRIVATE U230_CONTROL_ONLY_TEST)
        target_include_directories(u230_peripheral_control_test PRIVATE
            ${SDR_INCLUDE_DIR}/include ${V3PCIE_INCLUDE_DIR})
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
