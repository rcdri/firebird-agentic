#include <cassert>
#include <queue>

#include "emu.h"
#include "mem.h"
#include "usb.h"
#include "usb_cx2.h"
#include "usblink_cx2.h"
#include "interrupt.h"
#include "cpu.h"
#include "bench.h"

extern long long fb_now_us(void);
usb_cx2_state usb_cx2;
int usb_cx2_trace = 0;
void (*usb_cx2_host_hook)(uint8_t ep, const uint8_t *data, size_t size) = nullptr;
static void usb_cx2_int_check();
void (*usb_cx2_cx_hook)(bool done, bool stall) = nullptr;
void (*usb_cx2_reg_hook)(uint32_t off, uint32_t old, uint32_t value) = nullptr;
bool (*usb_cx2_drained_hook)(int fifo) = nullptr;
void (*usb_cx2_flushed_hook)(int fifo) = nullptr;
int (*usb_cx2_unread_hook)(int ep) = nullptr;
bool usb_cx2_host_mode = false;

/* DMAs that have been started for more than has arrived: the controller waits for the rest, or until the program gives up. (Upstream takes
 * what there is, and its count of what is left goes below zero.) */
static bool fdma_waits[5];
void usb_cx2_fdma_update(int fdma);

/* MSC host harness: put OUT data into the endpoint's FIFO like real hardware
   (OUT interrupt per full block, SPK for a short packet), no NavNet quirks. */
bool usb_cx2_host_out(uint8_t ep, const uint8_t *packet, size_t size)
{
    uint8_t fifo = (usb_cx2.epmap[ep > 4] >> (8 * ((ep - 1) & 0b11) + 4)) & 0b11;
    // One packet after the other: the count that a program reads is that of a single one
    if(usb_cx2.fifo[fifo].size || size > sizeof(usb_cx2.fifo[fifo].data))
        return false;
    memcpy(usb_cx2.fifo[fifo].data, packet, size);
    usb_cx2.fifo[fifo].size = size;
    usb_cx2.gisr[1] |= 1 << (fifo * 2);
    auto packet_size = usb_cx2.epout[(ep - 1) & 7] & 0x7ff;
    if(!packet_size || size % packet_size)
        usb_cx2.gisr[1] |= 1 << ((fifo * 2) + 1);
    if(fdma_waits[fifo + 1])
        usb_cx2_fdma_update(fifo + 1);
    usb_cx2_int_check();
    return true;
}



/* Nothing is left to read: with the interrupt still set TI-OS would look for it for ever */
static void fifo_clear(unsigned fifo)
{
    usb_cx2.fifo[fifo].size = 0;
    usb_cx2.gisr[1] &= ~(0b11u << (fifo * 2)); // OUT/SPK
}

bool usb_cx2_silent;

static void usb_cx2_int_check()
{
    // Room in the FIFOs. Without anyone to take the data TI-OS gives up after a second: "write failed(0!=77)"
    if (usb_cx2_silent)
        usb_cx2.gisr[1] &= ~(0b1111 << 16);
    else if (bench_headless)
        usb_cx2.gisr[1] |= 0b1111 << 16;

    // Update device controller group interrupt status
    usb_cx2.gisr_all = 0;

    if (usb_cx2.rxzlp)
        usb_cx2.gisr[2] |= 1 << 6;
    if (usb_cx2.txzlp)
        usb_cx2.gisr[2] |= 1 << 5;
    for(int i = 0; i < 3; ++i)
        if(usb_cx2.gisr[i] & ~usb_cx2.gimr[i])
            usb_cx2.gisr_all |= 1 << i;

    if(usb_cx2.dmasr & ~usb_cx2.dmamr)
        usb_cx2.gisr_all |= 1 << 3; // Device DMA interrupt

    // Update controller interrupt status
    usb_cx2.isr = 0;

    if((usb_cx2.gisr_all & ~usb_cx2.gimr_all) && (usb_cx2.devctrl & 0b100))
        usb_cx2.isr |= 1 << 0; // Device interrupt

    if(usb_cx2.otgisr & usb_cx2.otgier)
        usb_cx2.isr |= 1 << 1; // OTG interrupt

    if(usb_cx2.usbsts & usb_cx2.usbintr)
        usb_cx2.isr |= 1 << 2; // Host interrupt

    int_set(INT_USB, usb_cx2.isr & ~usb_cx2.imr);
}

struct usb_packet {
    usb_packet(uint16_t size) : size(size) {}
    uint16_t size;
    uint8_t data[1024];
    long long due;
};

std::queue<usb_packet> send_queue;

static bool usb_cx2_real_packet_to_calc(uint8_t ep, const uint8_t *packet, size_t size)
{
    uint8_t fifo = (usb_cx2.epmap[ep > 4] >> (8 * ((ep - 1) & 0b11) + 4)) & 0b11;

    // +1 to adjust for the hack below
    if(size + 1 > sizeof(usb_cx2.fifo[fifo].data) - usb_cx2.fifo[fifo].size)
        return false;

    memcpy(&usb_cx2.fifo[fifo].data[usb_cx2.fifo[fifo].size], packet, size);

    /* Hack ahead! Counterpart to the receiving side in usblink_cx2.
     * The nspire code has if(size & 0x3F == 0) ++size; for some reason,
     * so send them that way here as well. It's probably to avoid having to
     * deal with zero-length packets.
     * TODO: Move to usblink_cx2.cpp as NNSE specific. */
    if((size & 0x3F) == 0)
        ++size;

    usb_cx2.fifo[fifo].size += size;
    usb_cx2.gisr[1] |= 1 << (fifo * 2); // FIFO OUT IRQ
    auto packet_size = usb_cx2.epout[(ep - 1) & 7] & 0x7ff;
    if(size % packet_size) // Last pkt is short?
        usb_cx2.gisr[1] |= 1 << ((fifo * 2) + 1); // FIFO SPK IRQ
    else // ZLP needed
        error("Sending zero-length packets not implemented");

    if(fdma_waits[fifo + 1])
        usb_cx2_fdma_update(fifo + 1);
    usb_cx2_int_check();
    return true;
}

bool usb_cx2_packet_to_calc(uint8_t ep, const uint8_t *packet, size_t size)
{
    if(size > sizeof(usb_cx2.fifo[0].data) || size > sizeof(usb_packet::data))
        return false;

    if(bench_headless && ep == 1)
    {
        /* A computer needs some time for its answer. In the very moment in which the calculator has sent its own
         * packet TI-OS is not ready for one: it can lose it then, and never does with a real computer. */
        send_queue.emplace(size);
        memcpy(send_queue.back().data, packet, size);
        send_queue.back().due = fb_now_us() + 150;
        return true;
    }

    // If the FIFO is busy, queue it for sending later
    uint8_t fifo = (usb_cx2.epmap[ep > 4] >> (8 * ((ep - 1) & 0b11) + 4)) & 0b11;
    if(usb_cx2.fifo[fifo].size)
    {
        send_queue.emplace(size);
        memcpy(send_queue.back().data, packet, size);
        return true;
    }
    else
        return usb_cx2_real_packet_to_calc(ep, packet, size);
}

/* every 30 us */
void usb_cx2_tick()
{
    if(send_queue.empty()) return;
    uint8_t fifo = (usb_cx2.epmap[0] >> 4) & 0b11;          /* endpoint 1 */
    if(usb_cx2.fifo[fifo].size || fb_now_us() < send_queue.front().due) return;
    usb_cx2_real_packet_to_calc(1, send_queue.front().data, send_queue.front().size);
    send_queue.pop();
}

static void usb_cx2_packet_from_calc(uint8_t ep, uint8_t *packet, size_t size)
{
    if(usb_cx2_trace) {
        printf("[usb from calc ep%d len %u:", ep, (unsigned)size);
        for(size_t i = 0; i < size && i < 64; ++i) printf(" %02x", packet[i]);
        printf("]\n");
    }
    if(usb_cx2_silent && ep == 1)
        return;
    if(usb_cx2_host_hook && (usb_cx2_host_mode || ep != 1)) { usb_cx2_host_hook(ep, packet, size); return; }
    if(ep != 1) {
        /* a function of nDrive's while no computer talks to it: nobody takes the packet */
        printf("[usb: a packet of %u bytes on endpoint %u, but no program on the computer reads it]\n", (unsigned)size, ep);
        return;
    }

    if(!usblink_cx2_handle_packet(packet, size))
        warn("Packet not handled");
}

void usb_cx2_reset()
{
    send_queue = {};
    usb_cx2 = {};
    memset(fdma_waits, 0, sizeof fdma_waits);
    usb_cx2.usbcmd = 0x80000;
    usb_cx2.portsc = 0xEC000004;
    // All IRQs masked
    usb_cx2.imr = 0xF;
    usb_cx2.otgier = 0;

    // High speed, B-device, Acts as device
    usb_cx2.otgcs = (2 << 22) | (1 << 21) | (1 << 20);

    // Reset IRQ
    usb_cx2.gisr[1] |= 0b1111 << 16;
    usb_cx2.gisr[2] |= 1;

    usb_cx2_int_check();
}

void usb_cx2_events(uint32_t otgisr, uint32_t gisr2)
{
    usb_cx2.otgisr |= otgisr;
    usb_cx2.gisr[2] |= gisr2;
    usb_cx2_int_check();
}

void usb_cx2_bus_reset_on()
{
    usb_cx2.portsc &= ~1;
    usb_cx2.portsc |= 0x0C000100;
    usb_cx2.usbsts |= 0x40;

    usb_cx2.otgisr = (1 << 11) | (1 << 9) | (1 << 8) | (1 << 6);
    usb_cx2.otgcs = (1 << 21) | 1 << 16;

    usb_cx2_int_check();
    //gui_debug_printf("usb reset on\n");
}

void usb_cx2_bus_reset_off()
{
    usb_cx2.otgcs = (2 << 22) | (1 << 21) | (1 << 20) | (1 << 17);
    usb_cx2.otgisr = (1 << 9) | (1 << 8);

    // Device idle
    usb_cx2.gisr[2] |= (1 << 9);

    usb_cx2.portsc &= ~0x0C000100;
    usb_cx2.portsc |= 1;
    usb_cx2.usbsts |= 4;
    usb_cx2_int_check();
    //gui_debug_printf("usb reset off\n");
}

static usb_setup asked;                                     // the computer's last request
static int setup_words;        // of the request, not read yet
static bool cx_open;           // the calculator has not finished with the last one

void usb_cx2_receive_setup_packet(const usb_setup *packet)
{
    asked = *packet;
    setup_words = 2;
    // Copy data into DMA buffer
    static_assert(sizeof(*packet) == sizeof(usb_cx2.setup_packet), "");
    memcpy(usb_cx2.setup_packet, packet, sizeof(usb_cx2.setup_packet));

    // EP0 Setup packet, and "command abort" if the computer has given the last one up
    usb_cx2.gisr[0] |= cx_open ? 0x21 : 1;
    cx_open = true;

    usb_cx2_int_check();
}

void usb_cx2_fdma_update(int fdma)
{
    fdma_waits[fdma] = false;
    if(!(usb_cx2.fdma[fdma].ctrl & 1))
        return; // DMA disabled

    bool fromMemory = usb_cx2.fdma[fdma].ctrl & 0b10;
    size_t length = (usb_cx2.fdma[fdma].ctrl >> 8) & 0x1ffff;
    if(!fromMemory && fdma > 0 && length > usb_cx2.fifo[fdma - 1].size)
    {
        fdma_waits[fdma] = true;
        return;
    }
    uint8_t ep = 0;
    int fifo = fdma - 1;
    if(fdma > 0)
        ep = (usb_cx2.fifomap >> (fifo * 8)) & 0xF;
    if(fromMemory && fdma > 0 && usb_cx2_unread_hook && usb_cx2_unread_hook(ep) >= 2)
    {
        fdma_waits[fdma] = true;        // the computer has not taken the last packets yet
        return;
    }

    uint8_t *ptr = (uint8_t*) phys_mem_ptr(usb_cx2.fdma[fdma].addr, length);
    bench_dma(usb_cx2.fdma[fdma].addr, length, !fromMemory);

    if(fromMemory)
    {
        if(fdma == 0)
            usb_cx2.cxfifo.size = 0;
        else
            usb_cx2.fifo[fifo].size = 0;

        // This is an entire transfer and can be longer than the FIFO
        usb_cx2_packet_from_calc(ep, ptr, length);
    }
    else
    {
        if(fdma == 0)
            error("Reading from ep0 not expected\n");

        memcpy(ptr, usb_cx2.fifo[fifo].data, length);

        // Move the remaining data to the start
        usb_cx2.fifo[fifo].size -= length;
        if(usb_cx2.fifo[fifo].size)
            memmove(usb_cx2.fifo[fifo].data, usb_cx2.fifo[fifo].data + length, usb_cx2.fifo[fifo].size);
        else
        {
            usb_cx2.gisr[1] &= ~(0b11 << (fifo * 2)); // FIFO0 OUT/SPK

            if(usb_cx2_drained_hook && usb_cx2_drained_hook(fifo))
                ;
            else if(!bench_headless && ep == 1 && send_queue.size())
            {
                usb_cx2_packet_to_calc(1, send_queue.front().data, send_queue.front().size);
                send_queue.pop();
            }
        }
    }

    usb_cx2.dmasr |= 1 << fdma; // DMA done
    usb_cx2_int_check();
}

/* the computer reads again: DMAs that have waited for that go on */
void usb_cx2_in_taken(void)
{
    for(int fdma = 1; fdma < 5; ++fdma)
        if(fdma_waits[fdma] && (usb_cx2.fdma[fdma].ctrl & 0b10))
            usb_cx2_fdma_update(fdma);
}

static uint32_t usb_cx2_read_word_real(uint32_t addr);
uint32_t usb_cx2_read_word(uint32_t addr)
{
    uint32_t v = usb_cx2_read_word_real(addr);
    if(usb_cx2_trace > 1) {
        static uint32_t last_off = ~0u, last_v; static int repeat;
        uint32_t off = addr & 0xFFF;
        if(off == last_off && v == last_v) { repeat++; }
        else { if(repeat) printf("[usbr x%d]\n", repeat); repeat = 0; printf("[usbr %03x=%08x]\n", off, v); }
        last_off = off; last_v = v;
    }
    return v;
}
static uint32_t usb_cx2_read_word_real(uint32_t addr)
{
    uint32_t offset = addr & 0xFFF, bv;
    if(bench_usb_read(offset, &bv))
        return bv;
    switch(offset)
    {
    case 0x000: // CAPLENGTH + HCIVERSION
        return 0x01000010;
    case 0x004: // HCSPARAMS
        return 0x00000001;
    case 0x008: // HCCPARAMS
        return 0;
    case 0x010: // USBCMD
        return usb_cx2.usbcmd;
    case 0x014: // USBSTS
        return usb_cx2.usbsts;
    case 0x018: // USBINTR
        return usb_cx2.usbintr;
    case 0x030: // PORTSC (earlier than the spec...)
        return usb_cx2.portsc;
    case 0x040:
        return usb_cx2.miscr;
    case 0x080: // OTGCS
        return bench_headless ? bench_cable_csr(usb_cx2.otgcs) : usb_cx2.otgcs;
    case 0x084:
        return usb_cx2.otgisr;
    case 0x088:
        return usb_cx2.otgier;
    case 0x0C0:
        return usb_cx2.isr;
    case 0x0C4:
        return usb_cx2.imr;
    case 0x100:
        return usb_cx2.devctrl;
    case 0x104:
        return usb_cx2.devaddr;
    case 0x108:
        return usb_cx2.devtest;
    case 0x110:
        return 0x44c;
    case 0x114:
        return usb_cx2.phytest;
    case 0x120:
    {
        uint32_t value = usb_cx2.cxfifo.size << 24;
        for (int fifo = 0; fifo < 4; fifo++)
        {
            const uint8_t map = usb_cx2.fifomap >> (fifo * 8); // endpoint, and 0x10 for one to the computer
            const bool unread = (map & 0x30) == 0x10 && usb_cx2_unread_hook && usb_cx2_unread_hook(map & 0xF);
            if (!usb_cx2.fifo[fifo].size && !unread)
                value |= 1 << (8 + fifo); // FIFOE
        }
        if (!usb_cx2.cxfifo.size)
            value |= 1 << 5; // CX FIFO empty
        if (usb_cx2.cxfifo.size == sizeof(usb_cx2.cxfifo.data))
            value |= 1 << 4; // CX FIFO full
        return value;
    }
    case 0x130:
        return usb_cx2.gimr_all;
    case 0x134: case 0x138:
    case 0x13c:
        return usb_cx2.gimr[(offset - 0x134) >> 2];
    case 0x140:
        return usb_cx2.gisr_all;
    case 0x144: case 0x148:
    case 0x14C:
        return usb_cx2.gisr[(offset - 0x144) >> 2];
    case 0x150:
        return usb_cx2.rxzlp;
    case 0x154:
        return usb_cx2.txzlp;
    case 0x160: case 0x164:
    case 0x168: case 0x16c:
        return usb_cx2.epin[(offset - 0x160) >> 2];
    case 0x180: case 0x184:
    case 0x188: case 0x18c:
        return usb_cx2.epout[(offset - 0x180) >> 2];
    case 0x1A0: // EP 1-4 map register
    case 0x1A4: // EP 5-8 map register
        return usb_cx2.epmap[(offset - 0x1A0) >> 2];
    case 0x1A8: // FIFO map register
        return usb_cx2.fifomap;
    case 0x1AC: // FIFO config register
        return usb_cx2.fifocfg;
    case 0x1B0: // FIFO 0 status
    case 0x1B4: // FIFO 1 status
    case 0x1B8: // FIFO 2 status
    case 0x1BC: // FIFO 3 status
        return usb_cx2.fifo[(offset - 0x1B0) >> 2].size;
    case 0x1C0:
        return usb_cx2.dmafifo;
    case 0x1C8:
        return usb_cx2.dmactrl;
    case 0x1D0: // CX FIFO PIO register
    {
        uint32_t ret = usb_cx2.setup_packet[0];
        usb_cx2.setup_packet[0] = usb_cx2.setup_packet[1];
        // With the request read its interrupt is over. Else TI-OS answers it once more, unless the next one is there by then.
        if(setup_words && !--setup_words)
        {
            usb_cx2.gisr[0] &= ~1u;
            usb_cx2_int_check();
        }
        return ret;
    }
    case 0x300:
    case 0x308:
    case 0x310:
    case 0x318:
    case 0x320:
        return usb_cx2.fdma[(offset - 0x300) / 8].ctrl;
    case 0x304:
    case 0x30c:
    case 0x314:
    case 0x31c:
    case 0x324:
        return usb_cx2.fdma[(offset - 0x304) / 8].addr;
    case 0x328:
        return usb_cx2.dmasr;
    case 0x32C:
        return usb_cx2.dmamr;
    case 0x330:
        return 0; // ?
    }
    return bad_read_word(addr);
}

void usb_cx2_write_word(uint32_t addr, uint32_t value)
{
    uint32_t offset = addr & 0xFFF;
    if(usb_cx2_trace) printf("[usbw %03x=%08x pc=%08x lr=%08x sp=%08x cpsr=%02x r0=%08x]\n", offset, value, arm.reg[15], arm.reg[14], arm.reg[13], arm.cpsr_low28 & 0xff, arm.reg[0]);
    if(bench_usb_write(offset, value))
    {
        usb_cx2_int_check();
        return;
    }
    switch(offset)
    {
    case 0x000: // CAPLENGTH + HCIVERSION
        // This is actually read-only, but the OS seems to write a 2 in here.
        // I guess it should've been a write to 0x010 instead.
        return;
    case 0x010: // USBCMD
        if (value & 2) {
            // Reset USB HOST stuff, ignored
            return;
        }
        usb_cx2.usbcmd = value;
        return;
    case 0x014: // USBSTS
        usb_cx2.usbsts &= ~(value & 0x3F);
        usb_cx2_int_check();
        return;
    case 0x018: // USBINTR
        usb_cx2.usbintr = value & 0x030101D7;
        usb_cx2_int_check();
        return;
    case 0x01C: // FRINDEX
    case 0x020: // CTRLDSSEGMENT
    case 0x024: // PERIODICLISTBASE
    case 0x028: // ASYNCLISTADDR
        return; // USB HOST stuff, just ignore
    case 0x040:
        usb_cx2.miscr = value;
        return;
    case 0x080: // OTGCS
        usb_cx2.otgcs = value;
        return;
    case 0x084: // OTGISR
        usb_cx2.otgisr &= ~value;
        usb_cx2_int_check();
        return;
    case 0x088:
        usb_cx2.otgier = value;
        usb_cx2_int_check();
        return;
    case 0x0C0:
        usb_cx2.isr &= ~value;
        usb_cx2_int_check();
        return;
    case 0x0C4:
        usb_cx2.imr = value & 0b111;
        usb_cx2_int_check();
        return;
    case 0x100:
        usb_cx2.devctrl = value;
        usb_cx2_int_check();
        return;
    case 0x104:
        usb_cx2.devaddr = value;

        /*if(value == 0x81) // Configuration set
            gui_debug_printf("Completed SET_CONFIGURATION\n");*/

        return;
    case 0x108:
        usb_cx2.devtest = value;
        if(value & 1) // Clear all FIFOs: TI-OS does after every bus reset
        {
            for(unsigned fifo = 0; fifo < 4; ++fifo)
                fifo_clear(fifo);
            usb_cx2_int_check();
        }
        return;
    case 0x110: // SOF mask timer
        return;
    case 0x114:
    {
        uint32_t old = usb_cx2.phytest;
        usb_cx2.phytest = value;
        if(usb_cx2_reg_hook) usb_cx2_reg_hook(offset, old, value);
        return;
    }
    case 0x120:
    {
        if (value & 0b1000) // Clear CX FIFO
            usb_cx2.cxfifo.size = 0;

        if (value & 0b0101)
            cx_open = false;

        if (value & 0b0100) // Stall CX FIFO
        {
            if(!usb_cx2_host_mode && !usb_cx2_cx_hook && !bench_headless)
                error("control endpoint stall");
            usb_cx2.gisr[0] &= ~0b111;
            usb_cx2_int_check();
            if(!usb_cx2_host_mode && !usb_cx2_cx_hook) bench_cable_refused(asked.bRequest, asked.wValue);
            if(usb_cx2_cx_hook)
                usb_cx2_cx_hook(false, true);
            return;
        }

        if (value & 0b0010) // Test transfer finished
            error("test transfer finished");

        if (value & 0b0001) // Setup transfer finished
        {
            // Clear EP0 OUT/IN/SETUP packet IRQ
            usb_cx2.gisr[0] &= ~0b111;
            usb_cx2_int_check();

            if(usb_cx2_cx_hook)
                usb_cx2_cx_hook(true, false);
            if (!usb_cx2_host_mode && usb_cx2.devaddr == 1)
            {
                struct usb_setup packet = { 0, 9, 1, 0, 0 };
                usb_cx2_receive_setup_packet(&packet);
            }
        }

        return;
    }
    case 0x124: // IDLE counter
        return;
    case 0x130: // GIMR_ALL
        usb_cx2.gimr_all = value & 0b111;
        return;
    case 0x134: case 0x138:
    case 0x13c:
        usb_cx2.gimr[(offset - 0x134) >> 2] = value;
        usb_cx2_int_check();
        return;
    case 0x144: case 0x148:
    case 0x14c:
        usb_cx2.gisr[(offset - 0x144) >> 2] &= ~value;
        usb_cx2_int_check();
        return;
    case 0x150: // Rx zero length pkt
        usb_cx2.rxzlp = value;
        if(value)
            error("Not implemented");
        usb_cx2_int_check();
        return;
    case 0x154: // Tx zero length pkt (status; written back with bits cleared)
        usb_cx2.txzlp = value;
        usb_cx2_int_check();
        return;
    case 0x160: case 0x164:
    case 0x168: case 0x16c:
    {
        uint32_t old = usb_cx2.epin[(offset - 0x160) >> 2];
        if((value & 0x8000) && usb_cx2_host_hook) {
            /* TX0BYTE: the controller sends a zero-length packet on this IN
               endpoint, reports it in the TX0BYTE register and clears the bit. */
            unsigned ep = ((offset - 0x160) >> 2) + 1;
            value &= ~0x8000u;
            usb_cx2.txzlp |= 1u << (ep - 1);
            usb_cx2.epin[ep - 1] = value;
            usb_cx2_host_hook(ep, nullptr, 0);
            return;
        }
        usb_cx2.epin[(offset - 0x160) >> 2] = value;
        if(usb_cx2_reg_hook) usb_cx2_reg_hook(offset, old, value);
        return;
    }
    case 0x180: case 0x184:
    case 0x188: case 0x18c:
        usb_cx2.epout[(offset - 0x180) >> 2] = value;
        return;
    case 0x1A0: // EP 1-4 map register
    case 0x1A4: // EP 5-8 map register
        usb_cx2.epmap[(offset - 0x1A0) >> 2] = value;
        return;
    case 0x1A8: // FIFO map register
        usb_cx2.fifomap = value;
        return;
    case 0x1AC: // FIFO config register
        usb_cx2.fifocfg = value;
        return;
    case 0x1B0: // FIFO 0 status
    case 0x1B4: // FIFO 1 status
    case 0x1B8: // FIFO 2 status
    case 0x1BC: // FIFO 3 status
        if(value & (1 << 12)) {
            unsigned fifo = (offset - 0x1B0) >> 2;
            fifo_clear(fifo);
            usb_cx2_int_check();
            if(usb_cx2_flushed_hook)
                usb_cx2_flushed_hook(fifo);
        }
        return;
    case 0x1C0:
        usb_cx2.dmafifo = value;
        if(value != 0 && value != 0x10)
            error("Not implemented");
        return;
    case 0x1C8:
        usb_cx2.dmactrl = value;
        if(value != 0)
            error("Not implemented");
        return;
    case 0x300:
    case 0x308:
    case 0x310:
    case 0x318:
    case 0x320:
        usb_cx2.fdma[(offset - 0x300) / 8].ctrl = value;
        usb_cx2_fdma_update((offset - 0x300) / 8);
        return;
    case 0x304:
    case 0x30c:
    case 0x314:
    case 0x31c:
    case 0x324:
        usb_cx2.fdma[(offset - 0x304) / 8].addr = value;
        return;
    case 0x328:
        usb_cx2.dmasr &= ~value;
        usb_cx2_int_check();
        return;
    case 0x32c:
        usb_cx2.dmamr = value;
        usb_cx2_int_check();
        return;
    case 0x330:
        // No idea
        return;
    }
    bad_write_word(addr, value);
}

uint8_t usb_cx2_read_byte(uint32_t addr)
{
    switch(addr & 0xFFF)
    {
    case 0x00: // CAPLENGTH
        return 0x10;
    }
    return bad_read_byte(addr);
}

uint16_t usb_cx2_read_half(uint32_t addr)
{
    switch(addr & 0xFFF)
    {
    case 0x02: // HCIVERSION
        return 0x100;
    }
    return bad_read_half(addr);
}

bool usb_cx2_suspend(emu_snapshot *snapshot)
{
    return snapshot_write(snapshot, &usb_cx2, sizeof(usb_cx2));
}

bool usb_cx2_resume(const emu_snapshot *snapshot)
{
    return snapshot_read(snapshot, &usb_cx2, sizeof(usb_cx2));
}
