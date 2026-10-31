/*
 * Just enough flattened-device-tree parsing to find what ABL put in
 * /chosen (initrd location). Big-endian, 4-byte aligned tokens.
 */
#include "fdt.h"
#include "console.h"

#define FDT_MAGIC	0xd00dfeed
#define FDT_BEGIN_NODE	1
#define FDT_END_NODE	2
#define FDT_PROP	3
#define FDT_NOP		4
#define FDT_END		9

static uint32_t be32(uintptr_t a)
{
	return __builtin_bswap32(*(volatile uint32_t *)a);
}

static int streq(const char *a, const char *b)
{
	while (*a && *a == *b)
		a++, b++;
	return *a == *b;
}

static uintptr_t align4(uintptr_t a)
{
	return (a + 3) & ~3UL;
}

static uintptr_t skip_str(uintptr_t p)
{
	/* byte loads are fine on Device memory as long as they are aligned to 1 */
	while (*(volatile char *)p)
		p++;
	return p + 1;
}

int fdt_chosen_u64(uintptr_t fdt, const char *prop, uint64_t *out)
{
	if (!fdt || be32(fdt) != FDT_MAGIC)
		return 0;
	uintptr_t p = fdt + be32(fdt + 8);		/* off_dt_struct */
	uintptr_t strings = fdt + be32(fdt + 12);	/* off_dt_strings */
	int depth = 0, in_chosen = 0;

	for (;;) {
		uint32_t tok = be32(p);
		p += 4;
		switch (tok) {
		case FDT_BEGIN_NODE: {
			const char *name = (const char *)p;
			depth++;
			in_chosen = depth == 2 && streq(name, "chosen");
			p = align4(skip_str(p));
			break;
		}
		case FDT_END_NODE:
			if (in_chosen)
				return 0;
			depth--;
			break;
		case FDT_PROP: {
			uint32_t len = be32(p), nameoff = be32(p + 4);
			uintptr_t val = p + 8;
			if (in_chosen && streq((const char *)(strings + nameoff), prop)) {
				if (len == 4)
					*out = be32(val);
				else if (len == 8)
					*out = (uint64_t)be32(val) << 32 | be32(val + 4);
				else
					return 0;
				return 1;
			}
			p = align4(val + len);
			break;
		}
		case FDT_NOP:
			break;
		default:	/* FDT_END or garbage */
			return 0;
		}
	}
}

/*
 * Runtime-FDT dump for the touch bring-up: LK merges the board DTBO into the
 * FDT it hands us, but the mainline DTS has no touch node, so the live tree is
 * the only authoritative source for the SPI2 controller, the NT36672E window
 * and its interrupt. Print the interesting nodes and their properties.
 */
void fdt_dump_touch(uintptr_t fdt)
{
	/* Fixed-size char rows: an array of pointers would need R_AARCH64_ABS64
	 * relocations, which the shim cannot have (it runs at whatever address ABL
	 * loaded it). */
	static const char want[4][8] = { "memory", "spi", "novatek", "touch" };
	char path[128] = "";
	int depth = 0, marks[32] = { 0 };

	if (be32(fdt) != FDT_MAGIC) {
		con_str("FDT", "bad magic");
		return;
	}
	uintptr_t p = fdt + be32(fdt + 8);
	uintptr_t strings = fdt + be32(fdt + 12);

	for (;;) {
		uint32_t tok = be32(p);
		p += 4;
		if (tok == FDT_END) break;
		if (tok == FDT_NOP) continue;
		if (tok == FDT_BEGIN_NODE) {
			const char *name = (const char *)p;
			p = align4(skip_str(p));
			int hit = 0;
			for (int w = 0; w < 4 && !hit; w++) {
				for (const char *s = name; *s && !hit; s++) {
					int i = 0;
					while (want[w][i] && s[i] == want[w][i]) i++;
					if (!want[w][i]) hit = 1;
				}
			}
			if (depth < 31) marks[depth] = hit;
			if (hit) {
				int len = 0;
				while (path[len]) len++;
				if (len && len < (int)sizeof(path) - 2) path[len++] = '/';
				for (int i = 0; name[i] && len < (int)sizeof(path) - 1; i++) {
					path[len++] = name[i];
				}
				path[len] = 0;
				con_str("FDT", path);
			}
			depth++;
			continue;
		}
		if (tok == FDT_END_NODE) {
			depth--;
			continue;
		}
		if (tok != FDT_PROP) continue;
		uint32_t len = be32(p);
		uint32_t nameoff = be32(p + 4);
		const char *pname = (const char *)(strings + nameoff);
		uintptr_t val = p + 8;
		p = align4(val + len);
		int hit = (depth > 0 && depth < 32) ? marks[depth - 1] : 0;
		if (!hit) continue;
		if (streq(pname, "compatible") || streq(pname, "status") ||
		    streq(pname, "pinctrl-names")) {
			if (len && len < 64) con_str(pname, (const char *)val);
		} else if (streq(pname, "reg") || streq(pname, "interrupts") ||
		    streq(pname, "interrupt-parent") || streq(pname, "spi-max-frequency")) {
			con_hex2(pname, "len=", len, "v0=", len >= 4 ? be32(val) : 0);
			if (len >= 8) con_hex2(pname, "v1=", be32(val + 4),
			    "v2=", len >= 12 ? be32(val + 8) : 0);
			if (len >= 16) con_hex2(pname, "v3=", be32(val + 12),
			    "v4=", len >= 20 ? be32(val + 16) : 0);
		}
	}
	con_str("FDT", "dump done");
}


/* Boot summary: board, memory regions and CPU nodes from the live FDT. */
static int starts_with(const char *s, const char *p)
{
	while (*p && *s == *p) {
		s++, p++;
	}
	return *p == 0;
}

static uint64_t be64(uintptr_t a)
{
	return ((uint64_t)be32(a) << 32) | be32(a + 4);
}

void fdt_dump_bootinfo(uintptr_t fdt)
{
	int depth = 0, in_cpus = 0, mem = 0, cpu = 0, ncpu = 0;
	uint64_t total = 0;

	if (be32(fdt) != FDT_MAGIC) {
		con_str("FDT", "bad magic");
		return;
	}
	uintptr_t p = fdt + be32(fdt + 8);
	uintptr_t strings = fdt + be32(fdt + 12);

	for (;;) {
		uint32_t tok = be32(p);
		p += 4;
		if (tok == FDT_END) {
			break;
		}
		if (tok == FDT_NOP) {
			continue;
		}
		if (tok == FDT_BEGIN_NODE) {
			const char *name = (const char *)p;
			p = align4(skip_str(p));
			depth++;
			mem = 0;
			cpu = 0;
			if (depth == 2 && starts_with(name, "memory")) {
				mem = 1;
				con_str("MEM", name);
			} else if (depth == 2 && streq(name, "cpus")) {
				in_cpus = 1;
			} else if (depth == 3 && in_cpus && starts_with(name, "cpu@")) {
				cpu = 1;
				ncpu++;
				con_str("CPU", name);
			}
			continue;
		}
		if (tok == FDT_END_NODE) {
			if (depth == 2) {
				in_cpus = 0;
			}
			depth--;
			continue;
		}
		if (tok != FDT_PROP) {
			continue;
		}
		uint32_t len = be32(p);
		uint32_t nameoff = be32(p + 4);
		const char *pname = (const char *)(strings + nameoff);
		uintptr_t val = p + 8;
		p = align4(val + len);

		if (depth == 1 && streq(pname, "compatible") && len && len < 96) {
			con_str("BOARD", (const char *)val);
		} else if (mem) {
			if (streq(pname, "reg") && len >= 16) {
				uint64_t base = be64(val), size = be64(val + 8);
				con_hex("BASE", base);
				con_hex("SIZE", size);
				total += size;
			}
		} else if (cpu) {
			if (streq(pname, "reg") && len >= 4) {
				con_hex("MPIDR", be32(val));
			} else if (streq(pname, "enable-method") && len && len < 32) {
				con_str("METHOD", (const char *)val);
			}
		}
	}
	con_hex("MEMTOT", total);
	con_hex("NCPU", (uint64_t)ncpu);
}
