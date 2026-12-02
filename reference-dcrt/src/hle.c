/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "hle.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "loader.h"
#include "nid_db.h"

/* Test hook used by tests/run_synthetic.sh: SceDcTest::triple returns r0*3,
 * proving that a bound native function receives arguments and returns. */
static int dc_test_triple(int x) { return x * 3; }
static int dc_test_value = 100; /* SceDcTest variable import */

static void register_named(const HleNamed *t, unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        int found;
        uint32_t nid = nid_find(t[i].library, t[i].name, &found);
        if (!found) {
            fprintf(stderr, "[dcrt] warning: no NID for %s::%s\n", t[i].library,
                    t[i].name);
            continue;
        }
        HleBinding b = {t[i].library, nid, (HleFunc)t[i].fn};
        hle_register(&b, 1);
    }
}

const char *hle_app0_dir(void)
{
    const char *d = getenv("DCRT_APP0");
    return d && *d ? d : ".";
}

const char *hle_save_dir(void)
{
    const char *d = getenv("DCRT_SAVE");
    return d && *d ? d : "./save";
}

void hle_register_all(void)
{
    const char *t = getenv("DCRT_SELFTEST");
    if (t && strcmp(t, "1") == 0) {
        static const HleBinding test[] = {
            {"SceDcTest", 0x11111111u, (HleFunc)dc_test_triple},
            {"SceDcTest", 0x33333333u, (HleFunc)(void *)&dc_test_value},
        };
        hle_register(test, 2);
    }
    register_named(hle_kernel_table, hle_kernel_count);
    register_named(hle_libc_table, hle_libc_count);
    register_named(hle_io_table, hle_io_count);
    register_named(hle_misc_table, hle_misc_count);
    register_named(hle_ngs_table, hle_ngs_count);
    register_named(hle_ult_table, hle_ult_count);
    register_named(hle_audio_table, hle_audio_count);
    register_named(hle_pvf_table, hle_pvf_count);
    register_named(hle_gxm_table, hle_gxm_count);
    register_named(hle_net_table, hle_net_count);
    register_named(hle_adhoc_table, hle_adhoc_count);
}
