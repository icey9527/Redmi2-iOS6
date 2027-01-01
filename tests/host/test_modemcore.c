/* Modem layout guard, rmtfs shadow, service mask (kext/msmio/modemcore.c). */
#include <stdio.h>
#include <string.h>
#include "modemcore.h"

static int checks, failures;
#define CHECK(c) do { checks++; if (!(c)) { failures++; printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); } } while (0)

#define WCN_BASE 0x8b600000u            /* wcnsscore.h, WT88047 */
#define WCN_SIZE 0x00700000u

int main(void)
{
    /* Overlap: touching is fine, one byte in is not, wrap is overlap. */
    CHECK(!modem_range_overlap(0x1000, 0x1000, 0x2000, 0x1000));
    CHECK(modem_range_overlap(0x1000, 0x1001, 0x2000, 0x1000));
    CHECK(!modem_range_overlap(0x1000, 0, 0x1000, 0x1000));
    CHECK(modem_range_overlap(0xfffff000u, 0x2000, 0xfffff800u, 0x100));

    /* Segments: a normal modem segment, one reaching WCN, one escaping. */
    CHECK(modem_seg_check(MSS_MEM_BASE, 0x100000, WCN_BASE, WCN_SIZE) == MODEM_LAYOUT_OK);
    CHECK(modem_seg_check(WCN_BASE - 0x1000, 0x1000, WCN_BASE, WCN_SIZE) == MODEM_LAYOUT_OK);
    CHECK(modem_seg_check(WCN_BASE - 0x1000, 0x1001, WCN_BASE, WCN_SIZE) & MODEM_LAYOUT_WCN);
    CHECK(modem_seg_check(WCN_BASE, 0x1000, WCN_BASE, WCN_SIZE) & MODEM_LAYOUT_WCN);
    /* WCN_NV/WCN_NET live above the firmware span but inside WCN_SIZE. */
    CHECK(modem_seg_check(0x8bc20000u, 0x8000, WCN_BASE, WCN_SIZE) & MODEM_LAYOUT_WCN);
    CHECK(modem_seg_check(MSS_MEM_BASE - 0x1000, 0x1000, WCN_BASE, WCN_SIZE) & MODEM_LAYOUT_ESCAPE);
    CHECK(modem_seg_check(MSS_MEM_BASE + MSS_MEM_SIZE - 0x1000, 0x1001, WCN_BASE, WCN_SIZE)
          & MODEM_LAYOUT_ESCAPE);
    CHECK(modem_seg_check(MSS_MEM_BASE, 0, WCN_BASE, WCN_SIZE) == MODEM_LAYOUT_OK);

    /* The fixed layout as shipped is clean; a moved WCN base is caught. */
    CHECK(modem_fixed_check(WCN_BASE, WCN_SIZE) == MODEM_LAYOUT_OK);
    CHECK(modem_fixed_check(MSS_MBA_MEM, WCN_SIZE) & MODEM_LAYOUT_STAGE);
    CHECK(modem_fixed_check(MSS_SHM_BASE, MSS_SHM_SIZE) == MODEM_LAYOUT_OK);

    /* Stage names cover every shim code. */
    for (int rc = 0; rc >= -10; rc--)
        CHECK(modem_stage_name(rc) && modem_stage_name(rc)[0]);
    CHECK(!strcmp(modem_stage_name(-4), "tz-reset"));
    CHECK(!strcmp(modem_stage_name(-10), "layout-guard"));
    CHECK(!strcmp(modem_stage_name(7), "unknown"));

    /* Shadow: write then read back, other file/sector miss, overwrite. */
    static struct fs_shadow s;
    uint8_t in[512], out[512];
    fs_shadow_init(&s);
    for (unsigned i = 0; i < 512; i++) in[i] = (uint8_t)i;
    CHECK(!fs_shadow_read(&s, 0, 5, out));
    fs_shadow_write(&s, 0, 5, in);
    memset(out, 0, sizeof out);
    CHECK(fs_shadow_read(&s, 0, 5, out) && !memcmp(in, out, 512));
    CHECK(!fs_shadow_read(&s, 1, 5, out));      /* same sector, other file */
    CHECK(!fs_shadow_read(&s, 0, 6, out));
    in[0] = 0xa5;
    fs_shadow_write(&s, 0, 5, in);              /* overwrite in place */
    CHECK(fs_shadow_read(&s, 0, 5, out) && out[0] == 0xa5);
    CHECK(s.writes == 2 && s.hits == 2 && s.evictions == 0);

    /* Eviction: fill it, touch sector 0 so sector 1 is oldest, add one. */
    fs_shadow_init(&s);
    for (uint32_t i = 0; i < FS_SHADOW_SECTORS; i++) {
        memset(in, (int)i, sizeof in);
        fs_shadow_write(&s, 0, i, in);
    }
    CHECK(s.evictions == 0);
    CHECK(fs_shadow_read(&s, 0, 0, out));
    memset(in, 0xee, sizeof in);
    fs_shadow_write(&s, 0, 1000, in);
    CHECK(s.evictions == 1);
    CHECK(fs_shadow_read(&s, 0, 0, out));       /* kept alive by the read */
    CHECK(!fs_shadow_read(&s, 0, 1, out));      /* the evicted one */
    CHECK(fs_shadow_read(&s, 0, 1000, out) && out[0] == 0xee);

    /* Service mask. */
    CHECK(modem_svc_bit(2) == MODEM_SVC_DMS);
    CHECK(modem_svc_bit(3) == MODEM_SVC_NAS);
    CHECK(modem_svc_bit(11) == MODEM_SVC_UIM);
    CHECK(modem_svc_bit(14) == MODEM_SVC_RMTFS);
    CHECK(modem_svc_bit(16) == MODEM_SVC_LOC);
    CHECK(modem_svc_bit(1) == 0 && modem_svc_bit(99) == 0);
    CHECK((MODEM_SVC_DMS | MODEM_SVC_NAS | MODEM_SVC_UIM |
           MODEM_SVC_RMTFS | MODEM_SVC_LOC) == MODEM_SVC_ALL);

    printf("test_modemcore: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
