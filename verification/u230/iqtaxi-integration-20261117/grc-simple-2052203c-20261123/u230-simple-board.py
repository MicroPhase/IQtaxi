import importlib.util
from pathlib import Path
import subprocess
import sys
import tempfile
import time

from PyQt5 import Qt

path = Path(sys.argv[1])
app = Qt.QApplication([])
with tempfile.TemporaryDirectory() as folder:
    subprocess.run(['grcc', '-o', folder, str(path)], check=True)
    spec = importlib.util.spec_from_file_location(path.stem, Path(folder) / (path.stem + '.py'))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    flow = module.u230_gui_2r2t_simple()
    assert flow.samp_rate == 61_440_000 and not flow.tx.rf_enabled()
    module.snippets_main_after_init(flow)
    flow.resize(1540, 1120)
    flow.show()
    views = (flow.rx1_view, flow.rx2_view)
    widgets = (flow._rx1_view_win, flow._rx2_view_win)
    combos = [widget.findChild(Qt.QComboBox, 'FFTSizeComboBox') for widget in widgets]
    flow.start()
    try:
        for size, interval in ((4096, 2), (32768, 20), (4096, 2)):
            for combo in combos:
                idx = combo.findText(str(size))
                assert idx >= 0
                combo.setCurrentIndex(idx)
                combo.activated[str].emit(str(size))
            previous = tuple(view.nitems_read(0) for view in views)
            rx0 = flow.rx.received_samples()
            tx0 = flow.tx.accepted_samples()
            start = time.monotonic()
            while time.monotonic() - start < interval:
                app.processEvents()
                assert not flow.rx.failed() and not flow.tx.failed() and flow.rx.rx_gaps() == 0
                time.sleep(0.005)
            elapsed = time.monotonic() - start
            rx = (flow.rx.received_samples() - rx0) / elapsed / 1e6
            tx = (flow.tx.accepted_samples() - tx0) / elapsed / 1e6
            deltas = tuple(view.nitems_read(0) - before for view, before in zip(views, previous))
            print(f'fft={size} sec={elapsed:.3f} rx_msps={rx:.4f} tx_msps={tx:.4f} display={deltas}', flush=True)
            for view, widget, delta in zip(views, widgets, deltas):
                assert view.fft_size() == size and delta >= 3 * size and widget.isVisible()
            if interval == 20:
                assert min(rx, tx) >= 0.99 * 61.44
    finally:
        flow.stop()
        flow.wait()
    gaps = flow.rx.rx_gaps()
    rx = flow.rx.received_samples()
    accepted = flow.tx.accepted_samples()
    played = flow.tx.played_samples()
    print(f'rx={rx} gaps={gaps} accepted={accepted} played={played}', flush=True)
    assert gaps == 0 and accepted == played and not flow.rx.failed() and not flow.tx.failed()
    assert all(flow.rx.nitems_written(i) == rx and flow.tx.nitems_read(i) == played for i in (0, 1))
    assert flow.grab().save('/tmp/u230-2r2t-simple.png')
    print('PASS', flush=True)
    flow.close()
