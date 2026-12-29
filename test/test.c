//              ---- test.c ----
// this source code (making up part of the ahci driver)
// is copyright 2008 ScottNZ LTD, ALL RIGHTS RESERVED
// this code is covered by the BGL (BFOS Global License)

// test SEED SECONDS: use the whole driver as devmgr, VFS and FS drivers do, with disks that go wrong and
// come and go. Each request has to have one answer, and what's read has to be what's on that disk

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sys/os.h"
#include "devmgr/devmgr.h"
#include "vfs/disk.h"
#include "ahci.h"
#include "pretend.h"

#define DEVMGR 1
#define VFS 2
#define FS 3 // (and the ones after, one for each port)
#define REQUESTS 20 // (for each port: more than it has slots)
#define DISKS 5
#define AREA (BLOCKS / REQUESTS) // (each request has a part of the disk of its own)

int driver_main(void);

// ---- Messages to the driver ----
struct message {
	struct message *next;
	u32 from;
	size_t size;
	u8 data[];
};
static struct message *messages = NULL, **last = &messages;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;

static void send(u32 from, const void *data, size_t size, const void *more, size_t more_size){
	struct message *m = malloc(sizeof(*m) + size + more_size);
	*m = (struct message){ .from = from, .size = size + more_size };
	memcpy(m->data, data, size);
	if(more_size > 0){
		memcpy(m->data + size, more, more_size);
	}
	pthread_mutex_lock(&lock);
	*last = m;
	last = &m->next;
	pthread_mutex_unlock(&lock);
}

size_t ipc_recv(cap_id *cap, void *message, size_t size, cap_id *transfer, size_t transfer_max, bool block){
	(void)transfer, (void)transfer_max, (void)block;
	while(1){
		pthread_mutex_lock(&lock);
		struct message *m = messages;
		if(m != NULL && (messages = m->next) == NULL){
			last = &messages;
		}
		pthread_mutex_unlock(&lock);
		if(m != NULL){
			const size_t got = m->size;
			pretend_check("room for a message", got <= size);
			cap->id = m->from;
			memcpy(message, m->data, got);
			free(m);
			return got;
		}
		real_sleep(20);
	}
}

// ---- What it does with devmgr ----
bool devmgr_driv_init(const char *name, const char *subclass, const char *class){
	return name && subclass && class;
}

cap_id devmgr_get_cap(void){
	return (cap_id){ .id = DEVMGR };
}

bool devmgr_driv_find_class(const char *bus, u32 sort, u32 mask){
	pretend_check("the class", strcmp(bus, "PCI") == 0 && sort == 0x010601 && mask == 0xFFFFFF);
	const devmgr_driver_find_device found = { .header = { .type = DEVMGR_DRIVER_FIND_DEVICE }, .Did = 7 };
	send(DEVMGR, &found, sizeof(found), NULL, 0);
	return true;
}

bool devmgr_dev_was_reset(u32 dev){
	pretend_check("the device that was reset", dev == 7);
	return true;
}

bool devmgr_dev_get_info(u32 dev, devmgr_info_type dit, u32 extra){
	devmgr_device_get_info info = { .header = { .type = DEVMGR_DEVICE_GET_INFO }, .Did = dev, .dit = dit };
	pretend_check("BAR 5", dit != devmgr_cust || extra == 0x24);
	info.info.start = (dit == devmgr_irq) ? 11 : 0xFEB00000;
	send(DEVMGR, &info, sizeof(info), NULL, 0);
	return true;
}

// ---- And with VFS and the FS drivers ----
static struct pretend_disk disks[DISKS];
static struct side {
	u32 id; // what VFS was told (0: it's gone)
	struct pretend_disk *disk; // (what's plugged in)
	struct pretend_disk *known; // the one that VFS was told about
	u64 changed; // when it was plugged in or pulled out
	bool faulted; // has anything been wrong with it since ?
	struct sent {
		bool waiting;
		bool old; // it was for the disk before this one
		u32 type, uid, block, count;
		u64 when;
		u8 data[VFS_DISK_READ_MAX];
	} sent[REQUESTS];
} sides[PORTS];
static pthread_mutex_t answers = PTHREAD_MUTEX_INITIALIZER;
static u32 good = 0, bad = 0, registered = 0, gone = 0;

static bool only_bad = false; // nothing else is wrong now

static bool covers_bad(const struct side *s, const struct sent *q){
	const u32 block = (s->disk != NULL) ? s->disk->bad : 0;
	return block != 0 && q->type != VFS_DISK_SYNC && block >= q->block && block < q->block + q->count;
}

// Was it noticed soon after it happened ? (Not just because something took too long)
static void check_soon(const struct side *s){
	u64 time;
	get_time(&time);
	pretend_check("it's noticed soon", s->faulted || time - s->changed < 5 * SECOND);
}

static void got_answer(struct side *s, const vfs_disk_read_reply *r, size_t size){
	const u32 i = r->uid % REQUESTS;
	struct sent *q = &s->sent[i];
	pretend_check("an answer to something", q->waiting && q->uid == r->uid && q->type == r->header.type);
	q->waiting = false;
	pretend_check("it's really finished", q->type == VFS_DISK_SYNC || !pretend_has(s - sides, q->block));
	if(q->old && q->type == VFS_DISK_WRITE && s->disk != NULL){
		pretend_check("it isn't written to another disk", memcmp(q->data, s->disk->data + q->block * 512, q->count * 512) != 0);
	}
	if(r->count == 0){
		bad++;
		pretend_check("it only fails if it's bad", !only_bad || covers_bad(s, q));
		return;
	}
	good++;
	pretend_check("it fails if it's bad", q->old || !covers_bad(s, q));
	pretend_check("how much was done", r->count == q->count);
	if(q->type == VFS_DISK_SYNC){
		return;
	}
	if(q->old){
		return;
	}
	const u8 *right = (s->disk != NULL) ? s->disk->data + q->block * 512 : NULL;
	if(q->type == VFS_DISK_READ){
		pretend_check("how much was read", size == sizeof(*r) + q->count * 512);
		pretend_check("what was read", right == NULL || memcmp(r + 1, right, q->count * 512) == 0);
	}else{
		pretend_check("what was written", right == NULL || memcmp(q->data, right, q->count * 512) == 0);
	}
}

bool ipc_reply(cap_id cap, void *message, size_t size, cap_id *transfer, size_t transfer_max){
	(void)transfer, (void)transfer_max;
	pthread_mutex_lock(&answers);
	if(cap.id == VFS){
		const vfs_disk_register *r = message; // (both start the same way)
		struct side *s = &sides[r->localid & 0xFF];
		if(r->header.type == VFS_DISK_REGISTER){
			pretend_check("a new disk", s->id == 0 && r->blocks == BLOCKS && r->block_size == 512 && r->writable);
			s->id = r->localid;
			s->known = s->disk;
			check_soon(s);
			registered++;
		}else{
			pretend_check("a disk that's gone", r->header.type == VFS_DISK_GONE && s->id == r->localid);
			s->id = 0;
			s->known = NULL;
			if(s->disk == NULL){
				check_soon(s);
			}
			gone++;
		}
	}else{
		pretend_check("who it's for", cap.id >= FS && cap.id < FS + PORTS);
		got_answer(&sides[cap.id - FS], message, size);
	}
	pthread_mutex_unlock(&answers);
	return true;
}

bool cap_destroy(cap_id cap){
	(void)cap;
	return true;
}

static bool ask(u32 port, u32 i){
	static u32 uid = 0;
	struct side *s = &sides[port];
	struct sent *q = &s->sent[i];
	u64 when;
	get_time(&when);
	if(q->waiting){
		pretend_check("everything has an answer in the end", when - q->when < 200 * SECOND);
		return false;
	}
	if(s->id == 0){
		return false;
	}
	static const u32 types[] = { VFS_DISK_READ, VFS_DISK_READ, VFS_DISK_READ, VFS_DISK_WRITE, VFS_DISK_WRITE, VFS_DISK_SYNC };
	q->type = types[rand() % 6];
	q->waiting = true;
	q->old = (s->known != s->disk);
	q->when = when;
	uid++;
	q->uid = uid * REQUESTS + i;
	q->count = 1 + rand() % 16;
	q->block = i * AREA + rand() % (AREA - 16);
	if(q->type == VFS_DISK_READ){
		const vfs_disk_read r = { .header = { .type = q->type }, .localid = s->id, .block = q->block, .count = q->count, .uid = q->uid };
		send(FS + port, &r, sizeof(r), NULL, 0);
	}else if(q->type == VFS_DISK_WRITE){
		for(u32 k = 0; k < q->count * 512; k++){
			q->data[k] = rand();
		}
		const vfs_disk_write w = { .header = { .type = q->type }, .localid = s->id, .block = q->block, .count = q->count, .uid = q->uid };
		send(FS + port, &w, sizeof(w), q->data, q->count * 512);
	}else{
		q->count = 1;
		const vfs_disk_sync y = { .header = { .type = q->type }, .localid = s->id, .uid = q->uid };
		send(FS + port, &y, sizeof(y), NULL, 0);
	}
	return true;
}

static bool is_used(const struct pretend_disk *disk){
	for(u32 i = 0; i < PORTS; i++){
		if(sides[i].disk == disk){
			return true;
		}
	}
	return false;
}

// Pull out a disk, or put one in: any that isn't in use
static void change(u32 port){
	struct side *s = &sides[port];
	pthread_mutex_lock(&answers);
	struct pretend_disk *d = &disks[rand() % DISKS]; // (quickly, if there was one)
	s->disk = is_used(d) || (s->disk != NULL && rand() % 2) ? NULL : d;
	for(u32 i = 0; i < REQUESTS; i++){
		s->sent[i].old = true;
	}
	get_time(&s->changed);
	s->faulted = false;
	pretend_plug(port, s->disk);
	pthread_mutex_unlock(&answers);
}

static void *driver(void *param){
	driver_main();
	return param;
}

// Wait until everything has been answered, and every disk that's there is known
static bool is_quiet(void){
	bool quiet = true;
	pthread_mutex_lock(&answers);
	for(u32 i = 0; i < PORTS; i++){
		quiet = quiet && sides[i].known == sides[i].disk;
		for(u32 k = 0; k < REQUESTS; k++){
			quiet = quiet && !sides[i].sent[k].waiting;
		}
	}
	pthread_mutex_unlock(&answers);
	return quiet;
}

static void wait_quiet(void){
	u64 start, time;
	get_time(&start);
	while(!is_quiet()){
		real_sleep(1000);
		get_time(&time);
		pretend_check("it's quiet in the end", time - start < 200 * SECOND);
	}
}

int main(int argc, char **argv){
	const u32 seconds = (argc > 2) ? atoi(argv[2]) : 30;
	static const char *const serials[DISKS] = { "ONE", "TWO", "THREE", "FOUR", "FIVE" };
	setvbuf(stdout, NULL, _IOLBF, 0);
	srand((argc > 1) ? atoi(argv[1]) : 1);
	for(u32 i = 0; i < DISKS; i++){
		disks[i] = (struct pretend_disk){ .serial = serials[i], .data = malloc(BLOCKS * 512) };
		for(u32 k = 0; k < BLOCKS * 512; k++){
			disks[i].data[k] = rand();
		}
	}
	pretend_start();
	sides[0].disk = &disks[0];
	get_time(&sides[0].changed);
	pretend_plug(0, &disks[0]);
	pthread_t thread;
	pthread_create(&thread, NULL, driver, NULL);
	const devmgr_driver_engine_connect connect = { .header = { .type = DEVMGR_DRIVER_ENGINE_CONNECT }, .cap = { .id = VFS } };
	send(DEVMGR, &connect, sizeof(connect), NULL, 0);
	wait_quiet();
	u64 start, time;
	get_time(&start);
	u32 faults = 0, changes = 0;
	do{
		for(u32 port = 0; port < PORTS; port++){
			pthread_mutex_lock(&answers);
			ask(port, rand() % REQUESTS);
			pthread_mutex_unlock(&answers);
			if(rand() % 2000 == 0){
				pthread_mutex_lock(&answers);
				pretend_fault(port, rand() % fault_count);
				sides[port].faulted = true;
				pthread_mutex_unlock(&answers);
				faults++;
			}
			if(rand() % 8000 == 0){
				change(port);
				changes++;
			}
		}
		real_sleep(50);
		get_time(&time);
	}while(time - start < (u64)seconds * FASTER * SECOND);
	for(u32 port = 0; port < PORTS; port++){
		pretend_fault(port, fault_none);
	}
	wait_quiet();
	// (and does it all still work ?)
	for(u32 port = 0; port < PORTS; port++){
		if(sides[port].disk == NULL){
			while(sides[port].disk == NULL){
				change(port);
			}
		}
	}
	wait_quiet();
	for(u32 i = 0; i < DISKS; i++){
		disks[i].bad = 5 * AREA + 20;
	}
	only_bad = true;
	for(u32 n = 0; n < 4000; n++){
		pthread_mutex_lock(&answers);
		ask(rand() % PORTS, rand() % REQUESTS);
		pthread_mutex_unlock(&answers);
		real_sleep(50);
	}
	wait_quiet();
	printf("test: %u worked and %u didn't, with %u faults, and disks put in or pulled out %u times (%u found, %u lost)\n",
		good, bad, faults, changes, registered, gone);
	printf("test: PASS\n");
	fflush(stdout);
	_Exit(0);
}
