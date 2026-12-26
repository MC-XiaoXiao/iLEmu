// SPDX-License-Identifier: MPL-2.0
#define _GNU_SOURCE
#include "../src/execution/native_a32/protocol.h"
#include <assert.h>
#include <errno.h>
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
#define LOAD_WORD(field) BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, field))
#define MATCH(value, yes, no) BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (value), (yes), (no))
#define ACCEPT BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW)
#define TRAP BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM)
#define REQUIRE_WORD(field, value) LOAD_WORD(field), MATCH(value, 1, 0), TRAP

int main(void)
{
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
