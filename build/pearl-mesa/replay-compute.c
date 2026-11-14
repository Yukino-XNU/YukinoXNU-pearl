/* Replay a lowered Pearl compute NIR with the matching host Mesa backend.
 * This tool does not create a Vulkan device or submit GPU work. */
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>

#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_serialize.h"
#include "panfrost/compiler/pan_compiler.h"
#include "panfrost/model/pan_model.h"
#include "util/blob.h"
#include "util/u_dynarray.h"

#define REPLAY_NIR_LIMIT (16u * 1024u * 1024u)

static double
seconds(clockid_t clock)
{
   struct timespec t;
   if (clock_gettime(clock, &t)) {
      perror("clock_gettime");
      exit(2);
   }
   return t.tv_sec + t.tv_nsec * 1e-9;
}

static uint32_t
argument_u32(const char *s)
{
   char *end;
   errno = 0;
   unsigned long long value = strtoull(s, &end, 0);
   if (errno || !s[0] || *end || s[0] == '-' || value > UINT32_MAX) {
      fprintf(stderr, "Invalid unsigned argument: %s\n", s);
      exit(2);
   }
   return value;
}

static bool
argument_bool(const char *s)
{
   unsigned value = argument_u32(s);
   if (value > 1) {
      fprintf(stderr, "Invalid Boolean argument: %s\n", s);
      exit(2);
   }
   return value;
}

static void
save_file(const char *path, const void *data, size_t size)
{
   FILE *file = fopen(path, "wb");
   if (!file) {
      perror(path);
      exit(2);
   }
   bool ok = fwrite(data, 1, size, file) == size;
   if (fclose(file) || !ok) {
      fprintf(stderr, "Unable to write complete file: %s\n", path);
      exit(2);
   }
}

static void *
load_file(const char *path, size_t *size)
{
   FILE *file = fopen(path, "rb");
   if (!file) {
      perror(path);
      exit(2);
   }
   if (fseek(file, 0, SEEK_END)) {
      perror("seek NIR");
      exit(2);
   }
   long length = ftell(file);
   if (length <= 0 || (unsigned long)length > REPLAY_NIR_LIMIT) {
      fprintf(stderr, "NIR size is outside the 16 MiB bound\n");
      exit(2);
   }
   rewind(file);
   void *buffer = malloc(length);
   if (!buffer || fread(buffer, 1, length, file) != (size_t)length) {
      fprintf(stderr, "Unable to read complete NIR\n");
      exit(2);
   }
   if (fclose(file)) {
      perror("close NIR");
      exit(2);
   }
   *size = length;
   return buffer;
}

static void
generate_nir(const char *path)
{
   unsigned gpu_id = 0xa8670004;
   nir_builder b = nir_builder_init_simple_shader(
      MESA_SHADER_COMPUTE, pan_get_nir_shader_compiler_options(10),
      "pearl_replay_roundtrip");
   b.shader->info.workgroup_size[0] = 1;
   b.shader->info.workgroup_size[1] = 1;
   b.shader->info.workgroup_size[2] = 1;

   /* A real load/add/store remains after DCE; it is compiled, never run. */
   nir_def *address = nir_imm_int64(&b, 0x100000000ull);
   nir_def *value = nir_load_global(&b, 1, 32, address, .align_mul = 4);
   nir_store_global(&b, nir_iadd_imm(&b, value, 7), address,
                    .write_mask = 1, .align_mul = 4);
   pan_preprocess_nir(b.shader, gpu_id);
   pan_postprocess_nir(b.shader, gpu_id);
   nir_shader_gather_info(b.shader, nir_shader_get_entrypoint(b.shader));

   struct blob blob;
   blob_init(&blob);
   nir_serialize(&blob, b.shader, false);
   if (blob.out_of_memory) {
      fprintf(stderr, "Unable to serialize roundtrip NIR\n");
      exit(2);
   }
   save_file(path, blob.data, blob.size);
   printf("{\"generated_nir_bytes\":%zu}\n", blob.size);
   blob_finish(&blob);
   ralloc_free(b.shader);
}

int
main(int argc, char **argv)
{
   if (argc == 3 && !strcmp(argv[1], "--generate-nir")) {
      generate_nir(argv[2]);
      return 0;
   }

   if (argc != 17) {
      fprintf(stderr, "Use replay-compute.py for NIR/JSON input, or --generate-nir PATH\n");
      return 2;
   }

   uint32_t fau_values[PAN_MAX_PUSH] = {0};
   struct pan_compile_inputs input = {
      .gpu_id = argument_u32(argv[3]),
      .gpu_variant = argument_u32(argv[4]),
      .is_blend = argument_bool(argv[5]),
      .is_blit = argument_bool(argv[6]),
      .no_idvs = argument_bool(argv[7]),
      .view_mask = argument_u32(argv[8]),
      .robust2_modes = argument_u32(argv[9]),
      .robust_descriptors = argument_bool(argv[10]),
      .pushable_ubos = argument_u32(argv[11]),
      .trust_varying_flat_highp_types = argument_bool(argv[13]),
      .fau_consts = {
         .values = fau_values,
         .max_amount = argument_u32(argv[14]),
         .offset = argument_u32(argv[15]),
      },
      .valhall.use_ld_var_buf = argument_bool(argv[16]),
   };
   if (argument_bool(argv[12]) || input.is_blend ||
       input.fau_consts.offset > PAN_MAX_PUSH ||
       input.fau_consts.max_amount > PAN_MAX_PUSH - input.fau_consts.offset) {
      fprintf(stderr, "Unsupported compute inputs: varying layout, blend, or FAU extent\n");
      return 2;
   }
   unsigned arch = pan_arch(input.gpu_id);
   if (arch != 10) {
      fprintf(stderr, "This replay targets the captured Pearl arch 10 backend\n");
      return 2;
   }

   size_t size;
   void *data = load_file(argv[1], &size);
   struct blob_reader reader;
   blob_reader_init(&reader, data, size);
   double deserialize_start = seconds(CLOCK_MONOTONIC);
   nir_shader *nir = nir_deserialize(
      NULL, pan_get_nir_shader_compiler_options(arch), &reader);
   double deserialize_s = seconds(CLOCK_MONOTONIC) - deserialize_start;
   if (!nir || reader.overrun || reader.current != reader.end ||
       nir->info.stage != MESA_SHADER_COMPUTE) {
      fprintf(stderr, "NIR was incomplete, malformed, or not compute\n");
      return 2;
   }
   free(data);
   nir_validate_shader(nir, "pearl replay input");

   unsigned instructions = 0, blocks = 0;
   nir_function_impl *impl = nir_shader_get_entrypoint(nir);
   nir_foreach_block(block, impl) {
      ++blocks;
      nir_foreach_instr(instr, block)
         ++instructions;
   }
   unsigned ssa_count = impl->ssa_alloc;
   struct util_dynarray binary;
   util_dynarray_init(&binary, NULL);
   struct pan_shader_info info = {0};
   double wall_start = seconds(CLOCK_MONOTONIC);
   double cpu_start = seconds(CLOCK_PROCESS_CPUTIME_ID);
   pan_shader_compile(nir, &input, &binary, &info);
   double cpu_s = seconds(CLOCK_PROCESS_CPUTIME_ID) - cpu_start;
   double wall_s = seconds(CLOCK_MONOTONIC) - wall_start;
   if (!binary.size) {
      fprintf(stderr, "Backend returned an empty binary\n");
      return 2;
   }
   save_file(argv[2], binary.data, binary.size);
   struct rusage usage;
   if (getrusage(RUSAGE_SELF, &usage)) {
      perror("getrusage");
      return 2;
   }
   printf("{\"gpu_id\":%u,\"arch\":%u,\"nir_bytes\":%zu,"
          "\"nir_blocks\":%u,\"nir_instructions\":%u,\"nir_ssa_alloc\":%u,"
          "\"binary_bytes\":%zu,\"deserialize_s\":%.9f,"
          "\"compile_wall_s\":%.9f,\"compile_cpu_s\":%.9f,"
          "\"maxrss_kib\":%ld,\"work_reg_count\":%u,\"tls_size\":%u}\n",
          input.gpu_id, arch, size, blocks, instructions, ssa_count,
          (size_t)binary.size, deserialize_s, wall_s, cpu_s, usage.ru_maxrss,
          info.work_reg_count, info.tls_size);
   util_dynarray_fini(&binary);
   ralloc_free(nir);
   return 0;
}
