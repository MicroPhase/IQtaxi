#include "u230_windows_control.hpp"
#include "u230_pcie_transport.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winioctl.h>
#include <cfgmgr32.h>
#include <initguid.h>
#include <ant_pcie_win.h>

#include <algorithm>
#include <cwchar>
#include <string>
#include <system_error>
#include <vector>

namespace sdr::driver::u230 {
namespace {

[[noreturn]] void win_error(DWORD error, const char* operation)
{
    throw std::system_error(static_cast<int>(error), std::system_category(), operation);
}

struct ioctl_event {
    const HANDLE handle = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    const DWORD error = handle ? ERROR_SUCCESS : GetLastError();
    ~ioctl_event() { if (handle) CloseHandle(handle); }
};

std::wstring interface_path(unsigned index)
{
    GUID interface_guid = GUID_DEVINTERFACE_ANT_PCIE;
    for (unsigned attempt = 0; attempt != 4; ++attempt) {
        ULONG length = 0;
        auto status = CM_Get_Device_Interface_List_SizeW(&length, &interface_guid, nullptr,
                                                         CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
        if (status != CR_SUCCESS)
            win_error(CM_MapCrToWin32Err(status, ERROR_GEN_FAILURE), "size of U230 interface list");
        if (length == 0)
            win_error(ERROR_DEVICE_NOT_CONNECTED, "no active U230 interface at that index");

        std::vector<wchar_t> list(length, L'\0');
        status = CM_Get_Device_Interface_ListW(&interface_guid, nullptr, list.data(), length,
                                               CM_GET_DEVICE_INTERFACE_LIST_PRESENT);
        if (status == CR_BUFFER_SMALL)
            continue;
        if (status != CR_SUCCESS)
            win_error(CM_MapCrToWin32Err(status, ERROR_GEN_FAILURE), "enumerate U230 interfaces");

        std::vector<std::wstring> paths;
        for (const wchar_t* path = list.data(); *path != L'\0'; path += std::wcslen(path) + 1)
            paths.emplace_back(path);
        if (index >= paths.size())
            win_error(ERROR_DEVICE_NOT_CONNECTED, "no active U230 interface at that index");
        std::sort(paths.begin(), paths.end());
        return paths[index];
    }
    win_error(ERROR_RETRY, "U230 interfaces changed during enumeration");
}

} // namespace

windows_control::windows_control(unsigned index)
{
    const auto path = interface_path(index);
    _handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ,
                          nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
    if (_handle == INVALID_HANDLE_VALUE)
        win_error(GetLastError(), "open U230 control interface");
}

windows_control::~windows_control()
{
    CloseHandle(_handle);
}

bool windows_control::ioctl(DWORD code, void* input, DWORD input_bytes,
                            void* output, DWORD output_bytes, DWORD& returned, WindowsIoctlTiming* timing) const
{
    // Each caller waits for its own IOCTL. RX and TX can reach the driver's
    // queue independently while keeping both rings on the same file object.
    thread_local ioctl_event event;
    if (!event.handle) {
        SetLastError(event.error);
        return false;
    }
    OVERLAPPED operation{};
    operation.hEvent = event.handle;
    using clock = std::chrono::steady_clock;
    const auto begin = timing ? clock::now() : clock::time_point{};
    const BOOL completed = DeviceIoControl(_handle, code, input, input_bytes, output, output_bytes, nullptr, &operation);
    const DWORD submit_error = completed ? ERROR_SUCCESS : GetLastError();
    if (submit_error && submit_error != ERROR_IO_PENDING)
        return false;
    const auto submitted = timing ? clock::now() : clock::time_point{};
    const BOOL result = GetOverlappedResult(_handle, &operation, &returned, TRUE);
    const DWORD result_error = result ? ERROR_SUCCESS : GetLastError();
    if (timing)
        *timing = {submitted - begin, clock::now() - submitted, submit_error == ERROR_IO_PENDING};
    if (!result) SetLastError(result_error);
    return result != FALSE;
}

response windows_control::transact(const request& value, uint32_t timeout_ms) const
{
    static_assert(packet_bytes == ANT_PCIE_CONTROL_BYTES, "mismatched U230 frame size");
    if (timeout_ms == 0 || timeout_ms > ANT_PCIE_CONTROL_MAX_TIMEOUT_MS)
        throw std::invalid_argument("U230 control timeout is outside the Windows driver limit");
    if (value.seq == 0)
        throw std::invalid_argument("U230 control sequence zero is reserved");

    const auto command = encode_request(value);
    ANT_PCIE_CONTROL_V1 input{ANT_PCIE_ABI_VERSION, timeout_ms, {}};
    std::copy(command.begin(), command.end(), input.command);
    std::array<uint8_t, packet_bytes> reply{};
    DWORD transferred = 0;
    if (!ioctl(IOCTL_ANT_PCIE_CONTROL, &input, sizeof(input),
               reply.data(), static_cast<DWORD>(reply.size()), transferred))
        win_error(GetLastError(), "U230 PCIe control exchange");
    return decode_response(reply.data(), transferred, value.seq, value.target, value.opcode);
}

std::array<uint8_t, 4096> windows_control::receive_iq_packet(uint32_t timeout_ms) const
{
    if (timeout_ms == 0 || timeout_ms > ANT_PCIE_CONTROL_MAX_TIMEOUT_MS)
        throw std::invalid_argument("U230 IQ receive timeout is outside the Windows driver limit");

    ANT_PCIE_RX_PACKET_V1 input{ANT_PCIE_ABI_VERSION, timeout_ms};
    std::array<uint8_t, ANT_PCIE_IQ_PACKET_BYTES> packet{};
    DWORD transferred = 0;
    if (!ioctl(IOCTL_ANT_PCIE_RX_PACKET, &input, sizeof(input),
               packet.data(), static_cast<DWORD>(packet.size()), transferred))
        win_error(GetLastError(), "U230 PCIe IQ receive");
    if (transferred != packet.size())
        throw protocol_error("U230 PCIe driver returned an incomplete IQ packet");
    return packet;
}

void windows_control::send_iq_packet(const std::array<uint8_t, 4096>& packet,
                                     uint32_t timeout_ms) const
{
    if (timeout_ms == 0 || timeout_ms > ANT_PCIE_CONTROL_MAX_TIMEOUT_MS)
        throw std::invalid_argument("U230 IQ transmit timeout is outside the Windows driver limit");

    ANT_PCIE_TX_PACKET_V1 input{ANT_PCIE_ABI_VERSION, timeout_ms, {}};
    std::copy(packet.begin(), packet.end(), input.packet);
    DWORD transferred = 0;
    if (!ioctl(IOCTL_ANT_PCIE_TX_PACKET, &input, sizeof(input), nullptr, 0, transferred))
        win_error(GetLastError(), "U230 PCIe IQ transmit");
}

void windows_control::open_ring(bool transmit) const
{
    ANT_PCIE_RING_V1 input{ANT_PCIE_ABI_VERSION, ANT_PCIE_RING_OPEN, transmit, 0, 0};
    DWORD returned = 0;
    if (!ioctl(IOCTL_ANT_PCIE_IQ_RING, &input, sizeof(input), nullptr, 0, returned))
        win_error(GetLastError(), transmit ? "open U230 TX ring" : "open U230 RX ring");
}

void windows_control::close_ring(bool transmit) const
{
    ANT_PCIE_RING_V1 input{ANT_PCIE_ABI_VERSION, ANT_PCIE_RING_CLOSE, transmit, 0, 0};
    DWORD returned = 0;
    if (!ioctl(IOCTL_ANT_PCIE_IQ_RING, &input, sizeof(input), nullptr, 0, returned))
        win_error(GetLastError(), transmit ? "close U230 TX ring" : "close U230 RX ring");
}

void windows_control::submit_ring(bool transmit, unsigned slot, uint32_t bytes,
                                  const uint8_t* data, WindowsIoctlTiming* timing) const
{
    if (transmit && !data)
        throw std::invalid_argument("U230 TX ring requires a data buffer");
    ANT_PCIE_RING_V1 input{ANT_PCIE_ABI_VERSION, ANT_PCIE_RING_SUBMIT, transmit, slot, bytes};
    DWORD returned = 0;
    const DWORD code = transmit ? IOCTL_ANT_PCIE_RING_TX : IOCTL_ANT_PCIE_IQ_RING;
    if (!ioctl(code, &input, sizeof(input), const_cast<uint8_t*>(data), transmit ? bytes : 0, returned, timing))
        win_error(GetLastError(), transmit ? "submit U230 TX ring slot" : "submit U230 RX ring slot");
}

bool windows_control::reap_ring(bool transmit, unsigned slot, uint32_t bytes, uint8_t* data) const
{
    if (!transmit && !data)
        throw std::invalid_argument("U230 RX ring requires a data buffer");
    ANT_PCIE_RING_V1 input{ANT_PCIE_ABI_VERSION, ANT_PCIE_RING_REAP, transmit, slot, bytes};
    DWORD returned = 0;
    const DWORD expected = transmit ? 0 : bytes;
    if (!ioctl(IOCTL_ANT_PCIE_IQ_RING, &input, sizeof(input), data, expected, returned)) {
        const DWORD error = GetLastError();
        if (error == ERROR_NO_MORE_ITEMS || error == ERROR_NO_MORE_FILES)
            return false;
        win_error(error, transmit ? "reap U230 TX ring slot" : "reap U230 RX ring slot");
    }
    if (returned != expected)
        throw protocol_error("U230 PCIe ring returned an unexpected byte count");
    return true;
}

} // namespace sdr::driver::u230
