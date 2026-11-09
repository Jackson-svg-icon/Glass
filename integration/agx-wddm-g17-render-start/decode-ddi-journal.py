#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Decode AgxwG17DdiJournal, the J813 G17 render adapter's DDI journal.

Input (one argument, or stdin):
  - the raw REG_BINARY bytes (1616 bytes);
  - a .reg export containing "AgxwG17DdiJournal"=hex:...;
  - `reg query ... /v AgxwG17DdiJournal` output, or a bare hex string.

Layout: struct agxw_g17_ddi_journal in drivers/AppleAgxWddm/core/agxw_g17_boot.h.
Entry meanings: integration/agx-wddm-g17-render-start/FAILURE-MODEL.md.
Exit status: 0 decoded, 2 unreadable or not a journal.
"""
import argparse
import json
import re
import struct
import sys

MAGIC = 0x44373147  # 'G17D'
VERSION = 1
HEADER = "<6I2i12I"
ENTRY = "<IHHiIQ"
CAPACITY = 64
SIZE = struct.calcsize(HEADER) + CAPACITY * struct.calcsize(ENTRY)
STATUS_NONE = 0x7FFFFFFF

HEADER_FIELDS = ("magic", "version", "size", "capacity", "total", "lost", "sync_first",
                 "sync_last", "sync_ok", "sync_fail", "dpc_true", "dpc_false", "notified",
                 "faults", "inflight", "shadow_live", "shadow_leases", "flush_tlb", "root_bits",
                 "persisted")
DDI = {1: "START", 2: "QUERY_SEGMENT", 3: "CREATE_DEVICE", 4: "DESTROY_DEVICE",
       5: "CREATE_CONTEXT", 6: "DESTROY_CONTEXT", 7: "CREATE_ALLOCATION", 8: "BUILD_PAGING",
       9: "SET_ROOT", 10: "SUBMIT", 11: "JOB_OPEN", 12: "JOB_SUBMIT", 13: "SERVICE",
       14: "NOTIFY", 15: "RESET", 16: "RESTART", 17: "CREATE_PROCESS", 18: "QUERY_ADAPTER_INFO"}
REASON = {0: "OK", 1: "NOT_READY", 2: "ARGUMENT", 3: "CONTEXT_RANGE", 4: "ALLOCATION",
          5: "PUBLISH_FAILED", 6: "VM_NOT_PUBLISHED", 7: "DMA_FETCH", 8: "CMD_HEADER",
          9: "CMD_TYPE", 10: "SHADOW_PRESENT", 11: "JOB_OPEN_FAILED",
          12: "JOB_SUBMIT_REFUSED", 13: "JOB_FAULTED", 14: "NOTIFY_FAILED", 15: "LOST",
          16: "SECOND_CONTEXT", 17: "PRIVATE_MAPPING_LOST", 18: "ROOT_STALE",
          19: "PLAN_REFUSED", 20: "SHADOW_LEASE", 21: "RETAINED", 22: "QUEUE_FULL",
          23: "PRIVATE_DATA", 24: "CONTEXT", 25: "TIMEOUT", 26: "DRIVER_RANGE_SKIP",
          27: "REASSERTED", 28: "RESERVATION", 29: "REDIRECTED", 30: "DESTROY_BUSY",
          31: "PARTIAL_LEAF", 32: "JOB_POOL", 33: "FENCE_REFUSED", 34: "STALL",
          35: "HANDOFF", 36: "SCRUB", 37: "BINDING"}
# BINDING mode (enum agxw_g17_binding_mode).
BINDING_MODE = {1: "scrub_enforced", 2: "unsafe_no_scrub"}
# FENCE_REFUSED status (enum agxw_g17_fence_refusal) and what detail's high word is.
FENCE_REFUSAL = {1: ("STALE", "last_completed"), 2: ("REPEATED", "newest_accepted"),
                 3: ("HELD", "behind_g17_fence"), 4: ("SUBSUMED", "last_completed")}
# Job core results (agxw_g17_job.h) and boot core results (agxw_g17_boot.h).
JOB = {0: "OK", -1: "ERR_ARGUMENT", -2: "ERR_STATE", -3: "ERR_BUNDLE", -4: "ERR_ALLOCATION",
       -5: "ERR_MAPPING", -6: "ERR_TRANSLATE", -7: "ERR_ENCODE", -8: "ERR_BUSY",
       -9: "ERR_TIMEOUT", -10: "ERR_FIRMWARE", -11: "ERR_ORACLE", -12: "ERR_OUTPUT_HASH"}
BOOT = {0: "OK", -1: "ERR_ARGUMENT", -2: "ERR_STATE", -6: "ERR_UAT", -11: "ERR_CRASHED",
        -14: "ERR_REPORT", -15: "ERR_BUSY"}
STAGES = ["NONE", "ADMIT", "BUNDLE", "USER_VM", "USER_PAGES", "TRANSLATE", "CONTEXT", "USC",
          "PARAMETER_BUFFER", "TARGET", "COMPUTE_STORAGE", "VALIDATE", "JOB_GRAPH", "QUEUES",
          "ATTACH", "INSTALL", "INSTALL_POLL", "PUBLISH", "DRAW_POLL", "READBACK", "ORACLE",
          "DONE"]
# A9 (agxw_g17_ddi_stall_status / _detail): SERVICE / STALL, and the first
# service pass after a job's JOB_SUBMIT (SERVICE / OK with a nonzero status;
# a retirement's SERVICE / OK status is 0).
SERVICE_RESULT = {0: "IDLE", 1: "PENDING", 2: "RETIRED", 15: "UNSERVICED"}
PHASES = {0: "NONE", 1: "TA", 2: "DRAW"}


def is_stall(ddi, reason, status):
    return ddi == 13 and (reason == 34 or (reason == 0 and status != 0))


def stall_fields(reason, status, where, detail):
    s = status & 0xFFFFFFFF
    stage = (detail >> 11) & 0x1F
    return {
        "kind": "STALL" if reason == 34 else "FIRST_PASS",
        "fence_lo16": where >> 16,
        "elapsed_ms": s >> 16,
        "last_service": SERVICE_RESULT.get((s >> 12) & 0xF, str((s >> 12) & 0xF)),
        "passes": s & 0xFFF,
        "outer": [(detail >> (56 - 8 * i)) & 0xFF for i in range(3)],
        "inner": [(detail >> (36 - 4 * i)) & 0xF for i in range(6)],
        "stage": STAGES[stage] if stage < len(STAGES) else str(stage),
        "phase": PHASES.get((detail >> 9) & 3, str((detail >> 9) & 3)),
        "faulted": (detail >> 8) & 1,
        "ta_stamp": (detail >> 7) & 1,
        "fragment_stamp": (detail >> 6) & 1,
        "ta_end": (detail >> 5) & 1,
        "completed": (detail >> 3) & 3,
        "linked": (detail >> 2) & 1,
        "signalled": detail & 3,
    }


def stall_text(fields):
    f = fields
    return (("first_pass " if f["kind"] == "FIRST_PASS" else "") +
            f"fence_lo16={f['fence_lo16']} elapsed_ms={f['elapsed_ms']} "
            f"last_service={f['last_service']} passes={f['passes']} stage={f['stage']} "
            f"phase={f['phase']} outer={','.join(map(str, f['outer']))} "
            f"inner={','.join(map(str, f['inner'][:3]))}/{','.join(map(str, f['inner'][3:]))} "
            f"ta_stamp={f['ta_stamp']} fragment_stamp={f['fragment_stamp']} "
            f"ta_end={f['ta_end']} completed={f['completed']} linked={f['linked']} "
            f"signalled_q10_q11={f['signalled'] & 1}{f['signalled'] >> 1} faulted={f['faulted']}")


def read_input(arg):
    raw = open(arg, "rb").read() if arg and arg != "-" else sys.stdin.buffer.read()
    if len(raw) == SIZE and raw[:4] == struct.pack("<I", MAGIC):
        return raw
    text = raw.decode("utf-16") if raw[:2] in (b"\xff\xfe", b"\xfe\xff") else \
        raw.decode("latin-1")
    match = re.search(r'"?AgxwG17DdiJournal"?\s*=\s*hex:([0-9a-fA-F,\\\s]+)', text)
    if match:
        hexdigits = re.sub(r"[^0-9a-fA-F]", "", match.group(1))
    else:
        match = re.search(r"REG_BINARY\s+([0-9a-fA-F]+)", text)
        hexdigits = match.group(1) if match else re.sub(r"\s", "", text)
    try:
        return bytes.fromhex(hexdigits)
    except ValueError:
        return b""


def status_name(ddi, reason, status):
    if is_stall(ddi, reason, status):  # A9: the last service result for the head
        return SERVICE_RESULT.get((status >> 12) & 0xF, str((status >> 12) & 0xF))
    if reason == 33:
        return FENCE_REFUSAL.get(status, (str(status),))[0]
    if reason == 32:  # an NTSTATUS (the prewarm's), 0x00000103 = still pending
        return f"0x{status & 0xFFFFFFFF:08x}"
    if ddi in (11, 12, 13) and reason != 0:
        return JOB.get(status, str(status))
    if ddi in (3, 4, 9) and -32 < status < 0:
        return "boot " + BOOT.get(status, str(status))
    if ddi == 10 and reason == 7:
        return f"dma_copy {status}"
    return f"0x{status & 0xFFFFFFFF:08x}"


def detail_text(ddi, reason, detail, status=0, where=0):
    va42 = detail & 0x3FFFFFFFFFF
    if is_stall(ddi, reason, status):  # A9: how far the oldest unreported fence got
        return stall_text(stall_fields(reason, status, where, detail))
    if reason == 33:  # A8: nothing was sent to dxgkrnl
        label = FENCE_REFUSAL.get(status, (None, "reference"))[1]
        return f"fence={detail & 0xFFFFFFFF} {label}={detail >> 32}"
    if reason == 32 and ddi == 11:  # A7: this open's pool use
        return (f"pool_hits={detail >> 56} live_allocations={(detail >> 48) & 0xFF} "
                f"live_us={detail & 0xFFFFFFFFFFFF}")
    if reason == 32:  # A7: one prewarm pass ended
        pages = (detail >> 32) & 0xFFFF
        return (f"prewarm_pass={detail >> 56} blocks={(detail >> 48) & 0xFF} "
                f"bytes=0x{pages << 14:x} elapsed_us={detail & 0xFFFFFFFF}")
    if reason == 31:  # a 4 KiB leaf update not whole 16 KiB groups, invalidated (where = StartIndex)
        return (f"first_va=0x{va42:x} entries={(detail >> 42) & 0x7FF} "
                f"valid={(detail >> 53) & 0x7FF}")
    if reason == 26:  # F1b: VidMm leaf writes kept out of the driver range
        return (f"first_va=0x{va42:x} skipped={(detail >> 42) & 0x7FF} "
                f"valid_skipped={(detail >> 53) & 0x7FF}")
    if reason == 27:  # F1c/F1d
        return f"objects_reasserted={detail >> 32} pages_checked={detail & 0xFFFFFFFF}"
    if reason == 17:  # F1d: driver mapping still wrong after one re-assert
        return f"first_bad_va=0x{va42:x} mismatched_pages={detail >> 42}"
    if reason == 28 or ddi == 17:  # F1a
        return f"reserved_base=0x{detail:x}"
    if reason == 30:  # F3
        return f"pending={detail >> 32} inflight_fence={detail & 0xFFFFFFFF}"
    if reason == 35 and ddi == 3:  # A11: a retained job taken over with its slot
        return f"retained_record={detail >> 32} generation={detail & 0xFFFFFFFF}"
    if reason == 35 and status == 0:  # A11: the rebind at the first submit
        return (f"driver_objects={detail >> 48} handoffs={(detail >> 32) & 0xFFFF} "
                f"elapsed_us={detail & 0xFFFFFFFF}")
    if reason == 35:  # A11: refused; job->handoff_detail (VA, or check)
        return f"handoff_detail=0x{detail:x}"
    if reason == 36 and status == 0:  # A12: the retained job's objects scrubbed
        pages = detail >> 32
        return f"pages={pages} bytes={pages * 0x4000} elapsed_us={detail & 0xFFFFFFFF}"
    if reason == 36:  # A12: refused; job->scrub_detail
        return f"scrub_detail=0x{detail:x}"
    if reason == 37:  # A12: the device holding the boot's job
        mode = (detail >> 40) & 0xFF
        return (f"ordinal={detail >> 48} mode={BINDING_MODE.get(mode, mode)} "
                f"generations_used={(detail >> 20) & 0xFFFFF} job_generation={detail & 0xFFFFF}")
    if ddi == 4 and reason == 21:
        return f"destroy_action=0x{detail >> 32:x} retained_slot={detail & 0xFFFFFFFF}"
    if ddi == 5 and (detail >> 56) in (1, 2):  # F4: context private detail
        return (f"usc_exec_base=0x{detail & 0xFFFFFFFFFFFFFF:x}" if detail >> 56 == 1
                else f"short_blob_bytes={detail & 0xFFFFFFFF}")
    if ddi == 1:
        return (f"root_bits={detail & 0xFFFF} idle_service_ms={(detail >> 16) & 0xFFFF} "
                f"split_us={detail >> 32}")
    if ddi == 2:
        return f"segments={detail & 0xFF} aperture_bytes=0x{detail >> 8:x}"
    if ddi in (4, 9) and detail:
        return (f"ttb=0x{detail:x} root=0x{detail & 0xFFFFFFFFFFFC:x} "
                f"ctx={detail >> 48} valid={detail & 1}")
    if ddi == 11 and reason == 0:
        return (f"driver_objects={detail >> 48} allocations={(detail >> 32) & 0xFFFF} "
                f"elapsed_us={detail & 0xFFFFFFFF}")
    if ddi == 11:
        stage = detail >> 56
        return (f"failed_stage={STAGES[stage] if stage < len(STAGES) else stage} "
                f"job_detail=0x{(detail >> 32) & 0xFFFFFF:x} elapsed_us={detail & 0xFFFFFFFF}")
    if ddi in (12, 13) and reason == 13:
        stage = detail >> 32
        tag = "IDLE" if stage == 0x49444C45 else (STAGES[stage] if stage < len(STAGES)
                                                  else stage)
        return f"failed_stage={tag} fence/polls={detail & 0xFFFFFFFF}"
    if ddi in (12, 13):
        return f"generation={detail >> 32} fence={detail & 0xFFFFFFFF}"
    if ddi == 14:
        return f"dpc_queued={detail >> 32} fence={detail & 0xFFFFFFFF}"
    if ddi in (15, 16):
        return f"outstanding={detail & 0xFFFFFFFF} lost={detail >> 32}"
    if ddi == 7:
        return f"alloc_flags=0x{detail & 0xFFFFFFFF:x} bytes=0x{detail >> 32:x}"
    return f"0x{detail:x}"


def decode(blob):
    if len(blob) < struct.calcsize(HEADER):
        raise ValueError(f"{len(blob)} bytes: too short for a journal")
    header = dict(zip(HEADER_FIELDS, struct.unpack_from(HEADER, blob)))
    if header["magic"] != MAGIC or header["version"] != VERSION or header["size"] != SIZE or \
            header["capacity"] != CAPACITY or len(blob) != SIZE:
        raise ValueError(f"not a v{VERSION} AgxwG17DdiJournal: magic=0x{header['magic']:08x} "
                         f"version={header['version']} size={header['size']} "
                         f"bytes={len(blob)}")
    entries = []
    total = header["total"]
    for seq in range(max(0, total - CAPACITY), total):
        off = struct.calcsize(HEADER) + (seq % CAPACITY) * struct.calcsize(ENTRY)
        e_seq, ddi, reason, status, where, detail = struct.unpack_from(ENTRY, blob, off)
        if e_seq != seq:
            raise ValueError(f"ring slot {seq % CAPACITY} holds seq {e_seq}, expected {seq}")
        entry = {
            "seq": seq, "ddi": DDI.get(ddi, str(ddi)), "reason": REASON.get(reason, str(reason)),
            "status": status, "status_text": status_name(ddi, reason, status),
            "vm": where & 0xFF, "ctx": (where >> 8) & 0xFF, "context": where >> 16,
            "detail": detail, "detail_text": detail_text(ddi, reason, detail, status, where)}
        if is_stall(ddi, reason, status):
            entry["stall"] = stall_fields(reason, status, where, detail)
        entries.append(entry)
    for key in ("sync_first", "sync_last"):
        header[key + "_text"] = "none" if header[key] == STATUS_NONE else \
            f"0x{header[key] & 0xFFFFFFFF:08x}"
    return {"header": header, "entries": entries}


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("input", nargs="?", default="-")
    parser.add_argument("--json", action="store_true", help="machine-readable output")
    args = parser.parse_args()
    try:
        result = decode(read_input(args.input))
    except (OSError, ValueError) as error:
        print(f"decode-ddi-journal: {error}", file=sys.stderr)
        return 2
    if args.json:
        print(json.dumps(result, indent=2))
        return 0
    h = result["header"]
    print(f"journal: {h['total']} entries recorded ({len(result['entries'])} kept), "
          f"persisted {h['persisted']}x before this copy, lost={h['lost']}")
    print(f"scheduler callbacks (S5): SynchronizeExecution first={h['sync_first_text']} "
          f"last={h['sync_last_text']} ok={h['sync_ok']} fail={h['sync_fail']}; "
          f"QueueDpc true={h['dpc_true']} false={h['dpc_false']}")
    print(f"fences: notified={h['notified']} faults={h['faults']} inflight={h['inflight']}; "
          f"shadows live={h['shadow_live']} leased={h['shadow_leases']}; "
          f"flush_tlb={h['flush_tlb']} root_bits={h['root_bits']}")
    for e in result["entries"]:
        print(f"{e['seq']:6d} {e['ddi']:<17} {e['reason']:<20} {e['status_text']:<18} "
              f"vm={e['vm']} ctx={e['ctx']} context={e['context']} {e['detail_text']}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
