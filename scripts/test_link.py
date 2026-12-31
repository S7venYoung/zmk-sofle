#!/usr/bin/env python3
"""Host-side unit tests for sofle_link.h and phone_filter.h."""
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

TEST_C = r"""
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "sofle_link.h"

int main(void) {
    /* 1. CRC32 check ("123456789" -> 0xCBF43926) */
    const uint8_t s[] = "123456789";
    assert(sf_crc32(s, 9) == 0xCBF43926u);

    /* 2. Clock sanity */
    assert(sf_clock_ok(20000, 0));
    assert(sf_clock_ok(20000, 86399));
    assert(!sf_clock_ok(18999, 10));
    assert(!sf_clock_ok(20000, 86400));

    /* 3. VLINK chunk reassembly */
    struct sf_vlink_rx rx = {0};
    uint8_t p1[12] = {0xC0, 'V', 'T', 1, SF_VT_INFO, 0, 0, 0, 0, 0, 0, 0};
    int n = sf_vlink_feed(&rx, p1, sizeof(p1));
    assert(n == 11);
    assert(rx.buf[3] == SF_VT_INFO);

    /* Multi-packet reassembly */
    uint8_t m1[11] = {0x80, 'V', 'T', 1, SF_VT_DATA, 1, 2, 3, 4, 0, 0};
    uint8_t m2[6]  = {0x41, 0, 0xAA, 0xBB, 0xCC, 0xDD};
    assert(sf_vlink_feed(&rx, m1, sizeof(m1)) == 0);
    n = sf_vlink_feed(&rx, m2, sizeof(m2));
    assert(n == 15);
    assert(rx.buf[11] == 0xAA && rx.buf[14] == 0xDD);

    /* 4. Wire layout invariants */
    assert(SF_STATS_ROW_BYTES == 268u);
    assert(SF_FRAME_BYTES == 816u);
    assert(sizeof(struct sf_status_msg) == 20u);

    printf("sofle link host tests passed\n");
    return 0;
}
"""

def main() -> None:
    with tempfile.TemporaryDirectory() as td:
        src = Path(td) / "test.c"
        exe = Path(td) / "test"
        src.write_text(TEST_C)
        subprocess.run(
            ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
             f"-I{ROOT / 'include'}", f"-I{ROOT}", str(src), "-o", str(exe)],
            check=True,
        )
        subprocess.run([str(exe)], check=True)

if __name__ == "__main__":
    main()
