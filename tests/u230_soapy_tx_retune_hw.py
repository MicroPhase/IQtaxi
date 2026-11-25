"""Verify buffered Soapy U230 TX tails survive a rejected live RF change."""

import numpy as np
import SoapySDR as s


def main():
    s.setLogLevel(s.SOAPY_SDR_DEBUG)
    radio = s.Device(dict(driver='U230_PCIE', addr='0', tx_mode='muted'))
    tx = radio.setupStream(s.SOAPY_SDR_TX, s.SOAPY_SDR_CF32, [0, 1])
    mtu = radio.getStreamMTU(tx)
    buffers = [np.zeros(mtu, np.complex64) for _ in range(2)]
    active = False
    try:
        assert radio.activateStream(tx) == 0
        active = True
        prefix = mtu // 3
        assert radio.writeStream(tx, buffers, prefix).ret == prefix
        rates = [4_000_000, 7_680_000]
        bw = radio.getBandwidth(s.SOAPY_SDR_TX, 0)
        lo = radio.getFrequency(s.SOAPY_SDR_TX, 0)
        for change, readback, expected in (
            (lambda: radio.setSampleRate(s.SOAPY_SDR_TX, 0, rates[1]),
             lambda: radio.getSampleRate(s.SOAPY_SDR_TX, 0), rates[0]),
            (lambda: radio.setBandwidth(s.SOAPY_SDR_TX, 0, 5_000_000),
             lambda: radio.getBandwidth(s.SOAPY_SDR_TX, 0), bw),
            (lambda: radio.setFrequency(s.SOAPY_SDR_TX, 0, 1_860_000_000),
             lambda: radio.getFrequency(s.SOAPY_SDR_TX, 0), lo),
        ):
            try:
                change()
            except RuntimeError as error:
                assert 'partial TX packet' in str(error), error
            else:
                raise RuntimeError('RF change succeeded with a partial TX packet')
            assert readback() == expected
        radio.setSampleRate(s.SOAPY_SDR_TX, 0, rates[0])
        assert radio.writeStream(tx, buffers, mtu - prefix).ret == mtu - prefix
        radio.setSampleRate(s.SOAPY_SDR_TX, 0, rates[1])
        assert radio.getSampleRate(s.SOAPY_SDR_RX, 0) == rates[1]
        assert radio.writeStream(tx, buffers, mtu).ret == mtu
        result = radio.deactivateStream(tx)
        active = False
        assert result == 0
        print(f'PASS Soapy partial tail, 2T MTU={mtu} rate={rates[0]}->{rates[1]} accepted={2 * mtu}')
    finally:
        if active:
            radio.deactivateStream(tx)
        radio.closeStream(tx)


if __name__ == '__main__':
    main()
