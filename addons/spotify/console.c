// SPDX-License-Identifier: GPL-3.0-or-later
// The addon's start on the console. The device secret is chosen as in librespot-ps5 (connectd/modular/main.c).
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/sysctl.h>
#include <unistd.h>

int quint_spotify_run(const char *dir, const uint8_t *secret, size_t length);

int main(void) {
    static const char *const names[] = {"machdep.openpsid", "machdep.openpsid_for_sys", "kern.hostuuid"};
    static uint8_t value[64];
    signal(SIGPIPE, SIG_IGN);
    // Before 0.3 the folder had another name.
    const char *dir = access("/data/quint", F_OK) != 0 && access("/data/ps5-music-bridge", F_OK) == 0 ? "/data/ps5-music-bridge" : "/data/quint";
    for (size_t i = 0; i < sizeof names / sizeof *names; i++) {
        size_t length = sizeof value;
        uint8_t any = 0;
        if (sysctlbyname(names[i], value, &length, NULL, 0) != 0 || length < 16) continue;
        for (size_t k = 0; k < length; k++) any |= value[k];
        if (any) return quint_spotify_run(dir, value, length);
    }
    // Works, but the login has to be repeated after every start.
    return quint_spotify_run(dir, NULL, 0);
}
