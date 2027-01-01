//              ---- registers.h ----
// this source code (making up part of the ahci driver)
// is copyright 2026 Scott Parlane
// SPDX-License-Identifier: GPL-3.0-only

// What the controller has, and what it finds in memory. (The names in brackets are those in the
// AHCI specification, version 1.3.1: chapter 3 has the registers, and 4 the memory)

#ifndef ahci_registers_h
#define ahci_registers_h

#include "sys/types.h"

// ---- The controller's registers ----
#define HOST_CAP 0x00
#define CAP_PORTS(cap) (((cap) & 0x1F) + 1)
#define CAP_SLOTS(cap) ((((cap) >> 8) & 0x1F) + 1)
#define HOST_CONTROL 0x04 // (GHC)
#define CONTROL_RESET (1u << 0)
#define CONTROL_INTERRUPTS (1u << 1)
#define CONTROL_AHCI (1u << 31) // it isn't pretending to be an IDE one
#define HOST_INTERRUPTS 0x08 // (IS) a bit for each port that has one. Write them back to clear them
#define HOST_PORTS 0x0C // (PI) a bit for each port that there is
#define HOST_VERSION 0x10
#define HOST_CAP2 0x24
#define CAP2_HANDOFF (1u << 0)
#define HOST_HANDOFF 0x28 // (BOHC)
#define HANDOFF_BIOS (1u << 0) // the BIOS has it
#define HANDOFF_OS (1u << 1) // and we want it
#define HANDOFF_BUSY (1u << 4) // the BIOS is finishing something

// ---- Each port's ----
#define PORT_START 0x100
#define PORT_LENGTH 0x80
#define PORT_COMMANDS 0x00 // (CLB) where its command headers are
#define PORT_COMMANDS_HIGH 0x04
#define PORT_RECEIVED 0x08 // (FB) and what the disk sends
#define PORT_RECEIVED_HIGH 0x0C
#define PORT_INTERRUPTS 0x10 // (IS) write the bits back to clear them
#define PORT_INTERRUPT_ON 0x14 // (IE) which of those there's an interrupt for:
#define INT_REGISTERS (1u << 0) // (DHRS) most commands end with this
#define INT_PIO (1u << 1) // (PSS) IDENTIFY ends with this
#define INT_CONNECTED (1u << 6) // (PCS) it's there until ERROR_CONNECTED is cleared
#define INT_LINK (1u << 22) // (PRCS) and this until ERROR_LINK is
#define INT_LINK_FAILED (1u << 27) // (IFS)
#define INT_DATA_FAILED (1u << 28) // (HBDS)
#define INT_HOST_FAILED (1u << 29) // (HBFS)
#define INT_COMMAND_FAILED (1u << 30) // (TFES)
#define PORT_CONTROL 0x18 // (CMD)
#define PORT_GO (1u << 0) // (ST) do the commands
#define PORT_SPIN_UP (1u << 1) // (SUD)
#define PORT_POWER (1u << 2) // (POD)
#define PORT_RECEIVE (1u << 4) // (FRE)
#define PORT_RECEIVING (1u << 14) // (FR)
#define PORT_GOING (1u << 15) // (CR)
#define PORT_POWER_SAVING (3u << 26) // (ALPE and ASP)
#define PORT_LINK_MASK (0xFu << 28) // (ICC)
#define PORT_LINK_ON (1u << 28)
#define PORT_STATUS 0x20 // (TFD) the disk's status:
#define STATUS_ERROR (1u << 0)
#define STATUS_DATA (1u << 3) // (DRQ)
#define STATUS_BUSY (1u << 7)
#define PORT_SIGNATURE 0x24 // (SIG) which sort of device it is:
#define SIGNATURE_DISK 0x00000101
#define SIGNATURE_CD 0xEB140101 // (or anything else that uses packets)
#define PORT_LINK 0x28 // (SSTS)
#define LINK_DEVICE(link) ((link) & 0xF) // (DET)
#define DEVICE_OFF 4 // the port's turned off: the BIOS does that to those that nothing's connected to
#define DEVICE_NONE 0
#define DEVICE_READY 3
#define PORT_LINK_CONTROL 0x2C // (SCTL)
#define LINK_RESET_MASK 0xFu
#define LINK_RESET 1u
#define LINK_NO_SAVING_MASK 0xF00u // (IPM)
#define LINK_NO_SAVING 0x300u // it mustn't turn the link off to save power: that looks like the disk's gone
#define PORT_ERRORS 0x30 // (SERR) write the bits back to clear them
#define ERROR_LINK (1u << 16) // (DIAG.N)
#define ERROR_CONNECTED (1u << 26) // (DIAG.X)
#define PORT_ISSUE 0x38 // (CI) a bit for each command that it has to do. It clears them

// ---- Memory ----
struct command_header {
	u16 flags;
	u16 areas; // how many the table has
	u32 done; // how many bytes were copied
	u32 table, table_high;
	u32 reserved[4];
};
_Static_assert(sizeof(struct command_header) == 32, "it's what the controller has");
#define HEADER_FIS_WORDS 5 // how long the command is
#define HEADER_PACKET (1 << 5) // there's a packet with it
#define HEADER_WRITE (1 << 6)

struct command_table {
	u8 fis[64]; // the command
	u8 packet[16]; // (and SCSI's, for a CD drive)
	u8 reserved[48];
	struct {
		u32 address, address_high;
		u32 reserved;
		u32 length; // (less 1)
	} areas[1];
} __attribute__((aligned(128)));
_Static_assert(sizeof(struct command_table) == 256, "they're all in the right place");

#define FIS_COMMAND 0x27
#define FIS_IS_COMMAND 0x80 // (in the second byte: not just for the control register)

// ---- ATA's commands ----
#define ATA_READ 0xC8
#define ATA_READ_48 0x25
#define ATA_WRITE 0xCA
#define ATA_WRITE_48 0x35
#define ATA_FLUSH 0xE7
#define ATA_FLUSH_48 0xEA
#define ATA_IDENTIFY 0xEC
#define ATA_IDENTIFY_PACKET 0xA1
#define ATA_PACKET 0xA0
#define PACKET_DMA 1 // (its features)
#define PACKET_DMA_READ 4 // some want to know which way it goes too
#define DEVICE_LBA 0x40

#endif
