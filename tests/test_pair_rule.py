"""Runs the receiver's two-post rule (main/pair_rule.h) on this computer."""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CASES = {
    # name: ([(second, post, alarm?)], the answer to each ALARM)
    "one post alone, twice": ([(0, 1, 1), (9, 1, 0), (10, 1, 1)], [-1, -1]),
    "two posts 8 s apart": ([(0, 1, 1), (8, 2, 1)], [-1, 1]),
    "the first is still alarming": ([(0, 1, 1), (60, 2, 1)], [-1, 1]),
    # CLEAR comes 4 s after the sound stops: 1 stopped hearing it at 6 s
    "just inside 10 s": ([(0, 1, 1), (10, 1, 0), (16, 2, 1)], [-1, 1]),
    "just outside 10 s": ([(0, 1, 1), (10, 1, 0), (17, 2, 1)], [-1, -1]),
    "a lost CLEAR stops counting": ([(0, 1, 1), (301, 2, 1)], [-1, -1]),
    "names the latest of three": ([(0, 3, 1), (2, 9, 1), (4, 0, 1)], [-1, 3, 9]),
    "CLEAR from a post never heard": ([(0, 1, 0), (1, 2, 1)], [-1]),
    "post 255": ([(0, 255, 1), (1, 0, 1)], [-1, 255]),
}


@unittest.skipUnless(shutil.which("cc"), "needs a C compiler")
class PairRuleTest(unittest.TestCase):
    def test_cases(self):
        body = ""
        for events, _ in CASES.values():
            body += "memset(p, 0, sizeof p);\n"
            for second, post, alarm in events:
                call = f"pair_event(p, {post}, {alarm}, {1000 + second * 1000}LL, 10000)"
                body += f'printf("%d ", {call});\n' if alarm else f"(void){call};\n"
            body += 'puts("");\n'
        source = (
            '#include <stdio.h>\n#include <string.h>\n#include "pair_rule.h"\n'
            "static pair_post_t p[256];\nint main(void) {\n" + body + "return 0; }\n"
        )
        with tempfile.TemporaryDirectory() as directory:
            program = Path(directory) / "pair"
            (Path(directory) / "pair.c").write_text(source)
            subprocess.run(
                ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror"]
                + ["-fsanitize=address,undefined", "-I", str(ROOT / "main")]
                + ["-o", str(program), str(program) + ".c"],
                check=True,
            )
            result = subprocess.run(
                [str(program)], check=True, capture_output=True, text=True
            )
        got = [[int(v) for v in line.split()] for line in result.stdout.splitlines()]
        for (name, (_, want)), answer in zip(CASES.items(), got, strict=True):
            with self.subTest(name):
                self.assertEqual(answer, want)


if __name__ == "__main__":
    unittest.main()
