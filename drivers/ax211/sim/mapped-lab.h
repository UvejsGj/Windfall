// SPDX-License-Identifier: GPL-2.0-only
// Synchronous, user-mode test link. No WDK or packet structures cross this boundary.
#pragma once
#if defined(_KERNEL_MODE) || !defined(WF_MAPPED_LAB)
#error Only for the in-memory file transfer harness.
#endif
#include <stddef.h>

int WfLabOpen(const unsigned char local[6], const unsigned char remote[6],
              const unsigned char station[96]);
// Zero only after the Windows callback refused to reuse a queue ID.
int WfLabRequest(unsigned long long ticket, const unsigned char *mac, size_t length);
int WfLabAllocate(unsigned long long ticket, unsigned index, const unsigned char *response, size_t bytes);
void WfLabSend(unsigned long long ticket, const unsigned char *mac, size_t length,
               unsigned char *command, size_t size);
void WfLabReceive(unsigned long long ticket, unsigned char *record, size_t bytes);
void WfLabClose(void);
