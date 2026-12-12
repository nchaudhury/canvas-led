// What the exe needs from a C runtime beyond the one Windows 10 and later carry (the api-ms-win-crt-* DLLs, which set
// themselves up when they load): its entry point, and the few functions those DLLs do not export under their C name.
// build.ps1 links this instead of the compiler's static runtime, which was 70 KB of a 176 KB exe.
#include <windows.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

void start(void) {   // the exe's entry point: WinMain gets the command line without the program name, which is quoted if its path has spaces
  char *c = GetCommandLineA(); int q = 0;
  for (; *c && (q || (*c != ' ' && *c != '\t')); c++) q ^= *c == '"';
  while (*c == ' ' || *c == '\t') c++;
  for (size_t n = strlen(c); n && c[n - 1] == ' ';) c[--n] = 0;   // Windows PowerShell's Start-Process (setup.ps1) adds one, and WinMain compares the whole text
  STARTUPINFOA si; GetStartupInfoA(&si);
  ExitProcess(WinMain(GetModuleHandleA(NULL), NULL, c, si.dwFlags & STARTF_USESHOWWINDOW ? si.wShowWindow : SW_SHOWDEFAULT));
}

#define WRAP(call) va_list a; va_start(a, f); int r = call; va_end(a); return r;
int snprintf(char *b, size_t n, const char *f, ...) { WRAP(__stdio_common_vsprintf(2, b, n, f, NULL, a)) }   // 2: standard snprintf, which cuts off what does not fit
int swprintf(wchar_t *b, size_t n, const wchar_t *f, ...) { WRAP(__stdio_common_vswprintf(0, b, n, f, NULL, a)) }
int sscanf(const char *s, const char *f, ...) { WRAP(__stdio_common_vsscanf(0, s, (size_t)-1, f, NULL, a)) }
int fprintf(FILE *o, const char *f, ...) { WRAP(__stdio_common_vfprintf(0, o, f, NULL, a)) }
float hypotf(float x, float y) { return sqrtf(x * x + y * y); }   // fine for pixel distances, which cannot overflow

// The compiler calls this before it takes more than 4 KB of stack, with the size in rax. Windows grows a stack one guard
// page at a time, so every page has to be touched in order. It must leave all registers as they were.
__attribute__((naked)) void ___chkstk_ms(void) {
  __asm__("push %rcx\n push %rax\n lea 24(%rsp), %rcx\n"   // the caller's stack pointer
          "1: cmp $0x1000, %rax\n jb 2f\n"
          "sub $0x1000, %rcx\n test %rcx, (%rcx)\n sub $0x1000, %rax\n jmp 1b\n"
          "2: sub %rax, %rcx\n test %rcx, (%rcx)\n"
          "pop %rax\n pop %rcx\n ret");
}
