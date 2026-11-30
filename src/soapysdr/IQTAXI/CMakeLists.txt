if(ENABLE_LINUX)
    return()
endif()

find_package(SoapySDR REQUIRED)

if(ENABLE_E100 OR ENABLE_E200)
    SOAPY_SDR_MODULE_UTIL(
            TARGET ANTSDR_IQTAXI
            SOURCES
            Registration.cpp
            iqtaxi_Streaming.cpp
            iqtaxi_Settings.cpp
            LIBRARIES
            ${SOAPYSDR_LIBRARIES}
            sdr_core
            sdr_driver
    )
endif()

if(ENABLE_U230_PCIE AND U230_ANT_PCIE_HAS_RX_STOP)
    SOAPY_SDR_MODULE_UTIL(
            TARGET IQTAXI_U230
            SOURCES U230.cpp
            LIBRARIES sdr_driver
    )
    if(U230_ANT_PCIE_HAS_CANCEL)
        target_compile_definitions(IQTAXI_U230 PRIVATE IQTAXI_SOAPY_U230_TX)
    endif()
    add_executable(u230_soapy_rx_hw ../../../tests/u230_soapy_rx_hw.cpp)
    target_link_libraries(u230_soapy_rx_hw PRIVATE SoapySDR)
endif()
