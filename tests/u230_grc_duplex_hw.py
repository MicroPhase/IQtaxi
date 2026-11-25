"""Exercise the generated Qt flow on a U230 with TX muted at the DAC."""

import argparse
import importlib.util
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

from gnuradio import gr
from PyQt5 import Qt
import yaml


def write_muted_graph(source, destination):
    graph = yaml.safe_load(source.read_text())
    sinks = [block for block in graph['blocks'] if block['name'] == 'tx']
    if len(sinks) != 1:
        raise RuntimeError('expected exactly one TX block named tx')
    sink = sinks[0]
    params = sink['parameters']
    if sink['id'] != 'iqtaxi_u230_tx_sink' and not (
        sink['id'] == 'iqtaxi_tx_sink' and params.get('device') == '"U230_PCIE"'
    ):
        raise RuntimeError('expected a U230 TX sink for muted regression')
    params['tx_mode'] = 'muted'
    destination.write_text(yaml.safe_dump(graph, sort_keys=False))


def load_graph(directory, channels):
    examples = Path(__file__).resolve().parents[1] / 'src' / 'gnuradio'
    name = f'u230_gui_{channels}r{channels}t'
    stock = gr.prefs().get_string('grc', 'global_blocks_path', '')
    stock = stock or str(Path(gr.prefix()) / 'share' / 'gnuradio' / 'grc' / 'blocks')
    env = dict(os.environ, GR_CONF_GRC_GLOBAL_BLOCKS_PATH=f'{stock}:{examples / "grc"}')
    source = Path(directory) / f'{name}.grc'
    write_muted_graph(examples / source.name, source)
    subprocess.run(['grcc', '-o', directory, str(source)], env=env, check=True)
    spec = importlib.util.spec_from_file_location(name, Path(directory) / f'{name}.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return getattr(module, name)


def run(flow, app, args, run_number):
    flow.start()
    try:
        start = time.monotonic()
        gains_applied = flow.rx.set_gain(31)
        if args.channels == 2:
            gains_applied = flow.rx.set_gain_ch1(20) and gains_applied
        while time.monotonic() - start < args.seconds:
            app.processEvents()
            if flow.rx.failed() or flow.tx.failed():
                break
            time.sleep(0.01)
        elapsed = time.monotonic() - start
        rx_rate = flow.rx.received_samples() / elapsed
        tx_rate = flow.tx.accepted_samples() / elapsed
    finally:
        flow.stop()
        flow.wait()

    rx = flow.rx.received_samples()
    accepted, played = flow.tx.accepted_samples(), flow.tx.played_samples()
    gaps, rx_error, tx_error = flow.rx.rx_gaps(), flow.rx.failed(), flow.tx.failed()
    print(f'run={run_number} seconds={elapsed:.3f} RX_MSPS={rx_rate / 1e6:.4f} '
          f'TX_MSPS={tx_rate / 1e6:.4f} rx={rx} rx_gaps={gaps} '
          f'accepted={accepted} played={played} rx_error={rx_error} tx_error={tx_error} '
          f'gains_applied={gains_applied}', flush=True)
    if gaps or rx_error or tx_error or accepted != played or not gains_applied:
        raise RuntimeError('U230 duplex continuity or STOP verification failed')
    for port in range(args.channels):
        if flow.rx.nitems_written(port) != rx or flow.tx.nitems_read(port) != played:
            raise RuntimeError(f'GNU Radio scheduler count differs on port {port}')
    if min(rx_rate, tx_rate) < 0.99 * args.rate:
        raise RuntimeError('U230 flowgraph did not sustain the requested sample rate')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--channels', default=2, type=int, choices=(1, 2))
    parser.add_argument('--rate', default=61_440_000, type=int)
    parser.add_argument('--bandwidth', default=56_000_000, type=int)
    parser.add_argument('--seconds', default=60, type=float)
    parser.add_argument('--repeat', default=1, type=int)
    args = parser.parse_args()
    if args.seconds < 5 or args.repeat < 1:
        parser.error('use at least five seconds per run and a positive repeat count')
    app = Qt.QApplication([])
    with tempfile.TemporaryDirectory() as directory:
        graph = load_graph(directory, args.channels)
        flow = graph(samp_rate=args.rate, lo_freq=1_860_000_000, rx_rf_bandwidth=args.bandwidth)
        if flow.tx.rf_enabled():
            raise RuntimeError('muted regression must not enable RF TX')
        if 'SoapySDR' in sys.modules or 'iqtaxi_u230' in sys.modules:
            raise RuntimeError('flowgraph is not using the native IQTAXI path')
        flow.show()
        for run_number in range(1, args.repeat + 1):
            run(flow, app, args, run_number)


if __name__ == '__main__':
    main()
