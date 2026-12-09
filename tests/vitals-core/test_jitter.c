/*
 * test_jitter.c — host tests for src/vitals-core/jitter.h: bucketing,
 * percentiles and the CSV format read by tools/jitter-plot.py.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdio.h>
#include <string.h>

#include "../../src/vitals-core/jitter.h"
#include "check.h"

int main(void)
{
    CHECK(hist_bucket(0) == 0, "0 ns");
    CHECK(hist_bucket(9999) == 0, "9.999 us");
    CHECK(hist_bucket(10000) == 1, "10 us");
    CHECK(hist_bucket(3999999) == 399, "3.999 ms");
    CHECK(hist_bucket(4000000) == 400, "4 ms");
    CHECK(hist_bucket(UINT64_MAX) == VIGIL_HIST_BUCKETS - 1, "huge");

    static uint32_t h[VIGIL_HIST_BUCKETS];
    h[2] = 900;        /* 20-30 us  */
    h[5] = 99;         /* 50-60 us  */
    h[400] = 1;        /* >= 4 ms   */
    CHECK(hist_percentile_us(h, 1000, 500) == 30, "p50=%u", hist_percentile_us(h, 1000, 500));
    CHECK(hist_percentile_us(h, 1000, 990) == 60, "p99=%u", hist_percentile_us(h, 1000, 990));
    CHECK(hist_percentile_us(h, 1000, 1000) == UINT32_MAX, "p100");

    char buf[16384];
    FILE *f = fmemopen(buf, sizeof buf, "w");
    hist_write_csv(f, h, "qnx", "rest", 4.0, 4010);
    fclose(f);
    CHECK(strstr(buf, "# system=qnx label=rest ticks=1000 seconds=4.0 max_us=4010\n") != NULL,
          "header");
    CHECK(strstr(buf, "lower_us,upper_us,count\n0,10,0\n10,20,0\n20,30,900\n") != NULL, "rows");
    CHECK(strstr(buf, "\n4000,,1\n") != NULL, "overflow row");
    return check_report("test_jitter");
}
