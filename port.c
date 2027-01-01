//              ---- port.c ----
// this source code (making up part of the ahci driver)
// is copyright 2026-2027 Scott Parlane
// SPDX-License-Identifier: GPL-3.0-only

// A port, and whether it has a disk. While it does, a thread looks after it: it starts it, resets it when
// something goes wrong, and does what has to be done now and then

#include <stddef.h>
#include "stdio.h"
#include "stdlib.h"
#include "string.h"
#include "sys/os.h"
#include "extra/dma.h"
#include "extra/threads.h"

#include "ahci.h"

#define THREAD_STACK 0x4000
#define TICK 100 // how often the thread looks (in ms)
#define MAX_RESETS 5 // give up on a disk if it needs more than this without doing anything

#define LINK_CHANGED (INT_CONNECTED | INT_LINK)
#define LINK_ERRORS (ERROR_CONNECTED | ERROR_LINK)
#define FATAL (INT_LINK_FAILED | INT_DATA_FAILED | INT_HOST_FAILED)
#define INTERRUPTS (INT_REGISTERS | INT_PIO | LINK_CHANGED | FATAL | INT_COMMAND_FAILED)

struct port *port_make(struct controller *c, u32 number){
	struct port *p = calloc(1, sizeof(struct port));
	if(p == NULL || pthread_mutex_init(&p->lock, NULL) != 0){
		free(p);
		return NULL;
	}
	p->controller = c;
	p->number = number;
	p->registers = c->registers + (PORT_START + number * PORT_LENGTH) / 4;
	port_stop(p);
	port_set(p, PORT_CONTROL, port_get(p, PORT_CONTROL) | PORT_SPIN_UP | PORT_POWER);
	port_set(p, PORT_ERRORS, 0xFFFFFFFF);
	port_set(p, PORT_INTERRUPTS, 0xFFFFFFFF);
	port_set(p, PORT_INTERRUPT_ON, LINK_CHANGED);
	return p;
}

// Wait until these bits of a register are this
static bool wait_for(const struct port *p, u32 which, u32 bits, u32 value, u32 time){
	const u64 start = now();
	while((port_get(p, which) & bits) != value){
		if(now() - start > time){
			return false;
		}
		yield();
	}
	return true;
}

static bool stop_commands(const struct port *p){
	port_set(p, PORT_CONTROL, port_get(p, PORT_CONTROL) & ~PORT_GO);
	return wait_for(p, PORT_CONTROL, PORT_GOING, 0, SECOND / 2);
}

bool port_stop(const struct port *p){
	const bool stopped = stop_commands(p);
	port_set(p, PORT_CONTROL, port_get(p, PORT_CONTROL) & ~PORT_RECEIVE);
	return wait_for(p, PORT_CONTROL, PORT_RECEIVING, 0, SECOND / 2) && stopped;
}

static bool has_device(const struct port *p){
	const u32 device = LINK_DEVICE(port_get(p, PORT_LINK));
	return device != DEVICE_NONE && device != DEVICE_OFF;
}

// Give it its memory. Once it has some it keeps that, for the next disk
static bool give_memory(struct port *p){
	if(p->shared == NULL){
		p->shared = dma_alloc((sizeof(struct shared) + 4095) & ~(size_t)4095, &p->physical);
		if(p->shared == NULL){
			printf("AHCI: FAILURE getting memory for port %u\n", (unsigned)p->number);
			return false;
		}
	}
	port_set(p, PORT_COMMANDS, p->physical + offsetof(struct shared, headers));
	port_set(p, PORT_COMMANDS_HIGH, 0);
	port_set(p, PORT_RECEIVED, p->physical + offsetof(struct shared, received));
	port_set(p, PORT_RECEIVED_HIGH, 0);
	return true;
}

// Sleep, and let others use the port meanwhile
static void nap(struct port *p, u32 ms){
	pthread_mutex_unlock(&p->lock);
	thread_sleep(ms);
	pthread_mutex_lock(&p->lock);
}

// Reset the link, and so the disk. false: there's nothing there, or it doesn't work
static bool reset_link(struct port *p){
	u32 control = (port_get(p, PORT_LINK_CONTROL) & ~(LINK_RESET_MASK | LINK_NO_SAVING_MASK)) | LINK_NO_SAVING;
	port_set(p, PORT_LINK_CONTROL, control | LINK_RESET);
	nap(p, 10); // (it needs 1 ms)
	port_set(p, PORT_LINK_CONTROL, control);
	u64 start = now();
	while(LINK_DEVICE(port_get(p, PORT_LINK)) != DEVICE_READY){
		if(now() - start > SECOND){
			p->problem = "there's no link to it";
			return false;
		}
		nap(p, 10);
	}
	port_set(p, PORT_ERRORS, 0xFFFFFFFF); // (its status isn't there until this is)
	start = now();
	while(port_get(p, PORT_STATUS) & (STATUS_BUSY | STATUS_DATA)){ // (it could have to spin up)
		if(!has_device(p) || now() - start > 30 * SECOND){
			p->problem = "it's always busy";
			return false;
		}
		nap(p, 10);
	}
	return true;
}

static bool is_same(const struct identity *a, const struct identity *b){
	return a->type == b->type && strcmp(a->model, b->model) == 0 && strcmp(a->serial, b->serial) == 0
		&& (a->type == device_cd || (a->blocks == b->blocks && a->block_size == b->block_size));
}

static void lose_disk(struct port *p){
	if(p->id != 0){
		vfs_remove_disk(p);
		p->id = 0;
	}
	requests_fail_all(p);
	p->changed = p->sync_failed = false;
	p->disk = (struct identity){ .type = device_none };
}

static void found_disk(struct port *p, const struct identity *disk){
	p->disk = *disk;
	p->next_flush = p->next_check = 0;
	if(disk->type == device_cd){
		printf("AHCI: port %u has a CD drive, %s\n", (unsigned)p->number, disk->model);
		return; // (there could be a disc in it)
	}
	printf("AHCI: port %u has a disk, %s (%u MiB)\n", (unsigned)p->number, disk->model,
		(unsigned)(disk->blocks * disk->block_size >> 20));
	vfs_add_disk(p);
}

// Reset it, and find out what's there now. If it's the same disk, whatever it was asked for is done again.
// false: there isn't one, or it doesn't work
static bool start_disk(struct port *p){
	p->needs_reset = false;
	p->only_own = true;
	requests_finished(p);
	port_set(p, PORT_INTERRUPT_ON, 0); // (the link's interrupts would be about this)
	port_stop(p);
	requests_again(p);
	if(!give_memory(p)){
		return false;
	}
	port_set(p, PORT_CONTROL, (port_get(p, PORT_CONTROL) & ~(PORT_POWER_SAVING | PORT_LINK_MASK))
		| PORT_LINK_ON | PORT_SPIN_UP | PORT_POWER | PORT_RECEIVE);
	const bool there = reset_link(p);
	port_set(p, PORT_ERRORS, 0xFFFFFFFF);
	port_set(p, PORT_INTERRUPTS, 0xFFFFFFFF);
	if(!there){
		return false;
	}
	const u32 signature = port_get(p, PORT_SIGNATURE);
	if(signature != SIGNATURE_DISK && signature != SIGNATURE_CD){
		printf("AHCI: port %u has something that we can't use (0x%x)\n", (unsigned)p->number, (unsigned)signature);
		p->resets = MAX_RESETS; // (and it won't change)
		return false;
	}
	port_set(p, PORT_INTERRUPT_ON, INTERRUPTS);
	port_set(p, PORT_CONTROL, port_get(p, PORT_CONTROL) | PORT_GO);
	struct identity disk;
	if(!disk_identify(p, (signature == SIGNATURE_CD) ? device_cd : device_disk, &disk)){
		p->problem = "it doesn't say what it is";
		return false;
	}
	if(p->disk.type != device_none && !is_same(&p->disk, &disk)){
		printf("AHCI: port %u has a different disk\n", (unsigned)p->number);
		lose_disk(p);
	}
	if(p->disk.type == device_none){
		found_disk(p, &disk);
	}
	p->only_own = false;
	requests_push(p);
	return true;
}

// What has to be done now and then
static void look_after(struct port *p){
	if(!has_device(p)){ // (not every controller has an interrupt for that)
		p->needs_reset = true;
		return;
	}
	requests_finished(p); // (in case there wasn't an interrupt)
	requests_check_time(p);
	if(p->parked != 0 && !p->needs_reset){
		cd_retry(p);
	}
	requests_push(p);
	if(!p->needs_reset && p->disk.type == device_disk){
		disk_tidy(p);
	}
	if(!p->needs_reset && p->disk.type == device_cd && now() >= p->next_check){
		cd_check(p);
		p->next_check = now() + 2 * SECOND;
	}
}

static void start_thread(struct port *p);

static void thread(void *param){
	struct port *p = param;
	pthread_mutex_lock(&p->lock);
	p->needs_reset = true;
	while(!p->needs_reset || (has_device(p) && p->resets++ < MAX_RESETS)){
		if(!p->needs_reset){
			look_after(p);
		}else if(!start_disk(p)){
			p->needs_reset = true;
		}
		nap(p, TICK);
	}
	const bool broken = has_device(p);
	if(broken && p->problem != NULL){
		printf("AHCI: port %u: %s (link 0x%x, status 0x%x, signature 0x%x, control 0x%x)\n", (unsigned)p->number, p->problem,
			(unsigned)port_get(p, PORT_LINK), (unsigned)port_get(p, PORT_STATUS), (unsigned)port_get(p, PORT_SIGNATURE),
			(unsigned)port_get(p, PORT_CONTROL));
	}
	printf("AHCI: port %u %s\n", (unsigned)p->number, broken ? "has something that doesn't work" : "has nothing on it now");
	port_stop(p);
	lose_disk(p);
	p->resets = 0;
	p->has_thread = p->needs_reset = p->only_own = false;
	port_set(p, PORT_ERRORS, 0xFFFFFFFF);
	port_set(p, PORT_INTERRUPTS, 0xFFFFFFFF);
	port_set(p, PORT_INTERRUPT_ON, LINK_CHANGED);
	if(!broken){
		start_thread(p); // (something could have been connected before that)
	}
	pthread_mutex_unlock(&p->lock);
}

// (with the lock)
static void start_thread(struct port *p){
	if(!p->has_thread && has_device(p)){
		p->has_thread = (create_thread(thread, p, THREAD_STACK).id != CAP_ALL);
		if(!p->has_thread){
			printf("AHCI: FAILURE making a thread for port %u\n", (unsigned)p->number);
		}
	}
}

void port_look(struct port *p){
	pthread_mutex_lock(&p->lock);
	start_thread(p);
	pthread_mutex_unlock(&p->lock);
}

void port_interrupt(struct port *p){
	pthread_mutex_lock(&p->lock);
	const u32 why = port_get(p, PORT_INTERRUPTS) & port_get(p, PORT_INTERRUPT_ON);
	if(why & LINK_CHANGED){
		port_set(p, PORT_ERRORS, LINK_ERRORS); // (these interrupts are there until this is done)
	}
	port_set(p, PORT_INTERRUPTS, why);
	if(!p->has_thread){
		start_thread(p);
	}else{
		requests_finished(p);
		if(why & (LINK_CHANGED | FATAL)){
			p->needs_reset = true; // (the thread does that)
		}else if(why & INT_COMMAND_FAILED){
			requests_recover(p);
		}
	}
	pthread_mutex_unlock(&p->lock);
}
