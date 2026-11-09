#include "U230/u230_noos_platform.hpp"
#include <cerrno>
#include <iostream>
#include <map>
#include <stdexcept>
#include <vector>
using namespace sdr::driver;
void check(bool ok,const char* why) { if(!ok) throw std::runtime_error(why); }
int main() {
 try {
    std::vector<uint32_t> accesses; std::map<uint32_t,uint32_t> regs;
    u230_register_io io;
    io.read_spi=[&](uint16_t a){accesses.push_back(a); return uint8_t(a);};
    io.write_spi=[&](uint16_t a,uint8_t v){accesses.push_back(a); regs[a]=v;};
    io.read_axi=[&](uint32_t a){accesses.push_back(a); return regs[a];};
    io.write_axi=[&](uint32_t a,uint32_t v){accesses.push_back(a);regs[a]=v;};
    u230_noos_context context(io);
    uint8_t read[]={0x20,0x12,0,0,0}; // 3 bytes, descending address.
    check(context.spi_transfer(read,5)==0 && read[2]==0x12 && read[4]==0x10,"SPI descending read");
    uint8_t write[]={0x90,0x10,0xa5,0x5a};
    check(context.spi_transfer(write,4)==0 && regs[0x10]==0xa5 && regs[0xf]==0x5a,"SPI descending write");
    auto count=accesses.size(); uint8_t bad[]={0x10,0,1,2};
    check(context.spi_transfer(bad,4)==-EINVAL && accesses.size()==count,"SPI underflow must fail before IO");
    check(context.spi_transfer(read,3)==-EINVAL && accesses.size()==count,"short SPI packet");
    uint32_t value=0;
    check(context.axi_read(0xfffffffcu,4,&value)==-EINVAL,"AXI overflow");
    check(context.axi_write(0x44a00000,1,0)==-EINVAL,"AXI alignment");
    check(context.axi_read(0x44a10000,0x10000,&value)==-EINVAL,"AXI window");
    check(context.axi_read(0x44a00000,0,nullptr)==-EINVAL,"AXI null output");
    check(accesses.size()==count,"bad AXI issued IO");
    regs[0x44a10040]=0x100; regs[0x44a10048]=0x80;
    check(context.gpio_set_direction(0,true,true)==0 && regs[0x44a10040]==0x101 && regs[0x44a10048]==0x81,"GPIO preserve existing bits");
    check(context.gpio_set_value(0,false)==0 && regs[0x44a10040]==0x100,"GPIO RMW");
    regs[0x44a10050]=1;
    bool high=false; check(context.gpio_get_value(0,&high)==0 && high,"GPIO actual pin readback");
    check(context.gpio_set_value(9,true)==-EINVAL,"GPIO width");
    io.read_spi=[](uint16_t)->uint8_t {throw std::runtime_error("injected SPI failure");};
    u230_noos_context broken(io);
    check(broken.spi_transfer(read,5)==-EIO && !broken.last_error().empty(),"exception must not cross C ABI");
    std::cout<<"PASS U230 no-OS SPI/AXI/GPIO routing and failure latch\n";
 } catch(const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
}
