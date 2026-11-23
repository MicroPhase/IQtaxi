import threading
import time

import numpy as np
import SoapySDR as s


def check(ok, message):
    if not ok:
        raise RuntimeError(message)


d = s.Device(dict(driver='U230_PCIE', addr='0', tx_mode='muted'))
check(d.getNumChannels(s.SOAPY_SDR_TX) == 2, 'TX capability missing')
for channels in ([0], [1], [0, 1]):
    for fmt in (s.SOAPY_SDR_CS16, s.SOAPY_SDR_CF32):
        rx = d.setupStream(s.SOAPY_SDR_RX, s.SOAPY_SDR_CF32, channels)
        tx = d.setupStream(s.SOAPY_SDR_TX, fmt, channels)
        mtu = d.getStreamMTU(tx)
        check(mtu == 1020 // len(channels), 'unexpected TX MTU')
        samples = [np.zeros(mtu * 17, np.uint32 if fmt == s.SOAPY_SDR_CS16 else np.complex64)
                   for _ in channels]
        recv = [np.zeros(mtu, np.complex64) for _ in channels]
        check(d.activateStream(rx) == 0, 'RX activate failed')
        try:
            check(d.activateStream(tx, s.SOAPY_SDR_HAS_TIME, 1000000) == s.SOAPY_SDR_NOT_SUPPORTED,
                  'timed TX activation accepted')
            check(d.activateStream(tx) == 0, 'TX activate failed')
            check(d.writeStream(tx, samples, mtu - 13).ret == mtu - 13, 'first partial write failed')
            check(d.writeStream(tx, samples, 37).ret == 13, 'packet completion did not return short count')
            check(d.writeStream(tx, samples, 5 * mtu).ret == 5 * mtu, 'bulk send failed')
            check(d.deactivateStream(tx) == 0, 'TX drain failed')
            first = d.readStream(rx, recv, mtu, timeoutUs=200000)
            check(first.ret == mtu, f'RX stalled after TX STOP: {first.ret}')
            check(d.activateStream(tx) == 0, 'TX restart failed')
            check(d.writeStream(tx, samples, mtu - 1).ret == mtu - 1, 'incomplete write failed')
            check(d.deactivateStream(tx) == s.SOAPY_SDR_STREAM_ERROR, 'incomplete STOP silently succeeded')
            check(d.activateStream(tx) == 0, 'restart after partial failed')
            check(d.writeStream(tx, samples, mtu).ret == mtu, 'restart write failed')
            check(d.deactivateStream(tx) == 0, 'restart STOP failed')
            second = d.readStream(rx, recv, mtu, timeoutUs=200000)
            check(second.ret == mtu and second.timeNs > first.timeNs, 'RX did not advance across TX reopen')
        finally:
            d.closeStream(tx)
            check(d.deactivateStream(rx) == 0, 'RX stop failed')
            d.closeStream(rx)
        print('PASS_SOAPY_TX', channels, fmt, mtu, flush=True)

# Run a consumer throughout TX DMA and the final drain, without waiting until
# STOP to consume the already-buffered RX prefix.
channels = [0, 1]
rx = d.setupStream(s.SOAPY_SDR_RX, s.SOAPY_SDR_CF32, channels)
tx = d.setupStream(s.SOAPY_SDR_TX, s.SOAPY_SDR_CF32, channels)
mtu = d.getStreamMTU(tx)
packets = 8192
chunk = 32 * mtu
source = [np.full(chunk, 0.0625 - 0.125j, np.complex64),
          np.full(chunk, -0.25 + 0.0625j, np.complex64)]
reader_stop = threading.Event()
rx_progress = [0]
rx_errors = []


def read_rx():
    output = [np.empty(chunk, np.complex64) for _ in channels]
    expected = None
    while not reader_stop.is_set():
        result = d.readStream(rx, output, chunk, timeoutUs=10000)
        if result.ret == s.SOAPY_SDR_TIMEOUT:
            continue
        if result.ret <= 0 or (expected is not None and expected != result.timeNs):
            rx_errors.append((result.ret, expected, result.timeNs))
            return
        rx_progress[0] += result.ret
        expected = result.timeNs + result.ret * 250  # 4 MS/s


check(d.activateStream(rx) == 0, 'sustained RX activate failed')
reader = threading.Thread(target=read_rx)
reader.start()
try:
    check(d.activateStream(tx) == 0, 'sustained TX activate failed')
    remaining = packets * mtu
    while remaining:
        result = d.writeStream(tx, source, min(remaining, chunk), timeoutUs=100000)
        check(result.ret > 0, f'sustained TX write failed: {result.ret}')
        remaining -= result.ret
    check(d.deactivateStream(tx) == 0, 'sustained TX drain failed')
    received_at_stop = rx_progress[0]
    deadline = time.monotonic() + 0.5
    while rx_progress[0] <= received_at_stop and time.monotonic() < deadline and not rx_errors:
        time.sleep(0.001)
    check(not rx_errors, f'RX error during TX playback and drain: {rx_errors}')
    check(rx_progress[0] > received_at_stop and received_at_stop > 1_000_000,
          'RX progress missing before or after TX stop')
    print(f'PASS_SOAPY_DUPLEX tx_samples_per_channel={packets * mtu} '
          f'rx_samples_per_channel={rx_progress[0]} rate=4000000', flush=True)
finally:
    reader_stop.set()
    reader.join()
    d.closeStream(tx)
    check(d.deactivateStream(rx) == 0, 'sustained RX stop failed')
    d.closeStream(rx)
