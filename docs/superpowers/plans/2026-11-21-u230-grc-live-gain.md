# U230 GNU Radio live RX gain implementation plan

**Goal:** Apply the selected RX RF bandwidth before streaming and connect the existing online RX gain API to both GUI examples.

**Architecture:** The shared Python Soapy session configures bandwidth once before either stream starts. Gain callbacks address individual physical RX channels and serialize against session start and stop, not against sample I/O.

**Stack:** IQTAXI, SoapySDR, GNU Radio Companion and Qt.

**Constraints:** Keep existing legacy device templates and U230 constructor calls compatible. No live rate/LO/bandwidth change, automatic stream restart, RTL, bitstream, or kernel update.

- [x] Add session contract tests for startup ordering, mapping, live gain and control errors. Observe failures before implementing the session changes.
- [x] Add `rf_bandwidth` and per-port gain callbacks to the U230 Python block and templates. Verify actual GRC generation for 1R1T, 2R2T, dedicated U230 RX and legacy E100.
- [x] Document startup bandwidth and live gain, then run CTest and exercise the generated Qt graphs on an idle board using muted TX.

Bench evidence: bit `2052203c`, 1860 MHz center. Both GUI graphs passed with 4 MS/s and 3.2 MHz RX bandwidth, and with 30.72 MS/s and 24 MHz RX bandwidth. The harness used the actual Qt startup dialog and gain sliders, checked hardware readback and continued RX/TX item counts on the original streams, and verified board idle/DAC zero after each run. The bench used a temporary muted copy of 1R1T, leaving the user's RF selection unchanged. Logs and harness: `/home/wcc/u230-grc-live.j1Xzv5`.
