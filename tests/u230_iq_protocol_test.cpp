#include "../src/driver/U230/u230_iq_protocol.hpp"
#include "../src/driver/M300/m300_xdma_protocol.hpp"
#include "data/u230_iq_vectors.hpp"
#include <array>
#include <cmath>
#include <iostream>
#include <stdexcept>
using namespace sdr::driver::u230;
void check(bool b) { if (!b) throw std::runtime_error("IQ protocol mismatch"); }
template<class F> void rejects(F f, iq_error_code c) {
    try { f(); } catch (const iq_protocol_error& e) { check(e.code == c); return; }
    throw std::runtime_error("invalid IQ packet accepted");
}
int main() { try {
    for (const auto& v : iq_test_vectors) {
        iq_header h{v.length, v.sid, v.seq, v.tick};
        std::array<uint8_t,16> bytes{};
        encode_iq_header(bytes.data(), v.tx, h);
        check(bytes == v.bytes);
        sdr::driver::m300_header ref{};
        ref.length=h.length; ref.sid=h.sid; ref.seq=h.seq;
        ref.magic_type=v.tx ? 0x5504 : 0x5503;
        std::array<uint8_t,16> oracle{};
        sdr::driver::write_header(oracle.data(), ref);
        sdr::driver::store_le64(oracle.data()+8,h.timestamp);
        check(bytes == oracle);
        const auto got=decode_iq_header(bytes.data(),16,v.tx);
        const auto parsed=sdr::driver::parse_header(bytes.data());
        check(got.length==parsed.length && got.sid==parsed.sid && got.seq==parsed.seq && got.timestamp==h.timestamp);
        for(size_t n=0;n<16;++n) rejects([&]{decode_iq_header(bytes.data(),n,v.tx);},iq_error_code::short_header);
        auto bad=bytes; bad[6]^=1;
        rejects([&]{decode_iq_header(bad.data(),16,v.tx);},iq_error_code::bad_magic);
        bad=bytes; bad[3]^=1;
        rejects([&]{decode_iq_header(bad.data(),16,v.tx);},iq_error_code::bad_sid);
    }
    for(bool tx : {false,true}) {
        std::array<uint8_t,16> payload{};
        for(size_t n=0;n<4;++n) encode_sc16(payload.data()+4*n,tx,iq_samples[n][0],iq_samples[n][1]);
        check(payload==(tx?iq_tx_payload:iq_rx_payload));
        // In dual-channel mode adjacent words are CH0/CH1 at the same tick.
        for(size_t tick=0;tick<2;++tick) for(size_t ch=0;ch<2;++ch) {
            int16_t i,q;size_t index=tick*2+ch;
            decode_sc16(payload.data()+4*index,tx,i,q);
            check(i==iq_samples[index][0] && q==iq_samples[index][1]);
        }
    }
    for(uint32_t n : {0u,16u,31u,33u,4097u,0x1000020u}) {
        iq_header h{n,0,0,0}; std::array<uint8_t,16> b{};
        rejects([&]{encode_iq_header(b.data(),true,h);},iq_error_code::bad_length);
        if(n<=0xffffff) {
            h.length=32;encode_iq_header(b.data(),true,h);iq_store_le(b.data(),n,3);
            rejects([&]{decode_iq_header(b.data(),16,true);},iq_error_code::bad_length);
        }
    }
    for(int i : {-32768,-1234,0,1234,32767}) for(int q : {-32768,-7,0,7,32767}) {
        std::array<uint8_t,4> rx{},tx{};
        encode_sc16(rx.data(),false,int16_t(i),int16_t(q));
        encode_sc16(tx.data(),true,int16_t(i),int16_t(q));
        check(uint16_t(rx[0]|uint16_t(rx[1])<<8)==uint16_t(i));
        check(uint16_t(tx[0]|uint16_t(tx[1])<<8)==uint16_t(q));
        for(bool direction : {false,true}) {
            int16_t a,b; decode_sc16((direction?tx:rx).data(),direction,a,b);
            check(a==i && b==q);
        }
    }
    check(cf32_to_sc16(2)==32767 && cf32_to_sc16(-2)==-32767);
    check(cf32_to_sc16(.5f)==16383 && sc16_to_cf32(-32768)==-1.f);
    rejects([]{cf32_to_sc16(NAN);},iq_error_code::nonfinite_sample);
    rejects([]{cf32_to_sc16(INFINITY);},iq_error_code::nonfinite_sample);
    check(samples_per_channel(4096,1)==1020 && samples_per_channel(4096,3)==510);
    rejects([]{samples_per_channel(32,2);},iq_error_code::bad_mask);
} catch(const std::exception& e) { std::cerr<<e.what()<<'\n'; return 1; }
std::cout<<"PASS_U230_IQ_PROTOCOL\n";
}
