# U230 ordered TX STOP implementation

The approved STOP design, sections 4.3 and 5, applies to the U230-only API.
This increment accepts whole legacy IQ packets only. Keep finite TX, RX and
the existing Vivado project and clock constraints unchanged.

- [x] Test and expose TX CSR capability bit 6, ordered EOB (0x55e4), and
  command 8, stop before first launch or reject without interrupting playback.
- [x] Test the IQTAXI pump: reserve one H2C slot, seal at successful SUBMIT,
  reject late/short/error results, and never send an EOB for an empty stream.
- [x] Integrate the IQTAXI API with matching generation, hardware counts/ticks,
  and ABORT/CANCEL/REAP/CLOSE/FLUSH cleanup. Do not reuse unsettled state.
- [x] Run transport/player and host regressions. Build 20522037 in the existing
  project with the explicit TX capability switch; archive reports and artifacts.
- [x] Verify board identity, isolation, rollback, and actual IQTAXI digital
  loopback: all masks, zero/running stop, end samples, silence and reopen.

The packet-aligned path is qualified on 20522037 at 61.44 MSPS. The deadline
is a success/failure bound measured from the first observed true stop predicate;
it is not preemption of user callbacks, control IO or recovery. Failure can
take longer to return while settling ownership. No unaligned tail, public
streamer or multi-board capability is implied.
