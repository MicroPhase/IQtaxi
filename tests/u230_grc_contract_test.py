from types import SimpleNamespace
from unittest.mock import Mock, patch

try:
    from gnuradio import gr
    import SoapySDR  # noqa: F401
except ImportError as error:
    print(f'SKIP_U230_GRC_CONTRACT: {error}')
    raise SystemExit(77)

import iqtaxi_u230 as u

rx = u.rx_source('000', 4_000_000, 100e6, 3)
tx = u.tx_sink('0', 4_000_000, 100e6, 3)
assert rx._session is tx._session
for make in (
    lambda: u.tx_sink('0', 4_000_000, 100e6, 3),
    lambda: u.rx_source('1', 4_000_000, 100e6, 0),
):
    try:
        make()
    except ValueError:
        pass
    else:
        raise AssertionError('invalid stream registration was accepted')
a = u.rx_source('1', 4_000_000, 100e6, 1)
try:
    u.tx_sink('1', 4_000_000, 100e6, 2)
except ValueError:
    pass
else:
    raise AssertionError('mismatched physical masks were accepted')
print('PASS_U230_GRC_CONTRACT')

old_graph = gr.top_block()
new_graph = gr.top_block()
old_rx = u.rx_source('2', channel_mask=3, owner=old_graph)
old_tx = u.tx_sink('02', channel_mask=3, owner=old_graph)
new_rx = u.rx_source('2', channel_mask=1, owner=new_graph)
assert old_rx._session is old_tx._session
assert old_rx._session is not new_rx._session
print('PASS_U230_GRC_FLOWGRAPH_SCOPE')

session = old_rx._session
assert session.configure_idle(6_000_000, 101_000_001) == 101_000_000
assert (old_rx.rate, old_rx.frequency) == (6_000_000, 101_000_000)
assert (old_tx.rate, old_tx.frequency) == (old_rx.rate, old_rx.frequency)
assert (new_rx.rate, new_rx.frequency) == (4_000_000, 100_000_000)
session.device = object()
try:
    session.configure_idle(5_000_000, 102_000_000)
except RuntimeError:
    pass
else:
    raise AssertionError('active session accepted a rate/LO change')
finally:
    session.device = None
assert (old_rx.rate, old_rx.frequency) == (6_000_000, 101_000_000)
print('PASS_U230_GRC_IDLE_CONFIGURATION')


class FakeDevice:
    def __init__(self, kwargs):
        self.calls = [('open', kwargs)]
        self.fail_gain = False
        self.bandwidth = None
        self.gains = {}

    def getSampleRate(self, direction, channel):
        return 4_000_000

    def setFrequency(self, direction, channel, frequency):
        self.calls.append(('frequency', direction, channel, frequency))

    def setBandwidth(self, direction, channel, bandwidth):
        self.calls.append(('bandwidth', direction, channel, bandwidth))
        self.bandwidth = bandwidth

    def getBandwidth(self, direction, channel):
        self.calls.append(('get_bandwidth', direction, channel))
        return self.bandwidth

    def setGain(self, direction, channel, gain):
        self.calls.append(('gain', direction, channel, gain))
        if self.fail_gain:
            raise RuntimeError('injected gain failure')
        self.gains[direction, channel] = round(gain)

    def getGain(self, direction, channel):
        self.calls.append(('get_gain', direction, channel))
        return self.gains[direction, channel]

    def setupStream(self, direction, _format, channels):
        self.calls.append(('setup', direction, tuple(channels)))
        return direction

    def activateStream(self, stream):
        assert self.bandwidth == 24_000_000
        self.calls.append(('activate', stream))
        return 0

    def deactivateStream(self, stream):
        self.calls.append(('deactivate', stream))
        return 0

    def closeStream(self, stream):
        self.calls.append(('close', stream))


devices = []


def make_device(kwargs):
    device = FakeDevice(kwargs)
    devices.append(device)
    return device


assert rx.rf_bandwidth == 3_000_000  # Old flowgraphs keep their default.
rx_dir = SoapySDR.SOAPY_SDR_RX
tx_dir = SoapySDR.SOAPY_SDR_TX
with patch.object(u.soapy, 'Device', make_device):
    for addr, mask in [('3', 2), ('4', 3)]:
        source = u.rx_source(addr, channel_mask=mask, rf_bandwidth=24_000_000)
        sink = u.tx_sink(addr, channel_mask=mask)
        assert source.set_gain(19.0)
        assert sink.start() and source.start()  # TX may start first in GNU Radio.
        device = devices[-1]
        channel = source.channels[0]
        first_activate = device.calls.index(('activate', tx_dir))
        assert device.calls.index(('bandwidth', rx_dir, channel, 24_000_000)) < first_activate
        assert device.calls.index(('get_bandwidth', rx_dir, channel)) < first_activate
        assert sum(call[0] == 'bandwidth' for call in device.calls) == 1
        assert device.gains[rx_dir, channel] == 19

        before = len(device.calls)
        assert source.set_gain(27.8)
        assert source.gains[0] == 28
        assert device.calls[before:] == [('gain', rx_dir, channel, 27.8),
                                         ('get_gain', rx_dir, channel)]
        if mask == 3:
            assert source.set_gain_ch1(41)
            assert device.gains[rx_dir, 1] == 41
            assert device.gains[rx_dir, 0] == 28
        else:
            assert not source.set_gain_ch1(41)
            assert (rx_dir, 0) not in device.gains
        device.fail_gain = True
        applied = source.gains
        assert not source.set_gain(31)
        assert 'injected gain failure' in source.last_error
        assert source.gains == applied
        assert len(devices) == int(addr) - 2
        assert [call[0] for call in device.calls if call[0] in
                ('setup', 'activate', 'deactivate', 'close')] == ['setup', 'activate'] * 2
        assert sink.stop() and source.stop()

assert session.configure_idle(6_000_000, 101e6, 4_000_000) == 101e6
assert old_rx.rf_bandwidth == 4_000_000
for bandwidth in (199_999, 56_000_001, float('nan')):
    try:
        session.configure_idle(8_000_000, 103e6, bandwidth)
    except ValueError:
        pass
    else:
        raise AssertionError('invalid RX RF bandwidth was accepted')
    assert (old_rx.rate, old_rx.frequency, old_rx.rf_bandwidth) == (6_000_000, 101e6, 4_000_000)
print('PASS_U230_GRC_RX_RF_CONTROLS')

# An overflow marks a gap. The next read may already have fresh samples.
# Returning zero prematurely stalls inputless blocks in GNU Radio 3.8.
source = u.rx_source('5')
output = [u.np.empty(1024, u.np.complex64)]
source._stream = object()
read = Mock(side_effect=[SimpleNamespace(ret=code) for code in
                        (SoapySDR.SOAPY_SDR_OVERFLOW, 128)])
source._device = SimpleNamespace(readStream=read)
assert source.work([], output) == 128
assert read.call_count == 2
assert source.rx_overflows == 1

read.reset_mock(side_effect=True)
read.return_value = SimpleNamespace(ret=SoapySDR.SOAPY_SDR_OVERFLOW)
assert source.work([], output) == 0
assert read.call_count == 4
assert source.rx_overflows == 5

read.reset_mock()
read.return_value = SimpleNamespace(ret=SoapySDR.SOAPY_SDR_TIMEOUT)
assert source.work([], output) == 0
assert read.call_count == 1
assert source.last_error is None
print('PASS_U230_GRC_RX_OVERFLOW_RECOVERY')
