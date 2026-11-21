#include "u230_discovery.hpp"
#include "u230_control_protocol.hpp"
#include "sdr/api/U230ControlDevice.hpp"

#include <cerrno>
#include <limits>
#include <stdexcept>
#include <system_error>

namespace sdr { namespace driver { namespace u230 {

int parse_fpga_id(const std::string& address)
{
    int value = 0;
    for (const unsigned char digit : address) {
        if (digit < '0' || digit > '9' ||
            value > (std::numeric_limits<int>::max() - (digit - '0')) / 10) {
            throw std::invalid_argument("U230 FPGA ID must be a nonnegative decimal int (empty selects 0)");
        }
        value = value * 10 + (digit - '0');
    }
    return value;
}

std::string normalize_address(const std::string& address)
{
    return std::to_string(parse_fpga_id(address));
}

probe_result probe(const std::string& address)
{
    probe_result result;
    try {
        const int id = parse_fpga_id(address);
        api::U230ControlDevice device(id); // Includes nonce/product/ABI checks.
        result.info = {std::to_string(id), id, device.info().build_id, device.info().capabilities};
        result.status = probe_status::available;
    } catch (const std::invalid_argument& error) {
        result.status = probe_status::invalid_address;
        result.error = error.what();
    } catch (const api::U230AccessError& error) {
        const auto code = error.code().default_error_condition();
        if (code == std::errc::resource_unavailable_try_again ||
            code == std::errc::operation_would_block) {
            result.status = probe_status::busy;
        } else if (code == std::errc::permission_denied ||
                   code == std::errc::operation_not_permitted) {
            result.status = probe_status::permission_denied;
        } else if (code == std::errc::no_such_file_or_directory ||
                   code == std::errc::no_such_device || code == std::errc::no_such_device_or_address) {
            result.status = probe_status::not_found;
        } else if (code == std::errc::invalid_argument) {
            result.status = probe_status::invalid_address;
        } else {
            result.status = probe_status::transport_error;
        }
        result.error = error.what();
    } catch (const std::system_error& error) {
        // An opened endpoint failed a control transfer. Do not turn ENODEV,
        // EAGAIN, EACCES, etc. at this stage into a discovery/open result.
        result.status = probe_status::transport_error;
        result.error = error.what();
    } catch (const protocol_error& error) {
        result.status = probe_status::incompatible;
        result.error = error.what();
    } catch (const api::U230RemoteError& error) {
        result.status = probe_status::incompatible;
        result.error = error.what();
    } catch (const std::runtime_error& error) {
        result.status = probe_status::transport_error;
        result.error = error.what();
    }
    return result;
}

}}} // namespace sdr::driver::u230
