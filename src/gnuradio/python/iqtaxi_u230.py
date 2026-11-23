"""GNU Radio Companion blocks for the IQTAXI U230 SoapySDR backend."""

import math
import threading
import time
import weakref

import numpy as np
from gnuradio import gr
import SoapySDR as soapy


_SESSIONS = weakref.WeakValueDictionary()
_SCOPED_SESSIONS = weakref.WeakKeyDictionary()
_SESSIONS_LOCK = threading.Lock()
_CHANNELS = {1: (0,), 2: (1,), 3: (0, 1)}
_TIMEOUT_US = 20_000
_RX_READ_ATTEMPTS = 4
_RATE_MIN, _RATE_MAX = 2_083_334, 61_440_000
_BANDWIDTH_MIN, _BANDWIDTH_MAX = 200_000, 56_000_000
_DEFAULT_BANDWIDTH = 3_000_000


def _validated_rate(rate):
    if not math.isfinite(rate) or not _RATE_MIN <= rate <= _RATE_MAX or int(rate) != rate:
        raise ValueError('U230 needs an integer sample rate from 2083334 to 61440000 Hz')
    return int(rate)


def _validated_bandwidth(bandwidth):
    if not math.isfinite(bandwidth) or not _BANDWIDTH_MIN <= bandwidth <= _BANDWIDTH_MAX:
        raise ValueError('U230 RX RF bandwidth must be between 200000 and 56000000 Hz')
    return round(bandwidth)


class _DeviceSession:
    def __init__(self, address):
        self.address = address
        self.blocks = weakref.WeakValueDictionary()
        self.lock = threading.Lock()
        self.device = None
        self.streams = {}

    def register(self, block):
        with self.lock:
            if self.device is not None or block.direction in self.blocks:
                raise ValueError('U230 supports one RX Source and one TX Sink per FPGA ID')
            for peer in self.blocks.values():
                if peer.mask != block.mask or peer.rate != block.rate:
                    raise ValueError('U230 RX and TX require the same physical channel mask and sample rate')
            self.blocks[block.direction] = block

    def start(self, block):
        with self.lock:
            if block.direction in self.streams:
                raise RuntimeError('U230 stream already active')
            device = self.device
            if device is None:
                tx = self.blocks.get(soapy.SOAPY_SDR_TX)
                device = soapy.Device(dict(driver='U230_PCIE', addr=self.address,
                                           tx_mode=tx.tx_mode if tx is not None else 'off'))
                if device.getSampleRate(block.direction, block.channels[0]) != block.rate:
                    device.setSampleRate(block.direction, block.channels[0], block.rate)
                blocks = list(self.blocks.items())
                for direction, owner in blocks:
                    device.setFrequency(direction, owner.channels[0], owner.frequency)
                rx = self.blocks.get(soapy.SOAPY_SDR_RX)
                if rx is not None:
                    # Both RX channels share one AD9361 RF bandwidth.
                    channel = rx.channels[0]
                    device.setBandwidth(rx.direction, channel, rx.rf_bandwidth)
                    actual = device.getBandwidth(rx.direction, channel)
                    if actual != rx.rf_bandwidth:
                        raise RuntimeError(f'U230 RX RF bandwidth requested {rx.rf_bandwidth} Hz, got {actual} Hz')
                for direction, owner in blocks:
                    for channel, gain in zip(owner.channels, owner.gains):
                        device.setGain(direction, channel, gain)
            stream = device.setupStream(block.direction, soapy.SOAPY_SDR_CF32, list(block.channels))
            try:
                result = device.activateStream(stream)
                if result != 0:
                    raise RuntimeError(f'U230 activation failed ({soapy.errToStr(result)})')
            except BaseException:
                device.closeStream(stream)
                raise
            self.device = device
            self.streams[block.direction] = stream
            return device, stream

    def configure_idle(self, rate, frequency, rf_bandwidth=None):
        rate = _validated_rate(rate)
        if not math.isfinite(frequency) or not 70e6 <= frequency <= 6e9:
            raise ValueError('U230 duplex LO must be in the common RX/TX frequency range')
        frequency = 2 * round(frequency / 2)
        if rf_bandwidth is not None:
            rf_bandwidth = _validated_bandwidth(rf_bandwidth)
        with self.lock:
            if self.device is not None:
                raise RuntimeError('Stop the U230 flowgraph before changing RF settings')
            for block in self.blocks.values():
                block.rate = rate
                block.frequency = frequency
            rx = self.blocks.get(soapy.SOAPY_SDR_RX)
            if rx is not None and rf_bandwidth is not None:
                rx.rf_bandwidth = rf_bandwidth
        return frequency

    def stop(self, direction):
        with self.lock:
            stream = self.streams.pop(direction)
            try:
                result = self.device.deactivateStream(stream)
                if result != 0:
                    raise RuntimeError(f'U230 stop failed ({soapy.errToStr(result)})')
            finally:
                try:
                    self.device.closeStream(stream)
                finally:
                    if not self.streams:
                        self.device = None


class _U230Block(gr.sync_block):
    def __init__(self, name, direction, address, rate, frequency, mask, gains, tx_mode='off', owner=None):
        if not isinstance(address, str) or not address.isascii() or not address.isdecimal():
            raise ValueError('U230 FPGA ID must contain decimal digits')
        address = str(int(address))
        if int(address) > 2_147_483_647 or mask not in _CHANNELS:
            raise ValueError('Invalid U230 FPGA ID or channel mask')
        if not math.isfinite(frequency) or not all(math.isfinite(gain) for gain in gains):
            raise ValueError('U230 frequency and gain must be finite')
        self.direction = direction
        self.rate = _validated_rate(rate)
        self.frequency = frequency
        self.mask = mask
        self.channels = _CHANNELS[mask]
        self.gains = gains
        self.tx_mode = tx_mode
        self.last_error = None
        self._device = self._stream = None
        ports = [np.complex64] * len(self.channels)
        is_rx = direction == soapy.SOAPY_SDR_RX
        gr.sync_block.__init__(self, name=name, in_sig=None if is_rx else ports,
                               out_sig=ports if is_rx else None)
        with _SESSIONS_LOCK:
            sessions = _SESSIONS if owner is None else _SCOPED_SESSIONS.setdefault(
                owner, weakref.WeakValueDictionary())
            session = sessions.get(address)
            if session is None:
                session = _DeviceSession(address)
                sessions[address] = session
            session.register(self)
            self._session = session

    def start(self):
        self.last_error = None
        self._device, self._stream = self._session.start(self)
        return True

    def stop(self):
        if self._device is None:
            return True
        try:
            self._session.stop(self.direction)
        except Exception as error:
            self._report_error(str(error))
            return False
        finally:
            self._device = self._stream = None
        return True

    def _report_error(self, message):
        self.last_error = message
        gr.logger(self.name()).error(message)

    def _work_result(self, result):
        if result.ret >= 0:
            return result.ret
        if result.ret == soapy.SOAPY_SDR_TIMEOUT:
            return 0
        self._report_error(f'U230 stream failed ({soapy.errToStr(result.ret)})')
        return -1  # GNU Radio WORK_DONE


class rx_source(_U230Block):
    def __init__(self, addr='0', sample_rate=4e6, center_freq=100e6, channel_mask=1,
                 gain=20.0, gain_ch1=20.0, *, rf_bandwidth=_DEFAULT_BANDWIDTH, owner=None):
        self.rf_bandwidth = _validated_bandwidth(rf_bandwidth)
        self.rx_overflows = 0
        self._next_overflow_warning = 0.0
        super().__init__('U230 RX Source', soapy.SOAPY_SDR_RX, addr, sample_rate,
                         center_freq, channel_mask, (gain, gain_ch1), owner=owner)

    def set_gain(self, gain):
        return self._set_port_gain(0, gain)

    def set_gain_ch1(self, gain):
        return self._set_port_gain(1, gain)

    def _set_port_gain(self, port, gain):
        with self._session.lock:
            try:
                if port >= len(self.channels):
                    raise ValueError(f'RX port {port} is not enabled')
                if not math.isfinite(gain):
                    raise ValueError('gain must be finite')
                channel = self.channels[port]
                device = self._session.device
                if device is not None:
                    device.setGain(self.direction, channel, gain)
                    gain = device.getGain(self.direction, channel)
                gains = list(self.gains)
                gains[port] = gain
                self.gains = tuple(gains)
                return True
            except Exception as error:
                self._report_error(f'U230 RX gain update failed: {error}')
                return False

    def work(self, input_items, output_items):
        # GRC 3.8 can put an inputless block to sleep for 250 ms after a zero return.
        # OVERFLOW is a gap notification. Read again while the output buffer is available.
        for _ in range(_RX_READ_ATTEMPTS):
            result = self._device.readStream(self._stream, output_items, len(output_items[0]),
                                             timeoutUs=_TIMEOUT_US)
            if result.ret != soapy.SOAPY_SDR_OVERFLOW:
                return self._work_result(result)
            self.rx_overflows += 1
            now = time.monotonic()
            if now >= self._next_overflow_warning:
                gr.logger(self.name()).warn(f'U230 RX overflow ({self.rx_overflows} gaps reported)')
                self._next_overflow_warning = now + 1.0
        return 0


class tx_sink(_U230Block):
    def __init__(self, addr='0', sample_rate=4e6, center_freq=100e6, channel_mask=1,
                 attenuation=60.0, attenuation_ch1=60.0, tx_mode='muted', *, owner=None):
        if tx_mode not in ('muted', 'rf'):
            raise ValueError('U230 TX mode must be muted or rf')
        if not all(0 <= value <= 89.75 for value in (attenuation, attenuation_ch1)):
            raise ValueError('U230 TX attenuation must be between 0 and 89.75 dB')
        gains = (-attenuation, -attenuation_ch1) if tx_mode == 'rf' else (-89.75, -89.75)
        super().__init__('U230 TX Sink', soapy.SOAPY_SDR_TX, addr, sample_rate,
                         center_freq, channel_mask, gains, tx_mode, owner=owner)

    def work(self, input_items, output_items):
        result = self._device.writeStream(self._stream, input_items, len(input_items[0]),
                                          timeoutUs=_TIMEOUT_US)
        return self._work_result(result)


def configure_demo(flow):
    """Collect RF settings before GRC starts either stream."""
    from PyQt5 import Qt

    if flow.rx._session is not flow.tx._session:
        raise ValueError('U230 duplex demo requires RX and TX on the same FPGA ID')
    dialog = Qt.QDialog(flow)
    dialog.setWindowTitle(f'U230 PCIe | {len(flow.rx.channels)}R{len(flow.tx.channels)}T')
    form = Qt.QFormLayout(dialog)
    rate = Qt.QSpinBox(dialog)
    rate.setRange(_RATE_MIN, _RATE_MAX)
    rate.setSuffix(' Hz')
    rate.setSingleStep(100_000)
    rate.setValue(flow.rx.rate)
    form.addRow('Sample rate', rate)
    lo = Qt.QDoubleSpinBox(dialog)
    lo.setDecimals(6)
    lo.setRange(70, 6000)
    lo.setSuffix(' MHz')
    lo.setValue(flow.rx.frequency / 1e6)
    form.addRow('RF center', lo)
    bandwidth = Qt.QDoubleSpinBox(dialog)
    bandwidth.setDecimals(6)
    bandwidth.setRange(_BANDWIDTH_MIN / 1e6, _BANDWIDTH_MAX / 1e6)
    bandwidth.setSuffix(' MHz')
    bandwidth.setSingleStep(1)
    bandwidth.setValue(flow.rx.rf_bandwidth / 1e6)
    form.addRow('RX RF bandwidth', bandwidth)
    buttons = Qt.QDialogButtonBox(Qt.QDialogButtonBox.Ok | Qt.QDialogButtonBox.Cancel, parent=dialog)
    buttons.button(Qt.QDialogButtonBox.Ok).setText('Start')
    buttons.accepted.connect(dialog.accept)
    buttons.rejected.connect(dialog.reject)
    form.addRow(buttons)
    if dialog.exec_() != Qt.QDialog.Accepted:
        raise SystemExit(0)

    frequency = flow.rx._session.configure_idle(rate.value(), lo.value() * 1e6,
                                                 bandwidth.value() * 1e6)
    flow.set_samp_rate(rate.value())
    flow.set_lo_freq(frequency)
    # Stop without leaving an incomplete packet in the Soapy TX streamer.
    flow.tx.set_output_multiple(1020 // len(flow.tx.channels))
