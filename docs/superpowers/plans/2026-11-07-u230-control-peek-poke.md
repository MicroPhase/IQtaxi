# U230 Control Peek/Poke Implementation Plan

> **For agentic workers:** Implement this plan task-by-task with the `superpowers:executing-plans` workflow. Steps use checkbox syntax for tracking.

**Goal:** Add a control-only U230 host backend and a smoke CLI for validated local-register peek/poke over the custom PCIe DMA driver.

**Architecture:** Add a separate `U230ControlDevice` to IQTAXI; do not implement the full SDR `Device` interface or expose IQ/RF/time methods before those features exist. Use `libv3pcie` Block DMA channel 0 for one 32-byte H2C command followed by one 32-byte C2H response, validating the U230 protocol identity and transaction fields.

**Tech Stack:** C++17, CMake, IQTAXI `sdr_driver`, custom `libv3pcie`, CTest.

**Spec:** Approved in chat; wire protocol and local register map are defined in `/home/wcc/wcc_demo/pcie_worktrees/u230-sdr/docs/U230_CONTROL_PROTOCOL.md`.

## Global Constraints

- Do not alter the M300 XDMA backend or the custom PCIe kernel driver ABI.
- A normal U230 control request/response is exactly 32 bytes (8 DWORD), Block DMA channel 0.
- Only documented U230 LOCAL registers are accessible; RF, IQ streaming, timestamps, and Soapy/UHD registration are out of scope.
- A timeout or malformed response fails the control session closed; never retry a write using the same sequence number.
- Do not submit a C2H request before its matching H2C command has completed.
- Board programming must use the verified U230 bit identity and follow an idle/refcount preflight; do not restore or replace other software artifacts.

---

### Task 1: Protocol codec and tests

**Files:**
- Create: `src/driver/U230/u230_control_protocol.hpp`
- Create: `tests/u230_control_protocol_test.cpp`
- Modify: `src/driver/CMakeLists.txt`

**Interfaces:**
- Produces fixed 32-byte little-endian request encode and response decode helpers.
- Decode validates magic, version, reserved field, target, opcode, sequence and status before returning values.

- [x] Write tests for golden request bytes and valid response decoding.
- [x] Add negative tests for bad magic/version/reserved/sequence/target/opcode and non-OK status.
- [x] Run the test and confirm expected failures before implementation.
- [x] Implement the minimal codec and register the test with CTest.
- [x] Run the codec test and existing IQTAXI unit tests.

### Task 2: Custom-driver control backend and CLI

**Files:**
- Create: `src/driver/U230/u230_control_device.hpp`
- Create: `src/driver/U230/u230_control_device.cpp`
- Create: `src/example/u230/u230_ctrl_smoke.cpp`
- Modify: `src/driver/CMakeLists.txt`
- Modify: `src/example/CMakeLists.txt`
- Modify: `src/example/README.md`

**Interfaces:**
- `U230ControlDevice(id)` opens the custom driver FPGA ID and validates U230 GET_INFO before register access.
- `peek(address)` issues LOCAL READ32; `poke(address, value)` issues LOCAL WRITE32 and validates its response.
- CLI supports `--id`, `--peek`, `--poke`, and `--self-test`; self-test preserves/restores the original scratch register value.

- [x] Link the Linux-only backend against the discovered `v3pcie` headers/library without changing Windows/M300 builds.
- [x] Implement serial 8-DWORD H2C then C2H transactions, monotonic sequence validation, transport error handling, and no automatic retries.
- [x] Add documented-register address validation and user-facing CLI errors.
- [x] Configure and build `u230_ctrl_smoke` and `sdr_driver`.
- [x] Run the self-test only after the board preflight and U230 bit identity checks.

### Task 3: Hardware smoke and evidence

**Files:**
- Add a timestamped local smoke result under the IQTAXI/U230 verification output (not a shared baseline).
- Update this plan with actual results.

- [x] Confirm no process holds `/dev/v3pcie`, all DMA channels idle, and the driver refcount is zero.
- [x] Verify the JTAG target/device and exact U230 bit SHA-256/BUILD_ID.
- [x] Program the U230 bit, confirm PCIe re-enumeration and `v3pcie` binding.
- [x] Read product/build/capability/status, test at least two scratch patterns, restore the original scratch value, and confirm no protocol-error increment.
- [x] Record exact commands, exit codes, build ID, bit hash, PCI BDF, and outcome; keep RF/IQ claims out of the result.

实板结果记录：`verification/u230/smoke/2026-11-07T1743-CST.md`。首次烧录后仅执行 PCI rescan 不会重新 probe 已存在的 BDF；移除 endpoint 后 rescan 并重新绑定 `v3pcie` 后，SDK smoke 全部通过。
