/*
 * TT Play Windows test program.
 * Built for Windows x86-64 and x86 (32-bit) on the build server, then run on the
 * phone through Wine + FEX. If it prints "RESULT: OK", Windows programs work.
 */
#include <stdio.h>
#include <windows.h>

static const char *machine_name(USHORT m)
{
    switch (m) {
    case IMAGE_FILE_MACHINE_UNKNOWN: return "none";
    case IMAGE_FILE_MACHINE_I386:    return "x86 (32-bit)";
    case IMAGE_FILE_MACHINE_AMD64:   return "x86-64";
    case IMAGE_FILE_MACHINE_ARM64:   return "ARM64";
    default:                         return "other";
    }
}

static unsigned count_primes(unsigned limit)
{
    unsigned count = 0;
    for (unsigned n = 2; n < limit; n++) {
        int prime = 1;
        for (unsigned d = 2; d * d <= n; d++) {
            if (n % d == 0) { prime = 0; break; }
        }
        count += (unsigned)prime;
    }
    return count;
}

int main(void)
{
    printf("TT Play Windows test\n");
#if defined(_WIN64)
    printf("Built for: Windows x86-64\n");
#else
    printf("Built for: Windows x86 (32-bit)\n");
#endif

    OSVERSIONINFOA v = { sizeof(v) };
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    if (GetVersionExA(&v))
        printf("Windows version reported: %lu.%lu build %lu\n", v.dwMajorVersion, v.dwMinorVersion, v.dwBuildNumber);

    /* IsWow64Process2 shows the real machine underneath (ARM64 on the phone). */
    typedef BOOL (WINAPI *IsWow64Process2_t)(HANDLE, USHORT *, USHORT *);
    IsWow64Process2_t p = (IsWow64Process2_t)(void *)GetProcAddress(GetModuleHandleA("kernel32.dll"), "IsWow64Process2");
    if (p) {
        USHORT proc = 0, native = 0;
        if (p(GetCurrentProcess(), &proc, &native))
            printf("Process: %s, real machine: %s\n", machine_name(proc ? proc : IMAGE_FILE_MACHINE_AMD64), machine_name(native));
    }

    const char *wine = NULL;
    HMODULE ntdll = GetModuleHandleA("ntdll.dll");
    if (ntdll) {
        typedef const char *(CDECL *wine_get_version_t)(void);
        wine_get_version_t gv = (wine_get_version_t)(void *)GetProcAddress(ntdll, "wine_get_version");
        if (gv) wine = gv();
    }
    printf("Wine: %s\n", wine ? wine : "not detected");

    const unsigned limit = 300000, expected = 25997;
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t0);
    unsigned primes = count_primes(limit);
    QueryPerformanceCounter(&t1);
    printf("Prime numbers below %u: %u (expected %u)\n", limit, primes, expected);
    printf("Calculation time: %.1f ms\n", (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)f.QuadPart);
    printf("RESULT: %s\n", primes == expected ? "OK" : "WRONG ANSWER");
    fflush(stdout);
    return primes == expected ? 0 : 1;
}
