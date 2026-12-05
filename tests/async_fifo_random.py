"""Compare the FIFO bench's seeded draws with exact integer arithmetic."""
from pathlib import Path
import tempfile

from async_fifo_bench import RANDOM
from sim_engine import Simulation


def expected(state):
    # Scale the 23-bit fraction by (1 + 2^-23), then map to signed 32-bit values.
    scale = 1 << 23
    numerator = ((scale + (state >> 9)) * (scale + 1) - scale**2) << 32
    numerator -= (1 << 31) * scale**2
    if numerator < 0:
        value = -((-numerator + scale**2) // scale**2)
    else:
        value = numerator // scale**2
    return value & 0xffffffff


def main():
    work = Path(tempfile.mkdtemp(dir=Path.cwd()))
    (work / "random.v").write_text("module draws;\n" + RANDOM + "endmodule\n")
    (work / "tb.sv").write_text("""module tb;
  draws dut();
  integer stream, draw, count;
  reg [31:0] state;
  initial begin
    if (!$value$plusargs("seed=%d", stream)) $fatal;
    state = stream * 11 + 1;
    for (draw = 0; draw < 64; draw = draw + 1) begin
      state = dut.nl_random_next(state);
      $display("DRAW %08x %08x", state, dut.nl_random_value(state));
    end
    $display("CHECK_PASS");
    $finish;
  end
endmodule
""")
    engine = Simulation(work, "random.v")
    for seed in (0, 1, 617416494, 617416493, 617416495, 0xffffffff):
        result = engine.run([f"+seed={seed}"])
        assert result.returncode == 0, result.stdout
        rows = [line.split()[1:] for line in result.stdout.splitlines() if line.startswith("DRAW ")]
        assert len(rows) == 64, rows
        state = (seed * 11 + 1) & 0xffffffff
        for draw, (raw, value) in enumerate(rows):
            state = ((state or 259341593) * 69069 + 1) & 0xffffffff
            assert (int(raw, 16), int(value, 16)) == (state, expected(state)), (seed, draw, raw, value)
    print("384 seeded draws matched")


if __name__ == "__main__":
    main()
