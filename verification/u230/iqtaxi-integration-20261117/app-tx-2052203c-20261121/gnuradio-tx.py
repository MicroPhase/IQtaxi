import gc
from gnuradio import blocks, gr
import osmosdr

target = 'numchan=1 soapy=0,driver=U230_PCIE,device=U230,addr=0,tx_mode=muted'
count = 1020 * 4096
rate = 4_000_000
flow = gr.top_block()
source = blocks.vector_source_c([0.0625 - 0.125j, -0.0625 + 0.125j], True)
head = blocks.head(gr.sizeof_gr_complex, count)
sink = osmosdr.sink(target)
if sink.set_sample_rate(rate) != rate:
    raise RuntimeError('unexpected sample rate')
flow.connect(source, head, sink)
flow.run()
if head.nitems_written(0) != count:
    raise RuntimeError('incomplete GNU Radio flowgraph')
flow.disconnect_all()
del flow, sink
gc.collect()
print(f'PASS_GNURADIO_TX samples={count} rate={rate}', flush=True)
