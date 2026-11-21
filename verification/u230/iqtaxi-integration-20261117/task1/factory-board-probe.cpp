#include "sdr/api/Device.hpp"
#include "src/driver/U230/u230_device_impl.hpp"
#include "src/driver/U230/u230_discovery.hpp"
#include <iostream>
#include <stdexcept>

void require(bool condition, const char* text)
{
    if (!condition) throw std::runtime_error(text);
}

int main()
{
    try {
        namespace u230 = sdr::driver::u230;
        auto discovered = u230::probe(); // Default ID0. GET_INFO only.
        require(discovered.status == u230::probe_status::available, discovered.error.c_str());
        std::cout << "DISCOVERED addr=" << discovered.info.addr << " fpga_id="
                  << discovered.info.fpga_id << " build_id=0x" << std::hex
                  << discovered.info.build_id << " capabilities=0x"
                  << discovered.info.capabilities << std::dec << '\n';
        for (const char* name : {"U230", "U230_PCIE"}) {
            for (const char* addr : {"", "0", "000"}) {
                auto device = sdr::api::Device::makeDevice(name, addr);
                auto* impl = dynamic_cast<sdr::driver::u230_device_impl*>(device.get());
                require(impl && impl->address() == "0" && impl->fpga_id() == 0,
                        "factory did not canonicalize ID0");
                require(impl->control_info().build_id == discovered.info.build_id,
                        "factory and discovery identify different bitstreams");
                require(device->get_profile().product == "U230" &&
                        device->get_profile().transport == "pcie", "wrong product profile");
                auto busy = u230::probe("000");
                require(busy.status == u230::probe_status::busy, "duplicate lease was not busy");
                std::cout << "PASS_FACTORY_ALIAS name=" << name << " addr='" << addr
                          << "' canonical=" << impl->address() << " duplicate=busy\n";
            }
        }
        require(u230::probe("0").status == u230::probe_status::available,
                "factory destruction did not release device");
        std::cout << "PASS_U230_BOARD_FACTORY GET_INFO_only=1 RF_init=0 IQ_DMA=0\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL_U230_BOARD_FACTORY " << error.what() << '\n';
        return 1;
    }
}
