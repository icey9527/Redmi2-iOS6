/* Modem bring-up logic: see modemcore.h. */
#include "modemcore.h"

int modem_range_overlap(uint32_t a, uint32_t asz, uint32_t b, uint32_t bsz)
{
    /* 64-bit ends: a wrapped phys+mem must read as overlap, not escape. */
    uint64_t ae = (uint64_t)a + asz, be = (uint64_t)b + bsz;
    return asz && bsz && (uint64_t)a < be && (uint64_t)b < ae;
}

uint32_t modem_seg_check(uint32_t phys, uint32_t mem,
                         uint32_t wcn_base, uint32_t wcn_size)
{
    uint32_t bits = MODEM_LAYOUT_OK;
    if (modem_range_overlap(phys, mem, wcn_base, wcn_size))
        bits |= MODEM_LAYOUT_WCN;
    if (phys < MSS_MEM_BASE ||
        (uint64_t)phys + mem > (uint64_t)MSS_MEM_BASE + MSS_MEM_SIZE)
        bits |= MODEM_LAYOUT_ESCAPE;
    return bits;
}

uint32_t modem_fixed_check(uint32_t wcn_base, uint32_t wcn_size)
{
    uint32_t bits = MODEM_LAYOUT_OK;
    const uint32_t stage[2] = { MSS_MBA_MEM, MSS_META_MEM };
    for (unsigned i = 0; i < 2; i++)
        if (modem_range_overlap(stage[i], MSS_STAGE_SIZE, MSS_MEM_BASE, MSS_MEM_SIZE) ||
            modem_range_overlap(stage[i], MSS_STAGE_SIZE, wcn_base, wcn_size))
            bits |= MODEM_LAYOUT_STAGE;
    if (modem_range_overlap(MSS_SHM_BASE, MSS_SHM_SIZE, MSS_MEM_BASE, MSS_MEM_SIZE))
        bits |= MODEM_LAYOUT_SHM;
    return bits;
}

const char *modem_stage_name(int rc)
{
    switch (rc) {
    case 0:   return "running";
    case -1:  return "no-firmware";
    case -2:  return "bad-mdt";
    case -3:  return "missing-segment";
    case -4:  return "tz-reset";
    case -5:  return "gcc-clock";
    case -6:  return "pbl-status";
    case -7:  return "mba-status";
    case -8:  return "header-check";
    case -9:  return "firmware-check";
    case -10: return "layout-guard";
    default:  return "unknown";
    }
}

/* ---- rmtfs read-only shadow ---- */

void fs_shadow_init(struct fs_shadow *s)
{
    for (unsigned i = 0; i < FS_SHADOW_SECTORS; i++)
        s->valid[i] = 0;
    s->tick = s->writes = s->hits = s->evictions = 0;
}

static int shadow_find(struct fs_shadow *s, uint32_t file, uint32_t sector)
{
    for (unsigned i = 0; i < FS_SHADOW_SECTORS; i++)
        if (s->valid[i] && s->file[i] == file && s->sector[i] == sector)
            return (int)i;
    return -1;
}

void fs_shadow_write(struct fs_shadow *s, uint32_t file, uint32_t sector,
                     const uint8_t *src)
{
    int at = shadow_find(s, file, sector);
    if (at < 0) {
        at = 0;
        for (unsigned i = 0; i < FS_SHADOW_SECTORS; i++) {
            if (!s->valid[i]) { at = (int)i; break; }
            if (s->age[i] < s->age[at])
                at = (int)i;            /* oldest valid entry so far */
        }
        if (s->valid[at])
            s->evictions++;
    }
    for (unsigned i = 0; i < 512u; i++)
        s->data[at][i] = src[i];
    s->file[at] = file;
    s->sector[at] = sector;
    s->age[at] = ++s->tick;
    s->valid[at] = 1;
    s->writes++;
}

int fs_shadow_read(struct fs_shadow *s, uint32_t file, uint32_t sector,
                   uint8_t *dst)
{
    int at = shadow_find(s, file, sector);
    if (at < 0)
        return 0;
    for (unsigned i = 0; i < 512u; i++)
        dst[i] = s->data[at][i];
    s->age[at] = ++s->tick;             /* a read keeps it alive */
    s->hits++;
    return 1;
}

/* ---- QMI service readiness ---- */

uint32_t modem_svc_bit(uint32_t service)
{
    switch (service) {
    case 2:  return MODEM_SVC_DMS;
    case 3:  return MODEM_SVC_NAS;
    case 11: return MODEM_SVC_UIM;
    case 14: return MODEM_SVC_RMTFS;
    case 16: return MODEM_SVC_LOC;
    default: return 0;
    }
}
