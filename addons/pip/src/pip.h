// SPDX-License-Identifier: GPL-3.0-or-later
// What the addon's part for Quint (pip.cpp) uses of the rest, besides player.h.
#pragma once
#include <stddef.h>

extern char pip_dir[256];                    /* the addon's folder: everything it keeps is there */
void pip_name(char *out, size_t n);          /* what phones show */
void pip_rename(const char *name);

int pip_front(char *out, size_t n);          /* 1 while the addon Cast shows itself to DLNA for both of us, and its name */

int pip_start(const char *dir);              /* 0 when phones can find us */
void pip_address(char *out, size_t n);       /* of the page, which opens only on the console */
int pip_asked_to_end(void);                  /* by a newer copy */
void pip_end(void);
