"""Check both channels of the stock GNU Radio UHD Source on a U230."""

import math

from gnuradio import blocks, gr, uhd
import pmt


def check_run(flow, source, sinks, rate, explicit):
    expected_tick = None
    if explicit:
        when = source.get_time_now() + uhd.time_spec(0.2)
        source.set_start_time(when)
        expected_tick = when.to_ticks(rate)
    flow.run()
    ticks = []
    for sink in sinks:
        data = sink.data()
        assert len(data) == 32768 and any(data)
        assert all(math.isfinite(x.real) and math.isfinite(x.imag) for x in data)
        time_tags = [tag for tag in sink.tags() if pmt.symbol_to_string(tag.key) == 'rx_time']
        assert time_tags and time_tags[0].offset == 0
        value = time_tags[0].value
        ticks.append(pmt.to_uint64(pmt.tuple_ref(value, 0)) * rate
                     + round(pmt.to_double(pmt.tuple_ref(value, 1)) * rate))
    assert ticks[0] == ticks[1] and ticks[0] > 0
    if expected_tick is not None:
        assert ticks[0] == expected_tick, (ticks, expected_tick)
    print(f'PASS GNU Radio stock UHD Source 2R explicit={explicit} first_tick={ticks[0]}')


def main():
    rate = 4_000_000
    source = uhd.usrp_source('type=u230,addr=0,tx_mode=muted',
                             uhd.stream_args(cpu_format='fc32', channels=[0, 1]))
    source.set_samp_rate(rate)
    for channel in range(2):
        source.set_center_freq(1_860_000_000, channel)
        source.set_gain(20, channel)
    for explicit in (False, True):
        flow = gr.top_block()
        sinks = [blocks.vector_sink_c() for _ in range(2)]
        for channel, sink in enumerate(sinks):
            head = blocks.head(gr.sizeof_gr_complex, 32768)
            flow.connect((source, channel), head, sink)
        check_run(flow, source, sinks, rate, explicit)


if __name__ == '__main__':
    main()
