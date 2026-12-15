// SPDX-License-Identifier: MIT
/*
 * fork() and exec() from ring 3. A mode argument selects one scenario
 * (the kernel's tests run them one at a time); with none it runs them all.
 * Every wrong answer is printed and counted, and the exit status is the
 * number of failures.
 *
 *   basic     the child gets a private copy-on-write memory image
 *   pipe      the child inherits the parent's open files
 *   multi     two live children share frames with the parent at once
 *   fault     a child's page fault kills only the child
 *   execargv  exec() replaces the image and passes new arguments
 *   execfd    exec() keeps the pid and the open files
 *   execfail  a failed exec() leaves the old image untouched
 *   writefd N  the exec() target: writes a marker to fd N
 */
#include "libsys.h"

#include <lib/errno.h>
#include <lib/printf.h>
#include <lib/string.h>

static int failures;

static void expect(const char *what, long got, long want)
{
    if (got != want) {
        eprintf("forktest: FAIL %s: got %ld, want %ld\n", what, got, want);
        failures++;
    }
}

/* A writable global: fork() must give each side its own copy on the first write. */
static int shared_value = 7;
static int shared_multi = 40;
static int marker = 1234;

static int test_basic(void)
{
    int base = shared_value;
    long pid = sys_fork();

    if (pid < 0) {
        expect("fork", pid, 0);
        return failures;
    }
    if (pid == 0) {
        shared_value = 11; /* the child's own copy */
        int local = 5;

        local = 6;
        sys_exit(shared_value + local); /* 17 */
    }
    shared_value = 22; /* the parent's own copy */
    int status = -1;

    expect("wait(child)", sys_wait((int)pid, &status), pid);
    expect("child's private page", status, 17);
    expect("parent's private page", shared_value, 22);
    shared_value = base;
    return failures;
}

/* Reads exactly len bytes, or what is available before EOF. */
static long read_exact(int fd, void *buf, long len)
{
    long got = 0;

    while (got < len) {
        long n = sys_read(fd, (char *)buf + got, (usize)(len - got));

        if (n <= 0)
            return n < 0 ? n : got;
        got += n;
    }
    return got;
}

static int test_pipe(void)
{
    int p[2] = {-1, -1}, status = -1;
    long pid;

    expect("pipe", sys_pipe(p), 0);
    if (p[0] < 0)
        return failures;
    pid = sys_fork();
    if (pid < 0) {
        expect("fork", pid, 0);
        return failures;
    }
    if (pid == 0) {
        char c = 'P';

        expect("child closes the read end", sys_close(p[0]), 0);
        expect("child writes to the inherited pipe", sys_write(p[1], &c, 1), 1);
        expect("child closes the write end", sys_close(p[1]), 0);
        sys_exit(failures);
    }
    expect("parent closes the write end", sys_close(p[1]), 0);
    char c = 0;

    expect("parent reads the inherited pipe", read_exact(p[0], &c, 1), 1);
    expect("the byte is the child's", c, 'P');
    expect("parent closes the read end", sys_close(p[0]), 0);
    expect("wait(child)", sys_wait((int)pid, &status), pid);
    expect("child's exit status", status, 0);
    return failures;
}

/*
 * Two children both block with the parent's page shared: the frame has
 * three owners at once, and each child's first write takes a private copy.
 */
static int test_multi(void)
{
    int p1[2] = {-1, -1}, p2[2] = {-1, -1}, base = shared_multi, statuses[2] = {-1, -1};
    long a, b;

    expect("pipe 1", sys_pipe(p1), 0);
    expect("pipe 2", sys_pipe(p2), 0);
    if (p1[0] < 0 || p2[0] < 0)
        return failures;

    a = sys_fork();
    if (a < 0) {
        expect("fork(first child)", a, 0);
        return failures;
    }
    if (a == 0) {
        char c;

        if (read_exact(p1[0], &c, 1) != 1)
            sys_exit(1);
        shared_multi = 111;
        sys_exit(shared_multi);
    }
    b = sys_fork();
    if (b < 0) {
        expect("fork(second child)", b, 0);
        return failures;
    }
    if (b == 0) {
        char c;

        if (read_exact(p2[0], &c, 1) != 1)
            sys_exit(2);
        shared_multi = 222;
        sys_exit(shared_multi);
    }

    char x = 'x'; /* both children were forked before either is let go */

    expect("wake the first child", sys_write(p1[1], &x, 1), 1);
    expect("wake the second child", sys_write(p2[1], &x, 1), 1);
    expect("close pipe 1", sys_close(p1[1]), 0);
    expect("close pipe 2", sys_close(p2[1]), 0);

    for (int i = 0; i < 2; i++) {
        int status = -1, pid = (int)sys_wait(-1, &status);

        if (pid == a)
            statuses[0] = status;
        else if (pid == b)
            statuses[1] = status;
        else
            expect("wait returned one of the children", pid, a);
    }
    expect("first child's copy", statuses[0], 111);
    expect("second child's copy", statuses[1], 222);
    expect("parent's page after both children", shared_multi, base);
    shared_multi = 77;
    expect("parent can still write its page", shared_multi, 77);
    expect("close pipe 1 read end", sys_close(p1[0]), 0);
    expect("close pipe 2 read end", sys_close(p2[0]), 0);
    shared_multi = base;
    return failures;
}

static int test_fault(void)
{
    int base = shared_value;
    long pid = sys_fork();

    if (pid < 0) {
        expect("fork", pid, 0);
        return failures;
    }
    if (pid == 0) {
        /* The child's #PF, not the parent's. Inline asm keeps clang-tidy's
         * analyzer from calling the fault it is meant to cause a bug. */
        __asm__ volatile("movl $1, 0" ::: "memory");
        sys_exit(99);
    }
    int status = -1;

    expect("wait(faulting child)", sys_wait((int)pid, &status), pid);
    expect("the child died of a fault", status >= 128, 1);
    shared_value = 33;
    expect("the parent still runs and writes", shared_value, 33);
    shared_value = base;
    return failures;
}

static int test_execargv(void)
{
    long pid = sys_fork();
    int status = -1;

    if (pid < 0) {
        expect("fork", pid, 0);
        return failures;
    }
    if (pid == 0) {
        const char *args[] = {"one", "two", NULL};
        long err = sys_exec("argcheck", args);

        eprintf("forktest: exec(argcheck) failed: %ld\n", err);
        sys_exit(1);
    }
    expect("wait(exec child)", sys_wait((int)pid, &status), pid);
    /* argcheck exits argc once it has checked the whole vector. */
    expect("the new image saw argv", status, 3);
    return failures;
}

static int parse_fd(const char *s)
{
    int fd = 0;

    while (*s >= '0' && *s <= '9')
        fd = fd * 10 + (*s++ - '0');
    return *s == '\0' ? fd : -1;
}

static int writefd_mode(const char *arg)
{
    int fd = parse_fd(arg);

    if (fd < 0)
        return 2;
    return sys_write(fd, "exec-ok\n", 8) == 8 ? 0 : 1;
}

static int test_execfd(void)
{
    int p[2] = {-1, -1}, status = -1;
    long pid;

    expect("pipe", sys_pipe(p), 0);
    if (p[0] < 0)
        return failures;
    pid = sys_fork();
    if (pid < 0) {
        expect("fork", pid, 0);
        return failures;
    }
    if (pid == 0) {
        char fd[16];
        int n = k_snprintf(fd, sizeof(fd), "%d", p[1]);
        const char *args[] = {"writefd", fd, NULL};
        long err = sys_exec("forktest", args);

        eprintf("forktest: exec(forktest writefd) failed: %ld\n", err);
        (void)n;
        sys_exit(1);
    }
    expect("parent closes the write end", sys_close(p[1]), 0);
    char buf[8] = {0};

    expect("read from the exec'd child", read_exact(p[0], buf, 8), 8);
    expect("the fd survived exec", memcmp(buf, "exec-ok\n", 8), 0);
    expect("close the read end", sys_close(p[0]), 0);
    expect("wait(the exec'd child)", sys_wait((int)pid, &status), pid);
    expect("the pid survived exec", status, 0);
    if (!failures)
        printf("forktest: execfd ok\n");
    return failures;
}

static int test_execfail(void)
{
    long pid = sys_fork();
    int status = -1;

    if (pid < 0) {
        expect("fork", pid, 0);
        return failures;
    }
    if (pid == 0) {
        long err = sys_exec("no-such-program", NULL);

        if (err != -ENOENT)
            sys_exit(2);
        if (marker != 1234)
            sys_exit(3); /* the old image must still be intact */
        marker = 5678;
        if (marker != 5678)
            sys_exit(4);
        sys_exit(17);
    }
    expect("wait(child)", sys_wait((int)pid, &status), pid);
    expect("the old image survived", status, 17);
    expect("the parent's image is untouched", marker, 1234);
    return failures;
}

static int run_named(const char *mode)
{
    if (strcmp(mode, "basic") == 0)
        return test_basic();
    if (strcmp(mode, "pipe") == 0)
        return test_pipe();
    if (strcmp(mode, "multi") == 0)
        return test_multi();
    if (strcmp(mode, "fault") == 0)
        return test_fault();
    if (strcmp(mode, "execargv") == 0)
        return test_execargv();
    if (strcmp(mode, "execfd") == 0)
        return test_execfd();
    if (strcmp(mode, "execfail") == 0)
        return test_execfail();
    eprintf("forktest: unknown mode '%s'\n", mode);
    return 100;
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "writefd") == 0)
        return writefd_mode(argv[2]);
    if (argc > 2) {
        eprintf("forktest: too many arguments\n");
        return 100;
    }
    if (argc == 2)
        return run_named(argv[1]);

    failures = 0;
    run_named("basic");
    run_named("pipe");
    run_named("multi");
    run_named("fault");
    run_named("execargv");
    run_named("execfd");
    run_named("execfail");
    if (failures)
        eprintf("forktest: %d failure(s)\n", failures);
    else
        printf("forktest: all passed\n");
    return failures > 127 ? 127 : failures;
}
