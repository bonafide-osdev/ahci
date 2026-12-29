// SPDX-FileCopyrightText: 2026 Scott Parlane
// SPDX-License-Identifier: GPL-3.0-only

#include "sys/cap.h"
void *palloc(pointer address, size_t size);
bool cap_destroy(cap_id cap);
bool ipc_reply(cap_id cap, void *message, size_t size, cap_id *transfer, size_t transfer_max);
size_t ipc_recv(cap_id *cap, void *message, size_t size, cap_id *transfer, size_t transfer_max, bool block);
bool thread_sleep(u32 stime);
bool yield(void);
bool wait_irq(u8 irq);
bool get_time(u64 *time);
