//              ---- pretend.c ----
// this source code (making up part of the ahci driver)
// is copyright 2008 ScottNZ LTD, ALL RIGHTS RESERVED
// this code is covered by the BGL (BFOS Global License)

#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "sys/os.h"
#include "extra/dma.h"
#include "extra/threads.h"
#include "ahci.h"
#include "pretend.h"

struct pretend_port {
	pthread_mutex_t lock;
	u32 interrupts, on, control, status, signature, link, link_control, errors, issue;
	u32 headers, received;
	struct pretend_disk *disk;
	enum fault fault;
	bool stuck; // (after an error, until it's stopped)
	bool silent; // the disk has to be reset before it does anything
	u32 stops; // how many times it's been stopped
};
static struct pretend_port ports[PORTS];
static u32 host_interrupts, host_control, handoff = HANDOFF_BIOS;
static u32 registers[1024];

#define MEMORY (16 << 20)
#define MEMORY_AT 0x100000u
static u8 *memory;
static size_t memory_used = 0;

void pretend_check(const char *what, bool ok){
	if(!ok){
		printf("test: WRONG: %s\n", what);
		fflush(stdout);
		abort();
	}
}

void real_sleep(u32 us){
	nanosleep(&(struct timespec){ us / 1000000, (us % 1000000) * 1000 }, NULL);
}

static void *at(u32 address, size_t size){
	pretend_check("DMA to somewhere else", address >= MEMORY_AT && address + size <= MEMORY_AT + MEMORY);
	return memory + (address - MEMORY_AT);
}

// ---- What the disk does ----
static u32 lowest_bit(u32 bits){
	return bits & -bits;
}

static void identify(const struct pretend_disk *disk, u8 *to){
	u16 words[256] = { 0 };
	char serial[21];
	snprintf(serial, sizeof(serial), "%-20s", disk->serial);
	for(size_t i = 0; i < 10; i++){
		words[10 + i] = (u16)(serial[i * 2] << 8 | serial[i * 2 + 1]);
	}
	words[83] = 0x4000 | 1 << 10 | 1 << 12 | 1 << 13;
	words[60] = words[100] = BLOCKS;
	memcpy(to, words, sizeof(words));
}

static u64 get_block(const u8 *fis){
	return fis[4] | fis[5] << 8 | fis[6] << 16 | (u64)fis[8] << 24;
}

static const u8 *get_fis(const struct pretend_port *p, u32 slot){
	const struct command_header *header = (const struct command_header *)at(p->headers, 1024) + slot;
	return ((const struct command_table *)at(header->table, sizeof(struct command_table)))->fis;
}

static bool is_bad(const struct pretend_port *p, u32 slot){
	const u8 *fis = get_fis(p, slot);
	const u64 block = get_block(fis);
	return (fis[2] == ATA_READ_48 || fis[2] == ATA_WRITE_48) && p->disk->bad >= block && p->disk->bad < block + fis[12]
		&& p->disk->bad != 0;
}

bool pretend_has(u32 port, u64 block){
	struct pretend_port *p = &ports[port];
	bool has = false;
	pthread_mutex_lock(&p->lock);
	for(u32 i = 0; i < 32; i++){
		if(p->issue & (1u << i)){
			const u8 *fis = get_fis(p, i);
			has = has || ((fis[2] == ATA_READ_48 || fis[2] == ATA_WRITE_48) && get_block(fis) == block);
		}
	}
	pthread_mutex_unlock(&p->lock);
	return has;
}

static void do_command(struct pretend_port *p, u32 slot){
	struct command_header *header = (struct command_header *)at(p->headers, 1024) + slot;
	const struct command_table *t = at(header->table, sizeof(*t));
	const u8 *fis = t->fis;
	pretend_check("a FIS", fis[0] == 0x27 && fis[1] == 0x80 && (header->flags & 0x1F) == 5);
	const u64 block = get_block(fis);
	const u32 count = fis[12] | fis[13] << 8, length = header->areas ? t->areas[0].length + 1 : 0;
	const bool writes = (header->flags & HEADER_WRITE) != 0;
	u8 *data = length ? at(t->areas[0].address, length) : NULL;
	switch(fis[2]){
		case ATA_IDENTIFY:
			pretend_check("IDENTIFY's length", length == 512 && !writes);
			identify(p->disk, data);
			break;
		case ATA_READ_48:
			pretend_check("a read", length == count * 512 && block + count <= BLOCKS && !writes);
			memcpy(data, p->disk->data + block * 512, length);
			break;
		case ATA_WRITE_48:
			pretend_check("a write", length == count * 512 && block + count <= BLOCKS && writes);
			memcpy(p->disk->data + block * 512, data, length);
			break;
		case ATA_FLUSH_48:
			break;
		default:
			pretend_check("a command", false);
	}
	header->done = length;
}

static void *disk_thread(void *param){
	struct pretend_port *p = param;
	unsigned seed = (unsigned)(p - ports);
	while(1){
		real_sleep(rand_r(&seed) % 4 ? 20 : 500);
		pthread_mutex_lock(&p->lock);
		const u32 next = lowest_bit(p->issue), stops = p->stops;
		if(next != 0 && (p->control & PORT_GO) && !p->stuck && !p->silent && p->disk != NULL){
			pthread_mutex_unlock(&p->lock);
			real_sleep(rand_r(&seed) % 400);
			pthread_mutex_lock(&p->lock);
			if(p->stops == stops && !p->silent && p->disk != NULL && (p->issue & next)){
				const enum fault fault = is_bad(p, (u32)__builtin_ctz(next)) ? fault_error : p->fault;
				p->fault = fault_none;
				if(fault == fault_error){
					p->status = 0x40 | STATUS_ERROR;
					p->interrupts |= INT_COMMAND_FAILED;
					p->stuck = true;
				}else if(fault == fault_hang){
					p->status = 0x40 | STATUS_BUSY;
					p->stuck = true;
				}else if(fault == fault_link){
					p->interrupts |= INT_LINK_FAILED;
					p->stuck = true;
				}else{
					do_command(p, (u32)__builtin_ctz(next));
					p->issue &= ~next;
					p->interrupts |= (fault == fault_no_interrupt) ? 0 : INT_REGISTERS;
				}
			}
		}
		pthread_mutex_unlock(&p->lock);
	}
	return NULL;
}

void pretend_plug(u32 port, struct pretend_disk *disk){
	struct pretend_port *p = &ports[port];
	pthread_mutex_lock(&p->lock);
	p->disk = disk;
	p->silent = true;
	p->fault = fault_none;
	p->status = 0x7F;
	p->errors |= ERROR_LINK | (disk != NULL ? ERROR_CONNECTED : 0);
	p->link = (disk != NULL) ? 0x133 : 0;
	pthread_mutex_unlock(&p->lock);
}

void pretend_fault(u32 port, enum fault fault){
	pthread_mutex_lock(&ports[port].lock);
	ports[port].fault = fault;
	pthread_mutex_unlock(&ports[port].lock);
}

// ---- The registers ----
static u32 port_interrupts(const struct pretend_port *p){
	return p->interrupts | ((p->errors & ERROR_CONNECTED) ? INT_CONNECTED : 0) | ((p->errors & ERROR_LINK) ? INT_LINK : 0);
}

// Which ports want an interrupt ?
static u32 update_host(void){
	for(u32 i = 0; i < PORTS; i++){
		pthread_mutex_lock(&ports[i].lock);
		if(port_interrupts(&ports[i]) & ports[i].on){
			__atomic_or_fetch(&host_interrupts, 1u << i, __ATOMIC_SEQ_CST);
		}
		pthread_mutex_unlock(&ports[i].lock);
	}
	return __atomic_load_n(&host_interrupts, __ATOMIC_SEQ_CST);
}

static u32 read_port(struct pretend_port *p, u32 which){
	switch(which){
		case PORT_COMMANDS: return p->headers;
		case PORT_RECEIVED: return p->received;
		case PORT_INTERRUPTS: return port_interrupts(p);
		case PORT_INTERRUPT_ON: return p->on;
		case PORT_CONTROL: return p->control;
		case PORT_STATUS: return p->status;
		case PORT_SIGNATURE: return p->signature;
		case PORT_LINK: return p->link;
		case PORT_LINK_CONTROL: return p->link_control;
		case PORT_ERRORS: return p->errors;
		case PORT_ISSUE: return p->issue;
		default:
			pretend_check("which register it reads", false);
			return 0;
	}
}

static void reset_disk(struct pretend_port *p){
	p->silent = false;
	p->stuck = false;
	p->link = (p->disk != NULL) ? 0x133 : 0;
	p->status = (p->disk != NULL) ? 0x50 : 0x7F;
	p->signature = (p->disk != NULL) ? SIGNATURE_DISK : 0xFFFFFFFF;
	p->errors |= (p->disk != NULL) ? ERROR_CONNECTED | ERROR_LINK : 0;
}

static void control_port(struct pretend_port *p, u32 value){
	value &= ~(PORT_GOING | PORT_RECEIVING);
	if(value & PORT_GO){
		if(!(p->control & PORT_GO)){
			pretend_check("it's ready to start", (value & PORT_RECEIVE) && !(p->status & (STATUS_BUSY | STATUS_DATA)) && !p->silent);
		}
		value |= PORT_GOING;
	}else if(p->control & PORT_GO){
		p->issue = 0;
		p->stops++;
		if(!(p->status & STATUS_BUSY)){
			p->stuck = false;
		}
	}
	p->control = value | ((value & PORT_RECEIVE) ? PORT_RECEIVING : 0);
}

static void write_port(struct pretend_port *p, u32 which, u32 value){
	switch(which){
		case PORT_COMMANDS:
		case PORT_RECEIVED:
			pretend_check("it's stopped while its memory changes", !(p->control & (PORT_GOING | PORT_RECEIVING)));
			*(which == PORT_COMMANDS ? &p->headers : &p->received) = value;
			break;
		case PORT_COMMANDS_HIGH:
		case PORT_RECEIVED_HIGH: pretend_check("a high address", value == 0); break;
		case PORT_INTERRUPTS: p->interrupts &= ~value; break;
		case PORT_INTERRUPT_ON: p->on = value; break;
		case PORT_CONTROL: control_port(p, value); break;
		case PORT_LINK_CONTROL:
			if((value & 0xF) == 1){
				pretend_check("it's stopped before it's reset", !(p->control & PORT_GOING));
				p->link = 0;
			}else if((p->link_control & 0xF) == 1){
				reset_disk(p);
			}
			p->link_control = value;
			break;
		case PORT_ERRORS: p->errors &= ~value; break;
		case PORT_ISSUE:
			pretend_check("it's going when it's told what to do", (p->control & PORT_GO) != 0);
			pretend_check("it isn't told twice", !(p->issue & value));
			p->issue |= value;
			break;
		default: pretend_check("which register it writes", false);
	}
}

u32 pretend_read(volatile u32 *where){
	const u32 which = (u32)(where - registers) * 4;
	if(which >= PORT_START){
		struct pretend_port *p = &ports[(which - PORT_START) / PORT_LENGTH];
		pretend_check("which port", p < &ports[PORTS]);
		pthread_mutex_lock(&p->lock);
		const u32 value = read_port(p, (which - PORT_START) % PORT_LENGTH);
		pthread_mutex_unlock(&p->lock);
		return value;
	}
	switch(which){
		case HOST_CAP: return (PORTS - 1) | 31 << 8;
		case HOST_CONTROL: return host_control;
		case HOST_INTERRUPTS: return update_host();
		case HOST_PORTS: return (1u << PORTS) - 1;
		case HOST_VERSION: return 0x00010301;
		case HOST_CAP2: return CAP2_HANDOFF;
		case HOST_HANDOFF: return handoff;
		default: pretend_check("which of the controller's registers it reads", false); return 0;
	}
}

void pretend_write(volatile u32 *where, u32 value){
	const u32 which = (u32)(where - registers) * 4;
	if(which >= PORT_START){
		struct pretend_port *p = &ports[(which - PORT_START) / PORT_LENGTH];
		pretend_check("which port", p < &ports[PORTS]);
		pthread_mutex_lock(&p->lock);
		write_port(p, (which - PORT_START) % PORT_LENGTH, value);
		pthread_mutex_unlock(&p->lock);
	}else if(which == HOST_CONTROL){
		pretend_check("it's taken from the BIOS first", handoff == HANDOFF_OS);
		host_control = value & ~CONTROL_RESET;
	}else if(which == HOST_INTERRUPTS){
		__atomic_and_fetch(&host_interrupts, ~value, __ATOMIC_SEQ_CST);
	}else if(which == HOST_HANDOFF){
		handoff = HANDOFF_OS;
	}else{
		pretend_check("which of the controller's registers it writes", which == HOST_PORTS);
	}
}

// ---- What the kernel and the libraries do ----
void *palloc(pointer address, size_t size){
	pretend_check("palloc", address == 0xFEB00000 && size == 4096);
	return registers;
}

void *dma_alloc(size_t size, u32 *physical){
	const size_t at_once = (size + 0xFFFF) & ~(size_t)0xFFFF, start = __atomic_fetch_add(&memory_used, at_once, __ATOMIC_SEQ_CST);
	pretend_check("dma_alloc", start + at_once <= MEMORY);
	*physical = MEMORY_AT + (u32)start;
	return memory + start;
}

bool thread_sleep(u32 ms){
	real_sleep(ms * 1000 / FASTER);
	return true;
}

bool yield(void){
	sched_yield();
	return true;
}

bool get_time(u64 *when){
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	*when = ((u64)t.tv_sec * 1000 + (u64)t.tv_nsec / 1000000) * FASTER / 10;
	return true;
}

bool wait_irq(u8 irq){
	pretend_check("which IRQ", irq == 11);
	while(!(host_control & CONTROL_INTERRUPTS) || update_host() == 0){
		real_sleep(20);
	}
	return true;
}

struct start {
	thread_func func;
	void *param;
};

static void *start_thread(void *param){
	const struct start s = *(struct start *)param;
	free(param);
	s.func(s.param);
	return NULL;
}

cap_id create_thread(thread_func func, void *param, size_t stack_size){
	(void)stack_size;
	struct start *s = malloc(sizeof(*s));
	*s = (struct start){ func, param };
	pthread_t thread;
	pretend_check("a thread", pthread_create(&thread, NULL, start_thread, s) == 0);
	pthread_detach(thread);
	return (cap_id){ .id = 0x1234 };
}

void pretend_start(void){
	memory = aligned_alloc(65536, MEMORY);
	memset(memory, 0, MEMORY);
	for(u32 i = 0; i < PORTS; i++){
		pthread_mutex_init(&ports[i].lock, NULL);
		ports[i].status = 0x7F;
		pthread_t thread;
		pthread_create(&thread, NULL, disk_thread, &ports[i]);
	}
}
