//              ---- ahci.h ----
// this source code (making up part of the ahci driver)
// is copyright 2026-2027 Scott Parlane
// SPDX-License-Identifier: GPL-3.0-only

#ifndef ahci_h
#define ahci_h

#include <pthread.h>
#include "sys/types.h"
#include "sys/cap.h"
#include "vfs/disk.h"

#include "registers.h"

// (times are in 100ths of a second)
#define SECOND 100

// How many commands a port can have at once. The controller starts the next one by itself
#define SLOTS 8
#define OWN_SLOT 0 // (this one's for what we want to know, so there's always one for that)
#define MAX_PORTS 30 // (their registers are all in the first page)

// The memory that a port can use too
struct shared {
	struct command_header headers[32];
	u8 received[256];
	struct command_table tables[SLOTS];
	// (the answer to a read is sent from where the disk's data goes)
	union buffer {
		vfs_disk_read_reply reply;
		u8 bytes[sizeof(vfs_disk_read_reply) + VFS_DISK_READ_MAX];
	} buffers[SLOTS];
};
_Static_assert(sizeof(vfs_disk_read_reply) % 4 == 0, "DMA is to whole words");

typedef enum { request_read, request_write, request_flush, request_own } request_type;

// Something for a disk to do
struct request {
	request_type type;
	cap_id from; // who wants to know (0: nobody)
	u32 id, uid; // (what they called it)
	u64 block;
	u32 count;
	u32 length; // how much data there is, in bytes
	const u8 *packet; // (for a CD drive)
	u8 command; // (request_own)
	u32 time; // how long it can take
	int tries;
};

// One that there wasn't a slot for
struct waiting {
	struct waiting *next;
	struct request r;
	u8 data[]; // (for a write)
};

typedef enum { device_none, device_disk, device_cd } device_type;

// What IDENTIFY says about a disk
struct identity {
	device_type type;
	char model[41], serial[21];
	u64 blocks; // (0: there's no disc in it)
	u32 block_size;
	bool lba48;
	bool has_cache; // does it have to be told to keep what's written ?
	bool says_direction; // (see PACKET_DMA_READ)
};

struct port {
	struct controller *controller;
	u32 number;
	volatile u32 *registers;
	pthread_mutex_t lock; // (for all of this)
	bool has_thread; // there's one while there's a disk

	struct shared *shared; // (NULL: there hasn't been a disk yet)
	u32 physical; // where the controller finds that
	struct request slots[SLOTS];
	u64 ends[SLOTS]; // when each one has had long enough
	// (a bit for each slot, in all of these)
	u32 filled; // it has a request
	u32 issued; // the controller has it
	u32 alone; // one of these went wrong, so they're done again one at a time
	u32 over; // it's failed, but has to wait until the port's stopped
	u32 parked; // it didn't work, and we have to ask the CD drive why
	struct waiting *waiting; // (the first came first)

	bool only_own; // the disk isn't ready for anyone else's
	bool needs_reset;
	const char *problem; // the last thing that went wrong when it was started
	int resets; // how many there have been since something worked
	bool own_done, own_worked;

	struct identity disk;
	u32 id; // VFS's messages have this for it. (0: there isn't one)
	bool told_vfs;
	bool changed; // has anything been written since it was last flushed ?
	u32 flushes; // how many it's doing
	bool sync_failed; // (and nobody's been told)
	u64 next_flush, next_check;
};

struct controller {
	struct controller *next;
	u32 device; // devmgr's id for it
	u32 number; // and ours
	u32 base;
	u8 irq;
	volatile u32 *registers;
	size_t slots;
	u32 has_ports; // (a bit for each)
	struct port *ports[MAX_PORTS];
	bool ready;
};

#ifdef AHCI_PRETEND
// (the tests, which run on Linux, have a controller of their own)
u32 pretend_read(volatile u32 *where);
void pretend_write(volatile u32 *where, u32 value);
#define read_register(WHERE) pretend_read(WHERE)
#define write_register(WHERE, VALUE) pretend_write(WHERE, VALUE)
#else
#define read_register(WHERE) (*(WHERE))
#define write_register(WHERE, VALUE) (*(WHERE) = (VALUE))
#endif

static inline u32 host_get(const struct controller *c, u32 which){
	return read_register(&c->registers[which / 4]);
}

static inline void host_set(const struct controller *c, u32 which, u32 value){
	write_register(&c->registers[which / 4], value);
}

static inline u32 port_get(const struct port *p, u32 which){
	return read_register(&p->registers[which / 4]);
}

static inline void port_set(const struct port *p, u32 which, u32 value){
	write_register(&p->registers[which / 4], value);
}

u64 now(void); // (in 100ths of a second)

// ---- controller.c ----
// Take it from the BIOS, and look for disks. (base and irq are set)
bool controller_start(struct controller *c);

// ---- port.c: finding out what's there. Nothing here is for whoever has the lock, unless it says so ----
struct port *port_make(struct controller *c, u32 number); // (NULL: no memory)
// Stop it doing anything. false: it won't
bool port_stop(const struct port *p);
// Is there something there now ? Then it gets a thread, that finds out what
void port_look(struct port *p);
void port_interrupt(struct port *p);

// ---- requests.c: all of these are for whoever has the lock ----
// Do this, now or later. data is what to write. Whoever asked is told how it went
void request_add(struct port *p, const struct request *r, const void *data);
// Start as many as it can
void requests_push(struct port *p);
// Which ones has the controller finished ?
void requests_finished(struct port *p);
// One of them went wrong, and it's stopped. (This starts it again, unless it needs to be reset)
void requests_recover(struct port *p);
// Which have taken too long ? They've failed, and it needs to be reset
void requests_check_time(struct port *p);
// It's been stopped to be reset, so it's forgotten them: do them again
void requests_again(struct port *p);
// Do those that didn't work again, now that we know there's still a disc
void requests_retry(struct port *p);
// None of them can be done, as the disk's gone. (It's been stopped)
void requests_fail_all(struct port *p);
// Do something of our own, and wait for it (nothing has the lock meanwhile). What it reads is in own_data
bool request_own_command(struct port *p, u8 command, const u8 *packet, u32 length);
static inline void *own_data(const struct port *p){
	return &p->shared->buffers[OWN_SLOT].bytes[sizeof(vfs_disk_read_reply)];
}
// This program's gone, so don't answer it
void requests_forget(struct port *p, cap_id from);

// ---- disk.c ----
// Find out what it is (with the lock). false: it doesn't say, or we can't use it
bool disk_identify(struct port *p, device_type type, struct identity *disk);
// Flush it, if it's time to (with the lock)
void disk_tidy(struct port *p);

// ---- cd.c: these are for the port's thread, with the lock ----
#define CD_SECTOR 2048
#define CD_TRIES 3 // (discs can be scratched)
#define CD_PACKET 16 // (they're 12 long: the rest is 0s)
void cd_read_packet(u8 packet[CD_PACKET], u64 block, u32 count);
void cd_check(struct port *p); // is there a disc in it now ?
void cd_retry(struct port *p); // a read didn't work: find out why

// ---- main.c ----
// There's a disk (or a disc), or there isn't any more (with the lock)
void vfs_add_disk(struct port *p);
void vfs_remove_disk(struct port *p);
// Tell whoever wants to know how much of it was done (0: it didn't work). For a read, reply has the data
// after it
void answer(const struct request *r, u32 count, vfs_disk_read_reply *reply);

#endif
