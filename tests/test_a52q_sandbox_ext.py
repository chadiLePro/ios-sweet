"""Sandbox extension calls of the A52Q policy: run the real C functions against fake user memory."""
from pathlib import Path
import re, shutil, subprocess, tempfile, unittest

SRC = (Path(__file__).parents[1] / 'xnu/a52q/a52q_amfi.c').read_text(encoding='utf-8').replace('\r\n', '\n')
BODY = SRC[SRC.index('#define A52Q_SBEXT_PREFIX'):SRC.index('#define A52Q_PRIV_LOG_MAX')]
HARNESS = r'''
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>
#include <assert.h>
#define __c11_atomic_fetch_add(p, v, o) __atomic_fetch_add((int64_t *)(p), v, o)
typedef uint64_t user_addr_t;
struct proc { int x; };
static char U[0x4000];                       /* user memory at 0x1000 */
static int bad(user_addr_t a, size_t n) { return a < 0x1000 || a + n > 0x1000 + sizeof(U); }
static int copyin(user_addr_t a, void *d, size_t n) { if (bad(a, n)) return EFAULT; memcpy(d, U + a - 0x1000, n); return 0; }
static int copyout(const void *s, user_addr_t a, size_t n) { if (bad(a, n)) return EFAULT; memcpy(U + a - 0x1000, s, n); return 0; }
static int copyinstr(user_addr_t a, void *d, size_t n, size_t *got) {
  for (size_t i = 0; i < n; i++) { if (bad(a + i, 1)) return EFAULT; ((char *)d)[i] = U[a + i - 0x1000]; if (!((char *)d)[i]) { *got = i + 1; return 0; } }
  return ENAMETOOLONG; }
static int proc_pid(struct proc *p) { return p->x; }
static void proc_name(int p, char *b, int n) { (void)p; snprintf(b, n, "t"); }
static uint64_t a52q_sandbox_seen;
BODY
static void put(uint64_t at, const void *s, size_t n) { memcpy(U + at - 0x1000, s, n); }
int main(void) {
  struct proc p = {1}; uint64_t is[7] = {0x2000, 0, 0x2100, 0, 0x3000, 0, 0}, co[3] = {0x3000, 0, 0x4000}; int64_t h = 0, h2 = 0;
  put(0x2000, "com.apple.app-sandbox.read", 27); put(0x2100, "/private/var/x", 15); put(0x1000, is, sizeof is);
  memset(U + 0x2000, 0x7e, 0x800);
  assert(a52q_sandbox_syscall(&p, 5, 0x1000) == 0);
  char *tok = U + 0x2000; size_t n = strlen(tok); assert(n < 0x800 && strstr(tok, "com.apple.app-sandbox.read"));
  for (size_t i = n + 1; i < 0x800; i++) assert(U[0x2000 + i] == 0x7e);      /* nothing past the NUL */
  co[1] = n + 1; put(0x1100, co, sizeof co);
  assert(a52q_sandbox_syscall(&p, 6, 0x1100) == 0); memcpy(&h, U + 0x3000, 8); assert(h > 0);
  assert(a52q_sandbox_syscall(&p, 6, 0x1100) == 0); memcpy(&h2, U + 0x3000, 8); assert(h2 > h);
  assert(a52q_sandbox_syscall(&p, 7, 0x1100) == 0);
  /* foreign token, bad lengths, bad pointers, over-long class: errors, no write */
  put(0x3000, "deadbeef;00;", 13); assert(a52q_sandbox_syscall(&p, 6, 0x1100) == EINVAL);
  co[1] = 0; put(0x1100, co, sizeof co); assert(a52q_sandbox_syscall(&p, 6, 0x1100) == EINVAL);
  co[1] = 0x801; put(0x1100, co, sizeof co); assert(a52q_sandbox_syscall(&p, 6, 0x1100) == EINVAL);
  assert(a52q_sandbox_syscall(&p, 5, 0) == EFAULT); assert(a52q_sandbox_syscall(&p, 6, 0x10) == EFAULT);
  is[4] = 0x9999999; put(0x1000, is, sizeof is); assert(a52q_sandbox_syscall(&p, 5, 0x1000) == EFAULT);
  is[4] = 0; put(0x1000, is, sizeof is); assert(a52q_sandbox_syscall(&p, 5, 0x1000) == EINVAL);
  memset(U + 0x1000, 'c', 0x100); is[4] = 0x3000; put(0x1000, is, sizeof is); assert(a52q_sandbox_syscall(&p, 5, 0x1000) == ENAMETOOLONG);
  assert(a52q_sandbox_syscall(&p, 4, 0) == ENOENT && a52q_sandbox_syscall(&p, 0x43, 0) == ENOENT && a52q_sandbox_syscall(&p, 2, 0) == 0);
  return 0; }
'''


class SandboxExtensions(unittest.TestCase):
    @unittest.skipUnless(shutil.which('gcc'), 'needs gcc')
    def test_issue_consume_release(self):
        with tempfile.TemporaryDirectory() as d:
            c, exe = Path(d) / 't.c', Path(d) / 't'
            c.write_text(HARNESS.replace('BODY', BODY, 1))
            subprocess.run(['gcc', '-std=gnu11', '-Wall', '-Werror', '-fsanitize=address,undefined', str(c), '-o', str(exe)], check=True)
            subprocess.run([str(exe)], check=True)

    def test_registered_and_documented(self):
        self.assertIn('.mpo_policy_syscall = a52q_sandbox_syscall', SRC)
        self.assertRegex(BODY, r'case 5:\s+return a52q_sbext_issue')


if __name__ == '__main__':
    unittest.main()
