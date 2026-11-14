/*
 * Pearl SCP (MT6895 tinysys, RV55): state probe and bounded boot/IPI test.
 *
 * The vendor LK loads scp.img and reserves its DRAM before it jumps to this
 * kernel as if it were the Linux kernel; Android's SCP driver then releases
 * the core and talks to the sensor hub over the mailbox IPI. This probe only
 * reads what the LK left behind, so a boot that does not ask for it is
 * unchanged. scp-step=1 only reads:
 *   - the reset/status/debug registers of core 0,
 *   - the clock controller's SRAM power-down state,
 *   - the TCM's scp_region_info_st (SCP_REGION_INFO_OFFSET is 4 on RV55),
 *   - the first TCM words and the mailbox 1/4 status registers,
 *   - the device tree's scp_share reservation, if the LK resolved it.
 * scp-step=2 validates LK's carveouts against native usable RAM, releases
 * reset through the stock secure-monitor operation, receives SCP_READY_1,
 * then exchanges sensorhub READY notifications. Sensor data is not exposed
 * to iOS yet. scp-step=3 additionally enumerates sensor metadata and samples
 * accelerometer/gyro for up to five seconds, with bounded shared-ring checks,
 * then disables the sampled sensors and releases its awake vote.
 * Registers/protocol follow the stock RV55 driver, not CM4.
 */
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <vm/memory_types.h>
#include <lk/pearl_scp.h>
#include <lk/pearl_sensors.h>

extern vm_offset_t ml_io_map(vm_offset_t, vm_size_t);
extern vm_offset_t ml_io_map_unmappable(vm_offset_t, vm_size_t, unsigned int);
extern void ml_io_unmap(vm_offset_t, vm_size_t);
extern kern_return_t thread_terminate(thread_t);

#define SCP_SRAM_PHYS         0x1c400000UL
#define SCP_SRAM_SIZE         0x180000UL
#define SCP_CFG_PHYS          0x1c724000UL
#define SCP_CLKCTRL_PHYS      0x1c721000UL
#define SCP_CFG_CORE0_PHYS    0x1c730000UL
#define SCP_INFRA_PHYS        0x10001000UL

#define SCP_MBOX1_BASE        0x1c7fc000UL
#define SCP_MBOX1_SET         0x1c7fc100UL
#define SCP_MBOX1_CLR         0x1c7fc10cUL
#define SCP_MBOX4_BASE        0x1c7ff000UL
#define SCP_MBOX4_SET         0x1c7ff100UL
#define SCP_MBOX4_CLR         0x1c7ff10cUL

#define SCP_REGION_INFO_OFFSET 0x4U
#define SCP_RTOS_START         0x800U

#define SCP_INFRA_IRQ_SET     0x0b14U
#define SCP_CORE0_SW_RSTN     0x0000U
#define SCP_CORE0_STATUS      0x0070U
#define SCP_CORE0_MON_PC      0x0080U
#define SCP_CORE0_MON_LR      0x0084U
#define SCP_CORE0_MON_SP      0x0088U
#define SCP_CORE0_GPR0        0x0040U

#define SCP_CLK_L1_SRAM_PD    0x002cU
#define SCP_CLK_CPU0_SRAM_PD  0x0080U
#define SCP_CLK_CPU1_SRAM_PD  0x0084U
#define SCP_CLK_TCM_TAIL_PD   0x0094U

static int scp_step;
static int scp_started;
static unsigned sensor_requests[PEARL_SENSOR_COUNT];

void
pearl_scp_sensor_request(unsigned type, unsigned interval_us, int enabled)
{
	int slot = pearl_sensor_slot(type);
	if (slot < 0 || interval_us < 10000 || interval_us > 1000000) return;
	__atomic_store_n(&sensor_requests[slot], interval_us | (enabled ? 0x80000000U : 0), __ATOMIC_RELEASE);
}

static uint32_t
scp_read(vm_offset_t base, unsigned offset)
{
	return *(volatile uint32_t *)(base + offset);
}

static uint32_t
scp_be32(const unsigned char *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

/* The LK turns reserve-memory-scp_share into a static node when it allocates
 * it; if this FDT still carries size/alloc-ranges instead, say that too. */
static void
scp_probe_reservation(void)
{
	DTEntry reserved, entry;
	OpaqueDTEntryIterator iterator;
	const void *value;
	unsigned length;

	if (SecureDTLookupEntry(NULL, "/reserved-memory", &reserved) != kSuccess) {
		printf("YukinoXNU: SCP P1 dt no /reserved-memory\n");
		return;
	}
	if (SecureDTInitEntryIterator(reserved, &iterator) != kSuccess) {
		printf("YukinoXNU: SCP P1 dt iterator failed\n");
		return;
	}
	while (SecureDTIterateEntries(&iterator, &entry) == kSuccess) {
		const char key[] = "mediatek,reserve-memory-scp_share";

		if (SecureDTGetProperty(entry, "compatible", &value, &length) != kSuccess ||
		    length != sizeof(key) || memcmp(value, key, sizeof(key))) {
			continue;
		}
		if (SecureDTGetProperty(entry, "reg", &value, &length) == kSuccess && length == 16) {
			const unsigned char *p = value;

			printf("YukinoXNU: SCP P1 dt scp_share=%08x%08x+%08x%08x\n",
			    scp_be32(p), scp_be32(p + 4), scp_be32(p + 8), scp_be32(p + 12));
		} else if (SecureDTGetProperty(entry, "size", &value, &length) == kSuccess && length == 8) {
			const unsigned char *p = value;

			printf("YukinoXNU: SCP P1 dt scp_share dynamic size=%08x%08x\n",
			    scp_be32(p), scp_be32(p + 4));
		} else {
			printf("YukinoXNU: SCP P1 dt scp_share present, no reg/size\n");
		}
		return;
	}
	printf("YukinoXNU: SCP P1 dt scp_share absent\n");
}

static void
scp_probe(void)
{
	vm_offset_t infra, cfg, core0, clk, tcm, mbox1, mbox4;
	uint32_t gpr[8], status, pdn_l1, pdn0, pdn1, pdn_tail;
	unsigned i;

	infra = ml_io_map(SCP_INFRA_PHYS, 0x1000);
	cfg = ml_io_map(SCP_CFG_PHYS, 0x1000);
	core0 = ml_io_map(SCP_CFG_CORE0_PHYS, 0x1000);
	clk = ml_io_map(SCP_CLKCTRL_PHYS, 0x1000);
	tcm = ml_io_map(SCP_SRAM_PHYS, 0x2000);
	mbox1 = ml_io_map(SCP_MBOX1_BASE, 0x200);
	mbox4 = ml_io_map(SCP_MBOX4_BASE, 0x200);
	printf("YukinoXNU: SCP P1 begin infra=%d cfg=%d core0=%d clk=%d tcm=%d mbox=%d\n",
	    infra != 0, cfg != 0, core0 != 0, clk != 0, tcm != 0,
	    mbox1 != 0 && mbox4 != 0);
	if (!infra || !cfg || !core0 || !clk || !tcm) {
		return;
	}

	printf("YukinoXNU: SCP P1 infra irq_set=%08x\n",
	    scp_read(infra, SCP_INFRA_IRQ_SET));
	status = scp_read(core0, SCP_CORE0_STATUS);
	printf("YukinoXNU: SCP P1 core0 rstn=%08x status=%08x pc=%08x lr=%08x sp=%08x\n",
	    scp_read(core0, SCP_CORE0_SW_RSTN), status,
	    scp_read(core0, SCP_CORE0_MON_PC), scp_read(core0, SCP_CORE0_MON_LR),
	    scp_read(core0, SCP_CORE0_MON_SP));
	if (status == 0xffffffffU) {
		printf("YukinoXNU: SCP P1 core0 unreadable; TCM/mbox left untouched\n");
		return;
	}
	for (i = 0; i < 8; ++i) {
		gpr[i] = scp_read(core0, SCP_CORE0_GPR0 + 4 * i);
	}
	printf("YukinoXNU: SCP P1 gpr %08x %08x %08x %08x %08x %08x %08x %08x\n",
	    gpr[0], gpr[1], gpr[2], gpr[3], gpr[4], gpr[5], gpr[6], gpr[7]);
	pdn_l1 = scp_read(clk, SCP_CLK_L1_SRAM_PD);
	pdn0 = scp_read(clk, SCP_CLK_CPU0_SRAM_PD);
	pdn1 = scp_read(clk, SCP_CLK_CPU1_SRAM_PD);
	pdn_tail = scp_read(clk, SCP_CLK_TCM_TAIL_PD);
	printf("YukinoXNU: SCP P1 clk pdn l1=%08x cpu0=%08x cpu1=%08x tail=%08x\n",
	    pdn_l1, pdn0, pdn1, pdn_tail);
	if (pdn_l1 == 0xffffffffU && pdn0 == 0xffffffffU && pdn1 == 0xffffffffU &&
	    pdn_tail == 0xffffffffU) {
		printf("YukinoXNU: SCP P1 SRAM powered down; TCM not read\n");
		return;
	}

	/* struct scp_region_info_st, fourteen 32-bit words, on RV55 at TCM+4. */
	printf("YukinoXNU: SCP P1 region loader=%08x+%08x fw=%08x+%08x dram=%08x+%08x backup=%08x struct=%08x\n",
	    scp_read(tcm, SCP_REGION_INFO_OFFSET + 0), scp_read(tcm, SCP_REGION_INFO_OFFSET + 4),
	    scp_read(tcm, SCP_REGION_INFO_OFFSET + 8), scp_read(tcm, SCP_REGION_INFO_OFFSET + 12),
	    scp_read(tcm, SCP_REGION_INFO_OFFSET + 16), scp_read(tcm, SCP_REGION_INFO_OFFSET + 20),
	    scp_read(tcm, SCP_REGION_INFO_OFFSET + 24), scp_read(tcm, SCP_REGION_INFO_OFFSET + 28));
	printf("YukinoXNU: SCP P1 region tail log_uart=%08x task=%08x scpctl=%08x regdump=%08x+%08x params=%08x\n",
	    scp_read(tcm, SCP_REGION_INFO_OFFSET + 32), scp_read(tcm, SCP_REGION_INFO_OFFSET + 36),
	    scp_read(tcm, SCP_REGION_INFO_OFFSET + 40), scp_read(tcm, SCP_REGION_INFO_OFFSET + 44),
	    scp_read(tcm, SCP_REGION_INFO_OFFSET + 48), scp_read(tcm, SCP_REGION_INFO_OFFSET + 52));
	printf("YukinoXNU: SCP P1 tcm %08x %08x %08x %08x %08x %08x %08x %08x\n",
	    scp_read(tcm, 0), scp_read(tcm, 4), scp_read(tcm, 8), scp_read(tcm, 12),
	    scp_read(tcm, SCP_RTOS_START), scp_read(tcm, SCP_RTOS_START + 4),
	    scp_read(tcm, SCP_RTOS_START + 8), scp_read(tcm, SCP_RTOS_START + 12));
	if (mbox1 && mbox4) {
		printf("YukinoXNU: SCP P1 mbox1 set=%08x clr=%08x mbox4 set=%08x clr=%08x\n",
		    *(volatile uint32_t *)(mbox1 + 0x100), *(volatile uint32_t *)(mbox1 + 0x10c),
		    *(volatile uint32_t *)(mbox4 + 0x100), *(volatile uint32_t *)(mbox4 + 0x10c));
	}
	scp_probe_reservation();
	printf("YukinoXNU: SCP P1 done; no register was written\n");
}

struct scp_boot {
	struct pearl_scp_config config;
	vm_offset_t core, tcm, infra, mailbox[PEARL_SCP_MAILBOXES];
	unsigned ready, sensor_ready, notify_sent, reported[PEARL_SCP_MAILBOXES];
	uint32_t ack[2], list_position;
	unsigned ack_count, sequence, list_received, list_sequence, sensor_notifications;
};

static void
scp_barrier(void)
{
	__asm__ volatile("dsb sy" ::: "memory");
}

static void
scp_write(vm_offset_t base, unsigned offset, uint32_t value)
{
	*(volatile uint32_t *)(base + offset) = value;
	scp_barrier();
}

static void
scp_pause(struct scp_boot *p)
{
	uint64_t deadline;
	clock_interval_to_deadline(10, NSEC_PER_MSEC, &deadline);
	(void)assert_wait_deadline((event_t)p, THREAD_UNINT, deadline);
	thread_block(THREAD_CONTINUE_NULL);
}

/* ARM SMCCC fast SiP call; stock arm64 uses C2000528 operation 3 to release
 * reset when secure_dump=enable. Never fall back to raw writes after rejection. */
static uint64_t
scp_smc(uint64_t function, uint64_t operation, uint64_t argument)
{
	register uint64_t x0 __asm__("x0") = function;
	register uint64_t x1 __asm__("x1") = operation;
	register uint64_t x2 __asm__("x2") = argument;
	register uint64_t x3 __asm__("x3") = 0;
	register uint64_t x4 __asm__("x4") = 0;
	register uint64_t x5 __asm__("x5") = 0;
	register uint64_t x6 __asm__("x6") = 0;
	register uint64_t x7 __asm__("x7") = 0;
	__asm__ volatile("smc #0"
	    : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3),
	      "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
	    : : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15",
	        "x16", "x17", "memory");
	return x0;
}

static int
scp_handoff(struct scp_boot *p)
{
	DTEntry node, ram, chosen;
	const void *value;
	unsigned bytes;
	uint64_t base, size;
	const char compatible[] = "xiaomi,pearl-scp-rv55-v2";
	if (SecureDTLookupEntry(NULL, "/yukino-scp", &node) != kSuccess ||
	    SecureDTGetProperty(node, "compatible", &value, &bytes) != kSuccess ||
	    bytes != sizeof(compatible) || memcmp(value, compatible, bytes) ||
	    SecureDTGetProperty(node, "config", &value, &bytes) != kSuccess ||
	    bytes != sizeof(p->config)) return 0;
	memcpy(&p->config, value, bytes);
	if (pearl_scp_config_valid(&p->config) ||
	    SecureDTLookupEntry(NULL, "/chosen", &chosen) != kSuccess ||
	    SecureDTGetProperty(chosen, "dram-base", &value, &bytes) != kSuccess || bytes != 8)
		return 0;
	memcpy(&base, value, 8);
	if (SecureDTGetProperty(chosen, "dram-size", &value, &bytes) != kSuccess || bytes != 8)
		return 0;
	memcpy(&size, value, 8);
	struct lk_memory_range hardware = {base, size};
	if (!lk_memory_range_contains(&hardware, &p->config.firmware) ||
	    !lk_memory_range_contains(&hardware, &p->config.shared) ||
	    SecureDTLookupEntry(NULL, "/yukino-memory", &ram) != kSuccess ||
	    SecureDTGetProperty(ram, "usable-ranges", &value, &bytes) != kSuccess ||
	    !bytes || bytes % 16 || bytes > LK_MEMORY_MAX_USABLE * 16) return 0;
	const struct lk_memory_range *reserved[] = {&p->config.firmware, &p->config.shared};
	for (unsigned at = 0; at < bytes; at += 16) {
		struct lk_memory_range u;
		memcpy(&u, (const unsigned char *)value + at, 16);
		if (!lk_memory_range_contains(&hardware, &u)) return 0;
		for (unsigned i = 0; i < 2; ++i) {
			const struct lk_memory_range *r = reserved[i];
			if (r->base < u.base + u.size && u.base < r->base + r->size) return 0;
		}
	}
	return 1;
}

static int
scp_regions_owned(struct scp_boot *p)
{
	uint32_t region[14];
	for (unsigned i = 0; i < 14; ++i)
		region[i] = scp_read(p->tcm, SCP_REGION_INFO_OFFSET + 4 * i);
	return !pearl_scp_region_owned(&p->config, region);
}

static int
scp_receive(struct scp_boot *p)
{
	for (unsigned m = 0; m < PEARL_SCP_MAILBOXES; ++m) {
		uint32_t status = scp_read(p->mailbox[m], 0x10c), clear = 0;
		if (status == UINT32_MAX) return 0;
		if (!status) continue;
		scp_barrier();
		for (unsigned i = 0; i < p->config.recv_count; ++i) {
			const struct pearl_scp_pin *pin = &p->config.recv[i];
			if (pin->mailbox != m || !(status & (1U << pin->index))) continue;
			uint32_t message[64] = {0};
			for (unsigned word = 0; word < pin->words; ++word)
				message[word] = scp_read(p->mailbox[m], (pin->slot + word) * 4);
			scp_barrier();
			clear |= 1U << pin->index;
			if (pin->id == 22) {
				p->ready = message[0] == p->config.tcm_bytes;
				printf("YukinoXNU: SCP P2 READY id=22 mbox=%u slot=%u bit=%u image=%08x valid=%u\n",
				    m, pin->slot, pin->index, message[0], p->ready);
			} else if (pin->id == 32) {
				const unsigned char *b = (const unsigned char *)message;
				unsigned valid = pin->words == 7 && b[3] <= 20 && b[4] == pearl_scp_crc8(b, 4);
				if (valid && b[2] == 4) p->sensor_ready = 1;
				if (valid && b[2] == 5 && b[0] == p->list_sequence && b[3] == 4) {
					p->list_received = 1;
					p->list_position = message[2];
				}
				if (scp_step < 3 || b[2] >= 4 || p->sensor_notifications < 3)
					printf("YukinoXNU: SCP P2 sensor notify seq=%u type=%u cmd=%u len=%u crc=%u ready=%u\n",
					    b[0], b[1], b[2], b[3], valid, p->sensor_ready);
				++p->sensor_notifications;
			} else if (pin->id == 30) {
				memcpy(p->ack, message, sizeof(p->ack));
				++p->ack_count;
			} else if (!(p->reported[m] & (1U << pin->index))) {
				printf("YukinoXNU: SCP P2 receive id=%u mbox=%u slot=%u bit=%u words=%u data=%08x/%08x/%08x\n",
				    pin->id, m, pin->slot, pin->index, pin->words, message[0], message[1], message[2]);
			}
			p->reported[m] |= 1U << pin->index;
		}
		if (clear) scp_write(p->mailbox[m], 0x10c, clear);
	}
	return 1;
}

/* A finite test owns one awake vote while issuing synchronous sensor commands.
 * The remote clears the request bit; never reset SCP after an awake timeout. */
static int
scp_awake(struct scp_boot *p, unsigned unlock)
{
	unsigned bit = unlock ? 2 : 1;
	scp_write(p->infra, 0xb14, 0xa0 | bit);
	unsigned success = 0;
	for (unsigned i = 0; i < 100; ++i) {
		uint32_t value = scp_read(p->infra, 0xb14);
		if ((value & 0xa0) != 0xa0) break;
		if (!(value & bit)) { success = 1; break; }
		scp_pause(p);
	}
	scp_write(p->infra, 0xb18, 0xa0 | bit);
	printf("YukinoXNU: SCP P3 awake %s success=%u\n", unlock ? "unlock" : "lock", success);
	return success;
}

static int
scp_send(struct scp_boot *p, unsigned id, const uint32_t *message, unsigned words)
{
	const struct pearl_scp_pin *pin = pearl_scp_pin_find(&p->config, 0, id);
	if (!pin || !words || words > pin->words) return 0;
	unsigned available = 0;
	for (unsigned poll = 0; poll < 100; ++poll) {
		uint32_t status = scp_read(p->mailbox[pin->mailbox], 0x100);
		if (status == UINT32_MAX) return 0;
		if (!(status & (1U << pin->index))) { available = 1; break; }
		if (!scp_receive(p)) return 0;
		scp_pause(p);
	}
	if (!available) return 0;
	for (unsigned word = 0; word < words; ++word)
		scp_write(p->mailbox[pin->mailbox], (pin->slot + word) * 4, message[word]);
	scp_write(p->mailbox[pin->mailbox], 0x100, 1U << pin->index);
	return 1;
}

static int
scp_sensor_control(struct scp_boot *p, unsigned type, unsigned command,
                   const void *payload, unsigned bytes)
{
	uint32_t message[16];
	unsigned sequence = ++p->sequence & 255, before = p->ack_count;
	if (pearl_scp_control(message, sequence, type, command, payload, bytes)) return 0;
	printf("YukinoXNU: SCP P3 control send seq=%u type=%u cmd=%u bytes=%u header=%08x\n",
	    sequence, type, command, bytes, message[0]);
	if (!scp_send(p, 29, message, (8 + bytes + 3) / 4)) return 0;
	uint64_t end;
	clock_interval_to_deadline(1000, NSEC_PER_MSEC, &end);
	for (unsigned poll = 0; poll < 100 && mach_absolute_time() < end; ++poll) {
		if (!scp_receive(p)) return 0;
		if (p->ack_count != before) {
			int result = pearl_scp_ack(p->ack, sequence, type, command);
			printf("YukinoXNU: SCP P3 control seq=%u type=%u cmd=%u result=%d ack=%08x/%08x\n",
			    sequence, type, command, result, p->ack[0], p->ack[1]);
			return !result;
		}
		scp_pause(p);
	}
	printf("YukinoXNU: SCP P3 control timeout seq=%u type=%u cmd=%u tx=%08x rx=%08x\n",
	    sequence, type, command, scp_read(p->mailbox[4], 0x100), scp_read(p->mailbox[4], 0x10c));
	return 0;
}

static void
scp_ring_init(vm_offset_t mapping, uint64_t bytes, unsigned item)
{
	scp_write(mapping, 0, 0);
	scp_write(mapping, 4, 0);
	scp_write(mapping, 8, (uint32_t)((bytes - 16) / item * item));
	scp_write(mapping, 12, item);
}

static int
scp_ring_header(vm_offset_t mapping, uint64_t bytes, unsigned item, uint32_t header[4])
{
	for (unsigned i = 0; i < 4; ++i) header[i] = scp_read(mapping, i * 4);
	scp_barrier();
	return !pearl_scp_ring_valid(header, bytes, item);
}

struct scp_sample_stats {
	unsigned count, changed;
	uint64_t timestamp;
	int32_t last[3], minimum[3], maximum[3];
};

static int
scp_samples(vm_offset_t mapping, uint64_t bytes, struct scp_sample_stats stats[PEARL_SENSOR_COUNT], unsigned *bad)
{
	uint32_t header[4];
	if (!scp_ring_header(mapping, bytes, 36, header)) return 0;
	unsigned position = header[0];
	/* Read only committed whole records; rp moves after all loads finish. */
	for (unsigned records = 0; position != header[1] && records < 512; ++records) {
		uint32_t sample[9];
		for (unsigned i = 0; i < 9; ++i) sample[i] = scp_read(mapping, 16 + position + i * 4);
		unsigned type = sample[0] & 255, action = sample[0] >> 8 & 255;
		uint64_t timestamp = sample[1] | (uint64_t)sample[2] << 32;
		int slot = pearl_sensor_slot(type);
		if (slot >= 0 && action == 0 && timestamp) {
			struct scp_sample_stats *s = &stats[slot];
			if (s->count && timestamp <= s->timestamp) { ++*bad; goto next; }
			unsigned change = 0;
			for (unsigned i = 0; i < 3; ++i) {
				int32_t value = (int32_t)sample[3 + i];
				if (!s->count || value < s->minimum[i]) s->minimum[i] = value;
				if (!s->count || value > s->maximum[i]) s->maximum[i] = value;
				change |= s->last[i] != value;
				s->last[i] = value;
			}
			s->timestamp = timestamp;
			s->changed += change;
			++s->count;
			if (scp_step == 4) {
				struct pearl_sensor_sample event = {
					.type = type, .accuracy = sample[0] >> 16 & 255,
					.timestamp_ns = timestamp, .raw = {s->last[0],s->last[1],s->last[2]}};
				pearl_sensor_dispatch(&event);
			}
			if (s->count <= 3 || !(s->count % (scp_step == 4 ? 1000 : 100)))
				printf("YukinoXNU: SCP P3 sample type=%u n=%u time=%llu raw=%d/%d/%d\n",
				    type, s->count, timestamp, s->last[0], s->last[1], s->last[2]);
		} else if (slot >= 0 && action == 0) ++*bad;
	next:
		position = (position + 36) % header[2];
	}
	scp_barrier();
	scp_write(mapping, 0, position);
	return 1;
}

static void
scp_sensor_stream(struct scp_boot *p, vm_offset_t data_map, uint64_t bytes,
                  const struct pearl_sensor_metadata metadata[PEARL_SENSOR_COUNT])
{
	unsigned applied[PEARL_SENSOR_COUNT] = {0}, bad = 0;
	struct scp_sample_stats stats[PEARL_SENSOR_COUNT] = {0};
	for (unsigned i = 0; i < PEARL_SENSOR_COUNT; ++i)
		if (metadata[i].gain) (void)pearl_sensor_publish(&metadata[i]);
	(void)scp_awake(p, 1);
	printf("YukinoXNU: SCP P4 iOS sensor services published; requests control sampling\n");
	for (unsigned tick = 0;; ++tick) {
		for (unsigned i = 0; i < PEARL_SENSOR_COUNT; ++i) {
			unsigned request = __atomic_load_n(&sensor_requests[i], __ATOMIC_ACQUIRE);
			if (!metadata[i].gain || request == applied[i]) continue;
			unsigned enabled = request >> 31;
			uint64_t batch[2] = {(uint64_t)(request & 0x7fffffffU) * 1000, 0};
			if (!batch[0]) continue;
			if (!scp_awake(p, 0)) continue;
			int okay = scp_sensor_control(p, metadata[i].type, enabled ? 1 : 0,
			    enabled ? batch : NULL, enabled ? sizeof(batch) : 0);
			(void)scp_awake(p, 1);
			if (okay) {
				applied[i] = request;
				printf("YukinoXNU: SCP P4 sensor type=%u enabled=%u interval=%lluns\n",
				    metadata[i].type,enabled,batch[0]);
			}
		}
		if (!scp_receive(p) || !scp_samples(data_map, bytes, stats, &bad)) {
			printf("YukinoXNU: SCP P4 invalid sensor mailbox/ring; worker stopped\n");
			break;
		}
		if (!(tick % 1000))
			printf("YukinoXNU: SCP P4 status accel=%u gyro=%u compass=%u light=%u bad=%u\n",
			    stats[0].count,stats[1].count,stats[2].count,stats[3].count,bad);
		scp_pause(p);
	}
	for (unsigned i = 0; i < PEARL_SENSOR_COUNT; ++i)
		if (applied[i] >> 31) (void)scp_sensor_control(p, metadata[i].type, 0, NULL, 0);
}

static void
scp_sensor_test(struct scp_boot *p)
{
	struct lk_memory_range data, list, data_window, list_window;
	struct scp_sample_stats stats[PEARL_SENSOR_COUNT] = {0};
	struct pearl_sensor_metadata metadata[PEARL_SENSOR_COUNT] = {0};
	unsigned enabled = 0, sensors = 0, bad = 0, awake = 0;
	uint32_t gain[2] = {0};
	if (pearl_scp_memory_block(&p->config, 2, &data) ||
	    pearl_scp_memory_block(&p->config, 9, &list) ||
	    pearl_scp_ram_window(&p->config, data, &data_window) ||
	    pearl_scp_ram_window(&p->config, list, &list_window)) return;
	/* Normal non-cacheable DRAM, matching Linux ioremap_wc. Use kernel-map
     * allocations that can be released; permanent IO maps consume the fixed
     * 8 MiB io_submap also used by the GPU's 4 MiB CSF pool. */
	vm_offset_t data_base = ml_io_map_unmappable((vm_offset_t)data_window.base,
	    (vm_size_t)data_window.size, VM_WIMG_WCOMB);
	vm_offset_t list_base = ml_io_map_unmappable((vm_offset_t)list_window.base,
	    (vm_size_t)list_window.size, VM_WIMG_WCOMB);
	vm_offset_t data_map = data_base + data.base - data_window.base;
	vm_offset_t list_map = list_base + list.base - list_window.base;
	p->infra = ml_io_map(SCP_INFRA_PHYS, 0x1000);
	if (!data_base || !list_base || !p->infra || !scp_awake(p, 0)) goto unmap;
	awake = 1;
	printf("YukinoXNU: SCP P3 shared data=%llx+%llx list=%llx+%llx\n",
	    data.base, data.size, list.base, list.size);
	printf("YukinoXNU: SCP P3 temporary RAM mappings=%llu/%llu; permanent IO space preserved\n",
	    data_window.size, list_window.size);
	scp_ring_init(data_map, data.size, 36);
	scp_ring_init(list_map, list.size, 40);
	uint32_t check[4];
	if (!scp_ring_header(data_map, data.size, 36, check) ||
	    !scp_ring_header(list_map, list.size, 40, check)) {
		printf("YukinoXNU: SCP P3 queue header readback invalid; stopped\n");
		goto finish;
	}
	printf("YukinoXNU: SCP P3 queue headers readback verified; RAM mapped non-cacheable\n");
	unsigned char memory[36];
	const unsigned char types[4] = {0, 2, 0, 0};
	const uint32_t addresses[4] = {(uint32_t)data.base, (uint32_t)list.base, 0, 0};
	if (pearl_scp_share_payload(memory, 2, types, addresses)) goto finish;
	printf("YukinoXNU: SCP P3 shared command packed offsets=5/13 addresses=%08x/%08x\n",
	    addresses[0], addresses[1]);
	if (!scp_sensor_control(p, 0, 11, memory, sizeof(memory))) goto finish;
	uint32_t notify[7];
	pearl_scp_sensor_ready(notify);
	unsigned char *b = (unsigned char *)notify;
	p->list_sequence = 1;
	b[0] = (unsigned char)p->list_sequence;
	b[2] = 5;
	b[4] = pearl_scp_crc8(b, 4);
	if (!scp_send(p, 31, notify, 7)) goto finish;
	for (unsigned i = 0; i < 100 && !p->list_received; ++i) {
		if (!scp_receive(p)) goto finish;
		scp_pause(p);
	}
	uint32_t header[4];
	if (!p->list_received || !scp_ring_header(list_map, list.size, 40, header) ||
	    p->list_position >= header[2] || p->list_position % 40) {
		printf("YukinoXNU: SCP P3 list unavailable/invalid received=%u position=%u\n",
		    p->list_received, p->list_position);
		goto finish;
	}
	for (unsigned position = 0; position < p->list_position; position += 40) {
		uint32_t info[10];
		for (unsigned i = 0; i < 10; ++i) info[i] = scp_read(list_map, 16 + position + i * 4);
		unsigned type = info[0] & 255;
		char name[17] = {0}, vendor[17] = {0};
		memcpy(name, (unsigned char *)info + 8, 16);
		memcpy(vendor, (unsigned char *)info + 24, 16);
		printf("YukinoXNU: SCP P3 sensor type=%u gain=%u name=%s vendor=%s\n", type, info[1], name, vendor);
		int slot = pearl_sensor_slot(type);
		if (slot >= 0 && info[1]) {
			metadata[slot].type = type;
			metadata[slot].gain = info[1];
			memcpy(metadata[slot].name,name,sizeof(name));
			memcpy(metadata[slot].vendor,vendor,sizeof(vendor));
		}
		if ((type == 1 || type == 4) && info[1]) {
			sensors |= 1U << type;
			gain[type == 4] = info[1];
		}
	}
	scp_write(list_map, 0, p->list_position);
	if (scp_step == 4) {
		scp_sensor_stream(p, data_map, data.size, metadata);
		awake = 0;
		goto unmap;
	}
	const uint64_t batch[2] = {20000000, 0}; /* 50 Hz, no batching latency */
	for (unsigned i = 0; i < 2; ++i) {
		unsigned type = i ? 4 : 1;
		if (sensors & (1U << type) && scp_sensor_control(p, type, 1, batch, sizeof(batch)))
			enabled |= 1U << type;
	}
	printf("YukinoXNU: SCP P3 sampling enabled=%x duration=5000ms\n", enabled);
	uint64_t end;
	clock_interval_to_deadline(5000, NSEC_PER_MSEC, &end);
	for (unsigned poll = 0; enabled && poll < 500 && mach_absolute_time() < end; ++poll) {
		if (!scp_receive(p) || !scp_samples(data_map, data.size, stats, &bad)) {
			printf("YukinoXNU: SCP P3 sample ring invalid; stopped\n");
			++bad;
			break;
		}
		scp_pause(p);
	}
finish:
	for (unsigned i = 0; i < 2; ++i) {
		unsigned type = i ? 4 : 1;
		if (enabled & (1U << type)) (void)scp_sensor_control(p, type, 0, NULL, 0);
		printf("YukinoXNU: SCP P3 result type=%u samples=%u changed=%u gain=%u min=%d/%d/%d max=%d/%d/%d bad=%u\n",
		    type, stats[i].count, stats[i].changed, gain[i], stats[i].minimum[0], stats[i].minimum[1],
		    stats[i].minimum[2], stats[i].maximum[0], stats[i].maximum[1], stats[i].maximum[2], bad);
	}
	if (awake) (void)scp_awake(p, 1);
	unmap:
	if (data_base) ml_io_unmap(data_base, (vm_size_t)data_window.size);
	if (list_base) ml_io_unmap(list_base, (vm_size_t)list_window.size);
	printf("YukinoXNU: SCP P3 temporary RAM mappings released\n");
	printf("YukinoXNU: SCP P3 finite sensor test done; iOS sensor publication pending\n");
}

static void
scp_boot_ipi(void)
{
	struct scp_boot p = {0};
	if (!scp_handoff(&p)) {
		printf("YukinoXNU: SCP P2 handoff missing/invalid or overlaps native RAM; stopped\n");
		return;
	}
	printf("YukinoXNU: SCP P2 owned firmware=%llx+%llx shared=%llx+%llx secure=%u\n",
	    p.config.firmware.base, p.config.firmware.size, p.config.shared.base,
	    p.config.shared.size, p.config.secure_dump);
	p.core = ml_io_map(SCP_CFG_CORE0_PHYS, 0x1000);
	p.tcm = ml_io_map(SCP_SRAM_PHYS, 0x2000);
	for (unsigned i = 0; i < PEARL_SCP_MAILBOXES; ++i) {
		p.mailbox[i] = ml_io_map(0x1c7fb000UL + 0x1000UL * i, 0x200);
		if (!p.mailbox[i]) return;
	}
	if (!p.core || !p.tcm || scp_read(p.core, SCP_CORE0_STATUS) == UINT32_MAX ||
	    !scp_regions_owned(&p)) {
		printf("YukinoXNU: SCP P2 registers/firmware regions invalid; stopped\n");
		return;
	}
	const struct pearl_scp_pin *tx = pearl_scp_pin_find(&p.config, 0, 31);
	const struct pearl_scp_pin *rx = pearl_scp_pin_find(&p.config, 1, 22);
	printf("YukinoXNU: SCP P2 pins ready=%u/%u sensor-tx=%u/%u\n",
	    rx->slot, rx->index, tx->slot, tx->index);
	uint64_t resource = scp_smc(0xc2000232ULL, 1, 7); /* RESOURCE_REQ: 26M/infra/syspll */
	printf("YukinoXNU: SCP P2 resource request=7 result=%llx\n", resource);
	if (resource) return;
	uint64_t reset = 0;
	if (!scp_read(p.core, SCP_CORE0_MON_PC)) {
		if (p.config.secure_dump) reset = scp_smc(0xc2000528ULL, 3, 0);
		else {
			scp_write(p.core, SCP_CORE0_GPR0 + 4, (uint32_t)p.config.shared.base);
			scp_write(p.core, SCP_CORE0_GPR0 + 8, (uint32_t)p.config.shared.size);
			scp_write(p.core, SCP_CORE0_SW_RSTN, 1);
		}
	}
	printf("YukinoXNU: SCP P2 reset-release result=%llx rstn=%08x pc=%08x\n",
	    reset, scp_read(p.core, SCP_CORE0_SW_RSTN), scp_read(p.core, SCP_CORE0_MON_PC));
	if (reset) {
		(void)scp_smc(0xc2000232ULL, 1, 0);
		return;
	}
	uint64_t end;
	clock_interval_to_deadline(10000, NSEC_PER_MSEC, &end);
	for (unsigned poll = 0; poll < 1000 && mach_absolute_time() < end; ++poll) {
		if (!scp_receive(&p)) break;
		if (p.ready && !p.notify_sent) {
			uint32_t status = scp_read(p.mailbox[tx->mailbox], 0x100);
			if (status == UINT32_MAX) break;
			if (!(status & (1U << tx->index))) {
				uint32_t message[7];
				pearl_scp_sensor_ready(message);
				for (unsigned i = 0; i < 7; ++i)
					scp_write(p.mailbox[tx->mailbox], (tx->slot + i) * 4, message[i]);
				scp_write(p.mailbox[tx->mailbox], 0x100, 1U << tx->index);
				p.notify_sent = 1;
				printf("YukinoXNU: SCP P2 sensor READY sent id=31 slot=%u bit=%u\n", tx->slot, tx->index);
			}
		}
		if (p.ready && p.notify_sent && p.sensor_ready) break;
		scp_pause(&p);
	}
	printf("YukinoXNU: SCP P2 result ready=%u sensor-tx=%u sensor-ready=%u rstn=%08x status=%08x pc=%08x t1pc=%08x gpr1=%08x gpr2=%08x mbox1=%08x mbox4=%08x\n",
	    p.ready, p.notify_sent, p.sensor_ready, scp_read(p.core, SCP_CORE0_SW_RSTN),
	    scp_read(p.core, SCP_CORE0_STATUS), scp_read(p.core, SCP_CORE0_MON_PC),
	    scp_read(p.core, 0x160), scp_read(p.core, SCP_CORE0_GPR0 + 4),
	    scp_read(p.core, SCP_CORE0_GPR0 + 8), scp_read(p.mailbox[1], 0x10c),
	    scp_read(p.mailbox[4], 0x10c));
	if (scp_step >= 3 && p.ready && p.sensor_ready) scp_sensor_test(&p);
}

static void
scp_worker(void *parameter, wait_result_t result)
{
	(void)parameter;
	(void)result;
	scp_probe();
	if (scp_step >= 2) scp_boot_ipi();
	(void)thread_terminate(current_thread());
}

void
pearl_scp_probe_start(void)
{
	int enabled = 0;
	thread_t thread;

	PE_parse_boot_argn("scp-step", &enabled, sizeof(enabled));
	if ((enabled < 1 || enabled > 4) || scp_started) {
		return;
	}
	scp_step = enabled;
	if (kernel_thread_start(scp_worker, NULL, &thread) != KERN_SUCCESS) {
		printf("YukinoXNU: SCP P1 worker creation failed\n");
		return;
	}
	scp_started = 1;
	thread_deallocate(thread);
}
