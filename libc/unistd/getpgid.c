#include <errno.h>
#include <unistd.h>
#include <osv/pid.h>

// A fork child stays in its parent's process group, and OSv's first process leads
// its own (see setsid()).
pid_t getpgid(pid_t pid)
{
    if (pid != 0 && pid != OSV_PID && pid != getpid()) {
        errno = ESRCH;
        return -1;
    }
    return OSV_PID;
}
