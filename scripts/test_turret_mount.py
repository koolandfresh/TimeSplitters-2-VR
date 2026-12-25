"""After a fresh USA lift, run with python3 scripts/test_turret_mount.py [game-dir].
Gets on a mounted gun with this build's own lifted code and the VR head view.
Needs a host C compiler. Extracts code and data only into a temporary directory.
"""
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

from test_arenas import GEN, ROOT, guest_memory

NAMES = {"0015F800", "001460D0", "00142190", "0015D870", "0015CC30", "00142BC0",
         "000E6470_gen", "000E6510", "000E6570", "000E6D70", "000E6D10"}
HEAD = """#include <stdlib.h>
#define RECOMP_GENERATED_CODE
#define RECOMP_NO_SIMD
#include "recomp_funcs.h"
#undef RECOMP_ITAIL
#define RECOMP_ITAIL(x) abort()
#undef RECOMP_BACKEDGE
#define RECOMP_BACKEDGE() ((void)0)
RECOMP_TLS struct recomp_cpu g_cpu;
extern int use_pressed;
/* The use button, then the hand's weapon, the sound and the shared object step. */
void sub_000DA2D0(void) { eax = use_pressed; esp += 4; }
void sub_000AE6B0(void) { esp += 4; }
void sub_001C68C0(void) { esp += 4; }
void sub_0014A630(void) { eax = 0; esp += 4; }
void sub_0015C110(void) { abort(); }
void sub_0015D6F0(void) { abort(); }
void run_object(uint32_t object)
{
    esp = 0x7F0000; PUSH32(esp, object); PUSH32(esp, 0); sub_0015F800();
    if (esp != 0x7F0000 - 4) abort();
}
void run_getting_on(void)
{
    esp = 0x7F0000; PUSH32(esp, 0); sub_001460D0();
    if (esp != 0x7F0000) abort();
}
"""


def main():
    game = Path(sys.argv[1] if len(sys.argv) > 1 else ROOT / "game")
    names, bodies = set(NAMES), []
    for chunk in GEN.glob("recomp_*.c"):
        source = chunk.read_text()
        for name in sorted(names):
            match = re.search(r"^void sub_" + name + r"\(void\)\s*\{.*?^\}", source, re.M | re.S)
            if match:
                bodies.append(match.group())
                names.remove(name)
    assert not names, f"Relift the USA game first. Missing {names}"
    with TemporaryDirectory() as work:
        work = Path(work)
        # Their own prefix: recomp_manual.c, in the other file, wraps some of the same names.
        code = (HEAD + "\n".join(bodies)).replace("_gen(void)", "(void)").replace("sub_", "lift_")
        first, rest = code.split("extern int use_pressed;", 1)
        used = sorted(set(re.findall(r"\blift_[0-9A-F]{8}\b", rest)))
        declared = "".join(f"void {name}(void);\n" for name in used)
        (work / "lifted.c").write_text(first + declared + "extern int use_pressed;" + rest)
        (work / "memory").write_bytes(guest_memory(game))
        subprocess.run(["cc", "-w", "-O1", "-ffunction-sections", "-fdata-sections",
                        "-I", ROOT / "src/recomp", "-I", GEN, "-I", ROOT / "xboxrecomp/include",
                        ROOT / "scripts/test_turret_mount.c", work / "lifted.c",
                        "-Wl,--gc-sections", "-lm", "-o", work / "mount"], check=True)
        subprocess.run([work / "mount", work / "memory"], check=True)


if __name__ == "__main__":
    main()
