#include "ad9361/noos_platform.hpp"
extern "C" {
#include "no_os_spi.h"
#include "no_os_axi_io.h"
}
#include <cerrno>
#include <future>
#include <iostream>
#include <stdexcept>
using namespace sdr::driver;
void check(bool ok) { if (!ok) throw std::runtime_error("context dispatch assertion"); }
struct Backend : ad9361_noos_context {
    explicit Backend(uint32_t value) : value(value) {}
    uint32_t value;
    int32_t spi_transfer(uint8_t* p, uint16_t n) override { if(n != 3) return -EINVAL; p[2]=value; return 0; }
    int32_t axi_read(uint32_t b,uint32_t o,uint32_t* d) override { *d=value+b+o; return 0; }
    int32_t axi_write(uint32_t,uint32_t,uint32_t) override { return -EIO; }
    int32_t gpio_set_direction(uint32_t,bool,bool) override { return 0; }
    int32_t gpio_set_value(uint32_t,bool v) override { value=v; return 0; }
    int32_t gpio_get_value(uint32_t,bool* v) override { *v=value; return 0; }
};
int main() {
    try {
        uint32_t value=0; uint8_t p[3]={0,0,0};
        check(no_os_axi_io_read(0,0,&value)==-ENODEV);
        Backend a(7),b(11);
        {
            scoped_ad9361_context first(&a);
            check(no_os_spi_write_and_read(nullptr,p,3)==0 && p[2]==7);
            check(no_os_axi_io_read(2,3,&value)==0 && value==12);
            check(no_os_axi_io_write(0,0,0)==-EIO);
            try { scoped_ad9361_context nested(&b); check(ad9361_noos_get_active_context()==&b); throw 1; } catch(int) {}
            check(ad9361_noos_get_active_context()==&a);
            check(std::async(std::launch::async,[]{return ad9361_noos_get_active_context()==nullptr;}).get());
            no_os_gpio_init_param param{}; param.number=0; param.platform_ops=&ad9361_gpio_ops;
            no_os_gpio_desc* desc=nullptr;
            check(no_os_gpio_get(&desc,&param)==0);
            check(no_os_gpio_direction_output(desc,1)==0);
            check(no_os_gpio_set_value(desc,0)==0);
            uint8_t high=1; check(no_os_gpio_get_value(desc,&high)==0 && high==0);
            check(no_os_gpio_remove(desc)==0);
        }
        check(ad9361_noos_get_active_context()==nullptr);
        std::cout<<"PASS no-OS nested/thread-local SPI/AXI/GPIO dispatch\n";
    } catch(const std::exception& e) {std::cerr<<e.what()<<'\n'; return 1;}
}
