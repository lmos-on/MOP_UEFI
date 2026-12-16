#include <stdint.h>
#include <stddef.h>
#include "kprintf.h"
#include "pmm.h"
#include "pit.h"

/* ----------------------------------------------------------------------------
 *  MOP OS - Intel Wireless-AC 8260 (8086:24F3) uCode loader
 *
 *  iwl8260_load_ucode_full() - one pure-C function that drives the whole
 *  firmware bring-up of the 8000-series integrated Wi-Fi MAC through its
 *  BAR0 register file, in six phases:
 *
 *    PHASE 1  card bring-up, steps 0..7
 *    PHASE 2  CPU1 sections ("chunks"), six-register FH kick per piece
 *    PHASE 3  CPU2 sections ("chunks"), same kick, load-status << 16
 *    PHASE 4  RX FH channel bring-up (disable -> rings -> base regs -> enable)
 *    PHASE 5  wait for UCODE_ALIVE_NTFY and verify it in the RFD ring
 *    PHASE 6  stop RX, release MAC access, return
 *
 *  Every poll is bounded by 1000 ms and every failure prints the register
 *  that was read, the value that was expected and the value that was found.
 *
 *  ADDRESSING DISCIPLINE (same as e1000.c)
 *    phys  PMM-owned DMA address written into FH/RX descriptor registers.
 *    vaddr CPU view of the same byte: the PMM hands out identity-mapped
 *          blocks, so vaddr == phys for every buffer used here.
 *    bar0  the caller-mapped BAR0 register file (VA == PA, 1:1).
 *
 *  REGISTER VALUES are taken from the Linux iwlwifi sources
 *  (iwl-csr.h, iwl-fh.h, iwl-prph.h, iwl-trans.h, pcie/{trans,rx}.c,
 *  fw/{file,img}.h, fw/api/cmdhdr.h) - see the Arabic notes for the five
 *  document errors this routine corrects.
 * ------------------------------------------------------------------------- */

/* ===========================================================================
 *  CSR (configuration space registers, BAR0 offsets)
 * ======================================================================== */
#define CSR_HW_IF_CONFIG_REG        0x000u
#define CSR_INT                     0x008u   /* W1C: write 1s to clear        */
#define CSR_INT_MASK                0x00Cu
#define CSR_FH_INT_STATUS           0x010u   /* ack: write the bits read      */
#define CSR_RESET                   0x020u
#define CSR_GP_CNTRL                0x024u
#define CSR_HW_REV                  0x028u
#define CSR_MBOX_SET_REG            0x088u
#define CSR_MAC_SHADOW_REG_CTRL     0x0A8u

#define CSR_HW_IF_CONFIG_REG_PCI_OWN_SET    0x00400000u
#define CSR_GP_CNTRL_MAC_ACCESS_REQ         0x00000008u
#define CSR_GP_CNTRL_MAC_CLOCK_READY        0x00000001u
#define CSR_GP_CNTRL_GOING_TO_SLEEP         0x00000010u
#define CSR_GP_CNTRL_INIT_DONE              0x00000004u
#define CSR_INT_BIT_ALIVE                   0x00000001u
#define CSR_INT_BIT_FH_TX                   0x08000000u
#define CSR_INI_SET_MASK                    0xBA00008Fu
#define CSR_RESET_REG_FLAG_SW_RESET         0x00000080u
#define CSR_MBOX_SET_REG_OS_ALIVE           0x00000020u
/* 8000-series has shadow_reg_enable = true; Linux does set_bit(...,0x800FFFFF) */
#define CSR_MAC_SHADOW_REG_CTRL_VAL         0x800FFFFFu

/* interrupt flags in FH (flow handler / PCI busmaster DMA) */
#define CSR_FH_INT_BIT_TX_CHNL0             0x00000001u
#define CSR_FH_INT_BIT_TX_CHNL1             0x00000002u
#define CSR_FH_INT_TX_MASK                  (CSR_FH_INT_BIT_TX_CHNL0 | \
                                             CSR_FH_INT_BIT_TX_CHNL1) /* 0x3 */
#define CSR_FH_INT_BIT_ERR                  0x80000000u

/* ===========================================================================
 *  HBUS - the indirect window onto the periphery (PRPH) register space
 * ======================================================================== */
#define HBUS_PRPH_WADDR             0x444u   /* HBUS_BASE(0x400) + 0x044     */
#define HBUS_PRPH_RADDR             0x448u
#define HBUS_PRPH_WDAT              0x44Cu
#define HBUS_PRPH_RDAT              0x450u
#define PRPH_ADDR(a)                (((uint32_t)(a) & 0x000FFFFFu) | (3u << 24))

#define WFPM_GP2                    0xA030B4u
#define WFPM_GP2_VAL                0x01010101u
#define RELEASE_CPU_RESET           0x300Cu
#define RELEASE_CPU_RESET_BIT       0x01000000u   /* BIT(24)                  */
#define UREG_UCODE_LOAD_STATUS      0xA05C40u
#define LMPM_CHICK                  0xA01FF8u
#define LMPM_CHICK_EXTENDED_ADDR_SPACE 0x00000001u /* BIT(0)                  */

/* ===========================================================================
 *  FH (flow handler) - DMA engine registers, BAR0 offsets
 * ======================================================================== */
#define FH_MEM_LOWER_BOUND          0x1000u
#define FH_TFDIB_LOWER_BOUND        (FH_MEM_LOWER_BOUND + 0x900u)  /* 0x1900 */
#define FH_SRVC_LOWER_BOUND         (FH_MEM_LOWER_BOUND + 0x9C8u)  /* 0x19C8 */
#define FH_TCSR_LOWER_BOUND         (FH_MEM_LOWER_BOUND + 0xD00u)  /* 0x1D00 */
#define FH_RSCSR_LOWER_BOUND        (FH_MEM_LOWER_BOUND + 0xBC0u)  /* 0x1BC0 */
#define FH_RCSR_LOWER_BOUND         (FH_MEM_LOWER_BOUND + 0xC00u)  /* 0x1C00 */
#define FH_RSSR_LOWER_BOUND         (FH_MEM_LOWER_BOUND + 0xC40u)  /* 0x1C40 */
#define FH_TSSR_LOWER_BOUND         (FH_MEM_LOWER_BOUND + 0xEA0u)  /* 0x1EA0 */

/* service channel 9 is the uCode download channel */
#define FH_SRVC_CHNL                9u
#define FH_TFDIB_CTRL0_REG          (FH_TFDIB_LOWER_BOUND + 8u * FH_SRVC_CHNL)
#define FH_TFDIB_CTRL1_REG          (FH_TFDIB_CTRL0_REG + 4u)
#define FH_SRVC_CHNL_SRAM_ADDR_REG  (FH_SRVC_LOWER_BOUND)  /* (chnl-9)*4 = 0 */
#define FH_TCSR_CHNL_TX_CONFIG_REG  (FH_TCSR_LOWER_BOUND + 0x20u * FH_SRVC_CHNL)
#define FH_TCSR_CHNL_TX_BUF_STS_REG (FH_TCSR_CHNL_TX_CONFIG_REG + 8u)
#define FH_TX_CHICKEN_BITS_REG      (FH_MEM_LOWER_BOUND + 0xE98u)  /* 0x1E98 */
#define FH_TSSR_TX_STATUS_REG       (FH_TSSR_LOWER_BOUND + 0x010u) /* 0x1EB0 */
#define FH_KW_MEM_ADDR_REG          (FH_MEM_LOWER_BOUND + 0x97Cu)  /* 0x197C */
#define FH_UCODE_LOAD_STATUS        0x1AF0u

/* Rx channel 0 */
#define FH_RSCSR_CHNL0_STTS_WPTR_REG   (FH_RSCSR_LOWER_BOUND + 0x0u) /* 1BC0 */
#define FH_RSCSR_CHNL0_RBDCB_BASE_REG  (FH_RSCSR_LOWER_BOUND + 0x4u) /* 1BC4 */
#define FH_RSCSR_CHNL0_RBDCB_WPTR_REG  (FH_RSCSR_LOWER_BOUND + 0x8u) /* 1BC8 */
#define FH_RSCSR_CHNL0_RDPTR           (FH_RSCSR_LOWER_BOUND + 0xCu) /* 1BCC */
#define FH_RCSR_CHNL0_CONFIG_REG       (FH_RCSR_LOWER_BOUND + 0x0u)  /* 1C00 */
#define FH_RCSR_CHNL0_RBDCB_WPTR       (FH_RCSR_LOWER_BOUND + 0x8u)  /* 1C08 */
#define FH_RCSR_CHNL0_FLUSH_RB_REQ     (FH_RCSR_LOWER_BOUND + 0x10u) /* 1C10 */
#define FH_RSSR_RX_STATUS_REG          (FH_RSSR_LOWER_BOUND + 0x4u)  /* 1C44 */

/* --- values ------------------------------------------------------------- */
#define FH_TCSR_TX_CONFIG_REG_VAL_DMA_CHNL_PAUSE      0x00000000u
#define FH_TCSR_TX_CONFIG_REG_VAL_DMA_CHNL_ENABLE     0x80000000u
#define FH_TCSR_TX_CONFIG_REG_VAL_DMA_CREDIT_DISABLE  0x00000000u
#define FH_TCSR_TX_CONFIG_REG_VAL_CIRQ_HOST_ENDTFD    0x00100000u
#define FH_TCSR_CHNL_TX_BUF_STS_REG_VAL_TFDB_VALID    0x00000003u
#define FH_TCSR_CHNL_TX_BUF_STS_REG_POS_TB_NUM        20
#define FH_TCSR_CHNL_TX_BUF_STS_REG_POS_TB_IDX        12
#define FH_TXCHICKEN_BITS_SCD_AUTO_RETRY_EN           0x00000002u

#define FH_MEM_TFDIB_DRAM_ADDR_LSB_MSK    0xFFFFFFFFu
#define FH_MEM_TFDIB_REG1_ADDR_BITSHIFT   28
#define FH_MEM_TB_MAX_LENGTH              0x00020000u   /* 128 KiB per kick   */

/* TSSR idle bit for a channel: ((1 << chn) << 16).  For channel 9 this is
 * 0x02000000 - the document's 0x00020000 is channel 1 and is WRONG.        */
#define FH_TSSR_TX_STATUS_REG_MSK_CHNL_IDLE(chn) (((uint32_t)(1u << (chn))) << 16)

/* Rx config register fields */
#define FH_RCSR_RX_CONFIG_CHNL_EN_ENABLE_VAL        0x80000000u
#define FH_RCSR_CHNL0_RX_IGNORE_RXF_EMPTY           0x00000004u
#define FH_RCSR_CHNL0_RX_CONFIG_IRQ_DEST_INT_HOST_VAL 0x00001000u
#define FH_RCSR_RX_CONFIG_REG_VAL_RB_SIZE_4K        0x00000000u
#define FH_RCSR_RX_CONFIG_REG_IRQ_RBTH_POS          4
#define FH_RCSR_RX_CONFIG_RBDCB_SIZE_POS            20
#define RX_RB_TIMEOUT                               0x11u
#define RX_QUEUE_SIZE_LOG                           8
#define RX_QUEUE_SIZE                               (1u << RX_QUEUE_SIZE_LOG) /*256*/
#define FH_RSSR_CHNL0_RX_STATUS_CHNL_IDLE           0x01000000u

/* One RBD slot is 8 bytes. */
#define RX_RBD_BYTES                8u
/* Give the device 248 of the 256 RBDs: a multiple of the hardware's
 * 8-entry granularity that also keeps 8 slots free so the full/empty
 * ambiguity of a circular ring can never bite us.                          */
#define RX_RBD_ACTIVE               248u
#define RX_BUF_BYTES                4096u

/* ===========================================================================
 *  uCode file (TLV style) layout - fw/file.h + fw/img.h
 * ======================================================================== */
#define IWL_TLV_UCODE_MAGIC         0x0A4C5749u
#define IWL_TLV_UCODE_HEADER_SIZE   88u        /* zero,magic,hr[64],ver,bld,ign */

#define IWL_UCODE_TLV_SEC_RT        19u
#define IWL_UCODE_TLV_SEC_INIT      20u
#define IWL_UCODE_TLV_SECURE_SEC_RT 24u
#define IWL_UCODE_TLV_SECURE_SEC_INIT 25u
#define IWL_UCODE_TLV_NUM_OF_CPU    27u

#define IWL_CPU1_CPU2_SEPARATOR_SECTION  0xFFFFCCCCu
#define IWL_PAGING_SEPARATOR_SECTION     0xAAAABBBBu

/* Sections whose destination lies in this window need LMPM_CHICK bit0 set. */
#define IWL_FW_MEM_EXTENDED_START   0x00040000u
#define IWL_FW_MEM_EXTENDED_END     0x00057FFFu

/* ALIVE notification: cmd = UCODE_ALIVE_NTFY (0x01), group = LEGACY_GROUP (0) */
#define IWL_UCODE_ALIVE_NTFY        0x01u
#define IWL_LEGACY_GROUP            0x00u

/* RX frame header (iwl-trans.h) */
#define FH_RSCSR_FRAME_SIZE_MSK     0x00003FFFu
#define FH_RSCSR_FRAME_INVALID      0x55550000u
#define FH_RSCSR_FRAME_ALIGN        0x40u

/* Bounded poll: 1000 ms, one 1 ms step at a time. */
#define IWL_POLL_MS                 1000u
/* Maximum number of RT sections we collect from the file. */
#define IWL_MAX_SECTIONS            32u
/* 128 KiB bounce buffer = this many 4 KiB PMM blocks. */
#define IWL_BOUNCE_PAGES            (FH_MEM_TB_MAX_LENGTH / (uint32_t)PAGE_SIZE)

/* TLV file header, exactly 88 bytes (fw/file.h: struct iwl_tlv_ucode_header).
 * Packed because the caller's buffer is not guaranteed to be 8-byte aligned. */
struct iwl_tlv_ucode_header {
    uint32_t zero;
    uint32_t magic;
    char     human_readable[64];
    uint32_t version;
    uint32_t build;
    uint64_t ignore;
} __attribute__((packed));
_Static_assert(sizeof(struct iwl_tlv_ucode_header) == IWL_TLV_UCODE_HEADER_SIZE,
               "iwl_tlv_ucode_header must be 88 bytes");

/* TLV record: type, length (not counting these 8 bytes), then payload. */
struct iwl_ucode_tlv {
    uint32_t type;
    uint32_t length;
    uint8_t  data[];
};

/* Section payload prefix: the device offset the section must be written to. */
struct iwl_fw_sec_parsing {
    uint32_t offset;
    uint8_t  data[];
};

/* ---------------------------------------------------------------------------
 *  Register access primitives.  These are preprocessor macros, not helper
 *  functions: the whole loader must stay in ONE C function.
 * ------------------------------------------------------------------------- */
#define R32(a)          (bar0[((uint32_t)(a)) >> 2])
#define W32(a, v)       (bar0[((uint32_t)(a)) >> 2] = (uint32_t)(v))

#define PRPH_WRITE(a, v) do {                                                  \
        W32(HBUS_PRPH_WADDR, PRPH_ADDR(a));                                    \
        W32(HBUS_PRPH_WDAT,  (v));                                             \
    } while (0)

#define PRPH_READ(a)    (W32(HBUS_PRPH_RADDR, PRPH_ADDR(a)), R32(HBUS_PRPH_RDAT))

/* ---------------------------------------------------------------------------
 *  Failure report: always prints register, expected and actual.
 * ------------------------------------------------------------------------- */
#define IWL_FAIL(rg, exp, act, why) do {                                       \
        kprintf("IWL8260: FAILED: %s\r\n", (why));                             \
        kprintf("IWL8260:   register 0x%03x  expected 0x%08x  actual 0x%08x\r\n", \
                (unsigned)(rg), (unsigned)(exp), (unsigned)(act));             \
        ret = -1;                                                              \
        goto out;                                                              \
    } while (0)

/* ==========================================================================
 *
 *  iwl8260_load_ucode_full
 *
 *  bar0       mapped BAR0 of the 8260 (volatile 32-bit register file).
 *  ucode      raw contents of iwlwifi-8260.ucode (TLV container).
 *  ucode_len  its length in bytes.
 *
 *  Returns 0 on success, negative on the first failing step.
 *
 * ======================================================================== */
int iwl8260_load_ucode_full(volatile uint32_t *bar0,
                            const uint8_t *ucode,
                            uint32_t ucode_len)
{
    /* ---- image section table ------------------------------------------- */
    uint32_t sec_off[IWL_MAX_SECTIONS];
    uint32_t sec_len[IWL_MAX_SECTIONS];
    const uint8_t *sec_dat[IWL_MAX_SECTIONS];
    uint32_t nsec = 0;
    uint32_t off, t, i, k;

    /* ---- bounce buffer used to feed the FH DMA engine ------------------ */
    uint8_t  *bpages[IWL_BOUNCE_PAGES];
    uint8_t  *bounce      = NULL;
    uint64_t  bounce_phys = 0;
    uint32_t  bounce_nb   = 0;
    uint32_t  chunk_sz    = 0;
    int       contig;

    /* ---- kernel-window page (FH_KW_MEM_ADDR_REG) ----------------------- */
    uint8_t  *kw      = NULL;
    uint64_t  kw_phys = 0;

    /* ---- RX ring memory ------------------------------------------------ */
    uint8_t  *bd        = NULL;
    uint64_t  bd_phys   = 0;
    uint8_t  *stts      = NULL;
    uint64_t  stts_phys = 0;
    uint32_t  n_rfd     = 0;   /* how many RFD pages we managed to allocate */

    /* ---- scratch ------------------------------------------------------- */
    uint32_t v, exp, tlv_type, tlv_len, sec_num, shift, start, first_end;
    uint32_t chunk_off, copy_size, dst, len, flen, n_scan, found, last_cmd;
    uint32_t closed, ret = 0;
    uint64_t phys64;
    int      ok;
    char     name[65];
    const struct iwl_tlv_ucode_header *hdr;
    const struct iwl_ucode_tlv *tlv;

    if (bar0 == NULL || ucode == NULL) {
        kprintf("IWL8260: FAILED: null argument\r\n");
        return -1;
    }

    /* =====================================================================
     *  PHASE 1 - card bring-up, steps 0..7
     * ================================================================== */

    /* -- step 0 : read the hardware revision and sanity-check it --------- */
    v = R32(CSR_HW_REV);
    kprintf("IWL8260: step0 CSR_HW_REV(0x028) = 0x%08x\r\n", (unsigned)v);
    if (v == 0xFFFFFFFFu)
        IWL_FAIL(CSR_HW_REV, 0x00000000u, v, "hardware not responding");

    /* -- step 1 : take PCI ownership, then tell the mailbox we are alive - */
    W32(CSR_HW_IF_CONFIG_REG, R32(CSR_HW_IF_CONFIG_REG) |
                               CSR_HW_IF_CONFIG_REG_PCI_OWN_SET);
    exp = 0xFFFFFFFFu;                                  /* "not ready" value */
    ok  = 0;
    for (t = 0; t < IWL_POLL_MS; t++) {
        v = R32(CSR_HW_REV);
        if (v != exp) { ok = 1; break; }
        sleep_ms(1);
    }
    if (!ok)
        IWL_FAIL(CSR_HW_REV, 0x00000001u, v,
                 "CSR_HW_REV never left 0xFFFFFFFF after PCI_OWN_SET");

    W32(CSR_MBOX_SET_REG, R32(CSR_MBOX_SET_REG) | CSR_MBOX_SET_REG_OS_ALIVE);

    /* -- step 2 : grant MAC access and wait for the MAC clock ------------ */
    W32(CSR_GP_CNTRL, R32(CSR_GP_CNTRL) | CSR_GP_CNTRL_MAC_ACCESS_REQ);
    exp = CSR_GP_CNTRL_MAC_CLOCK_READY;                 /* == 0x01, !SLEEP   */
    ok  = 0;
    for (t = 0; t < IWL_POLL_MS; t++) {
        v = R32(CSR_GP_CNTRL);
        if ((v & (CSR_GP_CNTRL_MAC_CLOCK_READY |
                  CSR_GP_CNTRL_GOING_TO_SLEEP)) == exp) { ok = 1; break; }
        sleep_ms(1);
    }
    if (!ok)
        IWL_FAIL(CSR_GP_CNTRL, exp, v,
                 "MAC clock not ready (MAC_CLOCK_READY && !GOING_TO_SLEEP)");

    /* -- step 3 : clear every pending interrupt, mask to FH_TX only ------ */
    W32(CSR_INT, 0xFFFFFFFFu);                         /* write-1-to-clear   */
    W32(CSR_INT_MASK, CSR_INT_BIT_FH_TX);              /* 0x08000000         */
    kprintf("IWL8260: step3 CSR_INT cleared, CSR_INT_MASK = 0x%08x\r\n",
            (unsigned)CSR_INT_BIT_FH_TX);

    /* -- step 4 : enable the shadow registers (8000 has them) ------------ */
    W32(CSR_MAC_SHADOW_REG_CTRL,
        R32(CSR_MAC_SHADOW_REG_CTRL) | CSR_MAC_SHADOW_REG_CTRL_VAL);

    /* -- step 5 : publish the kernel-window (KW) page to the FH ---------- */
    kw = (uint8_t *)pmm_alloc_block();
    if (kw == NULL)
        IWL_FAIL(0u, 1u, 0u, "pmm_alloc_block() failed for the KW page");
    for (k = 0; k < (uint32_t)PAGE_SIZE; k++)
        kw[k] = 0;
    kw_phys = (uint64_t)(uintptr_t)kw;
    /* Document error #5: the register takes bits 35:4 of the address, i.e.
     * a plain >> 4 shift with NO mask of our own.                          */
    W32(FH_KW_MEM_ADDR_REG, (uint32_t)(kw_phys >> 4));
    kprintf("IWL8260: step5 FH_KW_MEM_ADDR(0x197C) = 0x%08x (kw 0x%llx >> 4)\r\n",
            (unsigned)(uint32_t)(kw_phys >> 4), (unsigned long long)kw_phys);

    /* -- step 6 : FH service-channel chicken bits ------------------------ */
    W32(FH_TX_CHICKEN_BITS_REG,
        R32(FH_TX_CHICKEN_BITS_REG) | FH_TXCHICKEN_BITS_SCD_AUTO_RETRY_EN);

    /* -- step 7 : default WFPM_GP2, then release the uCode reset --------- */
    PRPH_WRITE(WFPM_GP2, WFPM_GP2_VAL);
    PRPH_WRITE(RELEASE_CPU_RESET, RELEASE_CPU_RESET_BIT);
    v = PRPH_READ(RELEASE_CPU_RESET);
    kprintf("IWL8260: step7 RELEASE_CPU_RESET(0x300C) = 0x%08x\r\n", (unsigned)v);

    /* =====================================================================
     *  Parse the TLV container and collect the RUNTIME (RT) sections.
     *  Only SEC_RT(19)/SECURE_SEC_RT(24) become the image that is loaded by
     *  PHASE 2/3; SEC_INIT(20)/SECURE_SEC_INIT(25) belong to the separate
     *  init image which this single-load sequence does not run.
     * ================================================================== */
    if (ucode_len < IWL_TLV_UCODE_HEADER_SIZE) {
        kprintf("IWL8260: FAILED: image too short, register 0x%03x expected 0x%08x actual 0x%08x\r\n",
                0u, (unsigned)IWL_TLV_UCODE_HEADER_SIZE, (unsigned)ucode_len);
        ret = -1;
        goto out;
    }
    hdr = (const struct iwl_tlv_ucode_header *)(const void *)ucode;
    if (hdr->magic != IWL_TLV_UCODE_MAGIC) {
        kprintf("IWL8260: FAILED: bad TLV magic, register 0x%03x expected 0x%08x actual 0x%08x\r\n",
                4u, (unsigned)IWL_TLV_UCODE_MAGIC, (unsigned)hdr->magic);
        ret = -1;
        goto out;
    }
    for (k = 0; k < 64u; k++) {
        name[k] = hdr->human_readable[k];
        if (name[k] == '\0')
            break;
    }
    name[64] = '\0';
    kprintf("IWL8260: ucode \"%s\" ver %u build %u, %u bytes\r\n",
            name, (unsigned)hdr->version, (unsigned)hdr->build,
            (unsigned)ucode_len);

    off = IWL_TLV_UCODE_HEADER_SIZE;
    while (off + 8u <= ucode_len) {
        tlv      = (const struct iwl_ucode_tlv *)(const void *)(ucode + off);
        tlv_type = tlv->type;
        tlv_len  = tlv->length;
        if (tlv_len > ucode_len - off - 8u)
            break;                                   /* truncated trailing TLV */
        if (tlv_type == IWL_UCODE_TLV_SEC_RT ||
            tlv_type == IWL_UCODE_TLV_SECURE_SEC_RT) {
            const struct iwl_fw_sec_parsing *sp;
            if (tlv_len < 4u) {
                kprintf("IWL8260: FAILED: section TLV at 0x%x too short, register 0x%03x expected 0x%08x actual 0x%08x\r\n",
                        (unsigned)off, 8u, 4u, (unsigned)tlv_len);
                ret = -1;
                goto out;
            }
            if (nsec >= IWL_MAX_SECTIONS) {
                kprintf("IWL8260: FAILED: more than %u RT sections, register 0x%03x expected 0x%08x actual 0x%08x\r\n",
                        (unsigned)IWL_MAX_SECTIONS, 8u,
                        (unsigned)IWL_MAX_SECTIONS, (unsigned)(nsec + 1u));
                ret = -1;
                goto out;
            }
            sp = (const struct iwl_fw_sec_parsing *)(const void *)tlv->data;
            sec_off[nsec] = sp->offset;
            sec_len[nsec] = tlv_len - 4u;
            sec_dat[nsec] = sp->data;
            nsec++;
        }
        /* TLVs are padded to a 4-byte boundary (ALIGN(tlv_len, 4)). */
        off += 8u + ((tlv_len + 3u) & ~3u);
    }

    if (nsec == 0) {
        kprintf("IWL8260: FAILED: no SEC_RT/SECURE_SEC_RT sections, register 0x%03x expected 0x%08x actual 0x%08x\r\n",
                0u, 1u, 0u);
        ret = -1;
        goto out;
    }
    kprintf("IWL8260: %u RT sections collected\r\n", (unsigned)nsec);

    /* =====================================================================
     *  Bounce buffer: one contiguous 128 KiB window for the FH DMA engine.
     *  Falls back to a single 4 KiB page (Linux does exactly this when
     *  dma_alloc_coherent(128 KiB) fails) if the 32 blocks are not adjacent.
     * ================================================================== */
    for (k = 0; k < IWL_BOUNCE_PAGES; k++) {
        void *p = pmm_alloc_block();
        if (p == NULL)
            break;
        bpages[k] = (uint8_t *)p;
        bounce_nb++;
    }
    contig = (bounce_nb == IWL_BOUNCE_PAGES);
    if (contig) {
        bounce_phys = (uint64_t)(uintptr_t)bpages[0];
        for (k = 1; k < IWL_BOUNCE_PAGES; k++) {
            if ((uint64_t)(uintptr_t)bpages[k] !=
                bounce_phys + (uint64_t)k * (uint64_t)PAGE_SIZE) {
                contig = 0;
                break;
            }
        }
    }
    if (contig) {
        bounce   = bpages[0];
        chunk_sz = FH_MEM_TB_MAX_LENGTH;
    } else {
        for (k = 0; k < bounce_nb; k++)
            pmm_free_block(bpages[k]);
        bounce_nb   = 0;
        bounce_phys = 0;
        bounce = (uint8_t *)pmm_alloc_block();
        if (bounce == NULL)
            IWL_FAIL(0u, 1u, 0u, "pmm_alloc_block() failed for the bounce buffer");
        bounce_phys = (uint64_t)(uintptr_t)bounce;
        bounce_nb   = 1;
        chunk_sz    = (uint32_t)PAGE_SIZE;
    }
    kprintf("IWL8260: bounce buffer 0x%llx, chunk %u bytes\r\n",
            (unsigned long long)bounce_phys, (unsigned)chunk_sz);

    /* =====================================================================
     *  PHASE 2 - CPU1 sections ("chunks")
     *
     *  A "chunk" here is one RT section: Linux's
     *  iwl_pcie_load_cpu_sections_8000() advances FH_UCODE_LOAD_STATUS once
     *  per SECTION, not once per 128 KiB DMA piece - advancing it per piece
     *  would make uCode believe a section had arrived before its data did.
     * ================================================================== */
    kprintf("IWL8260: PHASE 2 - loading CPU1 sections\r\n");
    sec_num  = 0x1;
    shift    = 0;                       /* CPU1 -> bits 15:0                */
    first_end = nsec;                   /* index of the CPU1/CPU2 separator */
    for (i = 0; i < nsec; i++) {
        if (sec_off[i] == IWL_CPU1_CPU2_SEPARATOR_SECTION ||
            sec_off[i] == IWL_PAGING_SEPARATOR_SECTION) {
            first_end = i;
            break;
        }
        dst = sec_off[i];
        for (chunk_off = 0; chunk_off < sec_len[i]; chunk_off += chunk_sz) {
            copy_size = sec_len[i] - chunk_off;
            if (copy_size > chunk_sz)
                copy_size = chunk_sz;

            /* MAC access must be granted while the FH is kicked. */
            exp = CSR_GP_CNTRL_MAC_CLOCK_READY;
            ok  = 0;
            for (t = 0; t < IWL_POLL_MS; t++) {
                v = R32(CSR_GP_CNTRL);
                if ((v & (CSR_GP_CNTRL_MAC_CLOCK_READY |
                          CSR_GP_CNTRL_GOING_TO_SLEEP)) == exp) { ok = 1; break; }
                sleep_ms(1);
            }
            if (!ok)
                IWL_FAIL(CSR_GP_CNTRL, exp, v, "lost MAC access during CPU1 load");

            /* extended destination window -> LMPM_CHICK bit 0 */
            if (dst + chunk_off >= IWL_FW_MEM_EXTENDED_START &&
                dst + chunk_off <= IWL_FW_MEM_EXTENDED_END) {
                v = PRPH_READ(LMPM_CHICK);
                PRPH_WRITE(LMPM_CHICK, v | LMPM_CHICK_EXTENDED_ADDR_SPACE);
            }

            for (k = 0; k < copy_size; k++)
                bounce[k] = sec_dat[i][chunk_off + k];
            phys64 = bounce_phys;

            /* --- the six-register FH kick (channel 9) -------------------- */
            W32(FH_TCSR_CHNL_TX_CONFIG_REG,
                FH_TCSR_TX_CONFIG_REG_VAL_DMA_CHNL_PAUSE);          /* 1: PAUSE  */
            W32(FH_SRVC_CHNL_SRAM_ADDR_REG, dst + chunk_off);       /* 2: DST    */
            W32(FH_TFDIB_CTRL0_REG,
                (uint32_t)(phys64 & FH_MEM_TFDIB_DRAM_ADDR_LSB_MSK)); /* 3: LSB  */
            W32(FH_TFDIB_CTRL1_REG,
                ((uint32_t)(phys64 >> 32) << FH_MEM_TFDIB_REG1_ADDR_BITSHIFT) |
                copy_size);                                          /* 4: HI+LEN */
            W32(FH_TCSR_CHNL_TX_BUF_STS_REG,
                (1u << FH_TCSR_CHNL_TX_BUF_STS_REG_POS_TB_NUM) |
                (1u << FH_TCSR_CHNL_TX_BUF_STS_REG_POS_TB_IDX) |
                FH_TCSR_CHNL_TX_BUF_STS_REG_VAL_TFDB_VALID);        /* 5: 0x00101003 */
            W32(FH_TCSR_CHNL_TX_CONFIG_REG,
                FH_TCSR_TX_CONFIG_REG_VAL_DMA_CHNL_ENABLE |
                FH_TCSR_TX_CONFIG_REG_VAL_DMA_CREDIT_DISABLE |
                FH_TCSR_TX_CONFIG_REG_VAL_CIRQ_HOST_ENDTFD);        /* 6: 0x80100000 */

            /* --- wait for the FH to finish this piece -------------------- */
            exp = CSR_FH_INT_TX_MASK;                    /* 0x00000003       */
            ok  = 0;
            for (t = 0; t < IWL_POLL_MS; t++) {
                v = R32(CSR_FH_INT_STATUS);
                if ((v & exp) == exp) { ok = 1; break; }
                sleep_ms(1);
            }
            if (!ok)
                IWL_FAIL(CSR_FH_INT_STATUS, exp, v,
                         "CPU1 chunk: FH never signalled completion");
            if (v & CSR_FH_INT_BIT_ERR)
                IWL_FAIL(CSR_FH_INT_STATUS, 0x00000000u, v,
                         "CPU1 chunk: FH reported a DMA error");
            W32(CSR_FH_INT_STATUS, v);                   /* acknowledge       */
        }

        /* --- notify uCode of the section just completed ------------------ */
        v = R32(FH_UCODE_LOAD_STATUS);
        v |= (sec_num << shift);
        W32(FH_UCODE_LOAD_STATUS, v);
        /* The document also asks for UREG_UCODE_LOAD_STATUS (PRPH 0xA05C40).
         * Linux writes that register only when mac_cfg->gen2 is set; on the
         * 8260 (gen2 == 0) it writes FH_UCODE_LOAD_STATUS instead.  Both are
         * written here so the sequence matches the document; drop the PRPH
         * line if the card misbehaves.                                     */
        PRPH_WRITE(UREG_UCODE_LOAD_STATUS, v);
        kprintf("IWL8260: CPU1 sec %u off 0x%08x len %u -> load_status 0x%08x\r\n",
                (unsigned)i, (unsigned)sec_off[i], (unsigned)sec_len[i],
                (unsigned)v);
        sec_num = (sec_num << 1) | 0x1;
    }

    /* Final CPU1 load status: 0xFFFF. */
    W32(FH_UCODE_LOAD_STATUS, 0xFFFFu);
    PRPH_WRITE(UREG_UCODE_LOAD_STATUS, 0xFFFFu);

    if (first_end == nsec)
        kprintf("IWL8260: WARNING - no CPU1/CPU2 separator found; CPU2 gets nothing\r\n");

    /* =====================================================================
     *  PHASE 3 - CPU2 sections ("chunks"), load-status shifted by 16
     * ================================================================== */
    kprintf("IWL8260: PHASE 3 - loading CPU2 sections\r\n");
    sec_num = 0x1;
    shift   = 16;                      /* CPU2 -> bits 31:16               */
    start   = (first_end < nsec) ? (first_end + 1u) : nsec;
    for (i = start; i < nsec; i++) {
        if (sec_off[i] == IWL_CPU1_CPU2_SEPARATOR_SECTION ||
            sec_off[i] == IWL_PAGING_SEPARATOR_SECTION)
            break;                     /* paging sections are not loaded    */

        dst = sec_off[i];
        for (chunk_off = 0; chunk_off < sec_len[i]; chunk_off += chunk_sz) {
            copy_size = sec_len[i] - chunk_off;
            if (copy_size > chunk_sz)
                copy_size = chunk_sz;

            exp = CSR_GP_CNTRL_MAC_CLOCK_READY;
            ok  = 0;
            for (t = 0; t < IWL_POLL_MS; t++) {
                v = R32(CSR_GP_CNTRL);
                if ((v & (CSR_GP_CNTRL_MAC_CLOCK_READY |
                          CSR_GP_CNTRL_GOING_TO_SLEEP)) == exp) { ok = 1; break; }
                sleep_ms(1);
            }
            if (!ok)
                IWL_FAIL(CSR_GP_CNTRL, exp, v, "lost MAC access during CPU2 load");

            if (dst + chunk_off >= IWL_FW_MEM_EXTENDED_START &&
                dst + chunk_off <= IWL_FW_MEM_EXTENDED_END) {
                v = PRPH_READ(LMPM_CHICK);
                PRPH_WRITE(LMPM_CHICK, v | LMPM_CHICK_EXTENDED_ADDR_SPACE);
            }

            for (k = 0; k < copy_size; k++)
                bounce[k] = sec_dat[i][chunk_off + k];
            phys64 = bounce_phys;

            W32(FH_TCSR_CHNL_TX_CONFIG_REG,
                FH_TCSR_TX_CONFIG_REG_VAL_DMA_CHNL_PAUSE);
            W32(FH_SRVC_CHNL_SRAM_ADDR_REG, dst + chunk_off);
            W32(FH_TFDIB_CTRL0_REG,
                (uint32_t)(phys64 & FH_MEM_TFDIB_DRAM_ADDR_LSB_MSK));
            W32(FH_TFDIB_CTRL1_REG,
                ((uint32_t)(phys64 >> 32) << FH_MEM_TFDIB_REG1_ADDR_BITSHIFT) |
                copy_size);
            W32(FH_TCSR_CHNL_TX_BUF_STS_REG,
                (1u << FH_TCSR_CHNL_TX_BUF_STS_REG_POS_TB_NUM) |
                (1u << FH_TCSR_CHNL_TX_BUF_STS_REG_POS_TB_IDX) |
                FH_TCSR_CHNL_TX_BUF_STS_REG_VAL_TFDB_VALID);
            W32(FH_TCSR_CHNL_TX_CONFIG_REG,
                FH_TCSR_TX_CONFIG_REG_VAL_DMA_CHNL_ENABLE |
                FH_TCSR_TX_CONFIG_REG_VAL_DMA_CREDIT_DISABLE |
                FH_TCSR_TX_CONFIG_REG_VAL_CIRQ_HOST_ENDTFD);

            exp = CSR_FH_INT_TX_MASK;
            ok  = 0;
            for (t = 0; t < IWL_POLL_MS; t++) {
                v = R32(CSR_FH_INT_STATUS);
                if ((v & exp) == exp) { ok = 1; break; }
                sleep_ms(1);
            }
            if (!ok)
                IWL_FAIL(CSR_FH_INT_STATUS, exp, v,
                         "CPU2 chunk: FH never signalled completion");
            if (v & CSR_FH_INT_BIT_ERR)
                IWL_FAIL(CSR_FH_INT_STATUS, 0x00000000u, v,
                         "CPU2 chunk: FH reported a DMA error");
            W32(CSR_FH_INT_STATUS, v);
        }

        v = R32(FH_UCODE_LOAD_STATUS);
        v |= (sec_num << shift);
        W32(FH_UCODE_LOAD_STATUS, v);
        PRPH_WRITE(UREG_UCODE_LOAD_STATUS, v);   /* document requirement    */
        kprintf("IWL8260: CPU2 sec %u off 0x%08x len %u -> load_status 0x%08x\r\n",
                (unsigned)i, (unsigned)sec_off[i], (unsigned)sec_len[i],
                (unsigned)v);
        sec_num = (sec_num << 1) | 0x1;
    }

    /* Final CPU2 load status: 0xFFFFFFFF. */
    W32(FH_UCODE_LOAD_STATUS, 0xFFFFFFFFu);
    PRPH_WRITE(UREG_UCODE_LOAD_STATUS, 0xFFFFFFFFu);

    /* The service channel must be idle before we walk away from it.
     * Document error #1: the mask for channel 9 is 0x02000000, not 0x00020000. */
    exp = FH_TSSR_TX_STATUS_REG_MSK_CHNL_IDLE(FH_SRVC_CHNL);   /* 0x02000000 */
    ok  = 0;
    for (t = 0; t < IWL_POLL_MS; t++) {
        v = R32(FH_TSSR_TX_STATUS_REG);
        if ((v & exp) == exp) { ok = 1; break; }
        sleep_ms(1);
    }
    if (!ok)
        IWL_FAIL(FH_TSSR_TX_STATUS_REG, exp, v,
                 "channel 9 never went idle after the load");
    kprintf("IWL8260: FH_TSSR_TX_STATUS(0x1EB0) = 0x%08x, ch9 idle\r\n",
            (unsigned)v);

    /* =====================================================================
     *  PHASE 4 - RX FH channel bring-up
     *  (disable -> rings -> base registers -> enable)
     * ================================================================== */
    kprintf("IWL8260: PHASE 4 - RX FH channel init\r\n");

    /* 4.1 : disable the channel and reset every pointer ------------------ */
    W32(FH_RCSR_CHNL0_CONFIG_REG, 0u);
    W32(FH_RCSR_CHNL0_RBDCB_WPTR, 0u);
    W32(FH_RCSR_CHNL0_FLUSH_RB_REQ, 0u);
    W32(FH_RSCSR_CHNL0_RDPTR, 0u);
    W32(FH_RSCSR_CHNL0_RBDCB_WPTR_REG, 0u);

    /* 4.2 : allocate the RBD ring, the Rx status buffer and the RFD pages  */
    bd = (uint8_t *)pmm_alloc_block();
    if (bd == NULL)
        IWL_FAIL(0u, 1u, 0u, "pmm_alloc_block() failed for the RBD ring");
    bd_phys = (uint64_t)(uintptr_t)bd;
    for (k = 0; k < (uint32_t)PAGE_SIZE; k++)
        bd[k] = 0;

    stts = (uint8_t *)pmm_alloc_block();
    if (stts == NULL)
        IWL_FAIL(0u, 1u, 0u, "pmm_alloc_block() failed for the Rx status buffer");
    stts_phys = (uint64_t)(uintptr_t)stts;
    for (k = 0; k < (uint32_t)PAGE_SIZE; k++)
        stts[k] = 0;

    /* RBD entry layout for families older than AX210 (iwl_pcie_rx_fill):
     *     bd[i] = (u64)buffer_dma | vid        with vid = i + 1
     * The hardware ignores the low 12 bits when it fetches the buffer, which
     * is why a 4 KiB-aligned page can be OR-ed with a 1-based id.          */
    for (i = 0; i < RX_RBD_ACTIVE; i++) {
        uint8_t *page = (uint8_t *)pmm_alloc_block();
        uint64_t a;
        if (page == NULL)
            IWL_FAIL(0u, 1u, 0u, "pmm_alloc_block() failed for an RFD page");
        n_rfd++;
        for (k = 0; k < (uint32_t)PAGE_SIZE; k++)
            page[k] = 0;
        a = (uint64_t)(uintptr_t)page | (uint64_t)(i + 1u);
        *(volatile uint64_t *)(void *)(bd + (size_t)i * RX_RBD_BYTES) = a;
    }
    kprintf("IWL8260: RBD ring @0x%llx (%u entries), status @0x%llx, %u RFD pages\r\n",
            (unsigned long long)bd_phys, (unsigned)RX_RBD_ACTIVE,
            (unsigned long long)stts_phys, (unsigned)n_rfd);

    /* 4.3 : publish the base registers ----------------------------------- */
    W32(FH_RSCSR_CHNL0_RBDCB_BASE_REG, (uint32_t)(bd_phys >> 8));
    W32(FH_RSCSR_CHNL0_STTS_WPTR_REG,  (uint32_t)(stts_phys >> 4));

    /* 4.4 : enable the channel
     *   0x80000000  DMA_CHNL_ENABLE
     *   0x00000004  CHNL0_RX_IGNORE_RXF_EMPTY  (5000-series credit W/A)
     *   0x00001000  IRQ_DEST_INT_HOST
     *   0x00000000  RB size 4 KiB
     *   0x00000110  RX_RB_TIMEOUT (0x11) << 4
     *   0x00800000  rfdnlog (8 -> 256 RBDs) << 20
     *   = 0x80801114                                                        */
    W32(FH_RCSR_CHNL0_CONFIG_REG,
        FH_RCSR_RX_CONFIG_CHNL_EN_ENABLE_VAL |
        FH_RCSR_CHNL0_RX_IGNORE_RXF_EMPTY |
        FH_RCSR_CHNL0_RX_CONFIG_IRQ_DEST_INT_HOST_VAL |
        FH_RCSR_RX_CONFIG_REG_VAL_RB_SIZE_4K |
        (RX_RB_TIMEOUT << FH_RCSR_RX_CONFIG_REG_IRQ_RBTH_POS) |
        (RX_QUEUE_SIZE_LOG << FH_RCSR_RX_CONFIG_RBDCB_SIZE_POS));

    /* Drop anything that piled up while the uCode was loading BEFORE the
     * channel goes live, so the ALIVE bit we poll for in PHASE 5 can only
     * be set by a notification that arrives after this point.              */
    W32(CSR_INT, 0xFFFFFFFFu);

    /* 4.5 : hand the RBDs to the device (write actual = 248, a multiple of 8) */
    W32(FH_RSCSR_CHNL0_RBDCB_WPTR_REG, RX_RBD_ACTIVE);
    kprintf("IWL8260: FH_RCSR_CHNL0_CONFIG(0x1C00) = 0x%08x, WPTR = %u\r\n",
            (unsigned)(FH_RCSR_RX_CONFIG_CHNL_EN_ENABLE_VAL |
                       FH_RCSR_CHNL0_RX_IGNORE_RXF_EMPTY |
                       FH_RCSR_CHNL0_RX_CONFIG_IRQ_DEST_INT_HOST_VAL |
                       (RX_RB_TIMEOUT << FH_RCSR_RX_CONFIG_REG_IRQ_RBTH_POS) |
                       (RX_QUEUE_SIZE_LOG << FH_RCSR_RX_CONFIG_RBDCB_SIZE_POS)),
            (unsigned)RX_RBD_ACTIVE);

    /* =====================================================================
     *  PHASE 5 - wait for ALIVE and verify it in the RFD ring
     * ================================================================== */
    kprintf("IWL8260: PHASE 5 - waiting for UCODE_ALIVE_NTFY\r\n");

    /* Open the full interrupt mask (CSR_INI_SET_MASK includes ALIVE in bit 0).
     * CSR_INT itself is already clear: it was wiped right before the Rx
     * channel went live, so a set bit 0 can only mean a real notification.  */
    W32(CSR_INT_MASK, CSR_INI_SET_MASK);

    exp = CSR_INT_BIT_ALIVE;                          /* 0x00000001         */
    ok  = 0;
    for (t = 0; t < IWL_POLL_MS; t++) {
        v = R32(CSR_INT);
        if ((v & exp) == exp) { ok = 1; break; }
        sleep_ms(1);
    }
    if (!ok)
        IWL_FAIL(CSR_INT, exp, v, "no ALIVE interrupt from the uCode");

    /* How many RBDs has the hardware closed?  The status buffer is
     * struct iwl_rb_status { closed_rb_num, closed_fr_num,
     *                        finished_rb_num, finished_fr_num, __spare },
     * and the driver uses closed_rb_num & 0xFFF.                          */
    closed = 0;
    ok     = 0;
    for (t = 0; t < IWL_POLL_MS; t++) {
        closed = (uint32_t)(*(volatile uint16_t *)(void *)stts) & 0x0FFFu;
        if (closed != 0) { ok = 1; break; }
        sleep_ms(1);
    }
    if (!ok)
        IWL_FAIL(FH_RSCSR_CHNL0_STTS_WPTR_REG, 0x00000001u, closed,
                 "closed_rb_num (Rx status buffer) stayed 0 after ALIVE");
    kprintf("IWL8260: closed_rb_num = %u\r\n", (unsigned)closed);

    n_scan = closed;
    if (n_scan > RX_RBD_ACTIVE)
        n_scan = RX_RBD_ACTIVE;

    found    = 0;
    last_cmd = 0;
    for (i = 0; i < n_scan && !found; i++) {
        uint64_t a = *(volatile uint64_t *)(void *)(bd + (size_t)i * RX_RBD_BYTES);
        uint8_t *buf = (uint8_t *)(uintptr_t)(a & 0xFFFFFFFFFFFFF000ULL);
        uint32_t o = 0;

        while (o + 8u <= RX_BUF_BYTES) {
            uint32_t nf = *(volatile uint32_t *)(void *)(buf + o);
            if (nf == FH_RSCSR_FRAME_INVALID || nf == 0u)
                break;                                /* end marker / empty  */
            flen = nf & FH_RSCSR_FRAME_SIZE_MSK;
            len  = flen + 4u;                         /* + status word       */
            if (len < 8u)
                break;                                /* nonsense frame      */
            last_cmd = buf[o + 4u];
            if (buf[o + 4u] == IWL_UCODE_ALIVE_NTFY &&
                buf[o + 5u] == IWL_LEGACY_GROUP) {
                kprintf("IWL8260: ALIVE found in RBD %u at offset %u "
                        "(cmd 0x%02x group 0x%02x)\r\n",
                        (unsigned)i, (unsigned)o,
                        (unsigned)buf[o + 4u], (unsigned)buf[o + 5u]);
                found = 1;
                break;
            }
            /* next frame: ALIGN(len + status word, 0x40), as Linux does */
            o += (len + (FH_RSCSR_FRAME_ALIGN - 1u)) & ~(FH_RSCSR_FRAME_ALIGN - 1u);
            if (o > RX_BUF_BYTES)
                break;
        }
    }
    if (!found) {
        kprintf("IWL8260: FAILED: no UCODE_ALIVE_NTFY frame in the %u closed RBDs\r\n",
                (unsigned)n_scan);
        kprintf("IWL8260:   register 0x%03x  expected 0x%08x  actual 0x%08x\r\n",
                (unsigned)FH_RSCSR_CHNL0_RBDCB_BASE_REG,
                (unsigned)IWL_UCODE_ALIVE_NTFY, (unsigned)last_cmd);
        ret = -1;
        goto out;
    }

    /* =====================================================================
     *  PHASE 6 - stop RX, release MAC access, return
     * ================================================================== */
    kprintf("IWL8260: PHASE 6 - stopping the Rx channel\r\n");
    W32(FH_RCSR_CHNL0_CONFIG_REG, 0u);
    exp = FH_RSSR_CHNL0_RX_STATUS_CHNL_IDLE;           /* 0x01000000         */
    ok  = 0;
    for (t = 0; t < IWL_POLL_MS; t++) {
        v = R32(FH_RSSR_RX_STATUS_REG);
        if ((v & exp) == exp) { ok = 1; break; }
        sleep_ms(1);
    }
    if (!ok)
        IWL_FAIL(FH_RSSR_RX_STATUS_REG, exp, v,
                 "Rx channel never reported CHNL_IDLE after the stop");

    W32(CSR_INT, 0xFFFFFFFFu);                        /* clear everything    */
    W32(CSR_GP_CNTRL, R32(CSR_GP_CNTRL) & ~CSR_GP_CNTRL_MAC_ACCESS_REQ);
    kprintf("IWL8260: Rx stopped (RSSR 0x1C44 = 0x%08x), MAC access released\r\n",
            (unsigned)v);
    ret = 0;

out:
    /* The bounce buffer and the KW page are dead once the load is over.
     * bounce_nb pages starting at bounce_phys are contiguous whenever
     * bounce_nb == IWL_BOUNCE_PAGES, and a single page otherwise.          */
    for (k = 0; k < bounce_nb; k++)
        pmm_free_block((void *)(uintptr_t)(bounce_phys +
                                           (uint64_t)k * (uint64_t)PAGE_SIZE));
    if (kw != NULL)
        pmm_free_block(kw);

    /* The RX rings are kept only when the load succeeded: they are what a
     * later re-enable of the channel would point the hardware at again.   */
    if (ret != 0) {
        for (k = 0; k < n_rfd; k++) {
            uint64_t a = *(volatile uint64_t *)(void *)(bd + (size_t)k * RX_RBD_BYTES);
            if (a != 0)
                pmm_free_block((void *)(uintptr_t)(a & 0xFFFFFFFFFFFFF000ULL));
        }
        if (bd != NULL)
            pmm_free_block(bd);
        if (stts != NULL)
            pmm_free_block(stts);
    }

    kprintf("IWL8260: iwl8260_load_ucode_full() returning %d\r\n", (int)ret);
    return ret;
}
