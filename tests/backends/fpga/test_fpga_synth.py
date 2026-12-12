#!/usr/bin/env python3
"""
CFabric Milestone 6: Real FPGA Synthesis Validation (Lattice iCE40).

Optional integration with:
  - Verilator (lint)
  - Yosys (synth_ice40)
  - nextpnr-ice40 (place & route + Fmax timing estimate)
  - SymbiYosys (optional if `sby` is installed)

Preserves CFabric's dependency-free C compiler architecture: all FPGA tools
are invoked optionally by this validation script.
"""
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile

CFABRIC = os.path.abspath("./cfabric")
REPORT_JSON = os.path.abspath("benchmarks/fpga_synth_report.json")

KERNELS = {
    "dsp_fir": r"""
int main(void) {
    int x0 = 3, x1 = 5, x2 = 7, x3 = 11;
    return x0 * 1 + x1 * 2 + x2 * 3 + x3 * 4;
}
""",
    "bitwise_popcount": r"""
int main(void) {
    unsigned int x = 0xB5A3F019u;
    int c = 0;
    while (x) {
        c += (x & 1u);
        x >>= 1;
    }
    return c;
}
""",
    "control_gcd": r"""
int main(void) {
    int a = 1071, b = 462;
    while (b != 0) {
        int t = a % b;
        a = b;
        b = t;
    }
    return a;
}
""",
    "matrix_dot_2x2": r"""
int main(void) {
    int a00 = 1, a01 = 2, a10 = 3, a11 = 4;
    int b00 = 5, b01 = 6, b10 = 7, b11 = 8;
    int c00 = a00 * b00 + a01 * b10;
    int c11 = a10 * b01 + a11 * b11;
    return c00 + c11;
}
""",
}

def find_tool(name, fallback=None):
    return shutil.which(name) or (fallback if fallback and os.path.exists(fallback) else None)

def main():
    if not os.path.exists(CFABRIC):
        print("Error: ./cfabric not found", file=sys.stderr)
        sys.exit(1)

    verilator = find_tool("verilator", "/opt/homebrew/bin/verilator")
    yosys = find_tool("yosys", "/opt/homebrew/bin/yosys")
    nextpnr = find_tool("nextpnr-ice40", "/opt/homebrew/bin/nextpnr-ice40")
    sby = find_tool("sby")

    report = {
        "target_fpga": "Lattice iCE40UP5K (nextpnr-ice40 --up5k)",
        "tools": {
            "verilator": bool(verilator),
            "yosys": bool(yosys),
            "nextpnr_ice40": bool(nextpnr),
            "symbiyosys": bool(sby),
        },
        "kernels": {},
    }

    with tempfile.TemporaryDirectory() as tmp:
        for name, code in KERNELS.items():
            src = os.path.join(tmp, f"{name}.c")
            v_path = os.path.join(tmp, f"{name}.v")
            json_path = os.path.join(tmp, f"{name}.json")
            asc_path = os.path.join(tmp, f"{name}.asc")
            with open(src, "w") as f:
                f.write(code)

            cg = subprocess.run([CFABRIC, "--verilog", src, "-o", v_path], capture_output=True, text=True)
            if cg.returncode != 0:
                raise RuntimeError(f"Verilog gen failed for {name}:\n{cg.stderr}")

            # Find top module name
            with open(v_path) as f:
                v_txt = f.read()
            m_top = re.search(r"module\s+(\w+)\s*\(", v_txt)
            top_mod = m_top.group(1) if m_top else "main"

            kres = {"top_module": top_mod, "verilog_bytes": os.path.getsize(v_path)}

            if verilator:
                vl = subprocess.run([verilator, "--lint-only", "-Wno-WIDTH", v_path], capture_output=True, text=True)
                kres["verilator_lint_ok"] = (vl.returncode == 0)

            if yosys:
                ys = subprocess.run(
                    [yosys, "-q", "-p", f"read_verilog {v_path}; synth_ice40 -top {top_mod} -json {json_path}"],
                    capture_output=True, text=True, timeout=120
                )
                kres["yosys_ok"] = (ys.returncode == 0)
                if ys.returncode == 0 and os.path.exists(json_path):
                    kres["yosys_json_bytes"] = os.path.getsize(json_path)

            if nextpnr and kres.get("yosys_ok"):
                pnr = subprocess.run(
                    [nextpnr, "--up5k", "--package", "sg48", "--json", json_path, "--asc", asc_path],
                    capture_output=True, text=True, timeout=120
                )
                kres["nextpnr_ok"] = (pnr.returncode == 0)
                log = pnr.stdout + "\n" + pnr.stderr
                m_fmax = re.search(r"Max frequency for clock[^:]*:\s*([\d.]+)\s*MHz", log)
                m_luts = re.search(r"ICESTORM_LC:\s*(\d+)/\s*(\d+)", log)
                m_dsp = re.search(r"ICESTORM_DSP:\s*(\d+)/\s*(\d+)", log)
                m_ram = re.search(r"ICESTORM_RAM:\s*(\d+)/\s*(\d+)", log)
                if m_fmax:
                    kres["fmax_mhz"] = float(m_fmax.group(1))
                if m_luts:
                    kres["luts_used"] = int(m_luts.group(1))
                    kres["luts_total"] = int(m_luts.group(2))
                if m_dsp:
                    kres["dsp_used"] = int(m_dsp.group(1))
                    kres["dsp_total"] = int(m_dsp.group(2))
                if m_ram:
                    kres["ram_used"] = int(m_ram.group(1))
                    kres["ram_total"] = int(m_ram.group(2))

            report["kernels"][name] = kres
            print(f"[FPGA] {name}: {kres}")

    os.makedirs(os.path.dirname(REPORT_JSON), exist_ok=True)
    with open(REPORT_JSON, "w") as f:
        json.dump(report, f, indent=2)
    print(f"Wrote {REPORT_JSON}")

if __name__ == "__main__":
    main()
