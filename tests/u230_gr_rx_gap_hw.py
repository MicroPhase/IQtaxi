"""Verify GNU Radio U230 RX tags after a live rate change or application FIFO overflow."""

import argparse
import time

import numpy as np
from gnuradio import blocks, gr, iqtaxi
import pmt


GAP = pmt.intern('iqtaxi_rx_gap')
RX_TIME = pmt.intern('rx_time')


class GapSink(gr.sync_block):
    def __init__(self, pause_seconds=0):
        super().__init__(name='U230 gap collector', in_sig=[np.complex64], out_sig=None)
        self.gaps = []
        self.times = []
        self.pause_seconds = pause_seconds

    def work(self, input_items, output_items):
        if self.pause_seconds:
            time.sleep(self.pause_seconds)
            self.pause_seconds = 0
        count = len(input_items[0])
        self.gaps.extend((tag.offset, pmt.to_uint64(tag.value))
                         for tag in self.get_tags_in_window(0, 0, count, GAP))
        self.times.extend((tag.offset, pmt.to_uint64(pmt.tuple_ref(tag.value, 0)),
                           pmt.to_double(pmt.tuple_ref(tag.value, 1)))
                          for tag in self.get_tags_in_window(0, 0, count, RX_TIME))
        return count


def wait_for(predicate, description):
    deadline = time.monotonic() + 4
    while not predicate():
        if time.monotonic() >= deadline:
            raise RuntimeError(f'timed out waiting for {description}')
        time.sleep(0.01)


def check_overflow():
    rate = 4_000_000
    flow = gr.top_block()
    rx = iqtaxi.u230_rx_source('0', rate, 1_860_000_000, 3, 20, 20, 3_000_000)
    # The RX application FIFO holds 4096 × 510 samples per channel. Stop
    # consuming both ports long enough to fill it at the unchanged rate.
    sinks = [GapSink(pause_seconds=1.5) for _ in range(2)]
    for port, sink in enumerate(sinks):
        flow.connect((rx, port), sink)
    flow.start()
    try:
        wait_for(lambda: all(sink.gaps and len(sink.times) >= 2 for sink in sinks),
                 'gap and rx_time after application FIFO overflow')
    finally:
        flow.stop()
        flow.wait()
    assert not rx.failed() and rx.rx_gaps() > 0
    assert sinks[0].gaps[0] == sinks[1].gaps[0]
    assert sinks[0].times[:2] == sinks[1].times[:2]
    offset, tick = sinks[0].gaps[0]
    time_offset, seconds, fraction = sinks[0].times[1]
    assert time_offset == offset and round(fraction * rate) + seconds * rate == tick
    _, initial_seconds, initial_fraction = sinks[0].times[0]
    initial_tick = initial_seconds * rate + round(initial_fraction * rate)
    assert tick > initial_tick + offset  # Samples really were dropped.
    print(f'PASS RX overflow mask=3 gap_offset={offset} first_recovered_tick={tick} '
          f'lost_before_recovery={tick-initial_tick-offset} rx_time={sinks[0].times[1]}')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--mask', type=int, choices=(1, 2, 3), default=3)
    parser.add_argument('--overflow', action='store_true', help='exercise a 2R RX-only FIFO overflow')
    args = parser.parse_args()
    if args.overflow:
        check_overflow()
        return
    mask = args.mask
    channels = 2 if mask == 3 else 1
    frequency, bandwidth = 1_860_000_000, 3_000_000
    old_rate, new_rate = 4_000_000, 7_680_000
    flow = gr.top_block()
    rx = iqtaxi.u230_rx_source('0', old_rate, frequency, mask, 20, 20, bandwidth)
    tx = iqtaxi.u230_tx_sink('0', old_rate, frequency, mask, 89.75, 89.75, 'muted')
    assert not tx.rf_enabled()
    sinks = [GapSink() for _ in range(channels)]
    zeros = blocks.vector_source_c([0j] * 16320, True)
    for port, sink in enumerate(sinks):
        flow.connect((rx, port), sink)
        flow.connect(zeros, (tx, port))

    flow.start()
    try:
        rx.retain_rf_for_retune(True)
        wait_for(lambda: rx.received_samples() >= 32768 and tx.accepted_samples() > 0,
                 'initial duplex samples')
        before = rx.received_samples()
        assert not rx.rx_gaps() and not any(sink.gaps for sink in sinks)
        wait_for(lambda: all(sink.times for sink in sinks), 'rx_time on each initial sample')
        rx.configure_tuning(new_rate, frequency, frequency, bandwidth, bandwidth)
        assert rx.applied_sample_rate() == new_rate
        wait_for(lambda: rx.received_samples() >= before + 32768 and rx.rx_gaps() > 0,
                 'RX to resume with a reported gap')
        wait_for(lambda: all(sink.gaps for sink in sinks), 'gap tags on every RX port')
    finally:
        flow.stop()
        flow.wait()

    assert not rx.failed() and not tx.failed()
    assert tx.accepted_samples() == tx.played_samples() > 0
    assert all(sink.gaps == sinks[0].gaps for sink in sinks)
    assert sinks[0].gaps[0][0] >= before
    assert all(sink.times == sinks[0].times for sink in sinks)
    assert len(sinks[0].times) == 1 and sinks[0].times[0][0] == 0
    assert 0 <= sinks[0].times[0][2] < 1
    initial_time = sinks[0].times[0]
    initial_gap = sinks[0].gaps[0]
    flow.start()
    try:
        wait_for(lambda: all(len(sink.times) == 2 for sink in sinks), 'rx_time after STOP/reopen')
        wait_for(lambda: rx.received_samples() >= 32768 and tx.accepted_samples() > 0,
                 'duplex samples after STOP/reopen')
    finally:
        flow.stop()
        flow.wait()
    assert not rx.failed() and not tx.failed()
    assert tx.accepted_samples() == tx.played_samples() > 0
    assert all(sink.times == sinks[0].times for sink in sinks)
    print(f'PASS mask={mask} rate={old_rate}->{new_rate} initial_gap={initial_gap} '
          f'initial_rx_time={initial_time} reopened_rx_time={sinks[0].times[-1]} '
          f'reopened_tx_settled={tx.played_samples()}')


if __name__ == '__main__':
    main()
