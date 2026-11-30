#ifndef IQTAXI_U230_DISCOVERY_HPP
#define IQTAXI_U230_DISCOVERY_HPP

#include <cstdint>
#include <string>

namespace sdr { namespace driver { namespace u230 {

// Syntax is independent of libant_pcie's current slot count. The transport
// validates whether a syntactically valid ID actually exists/is supported.
int parse_fpga_id(const std::string& address);
std::string normalize_address(const std::string& address);
// Header-only so the same routing predicate is used in OFF/Windows builds
// without pulling in the PCIe backend or transport library.
inline bool is_device_name(const std::string& name)
{
    return name == "U230" || name == "U230_PCIE";
}

struct discovery_info {
    std::string addr;
    int fpga_id = -1;
    uint32_t build_id = 0;
    uint32_t capabilities = 0;
};

enum class probe_status {
    available,
    invalid_address,
    busy,
    permission_denied,
    not_found,
    incompatible,
    transport_error
};

struct probe_result {
    probe_status status = probe_status::not_found;
    discovery_info info; // Populated only after a verified GET_INFO.
    std::string error;
};

// Only opens one explicit ID (empty = ID0), verifies GET_INFO and closes it.
// Not a system-wide enumerator. Never initializes RF, configures time, submits
// IQ DMA or retries a timed-out command. Busy/permissions retain diagnostics.
probe_result probe(const std::string& address = {});

}}} // namespace sdr::driver::u230
#endif
