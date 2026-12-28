#ifndef USB_CX2_H
#define USB_CX2_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct usb_cx2_state {
    uint32_t usbcmd;    // 10
    uint32_t usbsts;    // 14
    uint32_t usbintr;   // 18
    uint32_t portsc;    // 30
    uint32_t miscr;     // 40
    uint32_t otgcs;     // 80
    uint32_t otgisr;    // 84
    uint32_t otgier;    // 88
    uint32_t isr;       // C0
    uint32_t imr;       // C4
    uint32_t devctrl;   // 100
    uint32_t devaddr;   // 104
    uint32_t devtest;   // 108
    uint32_t phytest;   // 114
    uint32_t gimr_all;  // 130
    uint32_t gimr[3];   // 134-
    uint32_t gisr_all;  // 140
    uint32_t gisr[3];   // 144-
    uint8_t rxzlp;      // 150
    uint8_t txzlp;      // 154
    uint32_t epin[4];   // 160-
    uint32_t epout[4];  // 180-
    uint32_t epmap[2];  // 1A0, 1A4
    uint32_t fifomap;   // 1A8
    uint32_t fifocfg;   // 1AC
    uint32_t dmafifo;   // 1C0
    uint32_t dmactrl;   // 1C8

    // For DMA directly to a FIFO (0 -> cxfifo)
    // There doesn't seem to be any public documentation
    struct {
        uint32_t ctrl;
        uint32_t addr;
    } fdma[5];

    // Also known as gisr4/gimr4.
    // Lower bits are DMA complete for the fdma,
    // Higher bits (<< 16) are DMA error.
    uint32_t dmasr;     // 328
    uint32_t dmamr;     // 32C

    struct {
        uint8_t data[64];
        uint8_t size;
    } cxfifo;
    struct {
        uint8_t data[1024];
        uint16_t size;
    } fifo[4];

    uint32_t setup_packet[2];
} usb_cx2_state;

extern struct usb_cx2_state usb_cx2;

void usb_cx2_reset(void);
extern int usb_cx2_trace;
extern void (*usb_cx2_host_hook)(uint8_t ep, const uint8_t *data, size_t size);
extern void (*usb_cx2_cx_hook)(bool done, bool stall);
extern void (*usb_cx2_reg_hook)(uint32_t off, uint32_t old, uint32_t value);
extern bool (*usb_cx2_drained_hook)(int fifo);
/* The device has emptied one of its FIFOs. */
extern void (*usb_cx2_flushed_hook)(int fifo);
/* How many packets does the endpoint hold that the computer has not fetched? With two its FIFO is full, and the program's next DMA waits until
 * usb_cx2_in_taken() is called. */
extern int (*usb_cx2_unread_hook)(int ep);
void usb_cx2_in_taken(void);
extern bool usb_cx2_host_mode;
bool usb_cx2_host_out(uint8_t ep, const uint8_t *packet, size_t size);

typedef struct emu_snapshot emu_snapshot;
bool usb_cx2_suspend(emu_snapshot *snapshot);
bool usb_cx2_resume(const emu_snapshot *snapshot);

uint8_t usb_cx2_read_byte(uint32_t addr);
uint16_t usb_cx2_read_half(uint32_t addr);
uint32_t usb_cx2_read_word(uint32_t addr);
void usb_cx2_write_word(uint32_t addr, uint32_t value);

void usb_cx2_bus_reset_on();
void usb_cx2_events(uint32_t otgisr, uint32_t gisr2);       // bench: something happens at the port or on the bus
extern bool usb_cx2_silent;                                 // bench: the computer never asks endpoint 1 for data
void usb_cx2_bus_reset_off();
void usb_cx2_receive_setup_packet(const struct usb_setup *packet);
bool usb_cx2_packet_to_calc(uint8_t ep, const uint8_t *packet, size_t size);
void usb_cx2_tick();

#ifdef __cplusplus
}
#endif

#endif // USB_CX2_H
