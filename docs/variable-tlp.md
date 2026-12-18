# Variable-Length TLPs (up to 128 B)

Design notes for moving the bridge from fixed 32 B single-beat TLPs to
exact-length TLPs of 1 byte up to 128 B (four 256-bit segments), with
byte-exact strobes. Measurements stay in [Performance](performance.md);
this page holds the rules, the decisions and the status.

Sources: PCI Express Base Specification 6.0 ("PCIe 6.0" below, page numbers
of the PDF copy in `~/kiro_play/docs`) and the R-Tile Avalon-ST IP User Guide
UG-20316 ("UG" below).

## Why

| Before (up to build 0x1C) | Consequence |
|-------|-------------|
| TX: one 256-bit beat per TLP | max 32 B payload per MWr/MRd/CplD |
| RX: each segment is a whole TLP (`rx_seg_fifo`) | a CplD longer than one segment cannot be received |
| DMA host bursts capped at 4 beats, lengths rounded up to 8 B, strobes forced to `0xFF`, byte enables `F/F` | H2C 4 KB = 128 reads of 32 B (~88 us); odd lengths overwrite bytes |
| BAR read completions are 32 B chunks | violates the RCB rule for reads over 32 B (see below) |

## Rules

### PCIe 6.0

| Rule | Where |
|------|-------|
| Length is an integral number of DW. Payload must not exceed MPS (512 B here). Receivers **must** check MPS; a violation is a Malformed TLP. Memory reads are limited by the read request size, not MPS. | 2.2.2, p.141-142 |
| A memory request must not cross a 4 KB boundary (address + length). Receivers *may* check; if they do, it is Malformed. The R-Tile IP checks ("Memory Address 4KB Boundary", UG p.188). | 2.2.7, p.162 |
| 1 DW: Last DW BE must be `0000`. Over 1 DW: First and Last DW BE must both be non-zero. | 2.2.5.1, p.149-150 |
| Non-contiguous byte enables only for 1 DW, or QW-aligned 2 DW. Otherwise (3 DW or more, non-aligned 2 DW) the enabled bytes must be contiguous with the data in between: First BE in `{1111,1110,1100,1000}`, Last BE in `{1111,0111,0011,0001}`. | 2.2.5.1, p.150-151 |
| Root complex RCB is 64 or 128 B (this host: 64 B, `lspci` LnkCtl). A read that does not cross an RCB boundary must be completed with **one** CplD containing all data. A read that crosses may be split: the first CplD ends at an RCB multiple (or the end), middle CplDs are RCB multiples, the last ends at the end of the request. CplDs return in increasing address order; Byte Count is the remaining bytes. Receivers may check; a violation is Malformed. | 2.3.1.1, p.214-215 |
| A completion must not carry more than the sender's MPS. Only bytes enabled in the request's First/Last BE are valid in the first/last DW. | 2.3.1.1, p.214-215 |
| In the first/last DW of read data only the enabled bytes are valid. | 2.3.1.1, p.215 |

### R-Tile Avalon-ST, x16 double-width (UG 4.3.1)

| Rule | Where |
|------|-------|
| Four 256-bit data segments, four 128-bit header segments; header and data are separate buses. | Table 48-50 |
| A TLP spans segments in the order st0, st1, st2, st3, st0 (and continues into the next cycle). | 4.3.1.3.1, 4.3.1.4.1 |
| **TX:** a TLP may only start on st0 or st2. The segment that carries EOP is set by the TLP length; a TLP shorter than a segment ends in the segment where it started. Valid must not drop between SOP and EOP unless `tx_st_ready` deasserts (otherwise a bad LCRC can be sent). | 4.3.1.4.1 |
| **RX:** SOP can occur on any segment; up to three SOPs per cycle; `dvalid` may deassert between SOP and EOP, so data must be qualified every cycle. `rx_st_ready` must be treated as always high; flow control is by credits. | 4.3.1.3.1 |
| One data credit is 16 B; one header credit covers the header and optional prefix. | 4.3.1.2.1 |
| Up to 512 B MPS; up to 768 outstanding non-posted requests with 10-bit tags (256 with 8-bit). | UG 1, Table 4 |

Consequence: RX must handle a TLP that starts on any segment and wraps into the next cycle even if payloads are at most 128 B (for example a 128 B CplD starting on st2). TX can avoid wrapping by always starting on st0.

## Decisions

1. **TLP split rule (DMA engine):** a chunk is `min(burst_len, beats left, beats to the next 4 KB host boundary, align64 ? beats to the next 64 B boundary : -)` beats of 8 B; `burst_len` defaults to 16 (128 B). Max TLP size is 128 B for this phase (one cycle across st0-st3); 256/512 B later (multi-cycle).
2. **Alignment (optional, to be measured):** `ctrl[4]` (`align64`) ends the first TLP on a 64 B boundary so later TLPs cover whole cache lines (full-line writes; reads complete as whole RCB blocks). It costs one extra small TLP, so it is a switch, not a rule, and off by default.
3. **Strobes to byte enables:** the DMA engine passes first/last-beat strobes; the bridge turns them into First/Last DW BE and the TLP length in DW. Both BEs are non-zero for lengths over 1 DW and contiguous by construction. The DMA length is byte-exact: no more rounding up to 8 B. `host_addr[2:0]` must equal `local_addr[2:0]` (no byte shifter); otherwise the start is refused with `status[2]` (error), done, and the error bit in the write-back record.
4. **RX path:** `rx_seg_fifo` passes every segment, including data-only continuation segments, as its own beat (one 256-bit beat per cycle to the core). The bridge counts the QWs of each CplD (`rx_len` on the header beat, then the rest on continuation beats) and of each request. A full TLP reassembly stage was not needed: the only multi-segment TLPs the bridge uses are CplDs for its own DMA reads. A BAR MWr longer than one segment still writes only its first 8 B and its continuation beats are ignored, as before (BAR writes over 8 B are not supported).
5. **TX path:** the core hands `tx_rl_adapter` one TLP with up to 1024 data bits; the adapter puts header, SOP and `hvalid` on st0 and sets `dvalid`/EOP on the segments the length needs. Valid is held from SOP to EOP because the whole TLP is in one cycle. Data credits are `ceil(len/16)`.
6. **BAR read completions:** split at the 64 B RCB (one CplD for a read inside one 64 B block, up to 16 DW). The 64 B AVX-512 read that hung the host on 0x0D had two candidate causes: the Lower Address bug (fixed in v3) and the RCB violation (fixed here, in v4); a 64 B read has not been retried on hardware since.
7. **Co-sim first:** the model implements the R-Tile segment rules and a TLP rule checker before any RTL changes, and returns host completions in random RCB-multiple splits (or whole), the full range the spec allows.

## Plan and status

| Step | Content | Status |
|------|---------|--------|
| 1 | Co-sim model: segment-accurate RX/TX, TLP checker (MPS, 4 KB, byte enables, RCB), random completion splitting, model unit test | **done** (`tb/rtile_model.h`, `run_rtile_model.sh`; existing RTL passes unchanged) |
| 2 | RX: `rx_seg_fifo` passes continuation segments, bridge consumes multi-segment CplD | **done** (`run_rx_fifo.sh` 6/6, modes with 1-4 segment TLPs) |
| 3 | TX: MWr/MRd/CplD up to 128 B across st0..st3, `tx_rl_adapter`, wrapper, BAR CplD RCB split | **done** |
| 4 | DMA engine: split rule, byte-exact lengths with strobes/BEs, 16-beat buffers, `align64`, misaligned refusal | **done** |
| 5 | Simulation tests: lengths 1, 3, 4, 8, 70, 72, 128, 130, 255, 4096 B; unaligned (same offset) and 4 KB-crossing transfers; bytes outside the range untouched; all completion split policies | **done** (`run.sh` tests 22-27, 27/27; co-sim with `-cplsplit 0/1/2` and `-txbp 30`: 0 rule / completion / RCB violations, 0 timeouts) |
| 6 | Build, hardware: n-1 first, odd and unaligned sizes, 64 B BAR read (with agreement), pinned measurements | **done** on 0x1D (v4) except the 64 B BAR read (not retried) and misaligned refusal (simulation only); results in [Performance](performance.md#design-v4-build-0x1d-variable-length-tlps-up-to-128-b) |

Not in this phase: multiple outstanding reads, a wider AXI path (64-bit AXI
caps at 4 GB/s at 500 MHz), TLPs over 128 B.

## Risks

- Timing: hold slack on 0x1C is +4 ps and this work touches the RX and TX
  paths; expect to add pipeline stages.
- RX reassembly is the likely source of bugs; the model must generate random
  segment starts, wraps and `dvalid` gaps.
- The single-beat path stays supported as a special case so the existing 21
  tests and the MSI-X / write-back paths keep working (they do, with tests 7,
  8, 9, 15 and 19 updated for RCB completions and 128 B TLPs).
