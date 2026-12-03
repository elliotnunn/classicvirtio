/* Copyright (c) 2026 Bruno Castello */
/* Licensed under the MIT license */

// Virtio console (QEMU virtio-serial-pci) for Mac OS 9, for UTM's guest
// clipboard: one named port, "org.vim.clipboard", is opened and its byte
// stream is offered to applications through the Device Manager as the
// driver ".VirtioSerial" (Read never blocks, Write waits for the device).
// Structure follows device-input.c.

#include <Devices.h>
#include <DriverServices.h>
#include <Types.h>

#include "allocator.h"
#include "cleanup.h"
#include "printf.h"
#include "panic.h"
#include "transport.h"
#include "virtqueue.h"

#include "device.h"

#include <string.h>

// Virtio 1.x, 5.3 Console Device
enum {
	F_MULTIPORT = 1,

	DEVICE_READY = 0,
	DEVICE_ADD = 1,
	DEVICE_REMOVE = 2,
	PORT_READY = 3,
	CONSOLE_PORT = 4,
	RESIZE = 5,
	PORT_OPEN = 6,
	PORT_NAME = 7,

	MAXPORT = 2, // queues for ports 0..MAXPORT
	NQUEUE = 2 * MAXPORT + 2,
	CTRL_RX = 2,
	CTRL_TX = 3,
	NCTRL = 32, // control buffers each way
	NDATA = 8, // receive buffers for the data port
	DATALEN = 512,
	RINGLEN = 65536, // received bytes not yet read
};

#define PORTNAME "org.vim.clipboard"

struct control {
	uint32_t id;
	uint16_t event;
	uint16_t value;
} __attribute((scalar_storage_order("little-endian")));

// One page each: control receive (with room for a port name),
// control send, data receive, data send
struct ctrlrx { struct control c; char name[128 - sizeof (struct control)]; };

static struct ctrlrx *ctrlrx; static uint32_t ctrlrx_p;
static struct control *ctrltx; static uint32_t ctrltx_p;
static char *datarx; static uint32_t datarx_p;
static char *datatx; static uint32_t datatx_p;

static volatile uint32_t ctrlrx_len[NCTRL];
static volatile uint32_t datarx_len[NDATA];
static int ctrltx_next;
static volatile uint32_t txLen;
static volatile int txDone;

static int port = -1; // the clipboard port's number, once named
static int hostOpen; // the host end is connected
static int hostOpenFor[MAXPORT + 1];

static char ring[RINGLEN];
static volatile uint32_t ringHead, ringTail; // head: next write, tail: next read

DriverDescription TheDriverDescription = {
	kTheDescriptionSignature,
	kInitialDriverDescriptor,
	{"\x0cpci1af4,1003", {0x00, 0x10, 0x80, 0x00}}, // v0.1
	{kDriverIsLoadedUponDiscovery |
		kDriverIsOpenedUponLoad,
		"\x0d.VirtioSerial"},
	{1, // nServices
	{{kServiceCategoryNdrvDriver, kNdrvTypeIsGeneric, {0x00, 0x10, 0x80, 0x00}}}} //v0.1
};

static void ctrlSend(uint32_t id, uint16_t event, uint16_t value);
static void ctrlQueue(int n);
static void dataQueue(int n);
static int rxq(void) { return 2 * port + 2; }
static int txq(void) { return 2 * port + 3; }

int DriverStop(void) {
	printf("Stopping\n");
	return noErr;
}

int DriverStart(short refNum) {
	InitLog();
	sprintf(LogPrefix, "Serial(%d) ", refNum);

	if (!VInit(refNum)) {
		printf("Transport layer failure\n");
		goto openErr;
	};

	void *pages[4];
	uint32_t phys[4];
	for (int i=0; i<4; i++) {
		pages[i] = AllocPages(1, &phys[i]);
		if (pages[i] == NULL) {
			printf("Memory allocation failure\n");
			goto openErr;
		}
		RegisterCleanupVoidPtr(FreePages, pages[i]);
	}
	ctrlrx = pages[0]; ctrlrx_p = phys[0];
	ctrltx = pages[1]; ctrltx_p = phys[1];
	datarx = pages[2]; datarx_p = phys[2];
	datatx = pages[3]; datatx_p = phys[3];

	if (!VGetDevFeature(F_MULTIPORT)) {
		printf("Device has no multiport feature\n");
		goto openErr;
	}
	VSetFeature(F_MULTIPORT, true);
	if (!VFeaturesOK()) {
		printf("Feature negotiation failure\n");
		goto openErr;
	}

	// Every queue up to the highest port we serve must exist:
	// the virtqueue layer polls them in order
	for (int q=0; q<NQUEUE; q++) {
		if (QInit(q, 64) == 0) {
			printf("Virtqueue layer failure (queue %d)\n", q);
			goto openErr;
		}
	}

	VDriverOK();

	for (int i=0; i<NCTRL; i++) ctrlQueue(i);
	ctrlSend(0, DEVICE_READY, 1);

	printf("Ready\n");
	return noErr;
openErr:
	VFail();
	return openErr;
}

// Never blocks: returns what has arrived, possibly nothing
int DriverRead(IOParam *pb) {
	char *buf = pb->ioBuffer;
	long want = pb->ioReqCount, got = 0;

	while (got < want && ringTail != ringHead) {
		buf[got++] = ring[ringTail];
		ringTail = (ringTail + 1) % RINGLEN;
	}
	pb->ioActCount = got;
	return noErr;
}

int DriverWrite(IOParam *pb) {
	const char *buf = pb->ioBuffer;
	long left = pb->ioReqCount, done = 0;

	if (port < 0) {
		pb->ioActCount = 0;
		return writErr;
	}
	while (left > 0) {
		long n = left > 4096 ? 4096 : left;
		memcpy(datatx, buf + done, n);
		// A send's used length is 0 (the device writes nothing back), so
		// QSend's own wait, which waits for a length, would never end:
		// wait for the completion instead
		txDone = 0;
		QSend(txq(), 1, 0, (uint32_t []){datatx_p}, (uint32_t []){n}, &txLen, false);
		while (!txDone) {}
		done += n;
		left -= n;
	}
	pb->ioActCount = done;
	return noErr;
}

int DriverCtl(CntrlParam *pb) {
	return controlErr;
}

// csCode 100: csParam[0] = bit 0 the port is open on our side,
// bit 1 the host end is connected
int DriverStatus(CntrlParam *pb) {
	if (pb->csCode == 100) {
		pb->csParam[0] = (port >= 0 ? 1 : 0) | (hostOpen ? 2 : 0);
		return noErr;
	}
	return statusErr;
}

static void ctrlQueue(int n) {
	QSend(CTRL_RX, 0, 1,
		(uint32_t []){ctrlrx_p + sizeof (struct ctrlrx) * n},
		(uint32_t []){sizeof (struct ctrlrx)},
		&ctrlrx_len[n], false);
}

static void dataQueue(int n) {
	QSend(rxq(), 0, 1,
		(uint32_t []){datarx_p + DATALEN * n},
		(uint32_t []){DATALEN},
		&datarx_len[n], false);
}

static void ctrlSend(uint32_t id, uint16_t event, uint16_t value) {
	int n = ctrltx_next;
	ctrltx_next = (ctrltx_next + 1) % NCTRL;
	ctrltx[n] = (struct control){.id=id, .event=event, .value=value};
	QSend(CTRL_TX, 1, 0,
		(uint32_t []){ctrltx_p + sizeof (struct control) * n},
		(uint32_t []){sizeof (struct control)},
		NULL, false);
}

static void handleControl(struct ctrlrx *m, uint32_t len) {
	uint32_t id = m->c.id;

	switch (m->c.event) {
	case DEVICE_ADD:
		// Accept every port; only the clipboard one gets opened (on its name)
		ctrlSend(id, PORT_READY, 1);
		break;
	case PORT_NAME: {
		// QEMU sends the name with its terminating NUL
		size_t n = len > sizeof (struct control) ? len - sizeof (struct control) : 0;
		if (n > sizeof m->name) n = sizeof m->name;
		n = strnlen(m->name, n);
		if (n == strlen(PORTNAME) && !memcmp(m->name, PORTNAME, n) &&
				id >= 1 && id <= MAXPORT && port < 0) {
			port = id;
			hostOpen = hostOpenFor[id];
			for (int i=0; i<NDATA; i++) dataQueue(i);
			ctrlSend(id, PORT_OPEN, 1);
		}
		break;
	}
	case PORT_OPEN:
		// may come before the port's name
		if (id <= MAXPORT) hostOpenFor[id] = m->c.value != 0;
		if ((int)id == port) {
			hostOpen = m->c.value != 0;
		}
		break;
	case DEVICE_REMOVE:
		if ((int)id == port) {
			port = -1;
			hostOpen = 0;
		}
		break;
	default:
		break;
	}
}

// Called at interrupt time
void DNotified(uint16_t q, volatile uint32_t *retlen) {
	if (q == CTRL_RX && retlen) {
		int n = retlen - ctrlrx_len;
		handleControl(&ctrlrx[n], *retlen);
		ctrlQueue(n);
	} else if (port >= 0 && q == rxq() && retlen) {
		int n = retlen - datarx_len;
		for (uint32_t i=0; i<*retlen; i++) {
			uint32_t next = (ringHead + 1) % RINGLEN;
			if (next == ringTail) break; // full: drop
			ring[ringHead] = datarx[DATALEN * n + i];
			ringHead = next;
		}
		dataQueue(n);
	} else if (port >= 0 && q == txq()) {
		txDone = 1;
	}
	// control sends need nothing
}

void DConfigChange(void) {
}
