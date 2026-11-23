# U230 Online RX Gain Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans for the ordered verification steps. Work locally in the existing U230 workspace.

**Goal:** Apply signed, per-channel U230 RX hardware gain without stopping its DMA session or changing TX configuration.

**Architecture:** Keep the generic device vtable unchanged. Expose a queryable U230 gain control and route the legacy unsigned setter and Soapy RX setter to it. Serialize the operation through the existing RF transaction; permit only the selected manual full-table gain index write during the operation.

**Tech Stack:** IQTAXI C++, local AD9361 no-OS, SoapySDR, CTest.

**Spec:** Conversation decision to keep the stream open for RX gain and preserve the wider RF and DMA interlocks. LO, RF bandwidth, sample rate, and GRC controls are separate work.

## Global Constraints

- Preserve existing time, full RF configuration, and TX stream semantics.
- Do not change RTL, reflash the bitstream, or open general SPI/AXI writes during owned streams.
- Test real hardware in RX-only or muted TX mode and distinguish a short regression from release qualification.

## Implementation

- [x] Add a failing native test for isolated writes and unchanged time generation, plus failure/readback and invalid gain tests.
- [x] Implement the controller operation, scoped SPI restriction and optional signed API; route Soapy and legacy RX gain through it.
- [x] Build, run CTest, and test RX-only and muted duplex with the build-tree driver; check samples/timestamps and RF configuration before and after gain updates.
- [x] Document actual verification and remaining limitations; leave unrelated worktree changes untouched.

CTest passed all 21 tests. The build-tree Soapy regression passed on FPGA
`2052203c` in both single-channel RX cases and in muted 2R2T. The final
hardware readback confirmed idle RX/TX and all four DAC lanes on the zero
source. No system libraries or bitstreams were replaced.
