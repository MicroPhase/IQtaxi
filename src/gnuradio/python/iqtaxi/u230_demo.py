"""Qt RF controls for the native GNU Radio U230 examples."""

_RATE_MIN, _RATE_MAX = 2_083_334, 61_440_000
_BANDWIDTH_MIN, _BANDWIDTH_MAX = 200_000, 56_000_000


def configure_demo(flow):
    """Collect RF settings before GRC starts either stream."""
    from PyQt5 import Qt

    dialog = Qt.QDialog(flow)
    dialog.setWindowTitle(f'U230 PCIe | {flow.rx.output_signature().max_streams()}R{flow.tx.input_signature().max_streams()}T')
    form = Qt.QFormLayout(dialog)
    rate = Qt.QSpinBox(dialog)
    rate.setRange(_RATE_MIN, _RATE_MAX)
    rate.setSuffix(' Hz')
    rate.setSingleStep(100_000)
    rate.setValue(int(flow.samp_rate))
    form.addRow('Sample rate', rate)
    lo = Qt.QDoubleSpinBox(dialog)
    lo.setDecimals(6)
    lo.setRange(70, 6000)
    lo.setSuffix(' MHz')
    lo.setValue(flow.lo_freq / 1e6)
    form.addRow('RF center', lo)
    bandwidth = Qt.QDoubleSpinBox(dialog)
    bandwidth.setDecimals(6)
    bandwidth.setRange(_BANDWIDTH_MIN / 1e6, _BANDWIDTH_MAX / 1e6)
    bandwidth.setSuffix(' MHz')
    bandwidth.setSingleStep(1)
    bandwidth.setValue(flow.rx_rf_bandwidth / 1e6)
    form.addRow('RX RF bandwidth', bandwidth)
    buttons = Qt.QDialogButtonBox(Qt.QDialogButtonBox.Ok | Qt.QDialogButtonBox.Cancel, parent=dialog)
    buttons.button(Qt.QDialogButtonBox.Ok).setText('Start')
    buttons.accepted.connect(dialog.accept)
    buttons.rejected.connect(dialog.reject)
    form.addRow(buttons)
    if dialog.exec_() != Qt.QDialog.Accepted:
        raise SystemExit(0)

    frequency = 2 * round(lo.value() * 1e6 / 2)
    flow.rx.configure_idle(rate.value(), frequency, bandwidth.value() * 1e6)
    flow.tx.configure_idle(rate.value(), frequency)
    flow.set_samp_rate(rate.value())
    flow.set_lo_freq(frequency)
    flow.set_rx_rf_bandwidth(bandwidth.value() * 1e6)


def install_level_controls(flow, rx_gains, tx_attenuations):
    """Apply per-channel levels as soon as the spin box commits a value."""
    from PyQt5 import Qt

    box = Qt.QGroupBox('RF levels', flow)
    form = Qt.QFormLayout(box)
    flow.top_layout.insertWidget(0, box)

    def add_level(label, initial, setter, maximum, step, enabled=True):
        field = Qt.QDoubleSpinBox(box)
        field.setRange(0, maximum)
        field.setDecimals(2 if step < 1 else 0)
        field.setSingleStep(step)
        field.setKeyboardTracking(False)
        field.setValue(initial)
        status = Qt.QLabel('' if enabled else 'TX Muted', box)
        field.setEnabled(enabled)
        row = Qt.QHBoxLayout()
        row.addWidget(field)
        row.addWidget(status)
        form.addRow(label, row)
        applied = field.value()

        def apply(value):
            nonlocal applied
            value = round(value / step) * step
            if value == applied or setter(value):
                applied = value
                status.setText(f'Applied {applied:.2f} dB')
            else:
                status.setText('Readback not confirmed. See console.')
            with Qt.QSignalBlocker(field):
                field.setValue(applied)

        if enabled:
            field.valueChanged.connect(apply)

    for port, (initial, setter) in enumerate(zip(rx_gains, (flow.rx.set_gain, flow.rx.set_gain_ch1)), 1):
        add_level(f'RX{port} gain (dB)', initial, setter, 62, 1)
    rf_enabled = flow.tx.rf_enabled()
    for port, (initial, setter) in enumerate(zip(tx_attenuations, (flow.tx.set_attenuation, flow.tx.set_attenuation_ch1)), 1):
        add_level(f'TX{port} attenuation (dB)', initial if rf_enabled else 89.75, setter, 89.75, 0.25, rf_enabled)
    return box


def apply_tuning(flow, rate, rx_lo, tx_lo, rx_bandwidth, tx_bandwidth, update_display):
    """Apply RF controls through the active IQTAXI device session."""
    flow.rx.configure_tuning(rate, rx_lo, tx_lo, rx_bandwidth, tx_bandwidth)
    applied = flow.rx.applied_sample_rate(), flow.rx.applied_center_freq(), flow.tx.applied_center_freq()
    flow.tone.set_sampling_freq(applied[0])
    update_display(*applied)
    return applied


def install_tuning_controls(flow, rx_lo, tx_lo, bandwidth, update_display, levels):
    from PyQt5 import Qt

    box = Qt.QGroupBox('RF tuning', flow)
    form = Qt.QFormLayout(box)
    flow.top_layout.insertWidget(0, box)
    rate = Qt.QSpinBox(box)
    rate.setRange(_RATE_MIN, _RATE_MAX)
    rate.setSuffix(' Hz')
    rate.setSingleStep(100_000)
    rate.setValue(int(flow.samp_rate))
    form.addRow('Shared sample rate', rate)

    def add_lo(label, minimum, initial):
        control = Qt.QDoubleSpinBox(box)
        control.setDecimals(6)
        control.setRange(minimum, 6000)
        control.setSuffix(' MHz')
        control.setValue(initial / 1e6)
        form.addRow(label, control)
        return control

    rx = add_lo('RX center', 70, rx_lo)
    tx = add_lo('TX center', 47, tx_lo)
    def add_bandwidth(label):
        control = Qt.QDoubleSpinBox(box)
        control.setDecimals(3)
        control.setRange(_BANDWIDTH_MIN / 1e6, _BANDWIDTH_MAX / 1e6)
        control.setSuffix(' MHz')
        control.setValue(bandwidth / 1e6)
        form.addRow(label, control)
        return control

    rx_bw = add_bandwidth('RX bandwidth')
    tx_bw = add_bandwidth('TX bandwidth')
    status = Qt.QLabel('Clock and filter changes can briefly interrupt samples.', box)
    form.addRow(status)
    controls = (rate, rx, tx, rx_bw, tx_bw)
    requested = [int(flow.samp_rate), rx_lo, tx_lo, int(bandwidth), int(bandwidth)]
    submitted = tuple(requested)
    timer = Qt.QTimer(box)
    timer.setSingleShot(True)
    timer.setInterval(150)

    def apply():
        nonlocal submitted
        target = tuple(requested)
        if target == submitted:
            return
        try:
            applied = apply_tuning(flow, *target, update_display)
        except Exception as error:
            status.setText(f'{error} Close and reopen the flowgraph.')
            for control in controls:
                control.setEnabled(False)
            levels.setEnabled(False)
        else:
            submitted = target
            for control, value in zip(controls, (applied[0], applied[1] / 1e6, applied[2] / 1e6)):
                with Qt.QSignalBlocker(control):
                    control.setValue(value)
            status.setText(f'Applied at {applied[0]:,} samples/s.')

    def change(index, value):
        if index == 0:
            requested[index] = value
        elif index < 3:
            requested[index] = 2 * round(value * 5e5)
        else:
            requested[index] = round(value * 1e6)
        timer.start()

    for index, control in enumerate(controls):
        control.setKeyboardTracking(False)
        control.valueChanged.connect(lambda value, index=index: change(index, value))
    timer.timeout.connect(apply)
    return box
