#include "u230_noos_platform.hpp"
#include <cerrno>
#include <exception>
#include <limits>
namespace sdr { namespace driver {
namespace {
bool valid_axi(uint32_t base,uint32_t offset) {
    if(offset>std::numeric_limits<uint32_t>::max()-base) return false;
    const uint32_t a=base+offset;
    return (a&3)==0 && ((a>=0x44a00000 && a<=0x44a0fffc) || (a>=0x44a10000 && a<=0x44a1fffc));
}
constexpr uint32_t gpio_out=0x44a10040, gpio_oe=0x44a10048, gpio_in=0x44a10050;
}
int32_t u230_noos_context::io_failure(const char* message) {
    if(error.empty()) error=message;
    return -EIO;
}
int32_t u230_noos_context::spi_transfer(uint8_t* data,uint16_t n) {
    if(!data || n<3) return -EINVAL;
    const uint16_t cmd=(uint16_t(data[0])<<8)|data[1];
    const unsigned reg=cmd&0x3ff, count=((cmd>>12)&7)+1;
    if(n!=count+2 || count>reg+1) return -EINVAL;
    try {
        for(unsigned i=0;i<count;++i) {
            if(cmd&0x8000) io.write_spi(reg-i,data[2+i]);
            else data[2+i]=io.read_spi(reg-i);
        }
        return 0;
    } catch(const std::exception& e) {return io_failure(e.what());}
      catch(...) {return io_failure("unknown SPI transport exception");}
}
int32_t u230_noos_context::axi_read(uint32_t base,uint32_t offset,uint32_t* value) {
    if(!value || !valid_axi(base,offset)) return -EINVAL;
    try {*value=io.read_axi(base+offset);return 0;}
    catch(const std::exception& e) {return io_failure(e.what());}
    catch(...) {return io_failure("unknown AXI read exception");}
}
int32_t u230_noos_context::axi_write(uint32_t base,uint32_t offset,uint32_t value) {
    if(!valid_axi(base,offset)) return -EINVAL;
    try {io.write_axi(base+offset,value);return 0;}
    catch(const std::exception& e) {return io_failure(e.what());}
    catch(...) {return io_failure("unknown AXI write exception");}
}
int32_t u230_noos_context::gpio_set_direction(uint32_t number,bool output,bool value) {
    if(number>8) return -EINVAL;
    uint32_t out=0,oe=0; int32_t ret=axi_read(gpio_out,0,&out);
    if(ret<0) return ret;
    ret=axi_read(gpio_oe,0,&oe); if(ret<0) return ret;
    const uint32_t mask=1u<<number;
    if(output) {out=value ? out|mask : out&~mask; oe|=mask;}
    else oe&=~mask;
    ret=axi_write(gpio_out,0,out); if(ret<0) return ret;
    return axi_write(gpio_oe,0,oe);
}
int32_t u230_noos_context::gpio_set_value(uint32_t number,bool value) {
    if(number>8) return -EINVAL;
    uint32_t out=0; int32_t ret=axi_read(gpio_out,0,&out); if(ret<0) return ret;
    const uint32_t mask=1u<<number;
    return axi_write(gpio_out,0,value ? out|mask : out&~mask);
}
int32_t u230_noos_context::gpio_get_value(uint32_t number,bool* value) {
    if(number>8 || !value) return -EINVAL;
    uint32_t in=0; int32_t ret=axi_read(gpio_in,0,&in);
    if(ret==0) *value=(in&(1u<<number))!=0;
    return ret;
}
}}
