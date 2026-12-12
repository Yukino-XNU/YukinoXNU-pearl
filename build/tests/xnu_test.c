#define _GNU_SOURCE
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lk/xnu.h>
#include <lk/memu.h>
#include <lk/xnu_abi.h>
#include <lk/adt.h>
#include <lk/pearl_gpu_memory.h>
#include <sys/mman.h>

static int sparse_fixture;

static void put32(unsigned char *p, lk_u32 v)
{
    for (unsigned i = 0; i < 4; ++i) p[i] = (unsigned char)(v >> (i * 8));
}
static void put64(unsigned char *p, lk_u64 v)
{
    for (unsigned i = 0; i < 8; ++i) p[i] = (unsigned char)(v >> (i * 8));
}
static const lk_u64 virtual_base = 0xfffffff000000000ULL;
static void kernel(unsigned char *data)
{
    memset(data, 0, 1024);
    put32(data, 0xfeedfacf); put32(data + 4, 0x0100000c); put32(data + 12, 2);
    put32(data + 16, 2); put32(data + 20, 72 + 288);
    unsigned char *segment = data + 32;
    put32(segment, 0x19); put32(segment + 4, 72);
    memcpy(segment + 8, "__TEXT", 7);
    put64(segment + 24, virtual_base); put64(segment + 32, LK_XNU_PAGE_SIZE);
    put64(segment + 48, 1024); put32(segment + 56, 5); put32(segment + 60, 5);
    unsigned char *thread = segment + 72;
    put32(thread, 5); put32(thread + 4, 288); put32(thread + 8, 6); put32(thread + 12, 68);
    put64(thread + 272, virtual_base + 800);
    for (unsigned i = 800; i < 1024; ++i) data[i] = (unsigned char)i;
}

static void parser(void)
{
    unsigned char data[1025];
    kernel(data + 1); /* Deliberately unaligned. */
    struct lk_xnu_image image;
    assert(!lk_xnu_inspect(data + 1, 1024, &image));
    assert(image.count == 1 && image.size == LK_XNU_PAGE_SIZE && image.entry == virtual_base + 800);
    for (unsigned i = 0; i < 1024; ++i) {
        assert(lk_xnu_inspect(data + 1, i, &image));
        assert(!image.count && !image.size && !image.entry);
    }
    unsigned char *p = data + 1;
    put32(p + 8, 2); assert(lk_xnu_inspect(p, 1024, &image) == LK_XNU_UNSUPPORTED);
    kernel(p); put32(p + 12, 12); assert(lk_xnu_inspect(p, 1024, &image) == LK_XNU_UNSUPPORTED);
    kernel(p); put32(p + 36, 71); assert(lk_xnu_inspect(p, 1024, &image));
    kernel(p); put64(p + 32 + 48, 1025); assert(lk_xnu_inspect(p, 1024, &image));
    kernel(p); put64(p + 32 + 24, ~(lk_u64)0 - 8); assert(lk_xnu_inspect(p, 1024, &image));
    kernel(p); put32(p + 32 + 60, 1); assert(lk_xnu_inspect(p, 1024, &image));
    kernel(p); put64(p + 104 + 272, virtual_base + 1024); assert(lk_xnu_inspect(p, 1024, &image));
    kernel(p); put64(p + 104 + 272, virtual_base + 801); assert(lk_xnu_inspect(p, 1024, &image));
    kernel(p); put32(p + 104, 0x80000034); assert(lk_xnu_inspect(p, 1024, &image) == LK_XNU_UNSUPPORTED);
    kernel(p); put32(p + 104, 0x777); assert(lk_xnu_inspect(p, 1024, &image) == LK_XNU_UNSUPPORTED);
    /* Add a second overlapping segment before the thread command. */
    kernel(p); memmove(p + 176, p + 104, 288); memcpy(p + 104, p + 32, 72);
    put32(p + 16, 3); put32(p + 20, 432);
    assert(lk_xnu_inspect(p, 1024, &image) == LK_XNU_INVALID);
    put64(p + 104 + 24, virtual_base + LK_XNU_PAGE_SIZE);
    assert(lk_xnu_inspect(p, 1024, &image) == LK_XNU_INVALID); /* file overlap */
    put64(p + 104 + 40, 1024); put64(p + 104 + 48, 0);
    assert(!lk_xnu_inspect(p, 1024, &image) && image.count == 2);
    /* Bounded metadata fuzzer, seeded deterministically for reproducibility. */
    unsigned seed = 0x6985;
    for (unsigned i = 0; i < 10000; ++i) {
        kernel(p);
        seed = seed * 1664525U + 1013904223U;
        unsigned offset = seed % 392;
        p[offset] ^= (unsigned char)(seed >> 24);
        int status = lk_xnu_inspect(p, 1024, &image);
        if (status) assert(!image.count && !image.size);
    }
}

static void claims(void)
{
    for (unsigned shape = 0; shape < 4; ++shape) {
        struct lk_memory_map map = {.banks = {{0x1000, 0x4000}}, .bank_count = 1};
        assert(!lk_memory_finalize(&map));
        struct lk_memory_range claim = shape == 0 ? (struct lk_memory_range){0x1000, 0x4000} :
            shape == 1 ? (struct lk_memory_range){0x1000, 0x1000} :
            shape == 2 ? (struct lk_memory_range){0x4000, 0x1000} : (struct lk_memory_range){0x2000, 0x1000};
        assert(!lk_memory_claim(&map, claim));
        assert(map.total_usable == 0x4000 - claim.size);
        struct lk_memory_map snapshot = map;
        assert(lk_memory_claim(&map, claim) && !memcmp(&map, &snapshot, sizeof(map)));
        assert(lk_memory_claim(&map, (struct lk_memory_range){~(lk_u64)0 - 1, 8}));
        assert(!memcmp(&map, &snapshot, sizeof(map)));
        struct lk_memory_map oracle = map;
        assert(!lk_memory_finalize(&oracle));
        assert(oracle.usable_count == map.usable_count && oracle.total_usable == map.total_usable);
        assert(!memcmp(oracle.usable, map.usable, map.usable_count * sizeof(map.usable[0])));
    }
    struct lk_memory_map full = {.banks = {{0x1000, 0x4000}}, .bank_count = 1};
    assert(!lk_memory_finalize(&full));
    full.reserved_count = LK_MEMORY_MAX_RESERVED;
    struct lk_memory_map copy = full;
    assert(lk_memory_claim(&full, (struct lk_memory_range){0x2000, 1}));
    assert(!memcmp(&copy, &full, sizeof(full)));
}

static void loading(void)
{
    size_t extent = 2 * LK_XNU_BASE_ALIGN;
    unsigned char *arena = aligned_alloc(LK_XNU_BASE_ALIGN, extent);
    assert(arena);
    unsigned char *source = arena + LK_XNU_BASE_ALIGN + 64;
    kernel(source);
    memset(arena, 0xcc, LK_XNU_PAGE_SIZE + 16);
    struct lk_memory_map map = {.banks = {{(lk_uptr)arena, extent}}, .bank_count = 1,
        .reserved = {{(lk_uptr)source, 1024}}, .reserved_count = 1};
    assert(!lk_memory_finalize(&map));
    struct lk_memory_map copy = map;
    struct lk_xnu_boot boot;
    assert(lk_xnu_load((const void *)1, 1024, &map, (lk_uptr)arena, &boot) == LK_XNU_INVALID);
    assert(lk_xnu_load(source, ~(lk_u64)0, &map, (lk_uptr)arena, &boot) == LK_XNU_INVALID);
    assert(!memcmp(&copy, &map, sizeof(map)) && arena[0] == 0xcc);
    put32(source + 8, 2);
    assert(lk_xnu_load(source, 1024, &map, (lk_uptr)arena, &boot) == LK_XNU_UNSUPPORTED);
    assert(!memcmp(&copy, &map, sizeof(map)) && arena[0] == 0xcc);
    kernel(source);
    assert(lk_xnu_load(source, 1024, &map, (lk_uptr)arena + 4, &boot));
    assert(!memcmp(&copy, &map, sizeof(map)) && arena[0] == 0xcc);
    assert(!lk_xnu_load(source, 1024, &map, (lk_uptr)arena, &boot));
    assert(boot.entry == (lk_uptr)arena + 800 && boot.size == LK_XNU_PAGE_SIZE);
    assert(!memcmp(arena, source, 1024));
    for (unsigned i = 1024; i < LK_XNU_PAGE_SIZE; ++i) assert(!arena[i]);
    assert(arena[LK_XNU_PAGE_SIZE] == 0xcc);
    copy = map;
    assert(lk_xnu_load(source, 1024, &map, (lk_uptr)arena, &boot));
    assert(!memcmp(&copy, &map, sizeof(map)));
    /* Preparation completes the load before exposing any menu entry, but
     * cannot call this a ready XNU handoff without the Apple boot contract. */
    map = (struct lk_memory_map){.banks = {{(lk_uptr)arena, extent}}, .bank_count = 1,
        .reserved = {{(lk_uptr)source, 1024}}, .reserved_count = 1};
    assert(!lk_memory_finalize(&map));
    const struct lk_xnu_environment env = {.actual_ram = extent};
    lk_xnu_prepare(&map, (struct lk_memory_range){(lk_uptr)source, 1024}, &env, &boot);
    {
        const void *value;lk_u32 length;lk_u64 timeout;
        assert(!lk_adt_lookup((const void *)(lk_uptr)boot.adt,boot.adt_size,
                             "/machine-timeouts","ticket-lock",&value,&length) && length==8);
        memcpy(&timeout,value,8);assert(timeout==125000000000ULL);
        /* XNU's external timeout ABI is picoseconds, independent of CNTFRQ. */
        const lk_u64 rates[]={13000000,24000000,62500000};
        for(unsigned i=0;i<3;++i){
            lk_u64 ticks=(timeout/1000)*rates[i]/1000000000ULL;
            assert(ticks*1000000ULL/rates[i]==125000);
        }
    }
    assert(boot.status == LK_XNU_HANDOFF_MISSING && boot.entry == (lk_uptr)arena + 800);
    assert(boot.unavailable && strstr(boot.unavailable, "platform port"));
    assert(!lk_xnu_check_args((const void *)(lk_uptr)boot.args));
    assert(!lk_adt_validate((const void *)(lk_uptr)boot.adt, boot.adt_size));
    const void *value; lk_u32 size;
    assert(!lk_adt_lookup((const void *)(lk_uptr)boot.adt, boot.adt_size,
                         "/", "compatible", &value, &size));
    const char compatible[] = "yukino,fixture\0yukino,arm64";
    assert(size == sizeof(compatible) && !memcmp(value, compatible, size));
    assert(!lk_adt_lookup((const void *)(lk_uptr)boot.adt, boot.adt_size,
                         "/chosen/memory-map", "Kernel-__TEXT", &value, &size));
    assert(size == 16);
    lk_xnu_prepare(&map, (struct lk_memory_range){0}, &env, &boot);
    assert(boot.status == LK_XNU_NO_KERNEL && !boot.entry);
    const char *commands[]={"yukino-ios-userland=1 yukino-desktop=1",
        "yukino-ios-userland=1 yukino-desktop=10",
        "yukino-ios-userland=1 noyukino-desktop=1","yukino-desktop=1"};
    for(unsigned i=0;i<4;++i){
        memset(source,0,96);kernel(source+96);
        lk_u64 bytes=1120+strlen(commands[i])+1;
        memcpy(source,"YUKXNU01",8);put32(source+8,1);put32(source+12,96);
        put64(source+16,bytes);put64(source+24,96);put64(source+32,1024);
        put64(source+56,1120);put64(source+64,strlen(commands[i])+1);
        memcpy(source+1120,commands[i],strlen(commands[i])+1);
        map=(struct lk_memory_map){.banks={{(lk_uptr)arena,extent}},.bank_count=1,
            .reserved={{(lk_uptr)source,bytes}},.reserved_count=1};
        assert(!lk_memory_finalize(&map));
        lk_xnu_prepare(&map,(struct lk_memory_range){(lk_uptr)source,bytes},&env,&boot);
        assert(boot.status==LK_XNU_HANDOFF_MISSING);
        const char *properties[]={"certificate-production-status","effective-production-status-ap",
            "certificate-security-mode","effective-security-mode-sep"};
        for(unsigned j=0;j<4;++j){
            int found=lk_adt_lookup((const void *)(lk_uptr)boot.adt,boot.adt_size,
                "/chosen",properties[j],&value,&size);
            if(i)assert(found);
            else {lk_u32 flag;assert(!found && size==4);memcpy(&flag,value,4);assert(flag==(j>=2));}
        }
        const char *local[]={"mac-address-wifi0","mac-address-bluetooth0"};
        for(unsigned j=0;j<2;++j){
            int found=lk_adt_lookup((const void *)(lk_uptr)boot.adt,boot.adt_size,
                "/chosen",local[j],&value,&size);
            if(i)assert(found);
            else assert(!found && size==6 && (((const unsigned char *)value)[0]&3)==2);
        }
        int serial=lk_adt_lookup((const void *)(lk_uptr)boot.adt,boot.adt_size,
            "/","serial-number",&value,&size);
        if(i)assert(serial);
        else assert(!serial && size==13 && !memcmp(value,"YKN",3));
        int product=lk_adt_lookup((const void *)(lk_uptr)boot.adt,boot.adt_size,
            "/product","product-id",&value,&size);
        if(i==3)assert(product);
        else {
            const unsigned char token[]={0xfd,0x07,0x9b,0x29,0x81,0x44,0xa7,0xde,0xb4,0xd7,
                                         0xc8,0x7f,0xef,0x3e,0xb4,0x74,0xd8,0xf0,0xe7,0xeb};
            assert(!product && size==sizeof(token) && !memcmp(value,token,sizeof(token)));
        }
    }
    free(arena);
}

static void gpu_carveout(void)
{
    /* Real Pearl physical addresses, with only the small loader destination
     * mapped in this process. The rest is interval metadata, not host RAM. */
    const size_t extent = 64 * 1024 * 1024;
    unsigned char *arena = mmap((void *)0x50000000UL, extent,
        PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    assert(arena != MAP_FAILED);
    unsigned char *source = arena + 32 * 1024 * 1024;
    const char *commands[] = {"mali_gpu=1", "mali_gpu=1 gpu_low=1",
        "mali_gpu=1 mali_low=0", "mali_gpu=0", "nomali_gpu=1", "gpu_low=1"};
    const int expected[] = {1, 1, 0, 0, 0, 1};
    sparse_fixture = 1;
    for (unsigned i = 0; i < sizeof(expected) / sizeof(expected[0]); ++i) {
        memset(source, 0, 96); kernel(source + 96);
        const lk_u64 bytes = 1120 + strlen(commands[i]) + 1;
        memcpy(source, "YUKXNU01", 8); put32(source + 8, 1); put32(source + 12, 96);
        put64(source + 16, bytes); put64(source + 24, 96); put64(source + 32, 1024);
        put64(source + 56, 1120); put64(source + 64, strlen(commands[i]) + 1);
        memcpy(source + 1120, commands[i], strlen(commands[i]) + 1);
        struct lk_memory_map map = {.banks = {{0x40000000, 0x300000000}}, .bank_count = 1,
            .reserved = {{0x40000000, 0x10000000}, {(lk_uptr)source, bytes}}, .reserved_count = 2};
        assert(!lk_memory_finalize(&map));
        const struct lk_xnu_environment env = {.actual_ram = 0x300000000};
        struct lk_xnu_boot boot;
        lk_xnu_prepare(&map, (struct lk_memory_range){(lk_uptr)source, bytes}, &env, &boot);
        assert(boot.status == LK_XNU_HANDOFF_MISSING);
        const void *value; lk_u32 size;
        int absent = lk_adt_lookup((const void *)(lk_uptr)boot.adt, boot.adt_size,
            "/chosen", PEARL_GPU_MEMORY_PROPERTY, &value, &size);
        assert(!!absent == !expected[i]);
        if (expected[i]) {
            lk_u64 reservation[2]; assert(size == sizeof(reservation));
            memcpy(reservation, value, size);
            assert(reservation[0] == PEARL_GPU_MEMORY_BASE && reservation[1] == PEARL_GPU_MEMORY_BYTES);
            assert(boot.physical_base + boot.memory_size <= PEARL_GPU_MEMORY_BASE);
        }
        assert(!lk_adt_lookup((const void *)(lk_uptr)boot.adt, boot.adt_size,
            "/yukino-memory", "usable-ranges", &value, &size));
        unsigned overlaps = 0;
        for (unsigned at = 0; at < size; at += 16) {
            lk_u64 range[2]; memcpy(range, (const unsigned char *)value + at, sizeof(range));
            if (range[0] < PEARL_GPU_MEMORY_END && range[0] + range[1] > PEARL_GPU_MEMORY_BASE) ++overlaps;
        }
        assert(!!overlaps == !expected[i]);
    }
    sparse_fixture = 0;
    assert(!munmap(arena, extent));
    puts("Pearl GPU: implicit/default reservation, opt-out, exact tokens and native ADT RAM exclusion passed");
}

static void dummy(void *context) { (void)context; assert(!"menu must not call boot while preparing/stepping"); }
static void menu(void)
{
    struct lk_memu menu = {0};
    const struct lk_memu_entry entries[] = {{.name = "XNU", .unavailable = "missing ADT"},
        {.name = "Fixture", .boot = dummy}};
    assert(lk_memu_open(&menu, entries, 0));
    assert(!lk_memu_open(&menu, entries, 2));
    assert(lk_memu_step(&menu, LK_MEMU_CONFIRM) == LK_MEMU_BLOCKED && !menu.committed);
    assert(lk_memu_step(&menu, LK_MEMU_UP) == LK_MEMU_REDRAW && menu.selected == 1);
    assert(lk_memu_step(&menu, LK_MEMU_DOWN) == LK_MEMU_REDRAW && !menu.selected);
    assert(lk_memu_step(&menu, LK_MEMU_DOWN) == LK_MEMU_REDRAW && menu.selected == 1);
    assert(lk_memu_step(&menu, LK_MEMU_NONE) == LK_MEMU_IDLE && !menu.committed);
    assert(lk_memu_step(&menu, LK_MEMU_CONFIRM) == LK_MEMU_BOOT && menu.committed);
    assert(lk_memu_step(&menu, LK_MEMU_CONFIRM) == LK_MEMU_IDLE);
    assert(lk_memu_step(&menu, LK_MEMU_DOWN) == LK_MEMU_IDLE && menu.selected == 1);
    const struct lk_memu_entry invalid = {.name = "XNU"};
    assert(lk_memu_open(&menu, &invalid, 1));
}

/* Host-only adapter; production code never bypasses platform or CPU_OFF. */
volatile struct lk_smp_cpu lk_smp_cpus[LK_SMP_MAX_CPUS];
void lk_platform_xnu_profile(struct lk_xnu_profile *profile)
{
    *profile = (struct lk_xnu_profile){.model = "Host fixture", .compatible = "yukino,fixture",
        .unavailable = "Host fixture platform port missing", .sparse_memory = sparse_fixture};
}
int lk_xnu_arch_check(void) { assert(!"unavailable platform must not arm entry"); return -1; }
lk_u64 lk_xnu_arch_affinity(void) { return 0; }
int lk_smp_quiesce(const struct lk_smp_result *result) { (void)result; assert(!"unavailable port must not power off CPUs"); return -1; }

int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "--payload")) {
        unsigned char data[1024]; kernel(data);
        FILE *file = fopen(argv[2], "wb"); assert(file);
        assert(fwrite(data, 1, sizeof(data), file) == sizeof(data)); assert(!fclose(file));
        return 0;
    }
    assert(argc == 1);
    parser(); claims(); loading(); gpu_carveout(); menu();
    puts("XNU: bounds, unsupported fixups, atomic claims, BSS, pre-menu load and guarded selection passed");
}
