import math
import osmosdr
from gnuradio import blocks, gr

num_samples = 1_000_000
flow = gr.top_block()
source = osmosdr.source(args='numchan=1 soapy=0,driver=U230_PCIE,device=U230,addr=0')
source.set_sample_rate(4e6)
source.set_center_freq(100e6, 0)
assert source.get_sample_rate() == 4e6
head = blocks.head(gr.sizeof_gr_complex, num_samples)
sink = blocks.vector_sink_c()
flow.connect(source, head, sink)
flow.run()
samples = sink.data()
assert len(samples) == num_samples
assert all(math.isfinite(s.real) and math.isfinite(s.imag) and abs(s.real) <= 1 and abs(s.imag) <= 1 for s in samples)
assert any(s != 0 for s in samples)
print(f'PASS_GNURADIO_RX rate={source.get_sample_rate():.0f} samples={len(samples)} peak={max(map(abs,samples)):.6f}')
