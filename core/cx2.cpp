#include "emu.h"

#include "mem.h"
#include "cx2.h"
#include "flash.h"
#include "misc.h"
#include "schedule.h"
#include "interrupt.h"
#include "keypad.h"
#include "bench.h"
#include "cpucost.h"

/* 90140000 */
struct aladdin_pmu_state aladdin_pmu;

void aladdin_pmu_reset(void) {
	memset(&aladdin_pmu, 0, sizeof(aladdin_pmu));
	aladdin_pmu.clocks = 0x21020303;
	aladdin_pmu.disable[0] = 0;
	aladdin_pmu.noidea[0] = 0x1A;
	aladdin_pmu.noidea[1] = 0x101;
	// Special cases for 0x808-0x810, see aladdin_pmu_read
	//aladdin_pmu.noidea[4] = 0x111;
	aladdin_pmu.noidea[5] = 0x1;
	aladdin_pmu.noidea[6] = 0x100;
	aladdin_pmu.noidea[7] = 0x10;

	uint32_t cpu = bench_cpu_hz ? bench_cpu_hz : 396000000;
	sched.clock_rates[CLOCK_CPU] = cpu;
	sched.clock_rates[CLOCK_AHB] = cpu / 2;
	sched.clock_rates[CLOCK_APB] = cpu / 4;
}

static void aladdin_pmu_update_int()
{
	int_set(INT_POWER, aladdin_pmu.int_state != 0);
}

static uint32_t aladdin_pmu_read_(uint32_t addr);
uint32_t aladdin_pmu_read(uint32_t addr)
{
	uint32_t v = aladdin_pmu_read_(addr);
	return v;
}
static uint32_t aladdin_pmu_read_(uint32_t addr)
{
	uint32_t offset = addr & 0xFFFF, bv;
	if(bench_pmu_read(offset, &bv))
		return bv;
	if(offset < 0x100)
	{
		switch (addr & 0xFF)
		{
		case 0x00: return bench_wake_reason;
		case 0x04: return bench_wake_mask;
		case 0x08: return 0x2000;
		case 0x20: return aladdin_pmu.disable[0];
		case 0x24: return aladdin_pmu.int_state;
		case 0x30: return aladdin_pmu.clocks;
		case 0x50: return aladdin_pmu.disable[1];
		case 0x60: return aladdin_pmu.disable[2];
		}
	}
	else if(offset == 0x808) // efuse
		return 0x0021DB19; // TODO: Taken from CX II CAS, same on other models?
	else if(offset == 0x80C) // also efuse
		return asic_user_flags << 20; // Has to match the 80E0 field in OS images
	else if(offset == 0x810)
		/* Bit 8 clear when ON key pressed, bit 4: 5 V at the port (TI-OS's USB driver starts differently without) */
		return 0x01 | (bench_port_power() ? 0x10 : 0) | ((keypad.key_map[0] & 1<<9) ? 0 : 0x100);
	else if(offset >= 0x800 && offset < 0x900)
		return aladdin_pmu.noidea[(offset & 0xFF) >> 2];

	return bad_read_word(addr);
}

void aladdin_pmu_write(uint32_t addr, uint32_t value)
{
	uint32_t offset = addr & 0xFFFF;
	if(bench_pmu_write(offset, value))
		return;
	if(offset < 0x100)
	{
		switch (offset & 0xFF)
		{
		case 0x00: return; // TI-OS writes ffffffff here: the next reason
		case 0x04: bench_wake_mask = value; return;
		case 0x08: return;
		case 0x20:
			if(value & 2)
			{
				/* enter sleep, jump to 0 when On pressed. */
				cpu_events |= EVENT_SLEEP;
				if(bench_headless) bench_falls_asleep();
				// Without this, the clocks are wrong
				aladdin_pmu_reset();
			}
			else
				aladdin_pmu.disable[0] = value;

			return;
		case 0x24:
			aladdin_pmu.int_state &= ~value;
			aladdin_pmu_update_int();
			return;
		case 0x30:
			aladdin_pmu.clocks = value;
			aladdin_pmu.int_state |= 1;
			aladdin_pmu_update_int();
			return;
		case 0x50: aladdin_pmu.disable[1] = value; return;
		case 0x60: aladdin_pmu.disable[2] = value; return;
		case 0xC4: return;
		}
	}
	else if(offset == 0x80C || offset == 0x810)
		return bad_write_word(addr, value);
	else if(offset >= 0x800 && offset < 0x900)
	{
		aladdin_pmu.noidea[(offset & 0xFF) >> 2] = value;
		return;
	}

	bad_write_word(addr, value);
}

/* 90120000: FTDDR3030 */
uint32_t memc_ddr_read(uint32_t addr)
{
	switch(addr & 0xFFFF)
	{
	case 0x04:
		return 0x102;
	case 0x10:
		return 3; // Size
	case 0x28:
		return 0;
	case 0x74:
		return 0;
	}
	return bad_read_word(addr);
}

void memc_ddr_write(uint32_t addr, uint32_t value)
{
	uint16_t offset = addr;
	if(offset < 0x40)
		return; // Config data - don't care

	switch(addr & 0xFFFF)
	{
	case 0x074:
	case 0x0A8:
	case 0x0AC:
	case 0x138:
		return;
	}
	bad_write_word(addr, value);
}

/* 90130000: ??? for LCD backlight */
static struct cx2_backlight_state cx2_backlight;

void cx2_backlight_reset()
{
	cx2_backlight.pwm_value = cx2_backlight.pwm_period = 0;
}

void cx2_backlight_write(uint32_t addr, uint32_t value)
{
	auto offset = addr & 0xFFF;
	if(offset == 0x014)
		cx2_backlight.pwm_value = value;
	else if(offset == 0x018)
		cx2_backlight.pwm_period = value;
	else if(offset != 0x020)
		bad_write_word(addr, value);

	// Hack: Mirror the value in hdq1w
	if(cx2_backlight.pwm_period == 0)
		hdq1w.lcd_contrast = 0;
	else
		// Lower value -> brighter
		hdq1w.lcd_contrast = 255 - (cx2_backlight.pwm_value * 255) / cx2_backlight.pwm_period;
}

/* 90040000: FTSSP010 SPI controller connected to the LCD.
   Only the bare minimum to get the OS to boot is implemented, and command 04, "read display ID", by which TI-OS
   tells its 14 screens apart. It clocks words of 9 bits: the first bit after the command is not used, then come
   the 24 bits of the ID. */
struct cx2_lcd_spi_state cx2_lcd_spi;
uint32_t cx2_lcd_id = 0xff05ff;         /* "LXD IPS", the only one with start commands of its own; 0: "Unknown Display" */
static uint16_t lcd_rx[16];             /* what came in while the last words went out */
static unsigned lcd_rx_n, lcd_id_word;

uint32_t cx2_lcd_spi_read(uint32_t addr)
{
	switch (addr & 0xFFF)
	{
	case 0x0C: // REG_SR
	{
		uint32_t ret = (lcd_rx_n ? lcd_rx_n << 4 : 0x10) | (cx2_lcd_spi.busy ? 0x04 : 0x02);
		cx2_lcd_spi.busy = false;
		return ret;
	}
	case 0x18: // REG_DR
	{
		if (!lcd_rx_n) return 0;
		uint32_t ret = lcd_rx[0];
		memmove(lcd_rx, lcd_rx + 1, sizeof(lcd_rx) - sizeof(lcd_rx[0]));
		--lcd_rx_n;
		return ret;
	}
	default:
		// Ignored.
		return 0;
	}
}

void cx2_lcd_spi_write(uint32_t addr, uint32_t value)
{
	switch (addr & 0xFF)
	{
	case 0x08: // REG_CR2
		if (value & 0xC) lcd_rx_n = lcd_id_word = 0;            // clear the FIFOs
		break;
	case 0x18: // REG_DR
	{
		cx2_lcd_spi.busy = true;
		uint32_t in = !lcd_id_word ? 0 : (lcd_id_word == 3 ? cx2_lcd_id << 2 : cx2_lcd_id >> (25 - 9 * lcd_id_word)) & 0x1FF;
		if (lcd_id_word && ++lcd_id_word > 3) lcd_id_word = 0;
		if ((value & 0x1FF) == 0x04 && !lcd_id_word) lcd_id_word = 1;
		if (lcd_rx_n < 16) lcd_rx[lcd_rx_n++] = (uint16_t)in;
		break;
	}
	default:
		// Ignored
		break;
	}
}

/* BC000000: An FTDMAC020 */
static dma_state dma;

void dma_cx2_reset()
{
	memset(&dma, 0, sizeof(dma));
}

/* Channels 1 to 3: nothing of TI-OS's uses them, programs may borrow one. From memory to memory, or from the flash controller's FIFO. Not in
 * snapshots: such a transfer takes a fraction of a millisecond. */
static struct { uint32_t control, config, src, dest, next, len; } dma_more[4];
static uint32_t dma_tc, dma_err;
static void dma_more_go(void)                               /* what is done by now */
{
	for(unsigned i = 1; i < 4; ++i)
	{
		auto &c = dma_more[i];
		if(!(dma.csr & 1) || !(c.control & 1))
			continue;
		if(c.control & (1 << 15)) // Abort
		{
			c.control &= ~0x8001u;
			continue;
		}
		uint32_t width = c.control >> 11 & 7, bytes = c.len << width, from = c.control >> 5 & 3, to = c.control >> 3 & 3;
		uint8_t *dst = bytes ? (uint8_t *)phys_mem_ptr(c.dest, bytes) : nullptr;
		const uint8_t *src = from == 0 && bytes ? (const uint8_t *)phys_mem_ptr(c.src, bytes) : nullptr;
		bool fifo = from == 2 && c.src == 0xB8000100u && width == 2;
		if(!dst || to != 0 || width > 2 || (c.control >> 8 & 7) != width || !(src || fifo))
		{
			dma_err |= 1u << i;
			c.control &= ~1u;
			continue;
		}
		if(fifo)
		{
			if(!spinand_cx2_dma_ready(bytes))
				continue;
			for(uint32_t k = 0; k < bytes; k += 4)
			{
				uint32_t w = spinand_cx2_read_word(0xB8000100u);
				memcpy(dst + k, &w, 4);
			}
		}
		else
			memmove(dst, src, bytes);
		c.src += from == 0 ? bytes : 0;
		c.dest += bytes;
		c.len = 0;
		c.control &= ~1u;
		dma_tc |= 1u << i;
	}
}
static uint32_t dma_running(void) { uint32_t r = 0; for(unsigned i = 1; i < 4; ++i) r |= (dma_more[i].control & 1) << i; return r; }

enum class DMAMemDir {
	INC=0,
	DEC=1,
	FIX=2
};

static void dma_cx2_update()
{
	if(!(dma.csr & 1)) // Enabled?
		return;

	if(dma.csr & 0b110) // Big-endian?
		return;

	for(auto &channel : dma.channels)
	{
		if(!(channel.control & 1)) // Start?
			continue;

		if((channel.control & 0b110) != 0b110) // AHB1?
			error("Not implemented");

		if(channel.control & (1 << 15)) // Abort
			error("Not implemented");

		auto dstdir = DMAMemDir((channel.control >> 3) & 3),
			 srcdir = DMAMemDir((channel.control >> 5) & 3);

		if(srcdir != DMAMemDir::INC || dstdir != DMAMemDir::INC)
			error("Not implemented");

		auto dstwidth = (channel.control >> 8) & 7,
			 srcwidth = (channel.control >> 11) & 7;

		if(dstwidth != srcwidth || dstwidth > 2)
			error("Not implemented");

		// Convert to bytes
		srcwidth = 1 << srcwidth;

		size_t total_len = channel.len * srcwidth;

		void *srcp = phys_mem_ptr(channel.src, total_len),
			 *dstp = phys_mem_ptr(channel.dest, total_len);

		if(!srcp || !dstp)
			error("Invalid DMA transfer?");

		/* Doesn't trigger any read or write actions. What is only in
		 * the data cache does not get there on HW either. */
		cc_dma((uint8_t *)dstp, (const uint8_t *)srcp, channel.src, total_len);

		channel.control &= ~1; // Clear start bit
	}
}

uint32_t dma_cx2_read_word(uint32_t addr)
{
	uint32_t reg = addr & 0x3FFFFFF;
	dma_more_go();
	if(reg >= 0x120 && reg < 0x180 && (reg & 0x1F) < 0x18)
	{
		auto &c = dma_more[(reg - 0x100) >> 5];
		switch(reg & 0x1F)
		{
			case 0x00: return c.control;
			case 0x04: return c.config | (c.control & 1) << 8;
			case 0x08: return c.src;
			case 0x0C: return c.dest;
			case 0x10: return c.next;
			case 0x14: return c.len;
		}
	}
	switch (reg) {
		case 0x000: return 0;
		case 0x004: return 0;
		case 0x00C: return 0;
		case 0x014: return dma_tc;
		case 0x018: return dma_err;
		case 0x01C: return dma_running();
		case 0x020: return dma_running();
		case 0x024: return dma.csr;
		case 0x030: return 0x00011300;                  // an FTDMAC020
		case 0x034: return 0x00004200;                  // four channels, one bus
		case 0x100: return dma.channels[0].control;
		case 0x104: return dma.channels[0].config;
	}
	return bad_read_word(addr);
}

void dma_cx2_write_word(uint32_t addr, uint32_t value)
{
	uint32_t reg = addr & 0x3FFFFFF;
	if(reg >= 0x120 && reg < 0x180 && (reg & 0x1F) < 0x18)
	{
		auto &c = dma_more[(reg - 0x100) >> 5];
		switch(reg & 0x1F)
		{
			case 0x00: c.control = value; dma_more_go(); return;
			case 0x04: c.config = value; return;
			case 0x08: c.src = value; return;
			case 0x0C: c.dest = value; return;
			case 0x10: c.next = value; return;
			case 0x14: c.len = value & 0x003fffff; return;
		}
	}
	switch (reg) {
		case 0x008: dma_tc &= ~value; return;
		case 0x010: dma_err &= ~value; return;
		case 0x024: dma.csr = value; return;
		case 0x100:
			dma.channels[0].control = value;
			dma_cx2_update();
			return;
		case 0x104: dma.channels[0].config = value; return;
		case 0x108: dma.channels[0].src = value; return;
		case 0x10C: dma.channels[0].dest = value; return;
		case 0x114: dma.channels[0].len = value & 0x003fffff; return;
	}
	bad_write_word(addr, value);
}

bool cx2_suspend(emu_snapshot *snapshot)
{
    return snapshot_write(snapshot, &aladdin_pmu, sizeof(aladdin_pmu))
            && snapshot_write(snapshot, &cx2_backlight, sizeof(cx2_backlight))
            && snapshot_write(snapshot, &cx2_lcd_spi, sizeof(cx2_lcd_spi))
            && snapshot_write(snapshot, &dma, sizeof(dma));
}

bool cx2_resume(const emu_snapshot *snapshot)
{
    return snapshot_read(snapshot, &aladdin_pmu, sizeof(aladdin_pmu))
            && snapshot_read(snapshot, &cx2_backlight, sizeof(cx2_backlight))
            && snapshot_read(snapshot, &cx2_lcd_spi, sizeof(cx2_lcd_spi))
            && snapshot_read(snapshot, &dma, sizeof(dma));
}
