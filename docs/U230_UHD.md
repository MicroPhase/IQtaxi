# U230 via IQTaxiUHD

The existing `libIQTaxiUHD` module registers `type=u230` separately from the M300 and E-series backends. U230 uses one IQTAXI control/streaming session over PCIe; no SoapySDR or Ethernet bridge is involved. Build the Linux loadable module from the IQTAXI tree with `ENABLE_UHD_IQTAXI=ON` and `ENABLE_U230_PCIE=ON`.

## Build and run locally

Run from the IQTAXI source directory. Point both ABI inputs at matching PCIe driver build artifacts.

```bash
pcie=/path/to/ant_pcie/driver
cmake -S . -B build/u230-uhd -DCMAKE_BUILD_TYPE=Release \
  -DENABLE_UHD_IQTAXI=ON -DENABLE_U230_PCIE=ON \
  -DANT_PCIE_INCLUDE_DIR="$pcie" -DANT_PCIE_LIBRARY="$pcie/libant_pcie.so"
cmake --build build/u230-uhd --target IQTaxiUHD -j8
./src/UHD/run_u230_uhd.sh uhd_find_devices --args 'type=u230,addr=0'
./src/UHD/run_u230_uhd.sh  # uhd_usrp_probe with TX muted
```

The local U230 at FPGA ID 0 is eligible for both an unfiltered `uhd_find_devices` scan and a bare `uhd_usrp_probe`. Use `type=u230,addr=0` to select it explicitly when multiple UHD devices are available. Discovery reads identity without initializing RF. Opening initializes the AD9361 without starting sample transfer. On conventional images the device argument `tx_mode` defaults to `rf`, initially with maximum TX attenuation. For bench testing use `tx_mode=muted`, which keeps the DAC zero source and maximum attenuation. The helper uses the local module and IQTAXI libraries without changing system installation.

## Experimental R1 hardware rate control (2.084–122.88 MS/s)

Use the R1 image for single-channel operation. UHD exposes one shared
RX/TX/master clock, default 122.88 MS/s. Pass `master_clock_rate=92160000`
at open, or call `set_rx_rate(92160000)`, `set_tx_rate(92160000)` or
`set_master_clock_rate(92160000)` on the existing session. Read the applied
rate back. UHD rounds in-range requests to the nearest 1000 Hz. The native
IQTAXI API expects an exact grid value in Hz. This is an experimental
AD9361 clock profile; RF bandwidth is selected at open (up to 56 MHz).
The normal dual-channel image still uses its own 61.44 MS/s ceiling.

A change settles the streams, mutes the DAC and reprograms the AD9361.
At and below 61.44 MS/s the native R1 filters are used; above it the driver programs
a half-rate base clock then bypasses HB2. It verifies clock-chain readback,
the recovered LVDS clock and both PN directions before restoring the route.
On these R1 v2 images RX CSR 0x1c only accepts its reset value 122880000.
It does not drive the sample counter. Use the verified RF rate for metadata,
never that CSR as a measurement. Each R1 tick pair still represents two
successive samples on channel 0.

Changing rate starts a new time epoch at zero. A running RX streamer reports
one discontinuity (UHD overflow) then resumes. An unchanged rate keeps the
epoch. Finish timed TX bursts with EOB and reschedule against the new clock.
Pending timed RX starts and PPS loads must finish or be cancelled first.
Do not change rate while recording contiguous IQ. At 122.88 MS/s the R1 RX
pump now posts 16 slots of 128 packets, ~1.063 ms per slot; even with one
held by the consumer, the other slots cover ~15.94 ms.

To check live changes and then verify an independent timed TX/RX burst
(duplex image only for the second command):

```bash
export IQTAXI_BUILD_DIR="$PWD/build/u230-uhd"
cmake --build "$IQTAXI_BUILD_DIR" --target u230_r1_rate_sweep u230_r1_duplex -j4
bin="$IQTAXI_BUILD_DIR/src/UHD/IQTAXI"
bash src/UHD/run_u230_uhd.sh "$bin/u230_r1_rate_sweep" muted 3840000 30720000 61440000 61441000 92160000 122880000 3840000
bash src/UHD/run_u230_uhd.sh "$bin/u230_r1_duplex" --loopback 65536 92160000
```

## Experimental R1 RX1/TX1 duplex

The R1 duplex images (`52314401`, `52314403`) have the RX v2 R1 feature and
TX v2 bit `0x200` plus ordered STOP. Both directions use physical channel 0
only. One packet carries 1020 SC16 samples. Schedule on even sample ticks.
The adapter checks final playback including EOB padding; a successful DMA
submission alone is insufficient. The following long-test counts assume 122.88 MS/s.

* `tx_mode=muted` (R1 default) exercises TX DMA, parser, player and DAC
  requests but the ADI DAC source is zero.
* `tx_mode=r1_loopback` switches TX1 to DMA with maximum attenuation and
  selects the AD9361 internal digital TX→RX loop. TX2 stays zero. The test
  compares the DAC's upper 12 bits against sign-extended SC16 RX, allowing
  one constant transport delay. This is not a measurement of RF output.
* `tx_mode=rf` must be explicit on R1. The route starts at 89.75 dB
  attenuation. Use channel 0 only. Select bandwidth at open. RF performance
  needs a separate cabled test. Close the session to return to DAC zero.

Use a matching local driver and plugin. Verify the loaded image and idle DMA
first. Run each stage only after its predecessor succeeds, with no other SDR
client open. The program accepts 1–220,000,000 packets on a 64-bit host and
sends three fewer useful samples than an integral packet count to test the
final zero padding. RX progress is reported every 10 seconds of sample time.
For 30 minutes use `--loopback 216847059` (221,184,000,177 useful samples);
check both the final loopback comparison and the FPGA playback counters.

```bash
export IQTAXI_BUILD_DIR="$PWD/build/u230-uhd"
cmake --build "$IQTAXI_BUILD_DIR" --target u230_r1_duplex -j6
testbin="$IQTAXI_BUILD_DIR/src/UHD/IQTAXI/u230_r1_duplex"
"$testbin" --offline 256
export IQTAXI_U230_TIME_TRACE=1
bash src/UHD/run_u230_uhd.sh "$testbin" --muted 16
bash src/UHD/run_u230_uhd.sh "$testbin" --loopback 16
bash src/UHD/run_u230_uhd.sh "$testbin" --loopback 256
```

### Continuing after application stalls

Strict timing remains the default. On `52314403`, the live TX1 stream
can opt in to `IQTAXI_U230_TX_CONTINUITY=elastic` (TX v2 feature `0x400`,
idle-only option at `0x44a20124`, cleared by FLUSH). The first timed launch
must still be on time. Supply a timestamp only on the first send. After
launch, a missing pair produces DAC zeros until the next pair is ready.
Queued IQ then resumes in order; elapsed time and latency grow by the gap.
This is unsuitable for fixed-latency LTE or individually scheduled packets.
Send EOB or close the stream to terminate a producer pause. The final
`zero_fill_samples` is the extra tick span, excluding EOB padding and any
silence after the last sample. Old bitstreams reject the option. Avoid
`52314402`: its ADI register readback failed on the test card (bit 3 high).

RX queue overflow is reported as UHD `ERROR_CODE_OVERFLOW`. Call `recv`
again on the same streamer and use the next timestamp to measure loss.
Neither direction masks actual DMA, parser or clock failures. The following
digital loopback checks inject 80 and 320 ms TX pauses. The second also
stalls the RX reader for 180 ms, skips only the timestamped hole and compares
all remaining samples without searching for a new alignment.

```bash
export IQTAXI_U230_RX_QUEUE_PACKETS=16384 IQTAXI_U230_RT_TX_POLICY=batch
IQTAXI_U230_TX_CONTINUITY=elastic bash src/UHD/run_u230_uhd.sh "$testbin" --recover 131072
IQTAXI_U230_TX_CONTINUITY=elastic bash src/UHD/run_u230_uhd.sh "$testbin" --recover-both 524288
```

## Experimental R1 RX1 capture

Load the dedicated R1 RX-only image (tested: `52315802`) over JTAG and verify the build ID after
PCIe re-enumeration. Streaming rejects `52315801`: the payload has
repeatable stuck bits even when all UHD timestamps are continuous. The normal
`42415202` image does not implement this mode. The plugin detects the R1 RX
feature and absent TX CSR; it supports only `tx_mode=muted`. The UHD TX frontend
is a compatibility placeholder; requesting a TX streamer fails.

With the build above, from the source root:

```bash
cmake --build build/u230-uhd --target IQTaxiUHD u230_r1_uhd_capture -j8
bash src/UHD/run_u230_uhd.sh build/u230-uhd/src/UHD/IQTAXI/u230_r1_uhd_capture 100000000 45 fm.sc16
# Only after PASS_UHD_RX; use the actual CONFIG values. Requires numpy and matplotlib.
python3 tests/u230_r1_spectrum.py fm.sc16 --center 100000000 --gain 45
```

The test uses `type=u230,addr=0,tx_mode=muted,master_clock_rate=122880000,u230_bandwidth_hz=56000000`,
RX channel 0 and SC16. RX gain and same-table LO changes are allowed
during streaming. When crossing the 1.3 GHz or 4 GHz gain-table boundaries,
the IQTAXI device settles RX, reapplies the gain within the new limits and
restarts it with a discontinuity. A pending timed start cannot be restarted.
For GQRX, suspend the entire flowgraph across such changes to avoid a slow
consumer after the boundary. The local GQRX toolbar has separate HW (input
clock) and IQ (FIR-decimated output) selectors. The optional final rate
argument of `u230_r1_uhd_capture` is in Hz. Pass the same `--rate` to
`u230_r1_spectrum.py`; both default to 122880000.
Use an even tick
for timed starts. The program checks one second of timestamps and saves
the first 8,388,608 complex samples (32 MiB) after STOP. Choose a fresh
filename each run. The per-position bit activity check can flag a quiet or
constant input; it is not a substitute for a known test waveform.
The PNG and CSV show digital power density relative to 12-bit full scale,
not calibrated RF power. The 122.88 MHz display span is distinct from the
56 MHz configured analog bandwidth. No DC subtraction is applied.

## Clock source

The UHD `get_clock_sources(0)`, `get_clock_source(0)` and `set_clock_source(name, 0)` APIs use the board's reference controls. The FPGA capability bits determine the options shown by `uhd_usrp_probe`. Omitting `clock_source` preserves the configured source. The current FPGA (`2052203c`) exposes:

| UHD name | U230 reference |
| --- | --- |
| `internal` | Free-running local 40 MHz oscillator |
| `gpsdo` | Onboard GPS PPS used to discipline the local oscillator |
| `external_pps` | External PPS used to discipline the local oscillator |

UHD's `external` name is reserved for an external 10 MHz input. The current FPGA does not advertise that input. The time/PPS source selection is separate from the clock reference selection.

Set the source before starting RX or TX. A source change establishes a new FPGA time epoch by reloading the current device tick. Selecting the already active source preserves tracking and the time epoch. A successful readback confirms selection. External PPS and GPS PPS require the reference signal and loop lock before the FPGA permits TX start.

```bash
uhd_usrp_probe --args 'type=u230,addr=0,tx_mode=muted,clock_source=internal'
```

In GRC's UHD USRP Source/Sink, use **Mb0: Clock Source** for `Internal` or `O/B GPSDO`. For external PPS, keep the Clock Source field on `Default` and pass `clock_source=external_pps` in **Device Address**.

## PPS and device time

Use `get_time_sources()`, `get_time_source()` and `set_time_source()` to select a PPS independently of the clock reference. The FPGA advertises `none`, `internal`, `external` and `gpsdo` on `2052203c`. UHD accepts `time_source=` in the device address.

With RX and TX idle, `set_time_now()` loads the sample counter immediately and `set_time_next_pps()` arms a one-shot load at the selected PPS. The target is in seconds, rounded to the nearest sample tick at the current rate. Confirm application using `get_time_last_pps()`. It requires a valid time epoch and an observed edge. Close the UHD device to cancel a pending load when an input pulse is missing. Select the source and rate before arming the load.

The internal PPS hardware test loaded `1700000000.125` exactly and observed the following PPS one second later. The external input test confirmed that a missing pulse leaves the old time advancing and that closing the device cancels the pending load. The onboard `gpsdo` selection is available. Full GPS UTC synchronization awaits reception and validation of MAX-M8Q time messages. UHD exposes `gps_gprmc`, a checksum-validated RMC sentence received from the onboard UART. The sensor reports `unavailable` when the receiver has not produced a fresh valid sentence. `gps_time` and `gps_locked` require hardware verification of the UTC-to-PPS association.

## System installation and RX check

Install the module and matching IQTAXI libraries together. Review the staged manifest first: a full CMake install also installs IQTAXI headers and `ANTSDRUtil`. For a runtime-only update on an existing install, compare the staged `libsdr_core` and installed PCIe userspace library, and back up any runtime binaries you are replacing. The prebuilt module must use the same UHD ABI as the application.

```bash
stage=$(mktemp -d)
DESTDIR="$stage" cmake --install build/u230-uhd
# After reviewing the manifest and backing up existing files:
sudo cmake --install build/u230-uhd
uhd_find_devices
uhd_find_devices --args 'type=u230,addr=0'
uhd_usrp_probe
uhd_usrp_probe --args 'type=u230,addr=0,tx_mode=muted'
/usr/local/lib/uhd/examples/rx_ascii_art_dft \
  --args 'type=u230,addr=0,tx_mode=muted' --subdev A:A \
  --rate 7.68e6 --freq 1860e6 --gain 25 --bw 5e6
```

`F` increases the center frequency by 1 MHz in the spectrum example; `q` exits. Close other applications using U230 before opening it from UHD.

How to read the probe:

- `Device: IQTAXI U230 PCIe` and `Mboard: U230` identify the U230 backend. UHD uses its generic motherboard/daughterboard hierarchy; `A:A` and `A:B` are logical frontend paths, not names printed on the enclosure. A blank `serial` means the backend does not have a board serial to report. `addr=0` selects PCIe FPGA ID 0, not an IP address.
- `RX/TX DSP Freq range: 0.000 to 0.000 MHz` means no digital frequency offset. Tune the RF frontend instead; the listed RX 70 MHz to 6 GHz and TX 47 MHz to 6 GHz are profile limits, not a full-band RF qualification.
  UHD AUTO tuning writes the RFPLL readback residual to the DSP property. The adapter accepts up to 5 Hz of quantization residual and reports the actual RF readback with zero DSP shift. For example, 5843000000 Hz can read back as 5842999996 Hz. This is a register readback, not a measurement of absolute oscillator accuracy. Run `u230_uhd_smoke --gqrx-tuning` through the local wrapper to check RX and muted TX tuning.
- In `tx_mode=muted`, the fixed `-89.75 dB` UHD TX gain is displayed as `-89.8 dB`. In `rf` mode the backend exposes `-89.75` to `0 dB` in `0.25 dB` steps; UHD TX gain is the negative of U230 attenuation. A probe does not start TX streaming.
- The PN scan deliberately tries passing and failing delay taps. Use the final positive `RX_PN ms=` and `TX_PN ms=` results and the application exit status to judge calibration, not an individual scan line.

On November 24, 2026, system UHD 4.9 discovered FPGA `2052203c`. The UHD `rx_ascii_art_dft` example received at 7.68 MS/s before and after retuning from 1860 to 1861 MHz with TX muted.

## Gqrx over UHD

Use the following Gqrx device string with an input rate of 4 MS/s and bandwidth of 3 MHz.

```text
numchan=1 uhd,type=u230,addr=0,tx_mode=muted
```

On the development host, `gqrx -c U230-UHD.conf` opens the 1860 MHz profile. Click Start DSP or press `Ctrl+D`. Open the IQ recorder with `Ctrl+I`. Gqrx uses the UHD RX path for the spectrum, waterfall and IQ recording. The independent UHD smoke test exercises muted TX.

To test an uninstalled build, use the wrapper with an absolute build directory:

```bash
IQTAXI_BUILD_DIR="$PWD/build/u230-uhd" IQTAXI_U230_LATENCY=1 \
  ./src/UHD/run_u230_uhd.sh gqrx -c U230-UHD.conf
```

The muted path also configures manual gain before the first gain write. Reapplying the current subdevice mapping, sample rate, bandwidth, frequency or RX gain preserves reception. Close the streamer before selecting a different mapping. Stop DSP to print `rx_delivered` counts with latency tracing enabled.

For single-channel Gqrx at 61.44 MS/s, set `IQTAXI_U230_RX_QUEUE_PACKETS=16384` before creating the streamer to buffer about 272 ms of input while the application pauses. This allocates about 64 MiB of host memory for packet data. The device default is 4096 packets (68 ms). Values from 4096 to 32768 are supported. This setting leaves the DMA ring and FPGA unchanged. The reader can consume packets immediately, but a stalled reader may see older samples until it catches up.

With `IQTAXI_U230_LATENCY=1`, `gaps` counts boundaries seen by the reader, including explicit reconfiguration. A notification and its following timestamp jump count once. `dropped_packets` and `dropped_samples` count host queue losses (samples per channel), even if stopped before the next delivery. `peak_packets` reports host queue usage. `rx_reap_to_read_us` measures the age of the first packet in a read since DMA reap, including time queued.

On a new exclusive open, IQTAXI checks for a previous drained or faulted RX session. For CSR v2, a guarded FLUSH requires a drained source with no error or pending packets; fault recovery requires firmware support and DMA settlement. Look for `U230_RX_FLUSHED` or `U230_RX_RECOVERED`. A running source, pending time command, active TX or a refused DMA guard blocks cleanup. Save the status, pending count and error before resetting a board. Discovery alone does not run recovery.

A cross-band RX retune can change the AD9361 gain table. IQTAXI preserves each channel's existing gain when supported by the new table; otherwise it applies the nearest supported endpoint and checks the hardware readback. The UHD named RX gain setter also clamps finite values to the current UHD range, so a cached Gqrx slider range does not cause an out-of-range exception. The slider itself may still show its old range; the UHD gain getter returns the applied value. Changing RX gain alone does not restart DMA. A cross-band retune can still require a DMA restart.

The GNU Radio 3.8.5 build used by Gqrx queries `time/now`, issues the start and stop commands through the legacy RX DSP properties, and requests single-packet reads. The U230 module serves all three calls. Per-channel DSP commands require an existing streamer that includes the physical channel. For a paired two-channel streamer, both start commands must agree on immediate versus timed start and on the target tick and epoch. Either channel can stop the pair. The first idle time read after RF initialization or a rate change establishes an FPGA time epoch at the current rate if there is no pending PPS load. A read requiring a new epoch while streaming reports an error.

System-path verification on FPGA `2052203c` at 1860 MHz confirmed the waterfall advanced, RX stopped and restarted, and Gqrx exited normally. The Gqrx recorder wrote 5,744,640 finite CF32 samples. The loaded module and IQTAXI driver were from `/usr/local/lib`.

## Continuous streaming contract

- `multi_usrp` exposes physical frontends `A:A` and `A:B`, depending on FPGA capabilities. Select one or both channels in physical order. Concurrent RX/TX require the same physical mask. One streamer per direction.
- CPU formats are `sc16` and `fc32`, and wire format is fixed at `sc16`. RX uses the IQTAXI sample scaling. RX accepts immediate and timed continuous start commands and packet-aligned stop. Single-packet reads preserve IQ packet boundaries and report offsets when a host buffer splits a packet. DSP frequency offset is fixed at zero.
- The first TX write starts a continuous stream. A timed first write selects an absolute, nonzero sample tick. Later timestamped fragments must be contiguous with the accepted samples. Handle short writes. IQTAXI assembles packets across writes (1020 samples/channel for single-channel, 510 for dual-channel). EOB or STOP pads the last packet with zeros and verifies the playback count and ticks at the FPGA.
- RX/TX center frequencies and bandwidths are independent across directions and shared within a direction. The sample rate is shared by all channels. RX gain and TX attenuation are per-channel. UHD TX gain represents negative attenuation; muted TX exposes only `-89.75 dB`.
- Bandwidth, rate and retunes requiring calibration can restart DMA inside IQTAXI. Applications keep their streamers; RX reports a gap as `ERROR_CODE_OVERFLOW`. Do not assume uninterrupted data through these changes.
- RX metadata includes `time_spec` for the first returned sample, including fragment offsets, whenever the session timebase is valid. An idle `get_time_now()` anchors the current sample rate. After a live rate change, the resumed RX session reports `has_time_spec=false`. Stop both directions, read `get_time_now()`, and restart to restore timestamps.
- Timed RX requires a valid current timebase and a target no more than four seconds ahead. Leave enough lead time for DMA setup. If the target expires before arm, the adapter rejects the command. Once the original DMA generation settles and closes, the caller can retry. A rate or bandwidth change that would restart the stream is rejected while the timed start is pending. Explicit stop cancels an armed start.
- Exact finite burst lengths and UHD TX async metadata are not supported. A successful send only confirms host acceptance. Check STOP for delayed DMA or playback errors.

For a reactive timing check, explicitly build the optional target `u230_reactive_duplex_hw` and run it with `--muted` and matching local libraries. On Linux it requires permission to lock process memory. It receives each complete 1 ms subframe at 3.84 MS/s before sending those IQ samples for RX tick + 15,360. By default it checks 35,000 subframes and the padded FPGA playback interval. See the [LTE checkpoint](U230_LTE_20261216.md) for longer runs and build compatibility. This test never runs under CTest. Set `IQTAXI_U230_TIME_TRACE=1` to log startup and UHD playback verification. The `full` setting adds a clock read to the first UHD receive and can affect latency.

## Hardware smoke test

```bash
cmake --build build/u230-uhd --target u230_uhd_smoke -j8
./src/UHD/run_u230_uhd.sh ./build/u230-uhd/src/UHD/IQTAXI/u230_uhd_smoke
./src/UHD/run_u230_uhd.sh ./build/u230-uhd/src/UHD/IQTAXI/u230_uhd_smoke --live-gain-only
./src/UHD/run_u230_uhd.sh ./build/u230-uhd/src/UHD/IQTAXI/u230_uhd_smoke --timed-rx-only
./src/UHD/run_u230_uhd.sh ./build/u230-uhd/src/UHD/IQTAXI/u230_uhd_smoke --pps-time internal
./src/UHD/run_u230_uhd.sh ./build/u230-uhd/src/UHD/IQTAXI/u230_uhd_smoke --pps-cancel-on-close
./src/UHD/run_u230_uhd.sh /usr/bin/python3 tests/u230_gr_uhd_timed_rx_hw.py
```

`--live-gain-only` checks per-channel gain readback and RX sample delivery across 1860 MHz, 106.512 MHz and 4500 MHz, including requests from a stale gain range. It leaves TX muted and does not open a TX streamer.

On UHD 4.9 and FPGA `2052203c`, `uhd_find_devices` and `uhd_usrp_probe` found and opened U230. The muted `multi_usrp` test checks clock source enumeration, current-source selection, and invalid-source rejection. Run it with `--clock-only` to skip streaming, or `--time-only` to also verify that the FPGA device clock advances. The single-channel smoke cases verify the legacy RX DSP commands and the first and final fragments of a split IQ packet. The full test covered masks 1, 2 and 3, both host IQ formats, online RX gain, both LOs and a bandwidth/rate transition from 7.68 to 15.36 MS/s. Each run reported an RX gap and resumed; the TX stop checked accepted samples against hardware playback. This is not a 61.44 MS/s performance qualification, over-the-air TX test or UHD application compatibility signoff.

On FPGA `2052203c`, the timed test checked the exact first tick at 7.68 MS/s for direct and legacy DSP commands, stop before the start tick, restart, and rejection of incompatible paired commands. GNU Radio used the stock UHD Source at 4 MS/s for automatic and explicit scheduled start. Both channels delivered matching `rx_time` tags at sample zero, and the explicit tag matched the requested tick. These tests used the workspace candidate.
