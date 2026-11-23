"""Manual U230 regression. The only allowed TX mode for this test is muted."""

import argparse
import threading
import time

import numpy as np
import SoapySDR as s


RX, TX = s.SOAPY_SDR_RX, s.SOAPY_SDR_TX
RATE = 4_000_000
LO = 1_860_000_000


def check(condition, message):
    if not condition:
        raise RuntimeError(message)


def verify(device, channels, duplex):
    device.setFrequency(RX, channels[0], LO)
    for channel in (0, 1):
        device.setGain(RX, channel, 20)
    rx = device.setupStream(RX, s.SOAPY_SDR_CF32, channels)
    tx = device.setupStream(TX, s.SOAPY_SDR_CF32, channels) if duplex else None
    mtu = device.getStreamMTU(rx)
    chunk = mtu * 32
    stop = threading.Event()
    reader = None
    samples = 0
    read_error = None
    tx_active = rx_active = False
    sent = 0

    def receive():
        nonlocal samples, read_error
        buffers = [np.empty(chunk, np.complex64) for _ in channels]
        expected = None
        try:
            while not stop.is_set():
                result = device.readStream(rx, buffers, chunk, timeoutUs=20_000)
                if result.ret == s.SOAPY_SDR_TIMEOUT:
                    continue
                check(result.ret > 0 and result.flags & s.SOAPY_SDR_HAS_TIME,
                      f"RX read error {result.ret}, flags {result.flags}")
                check(expected is None or expected == result.timeNs,
                      f"RX timestamp discontinuity: {expected} != {result.timeNs}")
                samples += result.ret
                expected = result.timeNs + result.ret * (1_000_000_000 // RATE)
        except Exception as error:
            read_error = error

    def wait_samples(target):
        deadline = time.monotonic() + 1
        while samples < target and read_error is None and time.monotonic() < deadline:
            time.sleep(0.001)
        check(read_error is None, f"RX failed: {read_error}")
        check(samples >= target, "RX made no sample progress")

    def change_gain(channel, value, peer):
        progress = samples
        device.setGain(RX, channel, value)
        check(device.getGain(RX, channel) == value, "target RX hardware gain differs")
        check(device.getGain(RX, 1 - channel) == peer, "gain update changed peer RX")
        check(device.getFrequency(RX, channel) == LO and
              device.getSampleRate(RX, channel) == RATE and
              device.getBandwidth(RX, channel) == 3_000_000, "RX RF settings changed")
        if duplex:
            check(device.getFrequency(TX, 0) == tx_lo and
                  all(device.getGain(TX, c) == -89.75 for c in channels),
                  "RX gain changed TX settings")
        return progress

    try:
        check(device.activateStream(rx) == 0, "RX activate failed")
        rx_active = True
        reader = threading.Thread(target=receive)
        reader.start()
        wait_samples(chunk)
        if tx is None:
            channel = channels[0]
            wait_samples(change_gain(channel, 39, 20) + chunk)
            wait_samples(change_gain(channel, -3, 20) + chunk)
            wait_samples(change_gain(channel, 20, 20) + chunk)
        else:
            tx_lo = device.getFrequency(TX, 0)
            check(device.activateStream(tx) == 0, "TX activate failed")
            tx_active = True
            buffers = [np.zeros(chunk, np.complex64) for _ in channels]
            updates = {2048 * mtu: (0, 39, 20), 4096 * mtu: (1, -3, 39),
                       6144 * mtu: (0, 20, -3)}
            last_update = samples
            while sent < 8192 * mtu:
                if sent in updates:
                    last_update = change_gain(*updates.pop(sent))
                next_update = min(updates, default=8192 * mtu)
                result = device.writeStream(tx, buffers, min(chunk, next_update - sent), timeoutUs=100_000)
                check(result.ret > 0, f"TX write failed: {result.ret}")
                sent += result.ret
                check(read_error is None, f"RX failed during TX: {read_error}")
            check(not updates, "missed a gain update during playback")
            check(device.deactivateStream(tx) == 0, "TX settlement failed")
            tx_active = False
            wait_samples(last_update + chunk)
    finally:
        stop.set()
        if reader:
            reader.join()
        try:
            if tx is not None:
                try:
                    if tx_active:
                        check(device.deactivateStream(tx) == 0, "TX stop failed")
                finally:
                    device.closeStream(tx)
        finally:
            try:
                if rx_active:
                    check(device.deactivateStream(rx) == 0, "RX stop failed")
            finally:
                device.closeStream(rx)
    check(read_error is None, f"RX failed before STOP: {read_error}")
    print(f"PASS_LIVE_RX_GAIN channels={channels} muted_duplex={duplex} "
          f"rx_samples={samples} tx_samples_per_channel={sent} timestamp_gaps=0", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--addr", default="0")
    parser.add_argument("--duplex", action="store_true", help="also test with TX muted")
    args = parser.parse_args()
    rx_only = s.Device(dict(driver="U230_PCIE", addr=args.addr, tx_mode="off"))
    for channels in ([0], [1]):
        verify(rx_only, channels, False)
    del rx_only
    if args.duplex:
        muted = s.Device(dict(driver="U230_PCIE", addr=args.addr, tx_mode="muted"))
        verify(muted, [0, 1], True)


if __name__ == "__main__":
    main()
