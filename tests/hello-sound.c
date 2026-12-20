/*
 * TT Play sound test - a small Windows program that plays a tone through the Windows
 * sound system (waveOut -> Wine's mmdevapi -> TT Audio). Prints what it finds:
 *   SOUND DEVICES n, then RESULT: OK when the tone was played to the end.
 */
#include <windows.h>
#include <mmsystem.h>
#include <math.h>
#include <stdio.h>

#define RATE 48000
#define SECONDS 2

int main(void)
{
    WAVEFORMATEX fmt = { 0 };
    WAVEHDR hdr = { 0 };
    HWAVEOUT wo;
    HANDLE done = CreateEventA(NULL, FALSE, FALSE, NULL);
    UINT devices = waveOutGetNumDevs();
    MMRESULT r;
    static short samples[RATE * SECONDS * 2];

    printf("TT Play sound test (%s)\n", sizeof(void *) == 8 ? "64-bit" : "32-bit");
    printf("SOUND DEVICES %u\n", devices);
    for (UINT i = 0; i < devices; i++) {
        WAVEOUTCAPSA caps;
        if (waveOutGetDevCapsA(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR) printf("  device %u: %s\n", i, caps.szPname);
    }
    fflush(stdout);
    if (!devices) { printf("RESULT: FAIL no sound device\n"); return 1; }

    /* A short tune: three rising tones, fading in and out. */
    for (int i = 0; i < RATE * SECONDS; i++) {
        double t = (double)i / RATE;
        double f = t < 0.66 ? 523.25 : t < 1.33 ? 659.25 : 783.99;
        double env = fmin(1.0, fmin(t, SECONDS - t) * 8);
        short v = (short)(9000 * env * sin(2 * M_PI * f * t));
        samples[i * 2] = v;
        samples[i * 2 + 1] = v;
    }

    fmt.wFormatTag = WAVE_FORMAT_PCM;
    fmt.nChannels = 2;
    fmt.nSamplesPerSec = RATE;
    fmt.wBitsPerSample = 16;
    fmt.nBlockAlign = 4;
    fmt.nAvgBytesPerSec = RATE * 4;
    r = waveOutOpen(&wo, WAVE_MAPPER, &fmt, (DWORD_PTR)done, 0, CALLBACK_EVENT);
    if (r != MMSYSERR_NOERROR) { printf("RESULT: FAIL waveOutOpen error %u\n", r); return 1; }
    WaitForSingleObject(done, 1000);   /* WOM_OPEN */

    hdr.lpData = (LPSTR)samples;
    hdr.dwBufferLength = sizeof(samples);
    waveOutPrepareHeader(wo, &hdr, sizeof(hdr));
    DWORD start = GetTickCount();
    r = waveOutWrite(wo, &hdr, sizeof(hdr));
    if (r != MMSYSERR_NOERROR) { printf("RESULT: FAIL waveOutWrite error %u\n", r); return 1; }
    printf("PLAYING\n");
    fflush(stdout);
    while (!(hdr.dwFlags & WHDR_DONE) && GetTickCount() - start < (SECONDS + 5) * 1000)
        WaitForSingleObject(done, 200);
    DWORD ms = GetTickCount() - start;
    int ok = (hdr.dwFlags & WHDR_DONE) != 0;
    waveOutUnprepareHeader(wo, &hdr, sizeof(hdr));
    waveOutClose(wo);
    printf("played for %lu ms\n", ms);
    printf(ok ? "RESULT: OK\n" : "RESULT: FAIL the sound did not finish\n");
    return ok ? 0 : 1;
}
