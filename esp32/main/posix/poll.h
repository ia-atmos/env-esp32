// ESP-IDF has <sys/poll.h> but no <poll.h>, which the loop of the
// environments of the runtime (src/runtime/envs.c of ia-atmos/lang)
// includes.
#pragma once
#include <sys/poll.h>
