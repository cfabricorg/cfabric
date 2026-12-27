"""Exercise Ada parsing, protected state and task lifetime through the CLI."""
from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[3]
CF = ROOT / "cfabric"
MAILBOX = ROOT / "examples/ada/mailbox.adb"
EXPECTED = "Received 1000\nSum 500500\n"

COUNTER = """
procedure Main is
   protected Counter is
      procedure Increment;
      entry Wait_For_All;
      function Value return Integer;
   private
      N : Integer := 0;
   end Counter;
   protected body Counter is
      procedure Increment is begin N := N + 1; return; end;
      entry Wait_For_All when N = 30000 is begin null; end Wait_For_All;
      function Value return Integer is begin return N; end;
   end Counter;
   task A;
   task B;
   task body A is begin
      for I in 1 .. 10000 loop Counter.Increment; end loop;
   end A;
   task body B is begin
      for I in 1 .. 10000 loop Counter.Increment; end loop;
   end B;
begin
   for I in 1 .. 10000 loop Counter.Increment; end loop;
   Counter.Wait_For_All;
   Put_Line (Counter.Value);
end Main;
"""


def run(*args):
    return subprocess.run(args, cwd=ROOT, capture_output=True, text=True, timeout=10)


class Ada(unittest.TestCase):
    def check_output(self, expected, *args):
        result = run(*args)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, expected)

    def test_mailbox(self):
        self.check_output(EXPECTED, CF, MAILBOX)
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / "mailbox"
            self.check_output("", CF, "--exe", "-o", binary, MAILBOX)
            for _ in range(3):
                self.check_output(EXPECTED, binary)

    def test_concurrent_updates(self):
        self.check_output("30000\n", CF, "--lang=ada", "-e", COUNTER)

    def test_scalars(self):
        self.check_output('hello "--" 100%\n42\n2\n-1\n', CF, "--lang=ada", "-e", '''
            WITH Ada.Text_IO; use Ada.Text_IO;
            procedure Demo is
               function Twice (A : in Integer) return Integer is
               begin return A * 2; end Twice;
               X : constant Integer := 16#0_F#;
               Y : Integer := 0;
            begin
               Ada.Text_IO.Put_Line ("hello ""--"" 100%"); -- preserve strings
               for I in reverse 1 .. 3 loop y := Y + i; end loop;
               if False then null;
               elsif y = 6 and then x /= 0 then
                  Put_Line (Integer'Image (
                     twice (X + Y)));
               else Put_Line (0); end if;
               Put_Line ((-7) mod 3); Put_Line ((-7) rem 3);
            end DEMO;
        ''')

    def test_private_initializers(self):
        self.check_output("12\n", CF, "--lang=ada", "-e", """
            procedure Main is
               protected Pair is
                  function Sum return Integer;
               private
                  A, B : Integer := 3;
                  C : Integer := A + B;
               end Pair;
               protected body Pair is
                  function Sum return Integer is begin return A + B + C; end;
               end Pair;
            begin Put_Line (Pair.Sum); end;
        """)

    def test_existing_example(self):
        self.check_output("385\n6\n", CF, "tests/programs/micro_ada_example.adb")

    def test_diagnostics(self):
        for old, new, message in [
            ("Put_Line (Counter.Value)", "Counter.N := 12", "private protected component"),
            ("return N;", "N := 9; return N;", "invalid write"),
            ("end Counter;", "end Wrong;", "expected end Counter"),
            ("task body A", "task body Missing", "undeclared task"),
            ("Counter.Increment;", "Counter.Increment (1);", "too many arguments"),
        ]:
            with self.subTest(message=message):
                result = run(CF, "--lang=ada", "-e", COUNTER.replace(old, new))
                self.assertGreater(result.returncode, 0)
                self.assertIn("Ada: " + message, result.stderr)

    def test_entry_barrier(self):
        src = MAILBOX.read_text().replace("when Full is", "when Value > 0 is")
        result = run(CF, "--lang=ada", "-e", src)
        self.assertGreater(result.returncode, 0)
        self.assertIn("entry barrier must use protected state", result.stderr)


if __name__ == "__main__":
    unittest.main()
