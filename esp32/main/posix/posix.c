// What the runtime of ia-atmos/lang takes from POSIX and ESP-IDF does
// not have.
//
// pipe: the loop of the environments (src/runtime/envs.c) opens a pipe
// by which `atm_env_wake` reaches a primary that waits on descriptors
// (the clock of Atmos). The environment of the board (env/env.atm) has a
// `wake` of its own and no secondaries, and the runtime goes on with no
// pipe when it fails.

#include <errno.h>

int pipe (int fds[2]) {
    (void) fds;
    errno = ENOSYS;
    return -1;
}
