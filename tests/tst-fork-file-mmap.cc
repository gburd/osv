/*
 * Copyright (C) 2026 Greg Burd
 *
 * This work is open source software, licensed under the terms of the
 * BSD license as described in the LICENSE file in the top-level directory.
 *
 * A fork child reads a page of a MAP_PRIVATE file mapping that the parent never
 * touched before the fork.  The child has no PTE for it, so its read faults, and
 * the child's copy of the mapping must still be one of the file: the child must
 * read the file's bytes, not zeros.
 *
 * The parent reads the expected bytes with pread() through another descriptor,
 * which doesn't fault the page in.  The file is on the read-only file system if
 * there is one, like the text of a program.
 */

#include <unistd.h>
#include <sys/wait.h>
#include <sys/types.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <cerrno>

int main()
{
    printf("=== tst-fork-file-mmap ===\n");
    // fork() is opt-in (CONF_fork). When it is off it returns -1/ENOSYS;
    // skip cleanly so the default test suite (fork disabled) stays green.
    errno = 0;
    pid_t probe = fork();
    if (probe == -1 && errno == ENOSYS) {
        printf("SKIP: fork() not enabled (CONF_fork off)\n");
        printf("=== tst-fork-file-mmap done: 0 failures ===\n");
        return 0;
    }
    if (probe == 0) {
        _exit(0);   // the probe fork's child: exit immediately
    }
    if (probe > 0) {
        int probe_st = 0;
        waitpid(probe, &probe_st, 0);   // reap the probe child
    }
    const size_t page = (size_t)sysconf(_SC_PAGESIZE);

    // A read-only ROFS file present on the test image (~47 KiB).
    const char *path = "/rofs/mmap-file-test1";
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        // fall back to the /tmp copy the image also ships
        fd = open("/tmp/mmap-file-test1", O_RDONLY);
    }
    if (fd < 0) { printf("FAIL: open %s (%s)\n", path, strerror(errno)); return 1; }

    struct stat st;
    if (fstat(fd, &st) != 0) { printf("FAIL: fstat\n"); return 1; }
    size_t size = (size_t)st.st_size;
    if (size < 6 * page) { printf("FAIL: file too small (%zu)\n", size); return 1; }

    // Target page the child will fault: a mid-file page (well past page 0) that
    // the parent never touches through the mapping.
    const size_t target_pg = 5;
    const off_t target_off = (off_t)(target_pg * page);

    // Read the EXPECTED bytes of that page via a SEPARATE fd + pread -- this
    // does not fault the mapping's PTE, so the child still demand-faults it.
    unsigned char *want = new unsigned char[page];
    {
        int fd2 = open(path, O_RDONLY);
        if (fd2 < 0) fd2 = open("/tmp/mmap-file-test1", O_RDONLY);
        if (fd2 < 0) { printf("FAIL: open2\n"); return 1; }
        ssize_t n = pread(fd2, want, page, target_off);
        close(fd2);
        if (n != (ssize_t)page) { printf("FAIL: pread expected page (%zd)\n", n); return 1; }
    }

    // mmap the file MAP_PRIVATE, read-only.  Do NOT touch the target page.
    unsigned char *p = (unsigned char *)mmap(nullptr, size, PROT_READ,
                                             MAP_PRIVATE, fd, 0);
    if (p == MAP_FAILED) { printf("FAIL: mmap (%s)\n", strerror(errno)); return 1; }
    close(fd);  // mmap holds its own fileref

    pid_t pid = fork();
    if (pid == 0) {
        // The first access to the target page.
        volatile unsigned char got0 = p[target_off];
        int bad = memcmp((const void *)(p + target_off), want, page);
        printf("child: page %zu byte0=0x%02x want=0x%02x %s\n",
               target_pg, (unsigned)got0, (unsigned)want[0],
               bad ? "MISMATCH" : "OK");
        _exit(bad ? 70 : 55);
    }

    int status = 0;
    waitpid(pid, &status, 0);
    munmap(p, size);
    delete[] want;

    if (WIFEXITED(status) && WEXITSTATUS(status) == 55) {
        printf("PASS: fork child reads real file bytes from an untouched "
               "file-backed mmap page\n");
        return 0;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 70) {
        printf("FAIL/BUG: child saw ZEROS/wrong data -- file_vma "
               "cloned as anon_vma (status=0x%x)\n", status);
    } else {
        printf("FAIL: child aborted (status=0x%x)\n", status);
    }
    return 1;
}
