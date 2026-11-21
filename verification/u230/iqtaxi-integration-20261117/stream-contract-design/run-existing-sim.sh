#!/usr/bin/env bash
set -euo pipefail
root="/home/wcc/wcc_demo/pcie_worktrees/u230-sdr"
u230="$root/fpga/u230"
top="${1:-all}"
if [[ $# -gt 0 ]]; then shift; fi
if [[ $top == all ]]; then
 for test in u230_clock_pipeline_tb u230_pps_qualifier_tb u230_clock_retention_tb u230_clock_noise_tb u230_clock_model_tb u230_clock_discipline_tb u230_tenmhz_reference_tb u230_reference_control_tb u230_reference_subsystem_tb u230_ltc2630_spi_tb u230_timed_rx_mailbox_tb u230_timed_rx_tb u230_pps_input_tb u230_time_control_tb u230_time_control_rx_only_tb u230_iq_channel_mode_tb u230_iq_link_small_packets_tb u230_iq_link_faults_tb u230_iq_link_duplex_tb u230_iq_link_adi_tb u230_iq_link_tb u230_iq_subsystem_modes_tb u230_iq_subsystem_tb u230_pcie_app_reset_tb u230_tx_csr_tb u230_tx_adi_timed_tb u230_tx_path_tb u230_iq_rx_stream_tb u230_rx_packet_queue_tb u230_iq_capture_link_tb u230_iq_capture_tb u230_iq_dma_lifecycle_tb u230_iq_dma_drain_tb u230_iq_adi_tx_tb u230_iq_timing_tb u230_iq_clock_convert_tb u230_timekeeper_tb u230_time_cdc_tb u230_iq_sample_adapter_tb u230_app_axis_tb u230_ctrl_core_tb u230_ctrl_dma_tb dma_axis_stream_tb u230_iq_stream_bridge_tb u230_app_wrapper_tb u230_periph_core_tb u230_axil_response_stall_tb u230_ctrl_parser_recovery_tb u230_axil_master_tb u230_peripherals_tb u230_spi_tb u230_board_ctrl_tb; do
  if [[ $test == u230_timed_rx_tb || $test == u230_iq_channel_mode_tb || $test == u230_iq_link_small_packets_tb || $test == u230_iq_link_duplex_tb || $test == u230_tx_adi_timed_tb || $test == u230_iq_link_adi_tb || $test == u230_iq_subsystem_tb ]]; then
   for phase in 0 1 2 3; do
    bash "$u230/scripts/run_sim.sh" "$test" "$@" +RESET_PHASE="$phase"
   done
  else
   bash "$u230/scripts/run_sim.sh" "$test" "$@"
  fi
 done
 exit 0
fi
case $top in u230_clock_pipeline_tb|u230_pps_qualifier_tb|u230_clock_retention_tb|u230_clock_noise_tb|u230_tenmhz_reference_tb|u230_clock_model_tb|u230_reference_subsystem_tb|u230_ltc2630_spi_tb|u230_clock_discipline_tb|u230_reference_control_tb|u230_timed_rx_mailbox_tb|u230_timed_rx_tb|u230_pps_input_tb|u230_time_control_tb|u230_time_control_rx_only_tb|u230_iq_channel_mode_tb|u230_iq_link_small_packets_tb|u230_iq_link_faults_tb|u230_iq_link_duplex_tb|u230_iq_link_adi_tb|u230_iq_link_tb|u230_iq_subsystem_modes_tb|u230_iq_subsystem_tb|u230_pcie_app_reset_tb|u230_tx_csr_tb|u230_tx_adi_timed_tb|u230_tx_path_tb|u230_iq_rx_stream_tb|u230_rx_packet_queue_tb|u230_iq_capture_link_tb|u230_iq_capture_tb|u230_iq_dma_lifecycle_tb|u230_iq_dma_drain_tb|u230_iq_adi_tx_tb|u230_iq_timing_tb|u230_iq_clock_convert_tb|u230_timekeeper_tb|u230_time_cdc_tb|u230_iq_sample_adapter_tb|u230_app_axis_tb|u230_ctrl_core_tb|u230_ctrl_dma_tb|dma_axis_stream_tb|u230_iq_stream_bridge_tb|u230_app_wrapper_tb|u230_periph_core_tb|u230_axil_response_stall_tb|u230_ctrl_parser_recovery_tb|u230_axil_master_tb|u230_peripherals_tb|u230_spi_tb|u230_board_ctrl_tb) ;; *) echo "unknown test: $top" >&2; exit 2;; esac
out="/home/wcc/mp_demo/custom_api/MICROPHASE_IQ_TAXI/verification/u230/iqtaxi-integration-20261117/stream-contract-design/sim/$top"
mkdir -p "$out"
sources=()
for name in pps_qualifier ltc2630_spi clock_discipline reference_control pps_input time_control iq_link iq_async_bridge iq_subsystem iq_tx_stream tx_packet_queue tx_timed_player iq_rx_stream rx_stream_radio rx_packet_queue iq_capture iq_capture_radio iq_capture_ram ad9361_iq_clock_convert reset_sync pcie_app_reset timekeeper time_cdc iq_sample_adapter; do
 sources+=("$u230/rtl/u230_$name.v")
done
for name in ctrl_parser ctrl_router sys_regs ctrl_core ctrl_axil_master ctrl_spi axil_decode rf_regs peripherals board_ctrl resp_builder sdr_app sdr_endpoint; do
 sources+=("$u230/rtl/u230_$name.v")
done
sources+=("$u230/vendor/m300_power/i2c_cfg.v" "$u230/vendor/m300_power/i2c_driver.v")
sources+=("$root/fpga/src/dma_axis_stream_adapter.v")
sources+=("$root/fpga/src/fifo/async_fifo_fwft.v" "$root/fpga/src/fifo/async_fifo.v" "$root/fpga/src/fifo/ram_2clk_1w_1r.v")
if [[ $top == u230_iq_link_adi_tb || $top == u230_iq_subsystem_modes_tb || $top == u230_iq_subsystem_tb || $top == u230_tx_csr_tb || $top == u230_tx_path_tb || $top == u230_iq_capture_link_tb || $top == u230_iq_adi_tx_tb || $top == u230_tx_adi_timed_tb || $top == u230_iq_timing_tb || $top == u230_iq_clock_convert_tb ]]; then
 for name in async_fifo sync_r2w sync_w2r wptr_full rptr_empty fifomem; do
  sources+=("$u230/vendor/m300_iq/fifo/u230_m300_iq_$name.v")
 done
fi
if [[ $top == u230_iq_stream_bridge_tb ]]; then
 sources+=("$u230/rtl/u230_iq_stream_bridge.v")

fi
if [[ $top == u230_iq_dma_lifecycle_tb ]]; then
 sources+=("$root/fpga/src/dma_multichannel_core.v")
fi
if [[ $top == u230_app_wrapper_tb ]]; then
 for name in dma_channel_regs block_dma_channel dma_rr_arbiter dma_event_fifo dma_multichannel_core sg_stall_watchdog pcie_dma_request_wrapper pcie_dma_wrapper dma_axis_bridge; do
  sources+=("$root/fpga/src/$name.v")
 done
 sources+=("$u230/tb/u230_packet_transport_model.sv")
fi
if [[ $top == u230_iq_link_adi_tb || $top == u230_iq_adi_tx_tb || $top == u230_tx_adi_timed_tb ]]; then
 while IFS= read -r path; do
  if [[ $path == */vendor/antsdr_hdl/* && $path == *.v ]]; then sources+=("$path"); fi
 done < <(tclsh "$u230/scripts/sources.tcl" --list)
fi
if [[ $top == u230_iq_link_adi_tb || $top == u230_iq_subsystem_modes_tb || $top == u230_iq_subsystem_tb || $top == u230_iq_capture_link_tb || $top == u230_iq_adi_tx_tb || $top == u230_tx_adi_timed_tb || $top == u230_iq_timing_tb || $top == u230_iq_clock_convert_tb ]]; then
 sources+=("$u230/tb/u230_clock_primitives_sim.sv")
fi
if [[ $top == u230_iq_link_adi_tb || $top == u230_iq_adi_tx_tb || $top == u230_tx_adi_timed_tb ]]; then U230_USE_UNISIM=1; fi
sim_defines=()
if [[ ( $top == u230_iq_link_adi_tb || $top == u230_iq_capture_link_tb || $top == u230_iq_clock_convert_tb || $top == u230_iq_timing_tb || $top == u230_iq_adi_tx_tb || $top == u230_tx_adi_timed_tb ) && ${U230_USE_UNISIM:-0} == 1 ]]; then
 vivado_root="${U230_VIVADO_ROOT:-/opt/Xilinx/Vivado/2022.2}"
 sim_defines+=(-DU230_USE_UNISIM -s glbl)
 if [[ $top == u230_iq_link_adi_tb || $top == u230_iq_adi_tx_tb || $top == u230_tx_adi_timed_tb ]]; then
  sources+=("$vivado_root/data/verilog/src/unimacro/MULT_MACRO.v" "$vivado_root/data/verilog/src/retarget/DSP48E.v" "$vivado_root/data/verilog/src/unisims/DSP48E1.v")
 fi
 sources+=("$vivado_root/data/verilog/src/unisims/BUFR.v" "$vivado_root/data/verilog/src/unisims/BUFG.v" "$vivado_root/data/verilog/src/glbl.v")
fi
if [[ $top == u230_time_control_rx_only_tb ]]; then
 sources+=("$u230/tb/u230_time_control_tb.sv")
fi
iverilog "${sim_defines[@]}" -g2012 -Wall -I "$u230/rtl" -I "$root/fpga/src/fifo" -s "$top" -o "$out/test.vvp" "${sources[@]}" "$u230/tb/$top.sv"
vvp "$out/test.vvp" "$@"
