//              ---- controller.c ----
// this source code (making up part of the ahci driver)
// is copyright 2008 ScottNZ LTD, ALL RIGHTS RESERVED
// this code is covered by the BGL (BFOS Global License)

#include "stdio.h"
#include "sys/os.h"
#include "extra/threads.h"
#include "devmgr/devmgr.h"

#include "ahci.h"

#define THREAD_STACK 0x4000

u64 now(void){
	u64 time = 0;
	get_time(&time);
	return time;
}

// Wait until none of these bits are set. (ms is roughly how long)
static bool wait_clear(const struct controller *c, u32 which, u32 bits, u32 ms){
	for(u32 waited = 0; host_get(c, which) & bits; waited += 10){
		if(waited >= ms){
			return false;
		}
		thread_sleep(10);
	}
	return true;
}

// The BIOS could be using it, to pretend that there are IDE disks
static void take_from_bios(const struct controller *c){
	if(!(host_get(c, HOST_CAP2) & CAP2_HANDOFF)){
		return;
	}
	host_set(c, HOST_HANDOFF, host_get(c, HOST_HANDOFF) | HANDOFF_OS);
	thread_sleep(30); // (it says that it's busy within 25 ms, if it is)
	if(!wait_clear(c, HOST_HANDOFF, HANDOFF_BIOS | HANDOFF_BUSY, 2000)){
		printf("AHCI: the BIOS still has controller %u, but we need it\n", (unsigned)c->number);
	}
}

static bool reset(const struct controller *c){
	const u32 ports = host_get(c, HOST_PORTS);
	host_set(c, HOST_CONTROL, host_get(c, HOST_CONTROL) | CONTROL_AHCI);
	host_set(c, HOST_CONTROL, CONTROL_AHCI | CONTROL_RESET);
	if(!wait_clear(c, HOST_CONTROL, CONTROL_RESET, 1000)){
		return false;
	}
	host_set(c, HOST_CONTROL, CONTROL_AHCI);
	if(host_get(c, HOST_PORTS) == 0){
		host_set(c, HOST_PORTS, ports); // (some forget what the BIOS said)
	}
	return true;
}

// Each controller's interrupts have a thread
static void interrupts(void *param){
	const struct controller *c = param;
	while(wait_irq(c->irq)){
		u32 which;
		while((which = host_get(c, HOST_INTERRUPTS) & c->has_ports) != 0){ // (0: it was for another device)
			if(which == c->has_ports && host_get(c, HOST_VERSION) == 0xFFFFFFFF){
				printf("AHCI: controller %u is gone\n", (unsigned)c->number);
				return;
			}
			for(u32 i = 0; i < MAX_PORTS; i++){
				if(which & (1u << i)){
					port_interrupt(c->ports[i]);
				}
			}
			host_set(c, HOST_INTERRUPTS, which); // (after each port's)
		}
	}
	printf("AHCI: FAILURE, can't wait for IRQ %u\n", c->irq);
}

bool controller_start(struct controller *c){
	const u32 page = c->base & ~4095u, offset = c->base & 4095;
	volatile u8 *mapped = palloc(page, 4096);
	if(mapped == NULL){
		printf("AHCI: FAILURE getting controller %u's registers\n", (unsigned)c->number);
		return false;
	}
	c->registers = (volatile u32 *)(mapped + offset);
	if(host_get(c, HOST_VERSION) == 0xFFFFFFFF){
		printf("AHCI: controller %u isn't there\n", (unsigned)c->number);
		return false;
	}
	take_from_bios(c);
	if(!reset(c)){
		printf("AHCI: FAILURE resetting controller %u\n", (unsigned)c->number);
		return false;
	}
	devmgr_dev_was_reset(c->device);
	const u32 cap = host_get(c, HOST_CAP), version = host_get(c, HOST_VERSION), ports = host_get(c, HOST_PORTS);
	c->slots = (CAP_SLOTS(cap) < SLOTS) ? CAP_SLOTS(cap) : SLOTS;
	for(u32 i = 0; i < 32; i++){
		if(!(ports & (1u << i))){
			continue;
		}
		if(i >= MAX_PORTS || offset + PORT_START + (i + 1) * PORT_LENGTH > 4096){
			printf("AHCI: can't use controller %u's port %u\n", (unsigned)c->number, (unsigned)i);
			continue;
		}
		c->ports[i] = port_make(c, i);
		if(c->ports[i] == NULL){
			printf("AHCI: no memory for a port\n");
			return false;
		}
		c->has_ports |= 1u << i;
	}
	printf("AHCI: controller %u is version %u.%u, with ports 0x%x, %u commands for each, and IRQ %u\n",
		(unsigned)c->number, (unsigned)(version >> 16), (unsigned)(version >> 8 & 0xFF), (unsigned)c->has_ports,
		(unsigned)CAP_SLOTS(cap), c->irq);
	host_set(c, HOST_INTERRUPTS, 0xFFFFFFFF);
	host_set(c, HOST_CONTROL, CONTROL_AHCI | CONTROL_INTERRUPTS);
	if(create_thread(interrupts, c, THREAD_STACK).id == CAP_ALL){
		printf("AHCI: FAILURE making a thread\n");
		return false;
	}
	c->ready = true;
	// (Any that aren't connected yet have an interrupt when they are)
	thread_sleep(20);
	for(u32 i = 0; i < MAX_PORTS; i++){
		if(c->ports[i] != NULL){
			port_look(c->ports[i]);
		}
	}
	return true;
}
