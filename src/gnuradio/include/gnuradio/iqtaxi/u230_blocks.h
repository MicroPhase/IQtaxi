#pragma once

#include <gnuradio/iqtaxi/rx_source.h>
#include <gnuradio/iqtaxi/tx_sink.h>

namespace gr {
namespace iqtaxi {

class IQTAXI_API u230_rx_source : virtual public gr::sync_block
{
public:
#if GR_VERSION_API >= 10
    using sptr = std::shared_ptr<u230_rx_source>;
#else
    typedef boost::shared_ptr<u230_rx_source> sptr;
#endif
    static sptr make(const std::string& addr, double rate, double lo,
                     unsigned mask, double gain, double gain_ch1, double bandwidth);
    virtual void configure_idle(double rate, double lo, double bandwidth) = 0;
    virtual bool set_gain(double gain) = 0;
    virtual bool set_gain_ch1(double gain) = 0;
    virtual uint64_t received_samples() const = 0;
    virtual uint64_t rx_gaps() const = 0;
    virtual bool failed() const = 0;
    virtual uint64_t applied_center_freq() const = 0;
    // Bracket a settled duplex restart while retaining the AD9361 context.
    virtual void retain_rf_for_retune(bool enable) = 0;
    virtual uint32_t applied_sample_rate() const = 0;
    virtual void configure_tuning(double rate, double rx_lo, double tx_lo,
                                  double rx_bandwidth, double tx_bandwidth) = 0;
};

class IQTAXI_API u230_tx_sink : virtual public gr::sync_block
{
public:
#if GR_VERSION_API >= 10
    using sptr = std::shared_ptr<u230_tx_sink>;
#else
    typedef boost::shared_ptr<u230_tx_sink> sptr;
#endif
    static sptr make(const std::string& addr, double rate, double lo, unsigned mask,
                     double attenuation, double attenuation_ch1, const std::string& mode);
    virtual void configure_idle(double rate, double lo) = 0;
    virtual uint64_t accepted_samples() const = 0;
    virtual uint64_t played_samples() const = 0;
    virtual bool failed() const = 0;
    virtual bool set_attenuation(double attenuation) = 0;
    virtual bool set_attenuation_ch1(double attenuation) = 0;
    virtual bool rf_enabled() const = 0;
    virtual uint64_t applied_center_freq() const = 0;
};

} // namespace iqtaxi
} // namespace gr
