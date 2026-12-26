// SPDX-License-Identifier: MPL-2.0
#define _GNU_SOURCE
#include "../src/execution/native_a32/protocol.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <signal.h>
#include <sched.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <time.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <stdbool.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

static _Alignas(ILEMU_A32_PAGE_SIZE) uint8_t transfer[ILEMU_A32_MAX_RANGE];
static bool transfer_dirty;
static unsigned calls;
static bool fail;
#define CALL(n, a, b, c) (++calls, fail ? -1 : syscall(n, a, b, c))
#include "../src/execution/native_a32/runner/transfer.h"
#include "../src/execution/native_a32/runner/thread_traps.h"
#define LOAD_WORD(field) BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, field))
#define MATCH(value, yes, no) BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (value), (yes), (no))
#define ACCEPT BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)
#define TRAP BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM)
#define REQUIRE_WORD(field, value) LOAD_WORD(field), MATCH(value, 1, 0), TRAP

#undef CALL
static unsigned wakes;
static long exchange_call(long number, uintptr_t address, uintptr_t op, uintptr_t value)
{
    if (number == SYS_futex) {
        assert(op == FUTEX_WAKE && value == 1);
        ++wakes;
    }
    return syscall(number, address, op, value, 0, 0, 0);
}
#define CALL(n, a, b, c) exchange_call(n, (uintptr_t)(a), (uintptr_t)(b), (uintptr_t)(c))
#define runner_syscall syscall
#define finish _exit
static void write_all(const void *bytes, size_t size)
{
    while (size) {
        const ssize_t n = write(ILEMU_A32_REPLY_PIPE_FD, bytes, size);
        assert(n > 0);
        bytes = (const uint8_t *)bytes + n;
        size -= (size_t)n;
    }
}
static void write_stream(struct iovec *parts, unsigned count)
{
    for (unsigned i = 0; i < count; ++i)
        write_all(parts[i].iov_base, parts[i].iov_len);
}
#include "../src/execution/native_a32/runner/run_exchange_io.h"
#undef CALL
#define CALL(n, a, b, c) (++calls, fail ? -1 : syscall(n, a, b, c))

// Use the real runner's exchange, protection and stream routines with a
// synthetic guest. After BEGIN no socket request is accepted, even after idle.
static void serve_exchange(void)
{
    prepare_exchange();
    assert(exchange && request_wait_enabled);
    const IlemuA32HelloV2 hello = {
        { ILEMU_A32_PAGE_SIZE, ILEMU_A32_CAP_VFP | ILEMU_A32_CAP_TLS |
          ILEMU_A32_CAP_SVC | ILEMU_A32_CAP_TIMEOUT | ILEMU_A32_CAP_RUN_EXCHANGE |
          ILEMU_A32_CAP_WRITE_GUARDS | ILEMU_A32_CAP_INLINE_DIRTY_BATCH_V2 },
        ILEMU_A32_EXT_REPLY_FUTEX
    };
    IlemuA32Header header = { ILEMU_A32_MAGIC, ILEMU_A32_VERSION, ILEMU_A32_HELLO, sizeof(hello), 0 };
    write_all(&header, sizeof(header));
    write_all(&hello, sizeof(hello));
    assert(read(ILEMU_A32_SOCKET_FD, &header, sizeof(header)) == sizeof(header));
    assert(header.opcode == ILEMU_A32_BEGIN_EXCHANGE && !header.payload_size);
    exchange_active = true;
    assert(!exchange_reply(&header, NULL));
    write_all(&header, sizeof(header));
    for (;;) {
        receive_next_frame();
        assert(shared_request);
        expose_frame(REQUEST_PAGE, request_end);
        uint8_t *input = request_payload(exchange, request_end);
        memcpy(&header, input, sizeof(header));
        request_offset = request_end;
        if (header.opcode == ILEMU_A32_PROTECT) {
            header.payload_size = 0;
            assert(exchange_reply(&header, NULL));
            continue;
        }
        assert(is_run_frame(header.opcode));
        IlemuA32RunRequest request;
        memcpy(&request, input + sizeof(header), sizeof(request));
        seal_exchange();
        unsigned mode = request.state.regs[0];
        if (mode)
            usleep(500);
        expose_frame(CONTROL_PAGE, 0);
        if (mode) {
            while (frame_state(&exchange->reply) == ILEMU_A32_LISTENING)
                sched_yield();
            assert(frame_state(&exchange->reply) == ILEMU_A32_WAITING);
        }
        if (mode == 3)
            kill(getpid(), SIGKILL);
        static uint8_t output[ILEMU_A32_MAX_RANGE];
        IlemuA32RunResult result = { .state = request.state, .reason = ILEMU_A32_SVC };
        memcpy(output, &result, sizeof(result));
        const unsigned count = mode == 2 ? 9 : mode == 1 ? 1 : 0;
        for (unsigned i = 0; i < count; ++i) {
            IlemuA32InlineDirtyPage record = { .address = (i + 1) * ILEMU_A32_PAGE_SIZE };
            record.bytes[0] = (uint8_t)(42 + i);
            memcpy(output + sizeof(result) + i * 4, &record.address, 4);
            memcpy(output + sizeof(result) + count * 4 + i * sizeof(record), &record, sizeof(record));
        }
        header.payload_size = sizeof(result) + count * (4 + sizeof(IlemuA32InlineDirtyPage));
        const unsigned before = wakes;
        if (mode == 2) {
            assert(!exchange_reply(&header, output));
            assert(streaming_reply && frame_state(&exchange->reply) == ILEMU_A32_STREAM);
            write_all(&header, sizeof(header));
            write_all(output, header.payload_size);
        } else {
            // Same protected-slot publication sequence as next_shared_run.
            assert(reply_offered(&exchange->reply));
            expose_frame(REPLY_PAGE, sizeof(header) + header.payload_size);
            offer_next_request();
            memcpy(exchange->reply_bytes, &header, sizeof(header));
            memcpy(exchange->reply_bytes + sizeof(header), output, header.payload_size);
            assert(publish_reply(sizeof(header) + header.payload_size));
            assert(request_offer == SHARED_REPLY);
        }
        if (mode)
            assert(wakes == before + 1);
    }
}

static uint32_t *mask_output;
static bool writable_mask(uint32_t address)
{
    return address == (uintptr_t)mask_output;
}

static void check_thread_traps(void)
{
    IlemuKernelView view = {0};
    uint32_t result = 99;
    assert(!ilemu_thread_trap(&view, 180, false, 0, 0, writable_mask, &result));
    assert(!ilemu_thread_trap(&view, 372, false, 0, 0, writable_mask, &result));
    assert(!ilemu_thread_trap(&view, 48, false, 0, 0, writable_mask, &result));
    view.kdebug_disabled = view.has_signal_mask = 1;
    view.thread_self_id = 123;
    view.signal_mask = 0x12345678;
    assert(ilemu_thread_trap(&view, 180, true, 0, 0, writable_mask, &result) && result == 22);
    assert(ilemu_thread_trap(&view, 372, false, 0, 0, writable_mask, &result) && result == 123);
    assert(!ilemu_thread_trap(&view, 372, true, 0, 0, writable_mask, &result));
    for (unsigned n = 27; n <= 29; ++n)
        assert(!ilemu_thread_trap(&view, 0U - n, false, 0, 0, writable_mask, &result));
    mask_output = mmap((void *)0x31000000, 4096, PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(mask_output != MAP_FAILED && (uintptr_t)mask_output <= UINT32_MAX);
    const uint32_t address = (uint32_t)(uintptr_t)mask_output;
    for (unsigned n = 48; n <= 329; n += 281) {
        *mask_output = 0;
        assert(!ilemu_thread_trap(&view, n, false, 1, address, writable_mask, &result));
        assert(!ilemu_thread_trap(&view, n, true, 0, address, writable_mask, &result));
        assert(!ilemu_thread_trap(&view, n, false, 0, address + 1, writable_mask, &result));
        assert(ilemu_thread_trap(&view, n, false, 0, 0, writable_mask, &result));
        assert(!*mask_output && !result);
        assert(ilemu_thread_trap(&view, n, false, 0, address, writable_mask, &result));
        assert(*mask_output == view.signal_mask && !result);
    }
    assert(!munmap(mask_output, 4096));
}

int main(void)
{
    check_thread_traps();
    if (getenv(ILEMU_A32_EXCHANGE_ENV))
        serve_exchange();
    IlemuA32FrameSlot slot = { 0 };
    offer_frame(&slot);
    assert(publish_reply_frame(&slot, 400) && take_frame(&slot) == 400);
    assert(!publish_reply_frame(&slot, 400) && !wakes);
    struct sock_filter filter[] = { LOAD_WORD(nr), TRANSFER_DISCARD_FILTER, ACCEPT };
    _Static_assert(sizeof(filter) / sizeof(*filter) == 13, "madvise filter length");
    struct sock_fprog program = { sizeof(filter) / sizeof(*filter), filter };
    assert(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0);
    assert(prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) == 0);
    assert(madvise(transfer + 4096, sizeof(transfer), MADV_DONTNEED) == -1 && errno == EPERM);
    assert(madvise(transfer, 4096, MADV_DONTNEED) == -1 && errno == EPERM);
    assert(madvise(transfer, sizeof(transfer), MADV_NORMAL) == -1 && errno == EPERM);
    unsigned char resident[sizeof(transfer) / ILEMU_A32_PAGE_SIZE];
    for (int i = 0; i < 2; ++i) {
        fail = i != 0;
        memset(transfer, 0x55, sizeof(transfer));
        transfer_dirty = true;
        discard_transfer();
        assert(!transfer_dirty);
        discard_transfer();
        assert(calls == (unsigned)i + 1);
        if (!fail) {
            assert(!mincore(transfer, sizeof(transfer), resident));
            for (size_t j = 0; j < sizeof(resident); ++j)
                assert(!(resident[j] & 1));
        }
        for (size_t j = 0; j < sizeof(transfer); ++j)
            assert(!transfer[j]);
    }
}
