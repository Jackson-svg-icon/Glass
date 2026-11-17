/* SPDX-License-Identifier: MIT */
#ifndef AGXW_J813_ADMISSION_H
#define AGXW_J813_ADMISSION_H
/*
 * Stage E: per-blocker admission of the J813 unified (AURA8171) FULL start
 * with no GPU producer (integration/j813-unified-display/FULL-NO-PRODUCER-
 * FAILURES.md). WDK-free. Each blocker's admission is its own function with
 * its own reason code, so a later correction touches one place:
 *   primary (1)   agxw_j813_admit_primary
 *   GPU lease (2) agxw_j813_admit_gpu_lease
 *   cadence (4)   agxw_j813_admit_cadence
 * Nothing here reads or consumes a registry value; the caller passes what it
 * read. Unarmed, an unknown arm value, a missing or unaccepted DCP session
 * arm, or any blocker not admitted gives mode NONE (refuse as before).
 */
#include <stdint.h>

#if defined(__cplusplus)
extern "C" {
#endif

#define AGXW_J813_UNIFIED_ARM UINT32_C(0x4a313355) /* 'J13U', AgxwJ813UnifiedArm */
#define AGXW_J813_BLOCK_PRIMARY 1u
#define AGXW_J813_BLOCK_GPU_LEASE 2u
#define AGXW_J813_BLOCK_CADENCE 4u
#define AGXW_J813_BLOCKS_ALL 7u

enum agxw_j813_mode {
    AGXW_J813_MODE_NONE = 0,
    AGXW_J813_MODE_FULL_NO_PRODUCER = 1 /* G17 firmware, then display; no GPU producer */
};

/* Why the mode is NONE (0 when admitted). */
enum agxw_j813_refusal {
    AGXW_J813_REFUSE_NOT_ARMED = 1,     /* no AgxwJ813UnifiedArm */
    AGXW_J813_REFUSE_UNKNOWN_MODE = 2,  /* AgxwJ813UnifiedArm holds another value */
    AGXW_J813_REFUSE_DCP_ARM = 3,       /* Parameters\J813DcpSessionArm absent or not accepted */
    AGXW_J813_REFUSE_BLOCKER = 4,       /* a blocker was not admitted (blocked_after != 0) */
    AGXW_J813_REFUSE_RESOURCES = 5      /* the resource admission failed first */
};

/* One reason per blocker, admitted or not. */
enum agxw_j813_reason {
    AGXW_J813_REASON_NOT_IN_MODE = 1,           /* refused: not the full-no-producer mode */
    AGXW_J813_REASON_PRIMARY_STANDARD_CPU = 0x10, /* admitted: standard CPU-visible primary only */
    AGXW_J813_REASON_GPU_NO_PRODUCER = 0x20,    /* admitted: no GPU producer for the boot; the
                                                 * linked gate's version is in gpu_gate_version */
    AGXW_J813_REASON_GPU_GATE_MISSING = 0x21,   /* refused: the gate's version is not the expected one */
    AGXW_J813_REASON_CADENCE_NOMINAL_LIMIT = 0x30 /* admitted as a stated limit: nominal timer cadence */
};

struct agxw_j813_arms {
    uint32_t unified_arm;     /* driver key AgxwJ813UnifiedArm, 0 = absent */
    uint32_t dcp_session_arm; /* driver key Parameters\J813DcpSessionArm, 0 = absent */
};

struct agxw_j813_admission {
    uint32_t mode;           /* enum agxw_j813_mode */
    uint32_t blocked_before; /* AGXW_J813_BLOCKS_ALL */
    uint32_t blocked_after;  /* blockers not admitted */
    uint32_t refusal;        /* enum agxw_j813_refusal, 0 when admitted */
    uint32_t reason[3];      /* primary, GPU lease, cadence */
    uint32_t gpu_gate_version; /* agxw_j813_np_gate_version() as the GPU-lease decision read it
                                * (0 when the decision ran outside the mode) */
};

/* The display core's accepted session-arm values (AppleDisplayJ813Platform.c
 * SessionArms[]); a workflow checks the two lists are equal. */
int agxw_j813_dcp_session_arm_accepted(uint32_t value);

uint32_t agxw_j813_admit_primary(uint32_t mode, uint32_t *reason);
uint32_t agxw_j813_admit_gpu_lease(uint32_t mode, uint32_t *reason, uint32_t *gate_version);
uint32_t agxw_j813_admit_cadence(uint32_t mode, uint32_t *reason);
uint32_t agxw_j813_admit(const struct agxw_j813_arms *in, struct agxw_j813_admission *out);

/* AgxwJ813UnifiedAdmissionV2 (new registry value; V1 is unchanged).
 * Decoder: integration/j813-unified-display/decode-admission-v2.py. */
#define AGXW_J813_ADMISSION_V2_MAGIC UINT32_C(0x3233314a) /* 'J132' */
#define AGXW_J813_ADMISSION_V2_VERSION 2u
struct agxw_j813_admission_v2 {
    uint32_t magic;
    uint32_t version;
    uint32_t bytes;
    int32_t status; /* the resource admission status */
    uint32_t mode;
    uint32_t blocked_before;
    uint32_t blocked_after;
    uint32_t refusal;
    uint32_t reason[3];
    uint32_t unified_arm_seen;     /* value read, not consumed */
    uint32_t dcp_session_arm_seen; /* value read, not consumed */
    uint32_t resource_count;
    uint32_t gpu_gate_version; /* the gate version blocker 2's decision recorded ('NP01') */
};
void agxw_j813_admission_v2_fill(const struct agxw_j813_admission *a, int32_t status,
                                 uint32_t resource_count, const struct agxw_j813_arms *in,
                                 struct agxw_j813_admission_v2 *out);

/* ---- Interface for the no-GPU-producer gate (section C) and the cadence
 * check (section D); implemented on their own branches. ---- */
enum agxw_j813_np_kind {
    AGXW_J813_NP_RENDER = 0,
    AGXW_J813_NP_COMPUTE = 1,
    AGXW_J813_NP_GPU_WRITE = 2, /* a v6 primary-write declaration (counted besides its command) */
    AGXW_J813_NP_OTHER = 3,
    AGXW_J813_NP_KINDS = 4
};
#define AGXW_J813_NP_WHERE_DECLARES_WRITES 0x100u
/* Command kind from the kmd_uapi command header (little-endian u16 cmd_type
 * at offset 0 of an 8-byte header); *declares_writes from a v6 private
 * (u32 version 6 at offset 0, u32 primary_write_range_count at offset 28). */
uint32_t agxw_j813_np_classify(const uint8_t *cmd, uint32_t cmd_bytes, const uint8_t *priv,
                               uint32_t priv_bytes, uint32_t *declares_writes);

/* Blocker 4's check: the nominal period (100 ns) equals 10^10 / refresh_millihz
 * within one 100 ns step of rounding. 0 for a zero input. */
int agxw_j813_cadence_matches(uint32_t period_100ns, uint32_t refresh_millihz);

#if defined(__cplusplus)
}
#endif
#endif
