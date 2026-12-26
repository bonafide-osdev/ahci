//              ---- cd.c ----
// this source code (making up part of the ahci driver)
// is copyright 2008 ScottNZ LTD, ALL RIGHTS RESERVED
// this code is covered by the BGL (BFOS Global License)

// CD and DVD drives. They're sent SCSI's commands, in packets. Discs come and go, so the drives are
// asked about that every couple of seconds. (ide does the same)

#include "stdio.h"
#include "string.h"
#include "sys/os.h"

#include "ahci.h"

// SCSI's commands
#define TEST_READY 0x00
#define REQUEST_SENSE 0x03
#define READ_CAPACITY 0x25
#define READ_10 0x28

// What went wrong with the last one
#define SENSE_SIZE 18
#define SENSE_NOT_READY 0x2 // (there's no disc, or it's still looking at it)
#define SENSE_ATTENTION 0x6 // it could be another disc now

void cd_read_packet(u8 packet[CD_PACKET], u64 block, u32 count){
	const u8 read[CD_PACKET] = { READ_10, 0, block >> 24, block >> 16, block >> 8, block, 0, count >> 8, count };
	memcpy(packet, read, sizeof(read));
}

static bool send_packet(struct port *p, const u8 packet[CD_PACKET], u32 length){
	return request_own_command(p, ATA_PACKET, packet, length);
}

// How much did the last one read ?
static u32 length_read(const struct port *p){
	return p->shared->headers[OWN_SLOT].done;
}

// Why didn't that work ? (0: we don't know)
static u8 get_sense(struct port *p){
	const u8 packet[CD_PACKET] = { REQUEST_SENSE, [4] = SENSE_SIZE };
	return (send_packet(p, packet, SENSE_SIZE) && length_read(p) > 2) ? ((const u8 *)own_data(p))[2] & 0xF : 0;
}

// What went wrong could be that there's no disc now, or another one
static void check_gone(struct port *p, u8 sense){
	if(p->id != 0 && (sense == SENSE_NOT_READY || sense == SENSE_ATTENTION)){
		printf("AHCI: the disc in port %u's drive is gone\n", (unsigned)p->number);
		vfs_remove_disk(p);
		p->id = 0;
		p->disk.blocks = 0;
	}
}

static u32 big_endian(const u8 *from){
	return (u32)from[0] << 24 | from[1] << 16 | from[2] << 8 | from[3];
}

void cd_check(struct port *p){
	const u8 test[CD_PACKET] = { TEST_READY }, get_capacity[CD_PACKET] = { READ_CAPACITY };
	if(!send_packet(p, test, 0)){
		check_gone(p, get_sense(p));
		return;
	}
	if(p->id != 0){
		return; // (it's the same one)
	}
	if(!send_packet(p, get_capacity, 8) || length_read(p) != 8){
		get_sense(p);
		return;
	}
	const u8 *capacity = own_data(p); // (the last sector, and how big they are)
	const u32 last = big_endian(capacity), size = big_endian(capacity + 4);
	if(size == CD_SECTOR && last > 0 && last != 0xFFFFFFFF){
		p->disk.blocks = (u64)last + 1;
		printf("AHCI: there's a disc in port %u's drive (%u KiB)\n", (unsigned)p->number,
			(unsigned)(p->disk.blocks * (CD_SECTOR / 1024)));
		vfs_add_disk(p);
	}
}

void cd_retry(struct port *p){
	check_gone(p, get_sense(p));
	requests_retry(p);
}
