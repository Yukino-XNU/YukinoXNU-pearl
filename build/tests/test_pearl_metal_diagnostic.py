"""Exercise the actual finite diagnostic program, including its stderr route."""
from pathlib import Path
import hashlib
import os
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]


class MetalDiagnosticTests(unittest.TestCase):
    def test_exact_bundle_and_captured_foreign_stderr(self):
        with tempfile.TemporaryDirectory() as directory:
            p = Path(directory)
            (p / 'fixture.c').write_text('#include <stdio.h>\n#include <stdlib.h>\nint pearl_metal_selftest(void){fputs("panic payload and location\\n",stderr);return getenv("PEARL_FAIL")?7:0;}\n')
            subprocess.run(['cc', '-shared', '-fPIC', str(p / 'fixture.c'), '-o', str(p / 'fixture.so')], check=True)
            binary = (p / 'fixture.so').read_bytes()
            (p / 'pearl-metal-expected.h').write_text('#define PEARL_METAL_EXPECTED_BYTES '+str(len(binary))+'\nstatic const unsigned char pearl_metal_expected_sha256[]={'+','.join(map(str, hashlib.sha256(binary).digest()))+'};\n')
            (p / 'pearl-test-common.h').write_text('''
#include <stdio.h>
#include <stdarg.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <string.h>
static int console=2;
static void say(const char *format,...){va_list args;va_start(args,format);vdprintf(console,format,args);dprintf(console,"\\n");va_end(args);}
static int prepare_memory_limit(void){return 0;}
typedef int io_service_t;
#define MACH_PORT_NULL 0
static const char *IOServiceMatching(const char *name){return name;}
static int IOServiceGetMatchingService(int port,const char *name){(void)port;(void)name;return 1;}
static void IOObjectRelease(int service){(void)service;}
''')
            (p / 'CommonCrypto').mkdir()
            (p / 'CommonCrypto/CommonDigest.h').write_text('''
#include <openssl/evp.h>
typedef EVP_MD_CTX *CC_SHA256_CTX;
typedef uint32_t CC_LONG;
#define CC_SHA256_DIGEST_LENGTH 32
static void CC_SHA256_Init(CC_SHA256_CTX *ctx){*ctx=EVP_MD_CTX_new();EVP_DigestInit_ex(*ctx,EVP_sha256(),NULL);}
static void CC_SHA256_Update(CC_SHA256_CTX *ctx,const void *data,CC_LONG bytes){EVP_DigestUpdate(*ctx,data,bytes);}
static void CC_SHA256_Final(unsigned char *digest,CC_SHA256_CTX *ctx){EVP_DigestFinal_ex(*ctx,digest,NULL);EVP_MD_CTX_free(*ctx);}
''')
            source = (ROOT / 'build/pearl-metal/diagnose.c').read_text().replace('"/dev/console"', '"console"').replace('"/System/Library/Extensions/NativeMaliMetal.bundle/NativeMaliMetal"', '"./bundle.so"').replace('st.st_uid == 0', 'st.st_uid == getuid()')
            (p / 'main.c').write_text(source)
            subprocess.run(['cc', '-std=gnu11', '-O2', '-Wall', '-Wextra', '-Werror', '-I'+str(p), str(p / 'main.c'), '-ldl', '-lcrypto', '-o', str(p / 'diagnose')], check=True)
            for case in ('success', 'failed-test', 'wrong-hash', 'symlink', 'wrong-mode', 'no-console'):
                folder = p / case
                folder.mkdir()
                if case != 'no-console': (folder / 'console').write_bytes(b'')
                (folder / 'bundle.so').write_bytes(binary)
                (folder / 'bundle.so').chmod(0o755)
                if case == 'symlink':
                    (folder / 'bundle.so').rename(folder / 'real.so')
                    (folder / 'bundle.so').symlink_to('real.so')
                if case == 'wrong-mode': (folder / 'bundle.so').chmod(0o644)
                if case == 'wrong-hash':
                    bad = bytearray(binary)
                    bad[-1] ^= 1
                    (folder / 'bundle.so').write_bytes(bad)
                env = dict(os.environ)
                env.pop('PEARL_FAIL', None)
                if case == 'failed-test': env['PEARL_FAIL'] = '1'
                # Both inherited stdio streams are unavailable for diagnostics:
                # only the program's dup2 route can preserve the fixture's text.
                result = subprocess.run([str(p / 'diagnose')], cwd=folder, env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=5)
                text = (folder / 'console').read_text() if case != 'no-console' else ''
                if case in ('success', 'failed-test'):
                    self.assertEqual(result.returncode, 0 if case == 'success' else 127)
                    self.assertIn('panic payload and location', text)
                    self.assertIn('publication unchanged', text)
                else:
                    self.assertEqual(result.returncode, 120 if case == 'no-console' else 126)
                    self.assertNotIn('panic payload and location', text)
        print('PASS: actual finite diagnostic captures foreign stderr; exact hashes/modes/symlinks checked before dlopen; failures preserve verdict')


if __name__ == '__main__':
    unittest.main()
