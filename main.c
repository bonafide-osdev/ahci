//              ---- main.c ----
// this source code (making up part of the ahci driver)
// is copyright 2008 ScottNZ LTD, ALL RIGHTS RESERVED
// this code is covered by the BGL (BFOS Global License)

// SATA disks, and CD drives, on controllers that have AHCI (which is all of the newer ones)

#include "stdio.h"
#include "stdlib.h"
#include "sys/os.h"
#include "devmgr/devmgr.h"
#include "vfs/disk.h"

#include "ahci.h"

// Any of the packets that devmgr, VFS or an FS driver sends
union packet {
	devmgr_packet header; // (VFS's is the same)
	devmgr_driver_find_device device;
	devmgr_device_get_info info;
	devmgr_driver_engine_connect engine;
	vfs_disk_read read;
	vfs_disk_write write;
	vfs_disk_sync sync;
	char data[sizeof(vfs_disk_write) + VFS_DISK_READ_MAX];
	vfs_disk_fs_driver fs;
};

#define PCI_BAR5 0x24 // (where AHCI's registers are)
#define REQUEST_TIME (8 * SECOND) // (FS drivers don't wait for more than 10)
#define FLUSH_TIME (30 * SECOND)

static struct controller *controllers = NULL;
static cap_id vfs = { 0 }; // (once it has us)

// ---- VFS's ids for disks: which controller and port, and a count, so each disk has a new one ----
#define DISK_ID(count, controller, port) ((u32)(count) << 16 | (controller) << 8 | (port))

static struct port *find(u32 id){
	const struct controller *c = controllers;
	while(c != NULL && c->number != (id >> 8 & 0xFF)){
		c = c->next;
	}
	return (c != NULL && (id & 0xFF) < MAX_PORTS) ? c->ports[id & 0xFF] : NULL;
}

static u32 new_id(const struct port *p){
	static u16 last = 0;
	u16 count;
	do{
		count = __atomic_add_fetch(&last, 1, __ATOMIC_RELAXED);
	}while(count == 0);
	return DISK_ID(count, p->controller->number, p->number);
}

static bool tell_vfs(const void *what, size_t size){
	if(!ipc_reply(vfs, (void *)what, size, NULL, 0)){
		printf("AHCI: couldn't talk to VFS\n");
		return false;
	}
	return true;
}

static void register_disk(struct port *p){
	const vfs_disk_register vdr = {
		.header = { VFS_DISK_REGISTER, sizeof(vdr) - sizeof(vfs_packet) },
		.localid = p->id,
		.block_size = p->disk.block_size,
		.blocks = p->disk.blocks,
		.readable = true,
		.writable = (p->disk.type == device_disk),
	};
	p->told_vfs = tell_vfs(&vdr, sizeof(vdr));
}

void vfs_add_disk(struct port *p){
	p->id = new_id(p);
	p->told_vfs = false;
	if(vfs.id != 0){
		register_disk(p);
	}
}

void vfs_remove_disk(struct port *p){
	const vfs_disk_gone vdg = {
		.header = { VFS_DISK_GONE, sizeof(vdg) - sizeof(vfs_packet) },
		.localid = p->id,
	};
	if(p->told_vfs && vfs.id != 0){
		tell_vfs(&vdg, sizeof(vdg));
	}
	p->told_vfs = false;
}

static void for_all_ports(void (*what)(struct port *p, cap_id cap), cap_id cap){
	for(const struct controller *c = controllers; c != NULL; c = c->next){
		for(u32 i = 0; i < MAX_PORTS; i++){
			struct port *p = c->ports[i];
			if(p != NULL){
				pthread_mutex_lock(&p->lock);
				what(p, cap);
				pthread_mutex_unlock(&p->lock);
			}
		}
	}
}

static void register_if_new(struct port *p, cap_id cap){
	(void)cap;
	if(p->id != 0 && !p->told_vfs){
		register_disk(p);
	}
}

static void engine_connected(cap_id cap){
	vfs = cap;
	for_all_ports(register_if_new, cap);
}

static void program_gone(cap_id cap){
	for_all_ports(requests_forget, cap);
	cap_destroy(cap); // (it's ours to free. There's one for each disk that an FS driver has had)
}

// ---- Finding controllers ----
// devmgr has found us one
static void device_found(u32 id){
	static u32 count = 0;
	struct controller *c = calloc(1, sizeof(struct controller));
	if(c == NULL || count > 0xFF){
		printf("AHCI: no memory for a controller\n");
		free(c);
		return;
	}
	c->device = id;
	c->number = count++;
	c->next = controllers;
	controllers = c;
	if(!devmgr_dev_get_info(id, devmgr_mem, 0)){ // (this lets it use memory. The others come after it)
		printf("AHCI: couldn't ask devmgr about a controller\n");
	}
}

static void got_info(const devmgr_device_get_info *ddgi){
	struct controller *c = controllers;
	while(c != NULL && c->device != ddgi->Did){
		c = c->next;
	}
	if(c == NULL || c->ready){
		return;
	}
	const u64 value = ddgi->info.start;
	bool asked = true;
	switch(ddgi->dit){
		case devmgr_mem:
			asked = devmgr_dev_get_info(c->device, devmgr_cust, PCI_BAR5);
			break;
		case devmgr_cust:
			c->base = value & ~0xFu;
			asked = devmgr_dev_get_info(c->device, devmgr_irq, DEVMGR_IRQ_MESSAGE);
			break;
		case devmgr_irq:
			c->irq = value;
			if(c->base == 0 || value == 0){
				printf("AHCI: controller %u isn't set up (registers at 0x%x, IRQ %u)\n",
					(unsigned)c->number, (unsigned)c->base, (unsigned)value);
			}else{
				controller_start(c);
			}
			break;
		default:
			break;
	}
	if(!asked){
		printf("AHCI: couldn't ask devmgr about a controller\n");
	}
}

// ---- What disks are asked to do ----
void answer(const struct request *r, u32 count, vfs_disk_read_reply *reply){
	static const u32 types[] = {
		[request_read] = VFS_DISK_READ, [request_write] = VFS_DISK_WRITE, [request_flush] = VFS_DISK_SYNC,
	};
	const size_t size = sizeof(*reply) + ((r->type == request_read && count > 0) ? r->length : 0);
	if(r->from.id == 0){
		return;
	}
	*reply = (vfs_disk_read_reply){
		.header = { types[r->type], size - sizeof(vfs_packet) },
		.localid = r->id,
		.uid = r->uid,
		.count = count,
	};
	if(!ipc_reply(r->from, reply, size, NULL, 0)){
		printf("AHCI: couldn't answer an FS driver\n");
	}
}

static bool is_possible(const struct port *p, const struct request *r){
	const struct identity *d = &p->disk;
	return r->type == request_flush || (r->count > 0 && r->count <= VFS_DISK_READ_MAX / d->block_size
		&& r->block < d->blocks && r->count <= d->blocks - r->block
		&& (r->type == request_read || d->type == device_disk));
}

// (An FS driver only has a cap for us if VFS gave it one). length is how much data there is to write
static void ask(struct request *r, const void *data, size_t length){
	struct port *p = find(r->id);
	bool ok = false;
	if(p != NULL){
		pthread_mutex_lock(&p->lock);
		ok = (p->id == r->id && is_possible(p, r));
		if(ok){
			r->length = (r->type != request_flush) ? r->count * p->disk.block_size : 0;
			ok = (r->type != request_write || r->length == length);
		}
		if(ok && r->type == request_flush && !p->changed && p->flushes == 0){
			vfs_disk_read_reply reply; // (it's done already)
			answer(r, p->sync_failed ? 0 : 1, &reply);
			p->sync_failed = false;
		}else if(ok){
			request_add(p, r, data);
		}
		pthread_mutex_unlock(&p->lock);
	}
	if(!ok){
		vfs_disk_read_reply reply;
		answer(r, 0, &reply);
	}
}

static void ask_read(cap_id from, const vfs_disk_read *vdr){
	ask(&(struct request){ .type = request_read, .from = from, .id = vdr->localid, .uid = vdr->uid,
		.block = vdr->block, .count = vdr->count, .time = REQUEST_TIME }, NULL, 0);
}

static void ask_write(cap_id from, const vfs_disk_write *vdw, size_t length){
	ask(&(struct request){ .type = request_write, .from = from, .id = vdw->localid, .uid = vdw->uid,
		.block = vdw->block, .count = vdw->count, .time = REQUEST_TIME }, vdw->data, length);
}

static void ask_sync(cap_id from, const vfs_disk_sync *vds){
	ask(&(struct request){ .type = request_flush, .from = from, .id = vds->localid, .uid = vds->uid,
		.count = 1, .time = FLUSH_TIME }, NULL, 0);
}

static void handle_message(cap_id from, const union packet *p, size_t size){
	const bool devmgr = (from.id == devmgr_get_cap().id);
	const u32 type = p->header.type;
	if(devmgr && size == sizeof(p->device) && type == DEVMGR_DRIVER_FIND_DEVICE){
		device_found(p->device.Did);
	}else if(devmgr && size == sizeof(p->info) && type == DEVMGR_DEVICE_GET_INFO){
		got_info(&p->info);
	}else if(devmgr && size == sizeof(p->engine) && type == DEVMGR_DRIVER_ENGINE_CONNECT){
		engine_connected(p->engine.cap);
	}else if(!devmgr && size == sizeof(p->read) && type == VFS_DISK_READ){
		ask_read(from, &p->read);
	}else if(!devmgr && size >= sizeof(p->write) && type == VFS_DISK_WRITE){
		ask_write(from, &p->write, size - sizeof(p->write));
	}else if(!devmgr && size == sizeof(p->sync) && type == VFS_DISK_SYNC){
		ask_sync(from, &p->sync);
	}else if(!devmgr && size == sizeof(p->fs) && type == VFS_DISK_FS_DRIVER){
		printf("AHCI: an FS driver has disk 0x%x\n", (unsigned)p->fs.localid);
	}else{
		printf("AHCI: not handling 0x%x atm\n", (unsigned)type);
	}
}

int main(void){
	if(!devmgr_driv_init("AHCI", "DISK", "STORAGE")
			|| !devmgr_driv_find_class("PCI", DEVMGR_CLASS(1, 6, 1), DEVMGR_CLASS_ALL)){
		printf("AHCI: FAILURE telling devmgr about us\n");
		return 1;
	}
	printf("AHCI: started\n");
	while(1){
		static union packet p;
		cap_id from = { CAP_ALL };
		const size_t size = ipc_recv(&from, &p, sizeof(p), NULL, 0, true);
		if(size >= sizeof(p.header)){
			handle_message(from, &p, size);
		}else if(size == 0 && from.id != CAP_ALL && from.id != vfs.id && from.id != devmgr_get_cap().id){
			program_gone(from);
		}else{
			yield(); // (NPM's doesn't wait)
		}
	}
}
