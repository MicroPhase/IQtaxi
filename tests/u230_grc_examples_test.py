"""Compile the shipped flows with GNU Radio's actual GRC compiler."""

import importlib.util
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
from types import SimpleNamespace

import yaml

try:
    from gnuradio import gr
except ImportError as error:
    print(f'SKIP_U230_GRC_EXAMPLES: {error}')
    raise SystemExit(77)

grcc = shutil.which('grcc')
if not grcc:
    print('SKIP_U230_GRC_EXAMPLES: grcc not available')
    raise SystemExit(77)

examples = Path(__file__).resolve().parents[1] / 'src' / 'gnuradio'


def check_tuning_transaction():
    helper = examples / 'python' / 'iqtaxi' / 'u230_demo.py'
    spec = importlib.util.spec_from_file_location('u230_demo', helper)
    demo = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(demo)
    events = []
    def retune(*args):
        events.append(('tune', *args))

    flow = SimpleNamespace(
        rx=SimpleNamespace(configure_tuning=retune,
                           applied_sample_rate=lambda: 30720000,
                           applied_center_freq=lambda: 1849999998),
        tx=SimpleNamespace(applied_center_freq=lambda: 1870000000),
        tone=SimpleNamespace(set_sampling_freq=lambda rate: events.append(('tone', rate))),
    )
    display = lambda *args: events.append(('display', *args))
    requested = (30720000, 1850000000, 1870000000, 24000000, 20000000)
    applied = (30720000, 1849999998, 1870000000)
    assert demo.apply_tuning(flow, *requested, display) == applied
    assert events == [('tune', *requested), ('tone', applied[0]), ('display', *applied)]
    events.clear()
    def rejected(*args):
        raise RuntimeError('U230 stream settlement failed')
    flow.rx.configure_tuning = rejected
    try:
        demo.apply_tuning(flow, *requested, display)
    except RuntimeError as error:
        assert 'settlement failed' in str(error) and events == []
    else:
        raise AssertionError('updated the display after a failed RF transaction')


check_tuning_transaction()


def check_widget_signals():
    from PyQt5 import Qt

    helper = examples / 'python' / 'iqtaxi' / 'u230_demo.py'
    spec = importlib.util.spec_from_file_location('u230_demo', helper)
    demo = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(demo)
    os.environ.setdefault('QT_QPA_PLATFORM', 'offscreen')
    app = Qt.QApplication([])
    flow = Qt.QWidget()
    flow.top_layout = Qt.QVBoxLayout(flow)
    flow.samp_rate = 30720000
    calls = []

    def setter(name, success=True):
        def apply(value):
            calls.append((name, value))
            return success
        return apply

    flow.rx = SimpleNamespace(set_gain=setter('RX1'), set_gain_ch1=setter('RX2', False))
    flow.tx = SimpleNamespace(rf_enabled=lambda: True, set_attenuation=setter('TX1'),
                              set_attenuation_ch1=setter('TX2'))
    levels = demo.install_level_controls(flow, (20, 20), (60, 60))
    assert not levels.findChildren(Qt.QPushButton) and calls == []
    rx1, rx2, tx1, tx2 = levels.findChildren(Qt.QDoubleSpinBox)
    rx1.setValue(31)
    rx2.setValue(29)
    tx1.setValue(60.26)
    tx2.setValue(61.0)
    assert calls == [('RX1', 31), ('RX2', 29), ('TX1', 60.25), ('TX2', 61)]
    assert rx2.value() == 20 and tx1.value() == 60.25
    flow.tx.rf_enabled = lambda: False
    muted = demo.install_level_controls(flow, (20,), (60,))
    assert not muted.findChildren(Qt.QDoubleSpinBox)[1].isEnabled()

    def tune(_, rate, rx, tx, rx_bw, tx_bw, update_display):
        calls.append((rate, rx, tx, rx_bw, tx_bw))
        return rate, rx, tx - 2

    demo.apply_tuning = tune
    box = demo.install_tuning_controls(flow, 1850000000, 1860000000, 3000000,
                                       lambda *_: None, levels)
    assert not box.findChildren(Qt.QPushButton)
    rx, tx, rx_bw, tx_bw = box.findChildren(Qt.QDoubleSpinBox)
    timer = box.findChild(Qt.QTimer)
    calls.clear()
    tx.setValue(1861)
    tx.setValue(1862)
    assert timer.isActive() and calls == []
    timer.stop()
    timer.timeout.emit()
    assert calls == [(30720000, 1850000000, 1862000000, 3000000, 3000000)]
    assert not timer.isActive() and tx.value() == 1861.999998
    rx.setValue(1851)
    timer.stop()
    timer.timeout.emit()
    assert calls[-1] == (30720000, 1851000000, 1862000000, 3000000, 3000000)
    rx_bw.setValue(5)
    tx_bw.setValue(4)
    timer.stop()
    timer.timeout.emit()
    assert calls[-1] == (30720000, 1851000000, 1862000000, 5000000, 4000000)
    flow.close()
    app.processEvents()


check_widget_signals()

from u230_grc_duplex_hw import write_muted_graph


for block_name in ('iqtaxi_tx_sink', 'iqtaxi_u230_tx_sink'):
    block = yaml.safe_load((examples / 'grc' / f'{block_name}.block.yml').read_text())
    mode = next(parameter for parameter in block['parameters'] if parameter['id'] == 'tx_mode')
    assert mode['default'] == 'rf' and 'muted' in mode['options'], block_name


def compile_graph(source, output, env):
    assert source.is_file(), f'missing example: {source.name}'
    subprocess.run([grcc, '-o', str(output), str(source)], env=env, check=True)
    generated = (output / f'{source.stem}.py').read_text()
    compile(generated, str(source), 'exec')
    return generated


with tempfile.TemporaryDirectory() as directory:
    output = Path(directory)
    stock_blocks = gr.prefs().get_string('grc', 'global_blocks_path', '')
    paths = [path for path in stock_blocks.split(os.pathsep) if path]
    if not paths:
        paths = [str(Path(gr.prefix()) / 'share' / 'gnuradio' / 'grc' / 'blocks')]
    # GRC 3.8 loads global blocks last; append the worktree definitions there.
    env = dict(os.environ, GR_CONF_GRC_GLOBAL_BLOCKS_PATH=os.pathsep.join([*paths, str(examples / 'grc')]))
    for name, channels, mask in [('1r1t', 1, 1), ('2r2t', 2, 3)]:
        code = compile_graph(examples / f'u230_gui_{name}.grc', output, env)
        assert 'iqtaxi.u230_rx_source' in code and 'iqtaxi.u230_tx_sink' in code
        tx_line = next(line for line in code.splitlines() if 'self.tx = iqtaxi.u230_tx_sink(' in line)
        mode = 'rf' if channels == 1 else 'muted'
        assert tx_line.endswith(f', "{mode}")'), f'u230_gui_{name} must use {mode}'
        assert f'self.rx, {channels - 1}' in code and f'self.tx, {channels - 1}' in code
        snapshot = 32768
        assert code.count(f'blocks.keep_m_in_n(gr.sizeof_gr_complex, {snapshot}, {16 * snapshot}, 0)') == channels
        for port in range(channels):
            assert f'self.display_rx{port}.set_min_output_buffer({2 * snapshot})' in code
        assert f'lo_freq, {mask},' in code
        assert 'import SoapySDR' not in code and 'import iqtaxi_u230' not in code
        if channels == 1:
            assert 'qtgui.sink_c' in code and 'self.qtgui_sink_x_0.enable_rf_freq(True)' in code
        else:
            assert code.count('qtgui.sink_c(') == 2
            assert 'qtgui.freq_sink_c' in code and 'qtgui.time_sink_c' in code
            assert 'self.rx_views = Qt.QTabWidget()' in code
            for index, label in enumerate(('RX1', 'RX2', 'RX1 / RX2 Compare')):
                assert f'self.rx_views.addTab(self.rx_views_widget_{index}, {label!r})' in code
            for index, name in enumerate(('rx1_view', 'rx2_view')):
                assert f'self.connect((self.display_rx{index}, 0), (self.{name}, 0))' in code
                assert code.count(f'self.{name}.set_frequency_range(self.lo_freq, self.samp_rate)') == 2
                assert f'self.rx_views_grid_layout_{index}.addWidget(self._{name}_win' in code
            assert 'self.spectrum.set_fft_average(0.2)' in code
            assert 'self.fft_points.currentIndexChanged[str].connect' in code
            assert 'self.rx_views_grid_layout_2.addLayout(fft_row' in code
        assert 'self.tone.set_frequency(self.bb_freq)' in code
        assert 'snippets_main_after_init(tb)' in code
        assert 'install_level_controls(self,' in code and 'install_tuning_controls(self,' in code
        assert 'rx_rf_bandwidth)' in code
        assert 'self.rx.set_gain(self.rx_gain)' in code
        assert ('self.rx.set_gain_ch1(self.rx_gain_ch1)' in code) == (channels == 2)
        assert 'self.tx.set_attenuation(self.tx_att)' in code
        assert ('self.tx.set_attenuation_ch1(self.tx_att_ch1)' in code) == (channels == 2)
    dedicated = compile_graph(examples / 'u230_duplex.grc', output, env)
    assert 'iqtaxi.u230_rx_source(' in dedicated and ', 3000000)' in dedicated
    tx_line = next(line for line in dedicated.splitlines() if 'self.tx = iqtaxi.u230_tx_sink(' in line)
    assert tx_line.endswith(', "muted")'), 'u230_duplex must default to Muted'
    simple = compile_graph(examples / 'u230_gui_2r2t_simple.grc', output, env)
    assert "iqtaxi.u230_rx_source('0', samp_rate, rx_lo_freq, 3, rx_gain, rx_gain_ch1, rx_rf_bandwidth)" in simple
    tx_ctor = "iqtaxi.u230_tx_sink('0', samp_rate, tx_lo_freq, 3, tx_att, tx_att_ch1, "
    assert f'{tx_ctor}"rf")' in simple, 'u230_gui_2r2t_simple must default to RF'
    muted_graph = output / 'u230_gui_1r1t.grc'
    write_muted_graph(examples / muted_graph.name, muted_graph)
    muted_code = compile_graph(muted_graph, output, env)
    tx_line = next(line for line in muted_code.splitlines() if 'self.tx = iqtaxi.u230_tx_sink(' in line)
    assert tx_line.endswith(', "muted")'), 'the hardware regression must explicitly mute TX'
    assert simple.count('qtgui.sink_c(') == 2
    assert 'qtgui.freq_sink_c(' not in simple and 'qtgui.time_sink_c(' not in simple
    assert 'configure_demo(' not in simple and 'self.fft_points' not in simple
    assert 'Qt.QTabWidget(' not in simple
    for port in range(2):
        view = f'rx{port + 1}_view'
        assert f'self.connect((self.rx, {port}), (self.display_rx{port}, 0))' in simple
        assert f'self.connect((self.display_rx{port}, 0), (self.{view}, 0))' in simple
        assert f'self.display_rx{port}.set_min_output_buffer(65536)' in simple
        assert f'self.top_grid_layout.addWidget(self._{view}_win, 2, {port}, 1, 1)' in simple
        assert f'self.connect((self.tone, 0), (self.tx, {port}))' in simple
        assert simple.count(f'self.{view}.set_frequency_range(self.rx_lo_freq, self.samp_rate)') == 2
    assert 'install_level_controls(self, (self.rx_gain, self.rx_gain_ch1), (self.tx_att, self.tx_att_ch1))' in simple
    assert 'install_tuning_controls(self, self.rx_lo_freq, self.tx_lo_freq,' in simple
    assert 'self.top_grid_layout.setRowStretch(0, 0)' in simple
    legacy = compile_graph(examples / 'e100_test.grc', output, env)
    assert 'iqtaxi.rx_source("E100",' in legacy and 'iqtaxi.tx_sink("E100",' in legacy
    assert 'iqtaxi_u230' not in legacy
    assert 'set_center_freq(self.lo_freq)' in legacy
    assert 'rf_bandwidth=' not in legacy
