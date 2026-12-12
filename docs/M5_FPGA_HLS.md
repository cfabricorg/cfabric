# CFabric Milestone 5: FPGA High-Level Synthesis Improvements

## Summary of Changes

### 1. RTL Lowering & Numerical Correctness (`src/fpga/verilog.c`)
- **Sign & Zero Extension (`OP_SXTB`, `OP_SXTH`, `OP_SXTW`, `OP_UXTB`, `OP_UXTH`, `OP_UXTW`)**:
  Replaced identity pass-throughs with explicit Verilog-2001 bit-slice sign-extension (`$signed(ref[7:0])`, `$signed(ref[15:0])`, `$signed(ref[31:0])`) and zero-extension (`$signed({56'd0, ref[7:0]})`, `$signed({48'd0, ref[15:0]})`, `$signed({32'd0, ref[31:0]})`).
- **Division & Modulo X-Propagation Guards (`OP_SDIV`, `OP_SMOD`, `OP_UDIV`, `OP_UMOD`)**:
  Added runtime zero-divisor guards (`(divisor != 64'sd0) ? (...) : 64'sd0`) to prevent `64'hx` X-propagation in Verilator simulation and synthesis.
- **Explicit Unsupported Construct Diagnostics**:
  Added explicit `stderr` diagnostics and inline Verilog comments (`/* UNSUPPORTED IR opcode ... */`) in the `default:` branch of the FSMD combinational emitter instead of silently dropping unsupported IR opcodes.

### 2. Verification (`tests/backends/fpga/test_fpga_hls.py`)
Added a dedicated Verilator HLS test suite covering:
- `dsp_fir`: 8-tap FIR-style multiply-accumulate loop (`PRINTF=92`)
- `matrix_dot_2x2`: 2x2 matrix multiplication (`PRINTF=134`)
- `bitwise_popcount`: 64-bit unsigned popcount loop (`PRINTF=32`)
- `fixed_point_q8`: Q8.8 fixed-point multiplication and shift (`PRINTF=960`)
- `control_gcd`: Euclidean GCD modulo loop (`PRINTF=21`)
- `signed_div_guard`: Signed division and remainder (`PRINTF=-82`)
