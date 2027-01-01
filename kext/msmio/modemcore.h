/*
 * Modem bring-up logic without a kernel or hardware dependency
 * (tests/host/test_modemcore.c), shared by the shim (which starts the
 * modem, shim/src/modem.c) and the kext (which talks to it,
 * kext/msmio/modem.c): the memory-layout guard, the rmtfs read-only
 * shadow, and the QMI service-readiness mask.
 *
 * Nothing here has run on the phone yet (2027-01-01). The layout guard
 * and the shadow are safety nets for the first run, not proof the
 * modem works: docs/MODEM-PLAN.md lists the log lines that decide.
 */
#ifndef SURNIA_MODEMCORE_H
#define SURNIA_MODEMCORE_H

#include <stdint.h>

/* WT88047 physical layout around the modem (docs/MODEM-PLAN.md).
 * The WCNSS firmware region sits *inside* the modem's reserved span:
 * wcnss_stage() runs before modem_start() in the shim, so a modem
 * segment copied over 0x8b600000.. would destroy the Wi-Fi image
 * that was just staged. The guard below refuses that start instead;
 * moving WCN is a separate, checklist-only job (reloc-bit and size
 * prerequisites first) and is deliberately not done here. */
#define MSS_MEM_BASE   0x86800000u      /* modem_adsp_region */
#define MSS_MEM_SIZE   0x05500000u      /* up to 0x8bd00000 */
#define MSS_SHM_BASE   0x86700000u      /* rmtfs_sharedmem, below MSS */
#define MSS_SHM_SIZE   0x000e0000u
#define MSS_MBA_MEM    0x8f000000u      /* mba.mbn staging, above kernel */
#define MSS_META_MEM   0x8f100000u      /* modem.mdt staging */
#define MSS_STAGE_SIZE 0x00100000u      /* each staging slot */

/* Layout verdict bits (modem_layout_check). */
enum {
    MODEM_LAYOUT_OK       = 0,
    MODEM_LAYOUT_WCN      = 1u << 0,    /* a segment hits the WCN region */
    MODEM_LAYOUT_ESCAPE   = 1u << 1,    /* a segment leaves the MSS span */
    MODEM_LAYOUT_STAGE    = 1u << 2,    /* staging overlaps MSS or WCN */
    MODEM_LAYOUT_SHM      = 1u << 3,    /* rmtfs shm overlaps MSS */
};

int modem_range_overlap(uint32_t a, uint32_t asz, uint32_t b, uint32_t bsz);

/* One loadable segment [phys, phys+mem) against the layout. wcn_base/
 * wcn_size are passed in (wcnsscore.h owns them) so this file does not
 * duplicate the WCN constants. Returns MODEM_LAYOUT_* bits. */
uint32_t modem_seg_check(uint32_t phys, uint32_t mem,
                         uint32_t wcn_base, uint32_t wcn_size);

/* The fixed parts of the layout (staging slots, rmtfs shm) against
 * MSS and WCN. Constant-foldable; checked at run time anyway so a
 * future base change cannot silently break the invariant. */
uint32_t modem_fixed_check(uint32_t wcn_base, uint32_t wcn_size);

/* Shim start() failure codes -> stage names for the log, so one boot
 * log says exactly which gate stopped the modem. Unknown codes and
 * success get a name too; never returns NULL. */
const char *modem_stage_name(int rc);

/* ---- rmtfs read-only shadow ----
 * The modem's settings live on copies on the card, never the original
 * partitions. For the first runs even the copies should not change:
 * writes land in this small RAM cache (read back within the boot,
 * gone at reboot), reads check the cache first and fall through to
 * the copy. That is mainline rmtfs's -r idea, sized for a kext.
 * A write that evicts is counted, not hidden: if evictions climb,
 * the cache is too small for what the modem is doing and the log
 * must say so before anyone trusts the shadow. */
#define FS_SHADOW_SECTORS 64u           /* 64 * 512 = 32 KiB of BSS */

struct fs_shadow {
    uint8_t data[FS_SHADOW_SECTORS][512];
    uint32_t file[FS_SHADOW_SECTORS];
    uint32_t sector[FS_SHADOW_SECTORS];
    uint32_t age[FS_SHADOW_SECTORS];    /* write tick, for eviction */
    uint8_t valid[FS_SHADOW_SECTORS];
    uint32_t tick;
    uint32_t writes;                    /* sectors taken into the shadow */
    uint32_t hits;                      /* read sectors served by it */
    uint32_t evictions;                 /* valid entries pushed out */
};

void fs_shadow_init(struct fs_shadow *s);
/* Store one sector (512 bytes at src). Always succeeds. */
void fs_shadow_write(struct fs_shadow *s, uint32_t file, uint32_t sector,
                     const uint8_t *src);
/* Copy one sector to dst if shadowed; 1 if served, 0 if the caller
 * must read the copy on the card. */
int fs_shadow_read(struct fs_shadow *s, uint32_t file, uint32_t sector,
                   uint8_t *dst);

/* ---- QMI service readiness ----
 * Which of the services step 1 needs have announced themselves on
 * the IPC router. Bit per service; the kext logs the mask once the
 * list settles, so a missing service is a named gap, not a hang. */
enum {
    MODEM_SVC_DMS   = 1u << 0,          /* QMI service 2  */
    MODEM_SVC_NAS   = 1u << 1,          /* 3  */
    MODEM_SVC_UIM   = 1u << 2,          /* 11 */
    MODEM_SVC_RMTFS = 1u << 3,          /* 14 (ours, announced to it) */
    MODEM_SVC_LOC   = 1u << 4,          /* 16 (GPS; feat/gps-20270101) */
    MODEM_SVC_ALL   = 0x1fu,
};

/* Mask bit for a QMI service number, 0 for one step 1 does not use. */
uint32_t modem_svc_bit(uint32_t service);

#endif
