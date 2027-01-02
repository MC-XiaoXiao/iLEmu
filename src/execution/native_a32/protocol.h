/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef ILEMU_NATIVE_A32_PROTOCOL_H
#define ILEMU_NATIVE_A32_PROTOCOL_H

#include "../include/execution/kernel_entry.h"
#include <stddef.h>
#include <stdint.h>

/* Local little-endian wire format shared by the emulator and the ARM32 runner. */
#define ILEMU_A32_MAGIC UINT32_C(0x41323349)
#define ILEMU_A32_VERSION UINT32_C(2)
#define ILEMU_A32_SOCKET_FD 3
#define ILEMU_A32_ALIAS_CHANNEL_FD 4
#define ILEMU_A32_REPLY_PIPE_FD 5
#define ILEMU_A32_EXCHANGE_FD 6
/* The old names still select the backing size at host launch. Only pass
 * the new names to the child: the padded layout has the same file sizes
 * but different byte offsets. Mixed peers stay on the stream. */
#define ILEMU_A32_EXCHANGE_V4_ENV "ILEMU_A32_FRAME_EXCHANGE_V4"
#define ILEMU_A32_MAX_ASYNC_CHANNELS 8U
#define ILEMU_A32_EXCHANGE_ENV "ILEMU_A32_FRAME_EXCHANGE_V3"
#define ILEMU_A32_EXCHANGE_V5_ENV "ILEMU_A32_FRAME_EXCHANGE_V5"
#define ILEMU_A32_EXCHANGE_V5_CONTROL_ENV "ILEMU_A32_FRAME_EXCHANGE_V5_CONTROL"
#define ILEMU_A32_REPLY_PIPE_ENV "ILEMU_A32_REPLY_PIPE"
/* Only clients accepting both HELLO sizes pass this spawn option. */
#define ILEMU_A32_HELLO_V2_ENV "ILEMU_A32_HELLO_V2"
#define ILEMU_A32_MAX_READ_AHEAD 8U
#define ILEMU_A32_ALIAS_MAP_FD 0
#define ILEMU_A32_ALIAS_MIN_ADDRESS UINT32_C(0x10000)
#define ILEMU_A32_PAGE_SIZE UINT32_C(4096)
/* The fast handoff stays within the middle page. Either slot can
 * grow to a full read-ahead range plus RUN metadata on demand. */
#define ILEMU_A32_SLOT_EXTENSION (ILEMU_A32_MAX_READ_AHEAD * ILEMU_A32_PAGE_SIZE)
#define ILEMU_A32_SLOT_BYTES (ILEMU_A32_SLOT_EXTENSION + ILEMU_A32_PAGE_SIZE / 2U)
#define ILEMU_A32_MAX_HOST_LOADS 8U
#define ILEMU_A32_CANONICAL_SLOTS UINT32_C(512)
#define ILEMU_A32_MAX_CANONICAL_RANGE UINT32_C(32)
#define ILEMU_A32_CANONICAL_BYTES (ILEMU_A32_CANONICAL_SLOTS * ILEMU_A32_PAGE_SIZE)
#define ILEMU_A32_MAX_RANGE UINT32_C(1048576)
/* Two lazy file windows can share one descriptor and receipt. Each mmap2
 * remains bounded by MAX_RANGE. Copied repairs and exchange slots stay small. */
#define ILEMU_A32_MAX_IMMUTABLE_RUN (2U * ILEMU_A32_MAX_RANGE)
#define ILEMU_A32_MAX_THREADS 4U
#define ILEMU_A32_MAX_THREAD_SLOTS 576U
#define ILEMU_A32_MAX_TIMEOUT_MS UINT32_C(1000)
#define ILEMU_A32_MAX_DIRTY_PAGES UINT32_C(256)
#define ILEMU_A32_MAX_REGISTER_CALLS UINT32_C(32)
#define ILEMU_A32_RECORD_WORDS 21U
/* Codes 9..12 opt into counted vectors. Old runners reject them before
 * retiring the SVC. Old hosts continue to offer single vectors (4..7). */
static inline unsigned ilemu_a32_payload_words(unsigned code, uint32_t count)
{
    if (code == 15) // ES 1 matrix pointer, no count or transpose arguments.
        return 16;
    if (code == 13 || code == 14)
        return count == 1 ? (code == 13 ? 4U : 9U) : 0U;
    if (code >= 9) {
        // Bound the product before multiplying. No division helper in a trap.
        if (code > 12 || count > 16U)
            return 0;
        const unsigned words = (code - 8U) * count;
        return words <= 16U ? words : 0U;
    }
    return code == 8 ? 16 : code >= 4 ? code - 3 : code;
}
#define ILEMU_A32_STOP_WHEN_FULL UINT32_C(2)
#define ILEMU_A32_REGISTER_REQUIRE_R0 UINT32_C(1)
#define ILEMU_A32_MAX_SVC_COMPLETIONS UINT32_C(32)
#define ILEMU_A32_MAX_COPYOUT_COMPLETIONS UINT32_C(256)
#define ILEMU_A32_MAX_SVC_RESULTS UINT32_C(5)
#define ILEMU_A32_MAX_INLINE_PAGES UINT32_C(8)
#define ILEMU_A32_MAX_INLINE_PAGES_V2 UINT32_C(32)

/* Keep the fixed request size. The last pair carries the run-scoped guard. */
static inline void ilemu_a32_require_r0(uint32_t *words, uint32_t r0)
{
    const unsigned guard = 2 * (ILEMU_A32_MAX_REGISTER_CALLS - 1);
    for (unsigned i = 0; i < guard; i += 2)
        if (words[i])
            words[i] |= ILEMU_A32_REGISTER_REQUIRE_R0;
    words[guard] = 0;
    words[guard + 1] = r0;
}

/* ARM AL SVC always has condition 0xe. XOR the condition nibble
 * with a capture code (0..3 stack words, 4..7 float vectors, 8 mat4, 9..12 counted float vectors). Legacy runners cannot match these
 * offers. The instruction fetched from guest memory remains unchanged. */
static inline unsigned ilemu_a32_stack_words(uint32_t offered)
{
    return ((offered >> 28) ^ 0xeU) & 15U;
}

static inline int ilemu_a32_register_match(const uint32_t *words, unsigned index,
    uint32_t pc, uint32_t instruction, uint32_t r0)
{
    const unsigned guard = 2 * (ILEMU_A32_MAX_REGISTER_CALLS - 1);
    const uint32_t address = words[2 * index];
    const uint32_t tags = ILEMU_A32_REGISTER_REQUIRE_R0 | (index ? 0U : ILEMU_A32_STOP_WHEN_FULL);
    const uint32_t offered = words[2 * index + 1];
    return (address & ~tags) == pc &&
           (offered ^ (ilemu_a32_stack_words(offered) << 28)) == instruction &&
           (!(address & ILEMU_A32_REGISTER_REQUIRE_R0) ||
               (!words[guard] && words[guard + 1] == r0));
}

enum {
    ILEMU_A32_HELLO = 1,
    ILEMU_A32_MAP = 2,
    ILEMU_A32_UNMAP = 3,
    ILEMU_A32_PUSH = 4,
    ILEMU_A32_PULL = 5,
    ILEMU_A32_RUN = 6,
    ILEMU_A32_SHUTDOWN = 7,
    ILEMU_A32_PROTECT = 8,
    ILEMU_A32_RUN_GUARDED = 9,
    ILEMU_A32_RUN_INLINE = 10,
    ILEMU_A32_RESET_IMAGE = 11,
    ILEMU_A32_RUN_INLINE_BATCH = 12,
    ILEMU_A32_READ_SHADOW_INSTALL = 13,
    ILEMU_A32_READ_SHADOW_REVOKE = 14,
    ILEMU_A32_RUN_AFTER_REPAIR = 15,
    ILEMU_A32_MAP_DATA_ALIAS = 17,
    ILEMU_A32_MAP_CANONICAL_PAGE = 21,
    ILEMU_A32_RUN_INLINE_BATCH_V2 = 16,
    ILEMU_A32_PROBE_ANYWHERE_RANGE = 18,
    ILEMU_A32_FIND_ANYWHERE_RANGE = 22,
    ILEMU_A32_HOST_LOAD_LAYOUT = 23,
    ILEMU_A32_BEGIN_EXCHANGE = 24,
    ILEMU_A32_RUN_SVC_COPYOUT = 25,
    ILEMU_A32_RUN_REGISTER_CALLS = 26,
    ILEMU_A32_RUN_THREADS = 27,
    ILEMU_A32_RUN_SLOTS = 28,
    ILEMU_A32_RUN_SVC_RESULTS = 29,
    ILEMU_A32_RUN_SVC_SAMPLE = 30,
    ILEMU_A32_RUN_SVC_CLOCK = 31,
    ILEMU_A32_MAP_CANONICAL_RANGE = 32,
    ILEMU_A32_RUN_SVC_COPYOUT_EXTENDED = 33,
    ILEMU_A32_RUN_AFTER_CANONICAL = 34,
    ILEMU_A32_MAP_DATA = 35, /* Range followed by size bytes, one atomic receipt. */
    ILEMU_A32_SET_KERNEL_VIEW = 36,
    ILEMU_A32_MAP_IMMUTABLE = 37,
    ILEMU_A32_RESET_KEEP_IMMUTABLE = 38,
    ILEMU_A32_OPEN_ASYNC_CHANNEL = 39,
    ILEMU_A32_QUIESCE = 40,
    ILEMU_A32_INTERRUPT_CHANNEL = 41,
    ILEMU_A32_SET_FAST_TRAPS = 42,
};

enum IlemuA32TrampKind {
    ILEMU_A32_TRAMP_MACH_ABSOLUTE_TIME,
    ILEMU_A32_TRAMP_GETTIMEOFDAY_REG,
    ILEMU_A32_TRAMP_KDEBUG_TRACE,
    ILEMU_A32_TRAMP_KDEBUG_TRACE_10,
    ILEMU_A32_TRAMP_GETTID,
    ILEMU_A32_TRAMP_GETUID,
    ILEMU_A32_TRAMP_GETEUID,
    ILEMU_A32_TRAMP_GETGID,
    ILEMU_A32_TRAMP_GETEGID,
    ILEMU_A32_TRAMP_ISSETUGID,
    ILEMU_A32_TRAMP_MACH_ABSOLUTE_TIME_ALT,
    ILEMU_A32_TRAMP_COUNT,
};

typedef struct {
    uint32_t stub_pc;
    uint8_t kind, svc_offset, tail_offset, reserved;
} IlemuA32FastTrapSpec;

typedef struct {
    uint32_t entry_pc[ILEMU_A32_TRAMP_COUNT];
} IlemuA32TrampolineTable;

enum {
    ILEMU_A32_READ = 1,
    ILEMU_A32_WRITE = 2,
    ILEMU_A32_EXEC = 4,
    // Bits 3-4 encode mutually exclusive mirror modes. The tracked mode
    // retains its tag across a write grant to rearm the original guard.
    ILEMU_A32_WRITE_GUARD = 1U << 3,
    ILEMU_A32_PRIVATE_WRITE_GRANTED = 2U << 3,
    ILEMU_A32_TRACKED_WRITE_GUARD = 3U << 3,
};

enum {
    ILEMU_A32_CAP_VFP = 1,
    ILEMU_A32_CAP_TLS = 2,
    ILEMU_A32_CAP_SVC = 4,
    ILEMU_A32_CAP_TIMEOUT = 8,
    ILEMU_A32_CAP_WRITE_GUARDS = 16,
    ILEMU_A32_CAP_INLINE_DIRTY_PAGE = 32,
    ILEMU_A32_CAP_RESET_IMAGE = 64,
    ILEMU_A32_CAP_INLINE_DIRTY_BATCH = 128,
    ILEMU_A32_CAP_READ_SHADOW = 256,
    ILEMU_A32_CAP_RUN_AFTER_REPAIR = 512,
    ILEMU_A32_CAP_DATA_ALIAS = 2048,
    ILEMU_A32_CAP_CANONICAL_PAGE = 16384,
    ILEMU_A32_CAP_INLINE_DIRTY_BATCH_V2 = 1024,
    ILEMU_A32_CAP_PROBE_ANYWHERE_RANGE = 4096,
    ILEMU_A32_CAP_FIND_ANYWHERE_RANGE = 32768,
    ILEMU_A32_CAP_HOST_LOAD_LAYOUT = 65536,
    ILEMU_A32_CAP_RUN_EXCHANGE = 131072,
    /* A streamed RUN may complete in an offered shared reply slot. */
    ILEMU_A32_CAP_STREAM_RUN_REPLY = 262144,
    /* A standalone streamed PUSH may acknowledge through the reply slot. */
    ILEMU_A32_CAP_STREAM_PUSH_REPLY = 524288,
    ILEMU_A32_CAP_RUN_SVC_COPYOUT = 1048576,
    ILEMU_A32_CAP_TRACKED_WRITE_GUARD = 2097152,
    ILEMU_A32_CAP_RUN_REGISTER_CALLS = 4194304,
    ILEMU_A32_CAP_RUN_THREADS = 8388608,
    ILEMU_A32_CAP_THREAD_SLOTS = 1U << 24,
    ILEMU_A32_CAP_RUN_SVC_RESULTS = 1U << 25,
    ILEMU_A32_CAP_RUN_SVC_SAMPLE = 1U << 26,
    ILEMU_A32_CAP_RUN_MACH_SAMPLE = 1U << 27,
    ILEMU_A32_CAP_RUN_SVC_CLOCK = 1U << 28,
    ILEMU_A32_CAP_CANONICAL_RANGE = 1U << 29,
    ILEMU_A32_CAP_RUN_SVC_COPYOUT_EXTENDED = 1U << 30,
    ILEMU_A32_CAP_RUN_AFTER_CANONICAL = 1U << 31,
};

enum {
    ILEMU_A32_SVC = 1,
    ILEMU_A32_FAULT = 2,
    ILEMU_A32_TIMEOUT = 3,
    ILEMU_A32_JOURNAL_FULL = 4,
};

enum {
    ILEMU_A32_ACCESS_UNKNOWN = 0,
    ILEMU_A32_ACCESS_READ = 1,
    ILEMU_A32_ACCESS_WRITE = 2,
    ILEMU_A32_ACCESS_EXEC = 3,
};

/* Half-open page indices, including the zero-fill tail of each main ELF
 * segment. flags are the original PF_R/PF_W/PF_X bits, not MAP permissions. */
typedef struct {
    uint32_t first_page;
    uint32_t end_page;
    uint32_t flags;
} IlemuA32HostLoad;

typedef struct {
    uint32_t count;
    IlemuA32HostLoad loads[ILEMU_A32_MAX_HOST_LOADS];
} IlemuA32HostLoadLayout;

/* Search only within this guest-free interval. An address reply of zero
 * means no exact host mapping was available in the interval. */
typedef struct {
    uint32_t address;
    uint32_t size;
    uint32_t limit;
} IlemuA32FindRange;

/* The child sends HELLO on startup. Replies echo the request opcode and carry
 * either success data or a positive Linux errno with an empty payload. */
typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t opcode;
    uint32_t payload_size;
    /* With EXT_KEEP_IMMUTABLE, request status counts IlemuA32Range
     * prefixes before the ordinary payload, excluded from payload_size. */
    uint32_t status;
} IlemuA32Header;

typedef struct { uint32_t channel; } IlemuA32OpenAsyncChannelRequest;
typedef struct { uint32_t tid; } IlemuA32OpenAsyncChannelReply;
typedef struct { uint32_t channel; } IlemuA32InterruptChannelRequest;

typedef struct {
    uint32_t page_size;
    uint32_t capabilities;
} IlemuA32Hello;

typedef struct {
    IlemuA32Hello hello;
    uint32_t extensions;
} IlemuA32HelloV2;

enum {
    ILEMU_A32_EXT_MAP_DATA = 1, /* MAP_DATA and REPAIR_MAP_RANGE */
    /* A single MAP_ZERO or MAP_DATA repair can grant a journaled private RW page. */
    ILEMU_A32_EXT_PRIVATE_WRITE_REPAIR = 2,
    ILEMU_A32_EXT_IMMUTABLE = 4,
    ILEMU_A32_EXT_KERNEL_ENTRY = 8,
    ILEMU_A32_EXT_TIMEOFDAY_COPYOUT = 16,
    ILEMU_A32_EXT_THREAD_VIEW = 32,
    ILEMU_A32_EXT_CALL_INLINE = 512,
    ILEMU_A32_EXT_COMPACT_CALLS = 1024,
    ILEMU_A32_EXT_REPLY_FUTEX = 2048U,
    ILEMU_A32_EXT_KEEP_IMMUTABLE = 4096U,
    ILEMU_A32_EXT_ASYNC_CHANNELS = 8192U,
    /* MAP_ZERO/DATA/RANGE repairs may install a tracked, read-only guard. */
    ILEMU_A32_EXT_TRACKED_READ_REPAIR = 16384U,
    ILEMU_A32_EXT_FAST_TRAMPOLINES = 32768U,
    /* GETTIMEOFDAY_REG with tail_offset == 0 uses the iOS 10 copyout ABI. */
    ILEMU_A32_EXT_COPYOUT_TRAMPOLINE = 65536U,
    /* Old clients pipeline receipts but never exceed one window. */
    ILEMU_A32_EXT_VM_RANGES_V1 = 131072U,
    /* Supports pipelined UNMAP/PROTECT receipts. MAP_IMMUTABLE,
     * restore prefixes and UNMAP accept up to MAX_IMMUTABLE_RUN bytes. */
    ILEMU_A32_EXT_VM_RANGES = 262144U,
};

/* Address and size are page-aligned. PUSH appends size bytes to the request.
 * PULL returns size bytes in the reply. MAP and PROTECT use protection bits.
 * READ | WRITE_GUARD maps an authorized private writable page read-only
 * until the first write in a guarded run. READ | TRACKED_WRITE_GUARD
 * grants only ordinary store faults on a tracked, unaliased RW mirror.
 * It does not grant private SWP retries. Both use the dirty page trailer.
 * Adding WRITE to a tracked guard represents an already journaled snapshot.
 * READ | WRITE | PRIVATE_WRITE_GRANTED authorizes publication of a
 * page already known to be an eligible private RW page in RUN_INLINE_BATCH.
 * MAP requires the requested address and reports EEXIST for occupied pages
 * or EADDRNOTAVAIL when the kernel only offers a different address. */
typedef struct {
    uint32_t address;
    uint32_t size;
    uint32_t protection;
} IlemuA32Range;

typedef struct {
    uint32_t regs[16];
    uint32_t cpsr;
    uint32_t fpscr;
    uint64_t d[32];
    uint32_t thread_pointer_read_only;
    uint32_t thread_pointer_user_rw;
} IlemuA32State;

typedef struct {
    uint32_t thread_self_id;
    uint32_t signal_mask;
    uint32_t has_signal_mask;
    uint32_t reserved;
} IlemuA32ThreadView;

typedef struct {
    IlemuA32State state;
    uint32_t timeout_ms;
    uint32_t reserved;
    IlemuA32ThreadView thread;
} IlemuA32RunRequest;

/* Permission to use the installed view lasts for one RUN only. */
#define ILEMU_A32_KERNEL_ENTRY UINT32_C(0x80000000)
/* The sender shares a CPU with the runner. Park on the next request. */
#define ILEMU_A32_RUN_NO_SPIN UINT32_C(0x40000000)
#define ILEMU_A32_INLINE_PROMOTIONS UINT32_C(0x10000000)
static inline uint32_t ilemu_a32_run_slot(uint32_t flags)
{
    return (flags & ~(ILEMU_A32_KERNEL_ENTRY | ILEMU_A32_RUN_NO_SPIN | ILEMU_A32_INLINE_PROMOTIONS)) >> 1U;
}

/* RUN_THREADS executes 2..MAX_THREADS consecutive RunRequests in the
 * same address space. Bit 0 selects background scheduling. For either
 * group opcode the first request's NO_SPIN controls the shared handoff.
 * A success reply contains one RunResult per request, in order, followed
 * by a single journal of at most MAX_DIRTY_PAGES promoted addresses.
 * All threads have stopped before the reply. ENOTSUP means none ran.
 *
 * With CAP_THREAD_SLOTS, RUN_SLOTS accepts 2..MAX_THREAD_SLOTS distinct
 * slots and returns the same ordered results and shared journal. Its
 * reserved word and that of every single-context RUN (including repairs)
 * encode (slot << 1) | background plus negotiated high-bit flags.
 * Slot zero is the runner leader. SET_KERNEL_VIEW installs one task view
 * for subsequent requests that explicitly opt in with KERNEL_ENTRY.
 * Without the capability, single-context RUNs use only the NO_SPIN hint.
 * EAGAIN on RUN_SLOTS means no thread ran and a later group may retry. */

/* RUN_AFTER_REPAIR contains this prefix, an ordinary guarded/inline RUN
 * body and, for MAP_DATA, one page of bytes. An error with the outer opcode
 * means the repair left no changes and no RUN began. A reply with the inner
 * opcode (including a RUN error) confirms the applied repair. A transport or
 * framing error leaves the transaction unconfirmed. */
enum {
    ILEMU_A32_REPAIR_MAP_ZERO = 1,
    ILEMU_A32_REPAIR_MAP_DATA = 2,
    ILEMU_A32_REPAIR_PROTECT = 3,
    /* Append a uint32_t page count after the prefix, then RUN and 2..8 pages. */
    ILEMU_A32_REPAIR_MAP_RANGE = 4,
};

typedef struct {
    uint32_t run_opcode;
    uint32_t operation;
    uint32_t base;
    uint32_t protection;
} IlemuA32RunRepair;

/* Queue one descriptor+token on the stopped runner's datagram channel
 * before sending this exact-address read-only MAP command. */
typedef struct {
    uint32_t base;
    uint32_t token;
} IlemuA32DataAlias;

/* Same stopped-runner FD handoff. Page offsets are in mmap2 units. */
typedef struct {
    IlemuA32Range range;
    uint32_t token;
    uint32_t offset_pages;
} IlemuA32Immutable;

/* Fixed RW/NX pages from a sealed canonical arena. Transfer its FD and
 * matching nonzero token before the command. Only UNMAP or image retirement
 * ends this mapping. Slot allocation and lifetime belong to the parent.
 * RANGE grants the same access to every slot in one contiguous run. */
typedef struct {
    uint32_t base;
    uint32_t token;
    uint32_t byte_offset;
    uint32_t page_count; /* Zero for legacy MAP_CANONICAL_PAGE. */
} IlemuA32CanonicalPage;

/* Same inner RUN and applied/error convention as RUN_AFTER_REPAIR.
 * Receive and close the transient range FD before replying or entering. */
typedef struct {
    uint32_t run_opcode;
    IlemuA32CanonicalPage mapping;
} IlemuA32CanonicalRun;

/* INSTALL uses a denied, page-aligned low guest base followed by exactly
 * one page of bytes. REVOKE uses only the base. Neither maps a guest VMA. */
typedef struct {
    uint32_t base;
} IlemuA32ReadShadow;

/* Inline publication is allowed only when the entire dirty set is one
 * eligible page. The requester either has no prior dirties, or supplies the
 * one it has already acknowledged from this lease. */
enum {
    ILEMU_A32_INLINE_NEW_DIRTY_PAGE = 1,
    ILEMU_A32_INLINE_PREVIOUS_DIRTY_PAGE = 2,
};

typedef struct {
    IlemuA32RunRequest run;
    uint32_t policy;
    uint32_t previous_page;
} IlemuA32InlineRunRequest;

/* Only the supplied prefix of previous_pages is put on the wire. */
typedef struct {
    IlemuA32RunRequest run;
    uint32_t previous_pages[ILEMU_A32_MAX_INLINE_PAGES];
} IlemuA32InlineBatchRequest;

typedef struct {
    IlemuA32RunRequest run;
    uint32_t previous_pages[ILEMU_A32_MAX_INLINE_PAGES_V2];
} IlemuA32InlineBatchRequestV2;

/* Two little-endian nanosecond counters, on a word-aligned wire boundary. */
typedef struct {
    uint32_t host[2];
    uint32_t value[2];
} IlemuA32ClockOrigin;

typedef struct {
    uint32_t address;
    uint32_t rearm_status;
    uint8_t bytes[ILEMU_A32_PAGE_SIZE];
} IlemuA32InlineDirtyPage;

typedef struct {
    IlemuA32State state;
    uint32_t reason;
    uint32_t exception_pc;
    uint32_t fault_address;
    /* Old peers send a zero-extended signal and get zero high bytes. */
    uint16_t signal_number;
    uint8_t unix_calls;
    uint8_t fast_traps;
    uint32_t svc_immediate;
    uint16_t fault_access;
    uint16_t concurrent_slots; /* At guest entry, with EXT_KERNEL_ENTRY. */
} IlemuA32RunResult;

/* RUN_GUARDED uses IlemuA32RunRequest. Its successful reply starts with
 * IlemuA32RunResult, followed by up to MAX_DIRTY_PAGES aligned uint32_t
 * addresses. These are newly promoted pages, which stay writable until
 * PROTECT or UNMAP. The payload size determines the number of addresses.
 *
 * RUN_REGISTER_CALLS appends MAX_REGISTER_CALLS ARM entry/instruction
 * pairs. Bit 1 of the first address opts into JOURNAL_FULL stops
 * immediately after the last bridge returns, with PC already at LR.
 * Bit 0 tags an ARM entry requiring r0 to equal the final pair's
 * second word (its address must be zero). Old helpers cannot match tagged
 * addresses. A matching register-only call returns through lr. Append each
 * completed slot index and r0..r3 to the RUN_GUARDED dirty page list,
 * followed by exactly the payload words specified by its capture code.
 * The final word holds record words in bits 31..16 and count in 15..0.
 * EXT_COMPACT_CALLS replaces the legacy 16-entry capability. Empty entries are zero. All entries
 * expire at the next stop, including faults and timeouts.
 *
 * RUN_SVC_COPYOUT appends a single uint32_t to IlemuA32RunRequest.
 * For repeated SVC #0x80 with the entry PC, instruction mode, r12, null
 * r1 and the same r2, copy this word to the private destination, return
 * r0 = 0 and clear carry. The RUN_GUARDED reply appends a uint32_t count
 * after the promoted addresses. No offer survives this RUN.
 *
 * RUN_SVC_RESULTS appends MAX_SVC_RESULTS pairs of uint32_t r12 and
 * result. On an exact SVC #0x80 and nonzero matching r12, return the
 * result in r0, zero r1, clear carry. Same reply and lifetime as COPYOUT.
 * RUN_SVC_SAMPLE extends RESULTS with one more nonzero r12. Each match
 * requires a fresh r0:r1 pair from the owner via the frame exchange.
 * A negative sampled r12 requires CAP_RUN_MACH_SAMPLE and preserves
 * carry. Other sampled calls clear carry as for fixed results.
 * RUN_SVC_CLOCK appends an IlemuA32ClockOrigin to SAMPLE. Only r12=-3
 * (nanoseconds) or 116 (seconds, microseconds) may use the local 1:1
 * monotonic clock. Each sample adds max(0, now - host) to value with
 * saturation. An unavailable sample returns to ordinary dispatch.
 * The optional sampling window ends with this RUN and cannot be used
 * in a repair or a group. All forms stop at MAX_SVC_COMPLETIONS
 * except RUN_SVC_COPYOUT_EXTENDED, which uses the same wire format as
 * RUN_SVC_COPYOUT but allows MAX_COPYOUT_COMPLETIONS.
 *
 * With EXT_CALL_INLINE, RUN_REGISTER_CALLS and RUN_SVC_* may set
 * INLINE_PROMOTIONS. The reply can then append up to MAX_READ_AHEAD
 * InlineDirtyPages after the count on a terminal stop. All promotions
 * must be present, in order. No previously granted pages are requested.
 *
 * RUN_INLINE uses IlemuA32InlineRunRequest and the same result layout. A
 * successful SVC or TIMEOUT may append one IlemuA32InlineDirtyPage after the
 * promoted addresses. Its size exceeds the largest address-only trailer.
 * The bytes must be published even when rearm_status reports a Linux errno.
 *
 * RUN_INLINE_BATCH uses IlemuA32InlineBatchRequest, shortened to the run
 * request plus the supplied previously acknowledged private pages. On a
 * terminal stop the reply may append up to MAX_INLINE_PAGES dirty page
 * records after the promoted addresses. The remainder after dividing the
 * tail length by the page record size is the promoted-address byte count.
 * A batch may omit dirty pages that lack private publication authorization.
 * RUN_INLINE_BATCH_V2 is available only with CAP_INLINE_DIRTY_BATCH_V2 and
 * uses the same request prefix and reply layout with MAX_INLINE_PAGES_V2.
 * The original opcode always retains the eight-page limit. */

/* PCs are canonical, with Thumb mode represented by CPSR.T. On SVC, regs[15]
 * is the next PC; on a fault or timeout it is the faulting or interrupted PC. */
#if defined(__cplusplus)
#define ILEMU_A32_STATIC_ASSERT static_assert
#else
#define ILEMU_A32_STATIC_ASSERT _Static_assert
#endif
ILEMU_A32_STATIC_ASSERT(sizeof(IlemuKernelView) == 56, "kernel view size");
ILEMU_A32_STATIC_ASSERT(sizeof(IlemuA32Header) == 20, "wire header size");
ILEMU_A32_STATIC_ASSERT(sizeof(IlemuA32Hello) == 8, "wire hello size");
ILEMU_A32_STATIC_ASSERT(sizeof(IlemuA32CanonicalPage) == 16, "wire canonical page size");
ILEMU_A32_STATIC_ASSERT(sizeof(IlemuA32Range) == 12, "wire range size");
ILEMU_A32_STATIC_ASSERT(offsetof(IlemuA32State, d) == 72, "wire VFP offset");
ILEMU_A32_STATIC_ASSERT(sizeof(IlemuA32State) == 336, "wire state size");
ILEMU_A32_STATIC_ASSERT(sizeof(IlemuA32RunRepair) == 16, "wire run repair size");
ILEMU_A32_STATIC_ASSERT(sizeof(IlemuA32RunRequest) == 360, "wire run request size");
ILEMU_A32_STATIC_ASSERT(sizeof(IlemuA32RunResult) == 360, "wire run result size");
ILEMU_A32_STATIC_ASSERT(ILEMU_A32_MAX_THREAD_SLOTS * sizeof(IlemuA32RunRequest) <= ILEMU_A32_MAX_RANGE &&
                        ILEMU_A32_MAX_THREAD_SLOTS * sizeof(IlemuA32RunResult) +
                        ILEMU_A32_MAX_DIRTY_PAGES * sizeof(uint32_t) <= ILEMU_A32_MAX_RANGE,
                        "thread group fits runner transfer buffer");
ILEMU_A32_STATIC_ASSERT(sizeof(IlemuA32InlineRunRequest) == 368, "wire inline run request size");
ILEMU_A32_STATIC_ASSERT(offsetof(IlemuA32InlineBatchRequest, previous_pages) == sizeof(IlemuA32RunRequest),
                        "wire inline batch addresses");
ILEMU_A32_STATIC_ASSERT(sizeof(IlemuA32InlineBatchRequest) == 392, "wire inline batch request size");
ILEMU_A32_STATIC_ASSERT(offsetof(IlemuA32InlineBatchRequestV2, previous_pages) == sizeof(IlemuA32RunRequest),
                        "wire inline batch v2 addresses");
ILEMU_A32_STATIC_ASSERT(sizeof(IlemuA32InlineBatchRequestV2) == 488, "wire inline batch v2 request size");
ILEMU_A32_STATIC_ASSERT(sizeof(IlemuA32InlineDirtyPage) == ILEMU_A32_PAGE_SIZE + 8,
                        "wire inline dirty page size");
ILEMU_A32_STATIC_ASSERT((ILEMU_A32_MAX_DIRTY_PAGES + ILEMU_A32_RECORD_WORDS * ILEMU_A32_MAX_REGISTER_CALLS + 1) *
                        sizeof(uint32_t) < sizeof(IlemuA32InlineDirtyPage),
                        "inline tail cannot overlap address-only tail size");
ILEMU_A32_STATIC_ASSERT(sizeof(IlemuA32RunResult) + ILEMU_A32_MAX_DIRTY_PAGES * sizeof(uint32_t) +
                        ILEMU_A32_MAX_INLINE_PAGES_V2 * sizeof(IlemuA32InlineDirtyPage) <= ILEMU_A32_MAX_RANGE,
                        "largest inline reply fits runner transfer buffer");
#undef ILEMU_A32_STATIC_ASSERT

#endif
