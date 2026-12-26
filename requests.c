//              ---- requests.c ----
// this source code (making up part of the ahci driver)
// is copyright 2008 ScottNZ LTD, ALL RIGHTS RESERVED
// this code is covered by the BGL (BFOS Global License)

// What a port's disk has to do. Each request has a slot, which the controller does by itself. When there
// are none left, they wait for one

#include <stddef.h>
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "sys/os.h"

#include "ahci.h"

#define FIRST_SLOT (OWN_SLOT + 1) // (for everyone else's)

// What's been written to memory has to be there before the controller's told about it. (x86 writes
// in order, and reads in order: it's just the compiler that wouldn't)
static void barrier(void){
	__atomic_signal_fence(__ATOMIC_SEQ_CST);
}

static u8 *slot_data(const struct port *p, u32 slot){
	return &p->shared->buffers[slot].bytes[sizeof(vfs_disk_read_reply)];
}

static u32 slot_address(const struct port *p, u32 slot){
	return p->physical + offsetof(struct shared, buffers) + slot * sizeof(union buffer) + sizeof(vfs_disk_read_reply);
}

static u8 get_command(const struct port *p, const struct request *r){
	const bool lba48 = p->disk.lba48;
	switch(r->type){
		case request_read:
			return (p->disk.type == device_cd) ? ATA_PACKET : lba48 ? ATA_READ_48 : ATA_READ;
		case request_write:
			return lba48 ? ATA_WRITE_48 : ATA_WRITE;
		case request_flush:
			return lba48 ? ATA_FLUSH_48 : ATA_FLUSH;
		default:
			return r->command;
	}
}

// Write what the controller needs to know about a request
static void fill_command(struct port *p, u32 slot){
	const struct request *r = &p->slots[slot];
	struct command_table *t = &p->shared->tables[slot];
	const u8 command = get_command(p, r);
	const bool is_packet = (command == ATA_PACKET);
	memset(t, 0, sizeof(*t));
	t->fis[0] = FIS_COMMAND;
	t->fis[1] = FIS_IS_COMMAND;
	t->fis[2] = command;
	if(is_packet){
		if(r->length > 0){
			t->fis[3] = PACKET_DMA | (p->disk.says_direction ? PACKET_DMA_READ : 0);
		}
		if(r->packet != NULL){
			memcpy(t->packet, r->packet, CD_PACKET);
		}else{
			cd_read_packet(t->packet, r->block, r->count);
		}
	}else if(r->type == request_read || r->type == request_write){
		t->fis[4] = r->block;
		t->fis[5] = r->block >> 8;
		t->fis[6] = r->block >> 16;
		t->fis[7] = DEVICE_LBA;
		if(p->disk.lba48){
			t->fis[8] = r->block >> 24;
			t->fis[9] = r->block >> 32;
			t->fis[10] = r->block >> 40;
		}else{
			t->fis[7] |= r->block >> 24 & 0xF;
		}
		t->fis[12] = r->count;
		t->fis[13] = r->count >> 8;
	}
	if(r->length > 0){
		t->areas[0].address = slot_address(p, slot);
		t->areas[0].length = r->length - 1;
	}
	p->shared->headers[slot] = (struct command_header){
		.flags = HEADER_FIS_WORDS | (is_packet ? HEADER_PACKET : 0) | (r->type == request_write ? HEADER_WRITE : 0),
		.areas = (r->length > 0) ? 1 : 0,
		.table = p->physical + offsetof(struct shared, tables) + slot * sizeof(struct command_table),
	};
}

static void issue(struct port *p, u32 slots){
	const u64 start = now();
	for(u32 i = 0; i < SLOTS; i++){
		if(slots & (1u << i)){
			p->shared->headers[i].done = 0;
			p->ends[i] = start + p->slots[i].time;
		}
	}
	p->issued |= slots;
	barrier();
	port_set(p, PORT_ISSUE, slots);
}

static void use_slot(struct port *p, u32 slot, const struct request *r, const void *data){
	p->slots[slot] = *r;
	if(r->type == request_write){
		memcpy(slot_data(p, slot), data, r->length);
	}
	p->filled |= 1u << slot;
}

static int find_slot(const struct port *p){
	for(u32 i = FIRST_SLOT; i < p->controller->slots; i++){
		if(!(p->filled & (1u << i))){
			return i;
		}
	}
	return -1;
}

static void use_empty_slots(struct port *p){
	int slot;
	while(p->waiting != NULL && (slot = find_slot(p)) >= 0){
		struct waiting *w = p->waiting;
		p->waiting = w->next;
		use_slot(p, slot, &w->r, w->data);
		free(w);
	}
}

static u32 lowest(u32 slots){
	return slots & -slots;
}

void requests_push(struct port *p){
	const u32 own = 1u << OWN_SLOT;
	if(p->needs_reset){
		return;
	}
	use_empty_slots(p);
	u32 ready = p->filled & ~p->issued & ~p->parked;
	if(p->only_own || p->parked != 0){
		ready &= own; // (asking about what went wrong has to be next)
	}else if(p->alone != 0){
		ready = (p->issued == 0) ? lowest(p->alone & ready) : 0;
	}
	for(u32 i = 0; i < SLOTS; i++){
		if(ready & (1u << i)){
			fill_command(p, i);
		}
	}
	if(ready != 0){
		issue(p, ready);
	}
}

static void free_slot(struct port *p, u32 slot){
	const u32 not = ~(1u << slot);
	p->filled &= not;
	p->issued &= not;
	p->alone &= not;
	p->parked &= not;
	p->over &= not;
}

// It's over. (The slot's data is still there)
static void finish(struct port *p, u32 slot, bool ok){
	struct request r = p->slots[slot];
	if(r.type != request_own){
		if(ok){
			p->resets = 0;
		}
		if(r.id != p->id){
			ok = false; // (there's another disc now, or none)
		}
	}
	if(!ok && r.type == request_read && p->disk.type == device_cd && r.id == p->id && r.tries < CD_TRIES - 1 && !p->only_own){
		// (its thread finds out if there's still a disc, and tries again)
		p->issued &= ~(1u << slot);
		p->alone &= ~(1u << slot);
		p->parked |= 1u << slot;
		return;
	}
	free_slot(p, slot);
	switch(r.type){
		case request_write:
			p->changed = p->changed || p->disk.has_cache; // (some of it could have been, if it failed)
			break;
		case request_flush:
			p->flushes--;
			p->sync_failed = p->sync_failed || !ok;
			ok = !p->sync_failed;
			if(r.from.id != 0){
				p->sync_failed = false; // (they know now)
			}
			break;
		case request_own:
			p->own_done = true;
			p->own_worked = ok;
			return;
		default:
			break;
	}
	if(!ok){
		static const char *const names[] = { [request_read] = "read", [request_write] = "write to", [request_flush] = "flush" };
		printf("AHCI: couldn't %s port %u's disk (at block %u)\n", names[r.type], (unsigned)p->number, (unsigned)r.block);
	}
	answer(&r, ok ? r.count : 0, &p->shared->buffers[slot].reply);
}

void requests_finished(struct port *p){
	if(p->issued == 0){
		return;
	}
	const u32 done = p->issued & ~port_get(p, PORT_ISSUE);
	barrier();
	for(u32 i = 0; i < SLOTS; i++){
		if(done & (1u << i)){
			// (a CD drive can have less than what was asked for)
			const bool is_cd = p->disk.type == device_cd && p->slots[i].type == request_read;
			finish(p, i, !is_cd || p->shared->headers[i].done == p->slots[i].length);
		}
	}
	if(done != 0){
		requests_push(p);
	}
}

void requests_recover(struct port *p){
	const u32 left = p->issued;
	port_set(p, PORT_CONTROL, port_get(p, PORT_CONTROL) & ~PORT_GO); // (it forgets the others)
	const u64 start = now();
	while((port_get(p, PORT_CONTROL) & PORT_GOING) && now() - start < SECOND / 2){
		yield();
	}
	port_set(p, PORT_ERRORS, 0xFFFFFFFF);
	// (PxCMD.CCS should say which one it was, but qemu's doesn't)
	const bool is_only = (left != 0 && left == lowest(left));
	if((port_get(p, PORT_CONTROL) & PORT_GOING) || (port_get(p, PORT_STATUS) & (STATUS_BUSY | STATUS_DATA))){
		p->needs_reset = true;
		p->over |= is_only ? left : 0;
		return;
	}
	p->issued = 0;
	if(is_only){
		finish(p, __builtin_ctz(left), false);
	}else{
		p->alone |= left;
	}
	port_set(p, PORT_CONTROL, port_get(p, PORT_CONTROL) | PORT_GO);
	requests_push(p);
}

void requests_check_time(struct port *p){
	const u64 time = now();
	for(u32 i = 0; i < SLOTS; i++){
		if((p->issued & (1u << i)) && time > p->ends[i]){
			printf("AHCI: port %u's disk is taking too long\n", (unsigned)p->number);
			p->needs_reset = true;
			p->over |= 1u << i; // (the controller could still write to its memory, until it's stopped)
		}
	}
}

void requests_again(struct port *p){
	const u32 over = p->over | (p->filled & (1u << OWN_SLOT)); // (whatever wanted that will ask again)
	p->alone |= p->issued & ~over;
	p->issued = 0;
	for(u32 i = 0; i < SLOTS; i++){
		if(over & (1u << i)){
			p->slots[i].tries = CD_TRIES;
			finish(p, i, false);
		}
	}
}

void requests_retry(struct port *p){
	for(u32 i = 0; i < SLOTS; i++){
		if(p->parked & (1u << i)){
			p->slots[i].tries++;
			p->parked &= ~(1u << i);
			p->alone |= 1u << i;
			if(p->slots[i].id != p->id){
				finish(p, i, false);
			}
		}
	}
	requests_push(p);
}

void requests_fail_all(struct port *p){
	p->only_own = true; // (so that none of them are tried again)
	p->issued = 0;
	for(u32 i = 0; i < SLOTS; i++){
		if(p->filled & (1u << i)){
			finish(p, i, false);
		}
	}
	while(p->waiting != NULL){
		struct waiting *w = p->waiting;
		p->waiting = w->next;
		if(w->r.type == request_flush){
			p->flushes--;
		}
		vfs_disk_read_reply reply;
		answer(&w->r, 0, &reply);
		free(w);
	}
}

void request_add(struct port *p, const struct request *r, const void *data){
	if(r->type == request_flush){
		p->flushes++;
		p->changed = false;
	}
	const int slot = (p->waiting == NULL) ? find_slot(p) : -1;
	if(slot >= 0){
		use_slot(p, slot, r, data);
		requests_push(p);
		return;
	}
	const size_t length = (r->type == request_write) ? r->length : 0;
	struct waiting *w = malloc(sizeof(struct waiting) + length);
	if(w == NULL){
		printf("AHCI: no memory for a request\n");
		if(r->type == request_flush){
			p->flushes--;
			p->changed = true;
		}
		vfs_disk_read_reply reply;
		answer(r, 0, &reply);
		return;
	}
	w->next = NULL;
	w->r = *r;
	if(length > 0){
		memcpy(w->data, data, length);
	}
	struct waiting **last = &p->waiting;
	while(*last != NULL){
		last = &(*last)->next;
	}
	*last = w;
}

bool request_own_command(struct port *p, u8 command, const u8 *packet, u32 length){
	const struct request r = {
		.type = request_own,
		.command = command,
		.packet = packet,
		.length = length,
		.time = 10 * SECOND,
	};
	if(p->needs_reset){
		return false;
	}
	p->own_done = p->own_worked = false;
	use_slot(p, OWN_SLOT, &r, NULL);
	requests_push(p);
	for(u32 i = 0; !p->own_done; i++){
		if(p->needs_reset){
			return false; // (requests_again has it)
		}
		pthread_mutex_unlock(&p->lock);
		if(i < 1000){
			yield();
		}else{
			thread_sleep(10);
		}
		pthread_mutex_lock(&p->lock);
		requests_finished(p);
		requests_check_time(p);
	}
	return p->own_worked;
}

void requests_forget(struct port *p, cap_id from){
	for(u32 i = 0; i < SLOTS; i++){
		if((p->filled & (1u << i)) && p->slots[i].from.id == from.id){
			p->slots[i].from.id = 0;
		}
	}
	for(struct waiting *w = p->waiting; w != NULL; w = w->next){
		if(w->r.from.id == from.id){
			w->r.from.id = 0;
		}
	}
}
