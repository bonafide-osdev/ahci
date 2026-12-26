//              ---- disk.c ----
// this source code (making up part of the ahci driver)
// is copyright 2008 ScottNZ LTD, ALL RIGHTS RESERVED
// this code is covered by the BGL (BFOS Global License)

// What a disk says about itself, and having it keep what's been written

#include "stdio.h"
#include "string.h"
#include "sys/os.h"

#include "ahci.h"

// Some of the words of what it says. (See IDENTIFY DEVICE in the ATA specification)
#define WORD_SERIAL 10
#define WORD_MODEL 27
#define WORD_CAPACITY 60 // (two of them: for LBA28)
#define WORD_DIRECTION 62 // (only CD drives have this one)
#define WORD_COMMANDS 83
#define COMMANDS_VALID 0xC000 // (these two bits are 01)
#define COMMANDS_LBA48 (1 << 10)
#define COMMANDS_FLUSH (1 << 12)
#define COMMANDS_FLUSH_48 (1 << 13)
#define WORD_CAPACITY_48 100 // (four)
#define WORD_SECTOR 106
#define SECTOR_VALID 0xC000 // (01 again)
#define SECTOR_IS_BIG (1 << 12)
#define WORD_SECTOR_SIZE 117 // (two, and it's in words too)

// Its text has the bytes of each word the wrong way around, and spaces at the end
static void get_text(const u16 *words, size_t count, char *to){
	size_t length = 0;
	for(size_t i = 0; i < count * 2; i++){
		const char c = words[i / 2] >> ((i % 2 == 0) ? 8 : 0);
		to[i] = (c >= ' ' && c < 127) ? c : ' ';
		length = (to[i] != ' ') ? i + 1 : length;
	}
	to[length] = '\0';
}

static u64 get_number(const u16 *words, size_t count){
	u64 number = 0;
	for(size_t i = count; i > 0; i--){
		number = number << 16 | words[i - 1];
	}
	return number;
}

bool disk_identify(struct port *p, device_type type, struct identity *disk){
	u16 words[256];
	if(!request_own_command(p, (type == device_cd) ? ATA_IDENTIFY_PACKET : ATA_IDENTIFY, NULL, sizeof(words))){
		printf("AHCI: port %u's device doesn't say what it is\n", (unsigned)p->number);
		return false;
	}
	memcpy(words, own_data(p), sizeof(words));
	*disk = (struct identity){ .type = type };
	get_text(&words[WORD_MODEL], 20, disk->model);
	get_text(&words[WORD_SERIAL], 10, disk->serial);
	if(type == device_cd){
		disk->block_size = CD_SECTOR;
		disk->says_direction = (words[WORD_DIRECTION] & 0x8000) != 0;
		return true;
	}
	const u16 commands = ((words[WORD_COMMANDS] & COMMANDS_VALID) == 0x4000) ? words[WORD_COMMANDS] : 0;
	disk->lba48 = (commands & COMMANDS_LBA48) != 0;
	disk->has_cache = (commands & (disk->lba48 ? COMMANDS_FLUSH_48 : COMMANDS_FLUSH)) != 0;
	disk->blocks = disk->lba48 ? get_number(&words[WORD_CAPACITY_48], 4) : get_number(&words[WORD_CAPACITY], 2);
	disk->block_size = 512;
	if((words[WORD_SECTOR] & SECTOR_VALID) == 0x4000 && (words[WORD_SECTOR] & SECTOR_IS_BIG)){
		disk->block_size = get_number(&words[WORD_SECTOR_SIZE], 2) * 2;
	}
	if(disk->blocks == 0 || disk->block_size < 512 || disk->block_size > VFS_DISK_READ_MAX){
		printf("AHCI: can't use port %u's disk (%u blocks of %u bytes)\n", (unsigned)p->number,
			(unsigned)disk->blocks, (unsigned)disk->block_size);
		return false;
	}
	return true;
}

// It takes a while, so it isn't done for each write
void disk_tidy(struct port *p){
	if(!p->changed){
		p->next_flush = now() + SECOND;
	}else if(now() >= p->next_flush && p->flushes == 0){
		const struct request r = { .type = request_flush, .id = p->id, .count = 1, .time = 30 * SECOND };
		request_add(p, &r, NULL);
		p->next_flush = now() + SECOND;
	}
}
