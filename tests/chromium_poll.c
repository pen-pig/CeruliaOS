// Standalone Chromium event adapter probe. No Chromium checkout required.
#define _GNU_SOURCE
#include <poll.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <unistd.h>
#include "runtime_threads.h"

#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)

static uint32_t signal_event(void *arg) {
    const uint64_t one = 1;
    return write(*(int *)arg, &one, sizeof(one)) == sizeof(one) ? 0 : 1;
}

int main(int argc, char **argv, char **envp) {
    (void)argc; (void)argv; (void)envp;
    int q = epoll_create1(0), fd = eventfd(0, EFD_NONBLOCK);
    CHECK(q >= 0 && fd >= 0);
    struct pollfd p = {q, POLLIN | POLLOUT, 0};
    struct epoll_event event = {.events = EPOLLIN | EPOLLONESHOT, .data.fd = fd}, out;
    CHECK(epoll_ctl(q, EPOLL_CTL_ADD, fd, &event) == 0);
    CHECK(poll(&p, 1, 10) == 0 && !p.revents);
    int bytes = cerulia_call3(SYS_THREAD_STACK_BYTES, 0, 0, 0);
    CHECK(bytes > 0);
    int stack = cerulia_call3(SYS_VM_ALLOC, bytes, 0, 0);
    CHECK(stack > 0);
    cerulia_thread_start_t start = {signal_event, &fd};
    int tid = cerulia_thread_start((void *)(uintptr_t)stack, &start);
    CHECK(tid > 0);
    CHECK(poll(&p, 1, 5000) == 1 && p.revents == POLLIN);
    uint32_t status;
    CHECK(cerulia_thread_join(tid, &status) == tid && !status);
    CHECK(cerulia_call3(SYS_VM_RELEASE, stack, 0, 0) == 0);
    for (int i = 0; i < 2; ++i) {
        if (i) CHECK(epoll_ctl(q, EPOLL_CTL_MOD, fd, &event) == 0);
        CHECK(poll(&p, 1, 0) == 1 && p.revents == POLLIN);
        CHECK(poll(&p, 1, 0) == 1 && p.revents == POLLIN);
        CHECK(epoll_wait(q, &out, 1, 0) == 1 && out.data.fd == fd && out.events == EPOLLIN);
        CHECK(poll(&p, 1, 0) == 0 && !p.revents);
    }
    CHECK(epoll_ctl(q, EPOLL_CTL_MOD, fd, &event) == 0);
    CHECK(close(fd) == 0 && poll(&p, 1, 0) == 0);
    CHECK(close(q) == 0);
    static const char pass[] = "CERULIA POLL PASS\n";
    return write(1, pass, sizeof(pass)-1) == sizeof(pass)-1 ? 0 : 1;
}
