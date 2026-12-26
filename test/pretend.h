//              ---- pretend.h ----
// this source code (making up part of the ahci driver)
// is copyright 2008 ScottNZ LTD, ALL RIGHTS RESERVED
// this code is covered by the BGL (BFOS Global License)

// A pretend controller, with disks that go wrong, and are pulled out: qemu's can't be

#ifndef pretend_h
#define pretend_h

#include "sys/types.h"

#define PORTS 3
#define FASTER 20 // time goes this much faster for the driver
#define BLOCKS 4096 // (each disk has this many, of 512 bytes)

struct pretend_disk {
	const char *serial;
	u8 *data;
	u32 bad; // this block can't be used, ever (0: they all can)
};

// What can happen to a command
enum fault { fault_none, fault_error, fault_hang, fault_link, fault_no_interrupt, fault_count };

void pretend_start(void);
void pretend_plug(u32 port, struct pretend_disk *disk); // (NULL: pull out what's there)
void pretend_fault(u32 port, enum fault fault); // the next command that it does has this
bool pretend_has(u32 port, u64 block); // could it still do something that starts there ?
void pretend_check(const char *what, bool ok); // stop if it's wrong
void real_sleep(u32 us);

#endif
