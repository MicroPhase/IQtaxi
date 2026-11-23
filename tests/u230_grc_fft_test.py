"""Exercise runtime FFT resizing with the examples' actual display buffers, without RF."""

import os
from pathlib import Path
import subprocess
import sys
import time
import traceback
from types import ModuleType, SimpleNamespace
from unittest.mock import patch


def check_tab_geometry(app, graph, widgets, spectrum):
    from PyQt5 import Qt

    tabs = Qt.QTabWidget()
    for name, widget in zip(('RX1', 'RX2'), widgets):
        page = Qt.QWidget()
        Qt.QVBoxLayout(page).addWidget(widget)
        tabs.addTab(page, name)
    compare = Qt.QWidget()
    compare_layout = Qt.QGridLayout(compare)
    tabs.addTab(compare, 'RX1 / RX2 Compare')
    flow = SimpleNamespace(_rx1_view_win=widgets[0], _rx2_view_win=widgets[1],
                           rx_views_widget_2=compare, rx_views_grid_layout_2=compare_layout,
                           rx_gain=20, rx_gain_ch1=20, tx_att=60, tx_att_ch1=60,
                           lo_freq=0, rx_rf_bandwidth=3e6, spectrum=spectrum)
    demo = ModuleType('gnuradio.iqtaxi.u230_demo')
    demo.configure_demo = demo.install_level_controls = demo.install_tuning_controls = lambda *_: None
    startup = next(block['parameters']['code'] for block in graph['blocks'] if block['name'] == 'startup')
    with patch.dict(sys.modules, {demo.__name__: demo}):
        exec(startup, {'self': flow, 'Qt': Qt})

    tabs.resize(1350, 800)
    tabs.show()
    app.processEvents()
    for width in (1350, 1050):
        tabs.resize(width, 800)
        for i, widget in enumerate(widgets):
            tabs.setCurrentIndex(i)
            app.processEvents()
            inner = widget.findChild(Qt.QTabWidget)
            for page in range(inner.count()):
                inner.setCurrentIndex(page)
                app.processEvents()
                for plot in inner.currentWidget().findChildren(Qt.QWidget):
                    if plot.inherits('QwtPlot'):
                        frame = plot.parentWidget()
                        assert plot.width() >= frame.width() - 20, (i, page, plot.size(), frame.size())
                        assert plot.height() >= frame.height() - 20, (i, page, plot.size(), frame.size())
    return tabs


def worker(channels):
    from PyQt5 import sip
    import yaml
    from PyQt5 import Qt
    from gnuradio import analog, blocks, gr, qtgui
    from gnuradio.filter import firdes

    examples = Path(__file__).resolve().parents[1] / 'src' / 'gnuradio'
    graph = yaml.safe_load((examples / f'u230_gui_{channels}r{channels}t.grc').read_text())
    configs = [block['parameters'] for block in graph['blocks']
               if block['name'].startswith('display_rx')]
    app = Qt.QApplication([])
    flow = gr.top_block()
    source = analog.sig_source_c(12e6, analog.GR_COS_WAVE, 1e6, 1)
    throttle = blocks.throttle(gr.sizeof_gr_complex, 12e6)
    flow.connect(source, throttle)
    views = [qtgui.sink_c(1024, firdes.WIN_BLACKMAN_hARRIS, 0, 12e6, '',
                          True, True, True, True) for _ in configs]
    spectrum = waveform = None
    if channels == 2:
        spectrum = qtgui.freq_sink_c(1024, firdes.WIN_BLACKMAN_hARRIS, 0, 12e6, '', channels)
        waveform = qtgui.time_sink_c(1024, 12e6, '', channels)
    for port, (config, view) in enumerate(zip(configs, views)):
        display = blocks.keep_m_in_n(gr.sizeof_gr_complex, int(config['m']),
                                     int(config['n']), int(config['offset']))
        display.set_min_output_buffer(int(config.get('minoutbuf', 0)))
        flow.connect(throttle, display, view)
        if spectrum is not None:
            flow.connect(display, (spectrum, port))
            flow.connect(display, (waveform, port))

    widgets = [sip.wrapinstance(view.pyqwidget(), Qt.QWidget) for view in views]
    if channels == 2:
        tabs = check_tab_geometry(app, graph, widgets, spectrum)
    combos = [widget.findChild(Qt.QComboBox, 'FFTSizeComboBox') for widget in widgets]
    assert all(combo is not None for combo in combos)
    readers = [(view, 0) for view in views]
    if spectrum is not None:
        readers.extend((sink, port) for sink in (spectrum, waveform) for port in range(channels))
    flow.start()
    try:
        for size in (4096, 8192, 16384, 32768, 4096):
            for combo in combos:
                index = combo.findText(str(size))
                assert index >= 0
                combo.setCurrentIndex(index)
                combo.activated[str].emit(str(size))
            compare_size = min(size, 8192)
            if spectrum is not None:
                spectrum.set_fft_size(compare_size)
            before = [sink.nitems_read(port) for sink, port in readers]
            deadline = time.monotonic() + 2
            while time.monotonic() < deadline:
                app.processEvents()
                sizes_applied = all(view.fft_size() == size for view in views) and (
                    spectrum is None or spectrum.fft_size() == compare_size)
                if sizes_applied and all(sink.nitems_read(port) - initial >= 3 * size
                                         for (sink, port), initial in zip(readers, before)):
                    break
                time.sleep(0.01)
            else:
                raise AssertionError(f'{channels}R{channels}T FFT={size} stalled')
            print(f'PASS {channels}R{channels}T FFT={size}', flush=True)
    finally:
        flow.stop()
        flow.wait()
    # Keep Qt widgets alive until process exit; GNU Radio 3.8 Qt/SWIG
    # destruction order can fault after the graph has already stopped.
    os._exit(0)


if __name__ == '__main__':
    if len(sys.argv) == 3 and sys.argv[1] == '--worker':
        try:
            worker(int(sys.argv[2]))
        except BaseException:
            traceback.print_exc()
            sys.stdout.flush()
            sys.stderr.flush()
            os._exit(1)
    try:
        from gnuradio import qtgui  # noqa: F401
        from PyQt5 import Qt  # noqa: F401
        import yaml  # noqa: F401
    except ImportError as error:
        print(f'SKIP_U230_GRC_FFT: {error}')
        raise SystemExit(77)
    for channels in (1, 2):
        subprocess.run([sys.executable, __file__, '--worker', str(channels)],
                       env=dict(os.environ, QT_QPA_PLATFORM='offscreen'), check=True, timeout=15)
