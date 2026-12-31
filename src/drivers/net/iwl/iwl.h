/*
 * iwl.h - the Intel Wi-Fi 6 AX201 driver (and its 22000-family relatives
 * that use the same firmware: "Qu" and "QuZ" MACs with an "HR" radio).
 *
 * WHAT THE CARD IS
 * The AX201 is a "CNVi" card: half of it (the MAC, "CNVi") lives inside
 * Intel's chipset and appears as an ordinary PCI device (00:14.3 on the
 * Legion 5), the radio half ("CRF") is the small module in the M.2 slot.
 * The PCI device has one register window (BAR 0, 16 KB):
 *   CSR      0x000-0x3FF   control and status: reset, power, interrupts
 *   HBUS     0x400-0x4FF   doors into the card: its memory (TARG_MEM),
 *                          its peripheral registers (PRPH), queue pointers
 *   FH/RFH   0x1000-...    the DMA engines (only the RX write index here)
 * Everything else happens in RAM, through DMA: the firmware image, the
 * queues of commands and frames, received frames.
 *
 * THE LAYERS (each in its file)
 *   iwl_fw.c      the firmware file: parsing, choosing it
 *   iwl_trans.c   the "transport": waking the card, power (APM), the DMA
 *                 memory, loading the firmware through the context info,
 *                 the command queue, the RX queue, data TX queues, host
 *                 commands and their answers, the error log
 *   iwl_mvm.c     what Kovalen says to the firmware: NVM (MAC address,
 *                 channels), regulatory, scan, connecting, frames - the
 *                 struct wifi_hw_ops the station layer (net/wifi) drives
 *   iwl_pcie.c    finding the card on the PCI bus and starting it all
 *
 * SAFETY
 * The card writes into RAM on its own (DMA). It may only ever write into
 * memory this driver allocated for it: every address handed to the card
 * comes from iwl_dma_alloc(), which takes physically contiguous pages
 * from the page allocator and records them; iwl_dma_check() is asked
 * before an address is written into any descriptor. Nothing else (no
 * pointer into a frame from elsewhere, no kernel stack) is ever given
 * to the card - frames are always copied into the driver's own buffers.
 * The driver touches no other device: only its own BAR and its own PCI
 * configuration space.
 *
 * INTERRUPTS (iwl_trans.c, INTERRUPTS)
 * By message (MSI, pci_msi.h) when the card proves it: its ALIVE at
 * start-up must arrive as an interrupt. The interrupt handler only masks
 * the card's causes (CSR_INT_MASK 0) and kicks the wifi thread, whose
 * poll acknowledges, empties the RX queue and arms the mask again. The
 * thread then polls only slowly, as a safety net (net/wifi/wifi.c).
 * Should the card's messages come with nothing to do, again and again
 * (a cause that never clears: K1330), a storm guard falls back to
 * polling and tries interrupts again later (iwl_trans.c, THE STORM GUARD).
 * Without a working MSI everything is polled as before: the wifi thread
 * calls ops->poll every few milliseconds while busy. Answers to host
 * commands are always waited for by polling CSR_INT and the RX queue,
 * with time limits.
 */
#ifndef DRIVERS_NET_IWL_IWL_H
#define DRIVERS_NET_IWL_IWL_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "mm/memory.h"
#include "drivers/net/iwl/iwl_fw.h"
#include "drivers/pci_msi.h"
#include "net/wifi/wifi.h"

/* ---- registers (offsets into BAR 0) ----------------------------------- */

#define CSR_HW_IF_CONFIG        0x000
#define   HW_IF_CONFIG_NIC_READY        0x00400000      /* "PCI_OWN_SET"     */
#define   HW_IF_CONFIG_PREPARE          0x08000000      /* "WAKE_ME"         */
#define   HW_IF_CONFIG_HAP_WAKE         0x00080000
#define CSR_INT_COALESCING      0x004
#define CSR_INT                 0x008
#define   CSR_INT_ALIVE                 (1u << 0)
#define   CSR_INT_SW_RX                 (1u << 3)
#define   CSR_INT_RF_KILL               (1u << 7)
#define   CSR_INT_SW_ERR                (1u << 25)
#define   CSR_INT_HW_ERR                (1u << 29)
#define   CSR_INT_FH_TX                 (1u << 27)
#define   CSR_INT_FH_RX                 (1u << 31)
#define CSR_INT_MASK            0x00c
#define CSR_FH_INT_STATUS       0x010
/* The DMA (flow handler) causes, write 1 to clear. RX is the high-priority
 * cause (bit 30: "bypass coalescing") and RX channels 0 and 1; bit 31 is
 * the DMA error behind CSR_INT_HW_ERR. K1330: this was 0x00030000, the
 * channels only, so a high-priority RX cause was never acknowledged and
 * stayed set. As Intel's own definition (Linux's iwl-csr.h,
 * CSR_FH_INT_RX_MASK = HI_PRIOR | RX_CHNL1 | RX_CHNL0; read for the
 * hardware's meaning, not copied). */
#define   CSR_FH_INT_ERR                (1u << 31)
#define   CSR_FH_INT_HI_PRIOR           (1u << 30)
#define   CSR_FH_INT_RX_MASK            (CSR_FH_INT_HI_PRIOR | 0x00030000u)
#define   CSR_FH_INT_TX_MASK            0x00000003      /* TX channels 0, 1  */
/* The causes that interrupt (by message) while the firmware runs. */
#define IWL_INT_WANTED  (CSR_INT_ALIVE | CSR_INT_SW_RX | CSR_INT_RF_KILL | CSR_INT_SW_ERR | \
                         CSR_INT_HW_ERR | CSR_INT_FH_TX | CSR_INT_FH_RX)
/* Interrupt coalescing, in units of 32 us: 0x40 = 2 ms (Intel's default,
 * IWL_HOST_INT_TIMEOUT_DEF in Linux): one interrupt for a burst. */
#define IWL_INT_COALESCING_DEFAULT 0x40
#define CSR_RESET               0x020
#define   CSR_RESET_SW_RESET            0x00000080
#define   CSR_RESET_MASTER_DISABLED     0x00000100
#define   CSR_RESET_STOP_MASTER         0x00000200
#define CSR_GP_CNTRL            0x024
#define   GP_CNTRL_MAC_CLOCK_READY      0x00000001
#define   GP_CNTRL_INIT_DONE            0x00000004
#define   GP_CNTRL_MAC_ACCESS_REQ       0x00000008
#define   GP_CNTRL_GOING_TO_SLEEP       0x00000010
#define   GP_CNTRL_HW_RF_KILL_SW        0x08000000      /* 1 = radio allowed */
#define CSR_HW_REV              0x028
#define CSR_GIO                 0x03C
#define   CSR_GIO_L0S_DISABLED          0x00000002
#define CSR_CTXT_INFO_BA        0x040                   /* 64 bits           */
#define CSR_UCODE_DRV_GP1_CLR   0x05c
#define   GP1_SW_RFKILL                 0x00000002
#define   GP1_CMD_BLOCKED               0x00000004
#define CSR_MBOX_SET            0x088
#define   MBOX_OS_ALIVE                 0x00000020
#define CSR_HW_RF_ID            0x09c
#define CSR_MAC_SHADOW_REG_CTRL 0x0A8
#define CSR_GIO_CHICKEN_BITS    0x100
#define   GIO_CHICKEN_L1A_NO_L0S_RX     0x00800000
#define CSR_DBG_HPET_MEM        0x240
#define CSR_DBG_LINK_PWR_MGMT   0x250
#define   LINK_PWR_MGMT_DISABLED        0x80000000
#define CSR_MAC_ADDR0_OTP       0x380                   /* the card's MAC    */
#define CSR_MAC_ADDR1_OTP       0x384
#define CSR_MAC_ADDR0_STRAP     0x388
#define CSR_MAC_ADDR1_STRAP     0x38c

#define HBUS_TARG_MEM_RADDR     0x40c
#define HBUS_TARG_MEM_RDAT      0x41c
#define HBUS_TARG_PRPH_WADDR    0x444
#define HBUS_TARG_PRPH_RADDR    0x448
#define HBUS_TARG_PRPH_WDAT     0x44c
#define HBUS_TARG_PRPH_RDAT     0x450
#define HBUS_TARG_WRPTR         0x460                   /* TX queue pointers */

#define RFH_Q0_FRBDCB_WIDX_TRG  0x1C80                  /* RX free index     */

#define IWL_BAR_MIN             0x2000                  /* what we touch     */

/* Peripheral ("PRPH") registers, reached through HBUS_TARG_PRPH_*. */
#define PRPH_WFPM_CTRL          0xA03030
#define   WFPM_AUX_IF_MAC_OWNER         0x80000000
#define PRPH_WFPM_OTP_CFG1      0xA03098
#define PRPH_HPM_DEBUG          0xA03440
#define   HPM_PERSISTENCE_BIT           (1u << 12)
#define PRPH_HPM_HIPM_GEN_CFG   0xA03458
#define   HIPM_PG_EN                    (1u << 0)
#define   HIPM_SLP_EN                   (1u << 1)
#define   HIPM_FORCE_ACTIVE             (1u << 10)
#define PRPH_HPM_UMAC_LTR       0xA03480
#define PRPH_HPM_MAC_LTR        0xA0348C
#define PRPH_WPROT_22000        0xA04D00
#define   WPROT_WFPM_ACCESS             (1u << 12)
#define PRPH_UREG_CHICK         0xA05C00
#define   UREG_CHICK_MSI_ENABLE         (1u << 24)
#define PRPH_UREG_CPU_INIT_RUN  0xA05C44
#define PRPH_CNVI_AUX_MISC_CHIP 0xA200B0
#define PRPH_SD_REG_VER         0xA29600
#define PRPH_CNVI_MBOX_C        0xA3400C

/* ---- DMA memory ------------------------------------------------------- */

struct iwl_dma {
    phys_addr_t phys;
    void       *virt;
    size_t      size;           /* bytes, a multiple of the page size     */
};

#define IWL_DMA_RECORDS 160

/* ---- queues ----------------------------------------------------------- */

#define IWL_CMD_QUEUE           0
#define IWL_CMD_SLOTS           32
#define IWL_DATA_SLOTS          64
#define IWL_TFD_QUEUE_MAX       256     /* write pointers wrap here        */
#define IWL_TFD_SIZE            256
#define IWL_TFD_MAX_TBS         25
#define IWL_FIRST_TB_SIZE       20
#define IWL_SLOT_BUFFER         4096    /* one command or frame per slot   */
#define IWL_RX_BUFFERS          256     /* power of two                    */
#define IWL_RX_BUFFER_SIZE      4096

struct iwl_txq {
    bool        used;
    unsigned    id;             /* the firmware's queue number             */
    unsigned    slots;          /* a power of two                          */
    unsigned    write, read;    /* 0..255, wrapping at IWL_TFD_QUEUE_MAX   */
    uint64_t    progress_ms;    /* uptime when the oldest waiting frame went
                                 * in or the queue last moved on (K1058)   */
    unsigned    freed;          /* slots just behind `read` the firmware is
                                 * done with, at most `slots`: a late ssn
                                 * there is stale, not an error (K1058)    */
    struct iwl_dma tfds;        /* slots * 256 bytes                       */
    struct iwl_dma bc;          /* byte count table (data queues)          */
    struct iwl_dma buffers;     /* slots * IWL_SLOT_BUFFER                 */
};

/* One answer to a host command, copied out of the RX buffer. */
#define IWL_RESP_MAX 2048

/* ---- firmware restarts ------------------------------------------------ */

/*
 * After a firmware error the driver stops the card, resets it, loads the
 * firmware again and redoes the start-up conversation (iwl_restart_device)
 * - but at most IWL_RESTART_MAX times within IWL_RESTART_WINDOW_MS. One
 * more error inside that window and the card stays off, said in the log
 * and the network flyout, until Wi-Fi is switched off and on.
 */
#define IWL_RESTART_MAX         3
#define IWL_RESTART_WINDOW_MS   (5u * 60u * 1000u)

struct iwl_restart_log {
    uint64_t at[IWL_RESTART_MAX];   /* uptime (ms) of the restarts in the window, oldest first */
    unsigned count;
    bool     given_up;              /* sticky until iwl_restart_log_clear()                   */
};

/* ---- the device ------------------------------------------------------- */

struct iwl {
    /* hardware */
    volatile uint8_t *regs;
    size_t      regs_size;
    const struct pci_device *pci;
    bool        test;           /* registers are plain RAM (iwl_test.c)  */
    uint32_t    hw_rev, rf_id, crf_id, cnv_id;
    char        fw_name[64];

    /* firmware */
    const uint8_t *fw_data;
    size_t      fw_size;
    struct iwl_fw fw;
    bool        fw_parsed;

    /* DMA memory: every block the card may touch */
    struct iwl_dma dma_records[IWL_DMA_RECORDS];
    size_t      dma_pages;      /* pages held now                        */
    struct iwl_dma ctxt_info;
    struct iwl_dma fw_sections[3 * IWL_FW_MAX_SECTIONS];
    unsigned    fw_section_count;
    unsigned    paging_first;   /* fw_sections[paging_first..] stay      */

    /* RX */
    struct iwl_dma rx_free;     /* free buffer descriptors (le64)        */
    struct iwl_dma rx_used;     /* used descriptors (le32)               */
    struct iwl_dma rx_status;   /* where the card writes its index       */
    struct iwl_dma rx_buffers;  /* IWL_RX_BUFFERS * 4 KB                 */
    unsigned    rx_read;        /* next used descriptor to look at       */
    unsigned    rx_write;       /* next free descriptor to fill          */
    unsigned    rx_visible;     /* free descriptors before this one have
                                 * been announced to the card (its index) */
    /* Which buffers the card owns (bit b: buffer b, id b + 1): set when
     * the card is told of a free descriptor naming it, cleared when a
     * used descriptor gives it back. The firmware's own word is never
     * trusted for this: a used descriptor naming a buffer the card does
     * not own (twice, or never given) is a firmware error. */
    uint64_t    rx_owned[IWL_RX_BUFFERS / 64];
    uint16_t    rx_free_id[IWL_RX_BUFFERS];     /* our copy of each free descriptor's id */

    /* TX */
    struct iwl_txq cmdq;
    struct iwl_txq mgmtq, dataq;

    /* host commands */
    bool        waiting;        /* for the answer to `wait_seq`          */
    uint16_t    wait_seq;
    bool        got_answer;
    uint8_t     answer[IWL_RESP_MAX];
    size_t      answer_len;
    /* a notification waited for (by command id) */
    uint16_t    wait_notif;     /* (group << 8) | cmd, 0 = none          */
    bool        got_notif;
    uint8_t     notif[IWL_RESP_MAX];
    size_t      notif_len;

    /* interrupts (iwl_trans.c, INTERRUPTS) */
    struct pci_msi msi;
    bool        irq;            /* MSI is on: the mask is armed while running */
    bool        irq_proven;     /* the ALIVE came by message              */
    uint64_t    irq_count;      /* interrupts handled (the log)           */
    /* the storm guard (K1330; iwl_trans.c, INTERRUPTS): rounds that found
     * a cause (or a message) but no work, counted per second */
    uint64_t    storm_window_ms;  /* start of the current second          */
    uint32_t    storm_empty;      /* empty rounds in it                    */
    uint64_t    storm_irq_seen;   /* irq_count at the last re-arm          */
    uint64_t    storm_retry_ms;   /* 0: interrupts used; else polled until */
    uint32_t    storm_backoff_ms; /* the next back-off (grows)             */
    uint64_t    storm_last_trip_ms;
    uint32_t    storm_trips;      /* times the guard stopped interrupts    */
    bool        storm_prev_empty; /* the last round was empty              */
    bool        storm_msi_off;    /* messages came with the mask off: the
                                     MSI itself is off until the retry    */

    /* state */
    bool        alive;
    bool        dead;           /* a firmware error: needs a restart     */
    bool        rfkill;         /* K1194: the radio switch is off: no host
                                   command is sent (as Linux refuses them
                                   with -ERFKILL) until the next start   */
    bool        fw_error;       /* ... asked for; done on the next poll  */
    /* 0, or the enum iommu_stop_reason the IOMMU stopped the card's DMA
     * for (atomic; iwl_iommu_stopped, K1050): given up for this boot, no
     * restart, no start. */
    int         iommu_stop;
    bool        iommu_stop_seen;    /* op_poll told the station layer    */
    struct iwl_restart_log restarts;
    unsigned    restarts_total; /* since boot, for the log               */
    uint32_t    lmac_error_table, umac_error_table;
    uint32_t    ucode_major, ucode_minor;

    /* NVM / regulatory */
    uint8_t     mac[6];
    uint32_t    tx_ant, rx_ant;
    bool        band_2ghz, band_5ghz;
    uint32_t    channel_flags[64];      /* by index into iwl_channels[]  */
    unsigned    channel_count;
    char        country[3];

    /* the radio's contexts in the firmware */
    bool        mac_added, link_added, phy_added, sta_added;
    bool        link_active;
    /* K399: the firmware chooses the data frames' rate (TLC_MNG_CONFIG
     * accepted after association), and the radio may doze (power save
     * on: DEVICE_POWER and MAC_PM_POWER_TABLE). Both forgotten with the
     * station (op_leave) and with the firmware (iwl_forget_contexts). */
    bool        tlc;
    bool        ps_on;
    unsigned    phy_channel;
    bool        scanning;
    struct wifi_bss bss;            /* the network joined               */
    uint32_t    missed_beacons;
    bool        beacon_warned;  /* said once per bad spell              */

    /* Tests only (d->test): answers the commands of iwl_mvm.c instead of
     * the card - fills d->answer / answer_len, returns 0 or an error. */
    int       (*test_cmd)(struct iwl *d, uint8_t group, uint8_t id, const void *data,
                          size_t length);

    /* counters for the log */
    uint64_t    rx_frames, tx_frames, tx_failed;
    unsigned    tx_stalls;      /* restarts asked by the TX watchdog     */
    unsigned    tx_stale_acks;  /* late TX responses/flushes ignored     */

    struct wifi_hw hw;
};

/* iwl_trans.c */
uint32_t iwl_read32(struct iwl *d, uint32_t reg);
void     iwl_write32(struct iwl *d, uint32_t reg, uint32_t value);
void     iwl_set_bits(struct iwl *d, uint32_t reg, uint32_t bits);
void     iwl_clear_bits(struct iwl *d, uint32_t reg, uint32_t bits);
bool     iwl_poll(struct iwl *d, uint32_t reg, uint32_t mask, uint32_t value, uint32_t timeout_us);
bool     iwl_grab_nic(struct iwl *d);
void     iwl_release_nic(struct iwl *d);
uint32_t iwl_read_prph(struct iwl *d, uint32_t addr);       /* NIC grabbed */
void     iwl_write_prph(struct iwl *d, uint32_t addr, uint32_t value);

bool     iwl_dma_alloc(struct iwl *d, struct iwl_dma *dma, size_t bytes, const char *what);
void     iwl_dma_free(struct iwl *d, struct iwl_dma *dma);
bool     iwl_dma_check(const struct iwl *d, phys_addr_t phys, size_t length);

int      iwl_trans_wake(struct iwl *d, char *why, size_t why_size);
void     iwl_trans_identify(struct iwl *d);
int      iwl_trans_start_fw(struct iwl *d, char *why, size_t why_size);
/* Stop the card's DMA and give back its memory. False when the card did
 * not confirm its DMA stopped: then the memory is kept, never reused, and
 * bus mastering is off (see abandon_dma). */
bool     iwl_trans_stop(struct iwl *d);
void     iwl_trans_free(struct iwl *d);
void     iwl_trans_dump_error(struct iwl *d);
/* A firmware error seen in CSR_INT (`during` says where): dump the error
 * logs, mark the device dead, ask for a restart. Only marks: the restart
 * runs from the wifi thread's next poll (iwl_restart_device), never inside
 * the command or wait that saw the error. */
void     iwl_trans_fw_error(struct iwl *d, uint32_t inta, const char *during);
/* The firmware broke the transport's rules (an answer for a command slot
 * not in flight, a used RX buffer the card did not own, a command never
 * answered): the same as a firmware error - logged with `what`, the
 * device marked dead, a restart asked for. Does nothing if already dead. */
void     iwl_trans_firmware_fault(struct iwl *d, const char *what);
/* Interrupts: set up MSI for the card (probe; false: polled), arm the
 * mask after a poll (and kick again if a cause is already waiting), and
 * the poll's first step - read CSR_INT, acknowledge it and the DMA
 * causes; returns what was read (0xFFFFFFFF: the card is gone).
 * iwl_irq_rearm is told whether the round did any work (`worked`) and
 * the time: the storm guard (K1330; iwl_trans.c, INTERRUPTS) stops
 * arming the mask, and the card is polled, when rounds keep finding a
 * cause but nothing to do, and tries interrupts again after a back-off. */
#define IWL_STORM_EMPTY_ROUNDS   2000   /* empty rounds in one second     */
#define IWL_STORM_WINDOW_MS      1000
#define IWL_STORM_BACKOFF_MS     10000  /* the first back-off, doubled ... */
#define IWL_STORM_BACKOFF_MAX_MS 600000 /* ... up to 10 minutes            */
#define IWL_STORM_FORGET_MS      3600000 /* last trip an hour ago: 10 s    */
#define IWL_STORM_MASKED_MESSAGES 1000  /* while polled, mask off: MSI off */
bool     iwl_irq_setup(struct iwl *d);
void     iwl_irq_rearm(struct iwl *d, bool worked, uint64_t now_ms);
uint32_t iwl_irq_ack(struct iwl *d);

/* Send a host command; with `answer`, wait for its answer (up to
 * `timeout_ms`) and leave it in d->answer. 0 or an error. */
int      iwl_send_cmd(struct iwl *d, uint8_t group, uint8_t id, uint8_t version,
                      const void *data, size_t length, bool answer, uint32_t timeout_ms);
/* Wait for a notification (group, id): 0 with it in d->notif, or an error. */
int      iwl_wait_notif(struct iwl *d, uint8_t group, uint8_t id, uint32_t timeout_ms);
/* Look at the RX queue and hand everything that arrived to iwl_rx_packet.
 * Returns how many RX buffers it took (0: nothing had arrived). */
unsigned iwl_rx_poll(struct iwl *d);
/* The firmware is done with the frames before index `ssn` (a TX response,
 * a flush's answer): `read` moves up to it, and the queue's progress time
 * to `now_ms` if it moved (IWL_RECLAIM_DONE). Only an ssn in [read, write]
 * is believed (K1058b) - before, `read` ran up to `write`, handing out
 * slots the card might still be fetching. An ssn just behind `read`, in
 * slots already given back (`freed`), is a late answer - a TX response
 * that comes after a flush's answer already moved `read` on - and is
 * IWL_RECLAIM_STALE: nothing changes, the caller counts it (Linux's
 * iwl_txq_reclaim only logs, too). Anything else names a slot never sent
 * (beyond `write`): IWL_RECLAIM_BAD, a firmware error for the caller.
 * Slot numbers are mod `slots`, so once a queue has gone round, every
 * slot outside [read, write] is a given-back one and reads as stale; a
 * firmware that really lost its place then stops making progress and the
 * TX watchdog below restarts it. */
enum iwl_reclaim { IWL_RECLAIM_DONE, IWL_RECLAIM_STALE, IWL_RECLAIM_BAD };
enum iwl_reclaim iwl_txq_reclaim(struct iwl_txq *q, unsigned ssn, uint64_t now_ms);
/* The stalled-TX watchdog (K1058), on the wifi thread's poll: a data
 * queue with frames waiting that has not moved on for IWL_TX_STALL_MS is
 * a firmware that stopped answering without crashing - it is marked for
 * a restart (iwl_trans_firmware_fault, so the restart limits apply), and
 * the reason logged. True if it did. */
#define IWL_TX_STALL_MS 2500u
bool     iwl_tx_watchdog(struct iwl *d, uint64_t now_ms);
int      iwl_txq_alloc(struct iwl *d, struct iwl_txq *q, unsigned slots, const char *what);
void     iwl_txq_free(struct iwl *d, struct iwl_txq *q);
int      iwl_tx_frame(struct iwl *d, struct iwl_txq *q, const uint8_t *frame, size_t length,
                      uint32_t rate_n_flags, uint32_t tx_flags);

/* iwl_mvm.c: one packet from the card (not an answer being waited for). */
void     iwl_rx_packet(struct iwl *d, const uint8_t *pkt, size_t length);
int      iwl_mvm_init(struct iwl *d, char *why, size_t why_size);
extern const struct wifi_hw_ops iwl_wifi_ops;

/* iwl_pcie.c: the whole device. Start: wake, firmware, start-up
 * conversation (0 or an error, the reason given to the station layer).
 * Stop: DMA stopped, memory back, firmware contexts forgotten; false as
 * iwl_trans_stop. Restart (after iwl_trans_fw_error, on the wifi thread):
 * 0 when the card runs again; -EBUSY when the limit is reached or the
 * card could not be stopped cleanly, -errno when the new start failed -
 * in every case the station layer is told the connection was lost. */
int      iwl_start_device(struct iwl *d);
bool     iwl_stop_device(struct iwl *d);
int      iwl_restart_device(struct iwl *d);

/* Pure helpers (tested in iwl_test.c). */
void     iwl_build_tfd(uint8_t *tfd, const phys_addr_t *addr, const uint16_t *len, unsigned n);
uint16_t iwl_bc_entry(size_t length, unsigned num_tbs);
/* Walk the packets in one RX buffer, calling fn for each; returns how many. */
unsigned iwl_rx_walk(const uint8_t *buffer, size_t size,
                     void (*fn)(void *ctx, const uint8_t *pkt, size_t length), void *ctx);
/* Hand every packet of one received buffer to the transport (answers to
 * commands, waited-for notifications) and to iwl_rx_packet: what
 * iwl_rx_poll does with each buffer. Exposed for the tests and fuzzer. */
void     iwl_rx_buffer(struct iwl *d, const uint8_t *buffer, size_t size);
/* Is command slot `idx` (0..255) in flight on `q`: in [read, write)? */
bool     iwl_txq_in_flight(const struct iwl_txq *q, unsigned idx);
/* Tests and the fuzzer (iwl_trans.c): set up the RX bookkeeping on
 * memory the caller owns, as rx_alloc does for DMA memory. */
void     iwl_rx_init_state(struct iwl *d);
/* Is this 802.11 data frame EAPOL (the key handshake), whatever its
 * header's length (QoS, four addresses)? */
bool     iwl_frame_is_eapol(const uint8_t *frame, size_t length);
/* NVM_GET_INFO and MCC_UPDATE answers (iwl_mvm.c); exposed for the fuzzer. */
int      iwl_parse_nvm(struct iwl *d, const uint8_t *p, size_t n);
void     iwl_parse_mcc(struct iwl *d, const uint8_t *p, size_t n);
/* The UMAC scan request (version 15, 1940 bytes): ssid NULL/empty for
 * any network; passive = listen only. Returns its length. */
size_t   iwl_build_scan(uint8_t *out, const uint8_t mac[6], const uint32_t *channel_flags,
                        const uint8_t *ssid, size_t ssid_len, bool passive, bool associated,
                        unsigned *channels);
/* While connected the scan leaves the AP's channel at most this long at
 * a time and comes back for this long (time units of 1.024 ms). */
#define IWL_SCAN_MAX_OUT_TU       120
#define IWL_SCAN_SUSPEND_TU       30
/* Leaving (iwl_mvm.c, K170): TXPATH_FLUSH (version 2) and the
 * SCD_QUEUE_CONFIG "remove" (version 3), as sent. */
#define IWL_FLUSH_SIZE            8
#define IWL_QUEUE_REMOVE_SIZE     12
size_t   iwl_build_flush(uint8_t *out, unsigned sta_id, uint16_t tid_mask);
size_t   iwl_build_queue_remove(uint8_t *out, unsigned sta_id, unsigned tid);
/* A MISSED_BEACONS_NOTIFICATION's two counts, judged as Linux does. */
enum iwl_beacon_verdict {
    IWL_BEACONS_FINE,
    IWL_BEACONS_WARN,           /* more than 8 with nothing heard: said in the log   */
    IWL_BEACONS_STILL_HEARD,    /* 19 in a row, but the AP's frames still come: stay */
    IWL_BEACONS_LOST,           /* 19 in a row and 4 with nothing heard: lost        */
};
enum iwl_beacon_verdict iwl_missed_beacons_verdict(uint32_t in_row, uint32_t since_rx);
/* LINK_CONFIG (version 1): the modify-mask bits, the builder (bss NULL:
 * ids and address only) and the steps a join takes (iwl_mvm.c). */
#define IWL_LINK_CONFIG_SIZE      208
#define IWL_LINK_MODIFY_ACTIVE    (1u << 0)
#define IWL_LINK_MODIFY_RATES     (1u << 1)
#define IWL_LINK_MODIFY_PROTECT   (1u << 2)
#define IWL_LINK_MODIFY_QOS       (1u << 3)
#define IWL_LINK_MODIFY_BEACON    (1u << 4)
size_t   iwl_build_link_config(uint8_t *out, uint32_t action, uint32_t modify, bool active,
                               uint32_t phy_id, const uint8_t mac[6], const struct wifi_bss *bss);
struct iwl_link_step { uint32_t modify; bool active; };
#define IWL_JOIN_LINK_STEPS 3
extern const struct iwl_link_step iwl_join_link_steps[IWL_JOIN_LINK_STEPS];
/*
 * Power saving (K399; iwl_mvm.c, POWER SAVING). DEVICE_POWER (0x77,
 * version 7: 4 bytes) and MAC_PM_POWER_TABLE (0xA9: version 3 is 20
 * bytes, versions 1-2 are 40) as sent: `ps` on lets the radio doze
 * between beacons while associated with `bss` (its beacon interval and
 * DTIM period set the keep-alive). Builders, tested in iwl_test.c.
 */
#define IWL_DEVICE_POWER_SIZE     4
#define IWL_MAC_POWER_SIZE_V3     20
#define IWL_MAC_POWER_SIZE_V2     40
#define IWL_POWER_FLAGS_SAVE_ENA  (1u << 0)
#define IWL_POWER_FLAGS_PM_ENA    (1u << 1)
#define IWL_POWER_FLAGS_SMPS_ENA  (1u << 14)
#define IWL_PS_DATA_TIMEOUT_US    100000u   /* awake this long after traffic   */
#define IWL_PS_KEEP_ALIVE_MIN_S   25u
size_t   iwl_build_device_power(uint8_t *out, bool ps);
/* 0 for a version Kovalen has no layout for. */
size_t   iwl_build_mac_power(uint8_t *out, unsigned version, unsigned mac_id, bool ps,
                             const struct wifi_bss *bss);
/*
 * Rate selection (K399): TLC_MNG_CONFIG (data path group, 0x0F) hands the
 * choice of the data frames' rate to the firmware's rate scaling, for the
 * legacy (802.11a/b/g) rates the AP offers. Versions 0-2 (24 bytes), 3
 * (28), 4 (28, another layout) and 6 (44) are written; 0 for any other.
 * iwl_legacy_rates: the firmware's bitmap of the AP's rates (bit i: rate
 * index i of 1, 2, 5.5, 11, 6, 9, 12, 18, 24, 36, 48, 54 Mb/s), CCK left
 * out on 5 GHz; 0 when the AP named none Kovalen knows.
 */
#define IWL_TLC_SIZE_MAX          44
uint16_t iwl_legacy_rates(const struct wifi_bss *bss);
size_t   iwl_build_tlc_config(uint8_t *out, unsigned version, unsigned sta_id, unsigned phy_id,
                              uint32_t tx_ant, uint16_t rates);
/* One frame's TX rate and flags (op_tx): `tlc` when the firmware's rate
 * scaling is set up. The frame is at least WLAN_HDR_LEN bytes. */
#define IWL_TX_FLAG_CMD_RATE      (1u << 0)
#define IWL_TX_FLAG_ENCRYPT_DIS   (1u << 1)
#define IWL_TX_FLAG_HIGH_PRI      (1u << 2)
void     iwl_tx_rate(const uint8_t *frame, size_t length, bool b24, uint32_t tx_ant, bool tlc,
                     uint32_t *rate_n_flags, uint32_t *tx_flags);
/* A legacy rate_n_flags (format 2: TX command and TLC notification from
 * version 3) in units of 100 kb/s; 0 for one that is not a legacy rate. */
unsigned iwl_rate_100kbps(uint32_t rate_n_flags);

/* Restart limit (iwl_pcie.c): may the firmware be restarted at `now_ms`?
 * True records the restart; false (IWL_RESTART_MAX restarts already in
 * the window, or given up before) sets given_up. */
bool     iwl_restart_allowed(struct iwl_restart_log *log, uint64_t now_ms);
void     iwl_restart_log_clear(struct iwl_restart_log *log);
/* Forget everything the firmware knew (MAC, link, PHY, station, scan,
 * waits): after a stop the new firmware knows none of it. */
void     iwl_forget_contexts(struct iwl *d);
/* Tests (iwl_pcie.c, K1050): a card on RAM "registers" whose DMA the
 * IOMMU stopped is not started again (NULL, or what went wrong). */
const char *iwl_test_iommu_stop(volatile uint8_t *regs);
/* Tests (iwl_pcie.c): the firmware load on RAM "registers". */
const char *iwl_test_boot(volatile uint8_t *regs, const struct iwl_fw *fw, size_t *pages_used,
                          bool *ctxt_ok);
/* The firmware's channel list (51 entries: 1-14, 36-144, 149-181). */
extern const uint8_t iwl_channels[];
extern const unsigned iwl_channel_count;

#endif
