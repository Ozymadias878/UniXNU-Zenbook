// Stands in for Windows' boot manager in the boot menu's test: says which file it is, and what the TPM measured on the way.
// Built like two-banks.c. Prints to the serial port: "PROBE start <args>", "PROBE pcr NN <sha256>", "PROBE done", then waits.
typedef unsigned char u8; typedef unsigned short u16; typedef unsigned int u32; typedef unsigned long long u64;
typedef struct { u32 a; u16 b, c; u8 d[8]; } Guid;
typedef struct Text { void *reset; u64 (*print)(struct Text *, const u16 *); } Text;
typedef struct {
    u8 header[24]; void *raiseTpl, *restoreTpl, *allocatePages, *freePages, *getMap, *allocatePool, *freePool, *createEvent, *setTimer,
        *waitForEvent, *signalEvent, *closeEvent, *checkEvent, *installProtocol, *reinstall, *uninstall;
    u64 (*handleProtocol)(void *, const Guid *, void **);
    void *reserved, *registerNotify, *locateHandle, *locateDevicePath, *installTable, *loadImage, *startImage, *exit, *unload, *exitBoot,
        *monotonic; u64 (*stall)(u64); void *watchdog, *connect, *disconnect, *openProtocol, *closeProtocol, *openInformation, *perHandle,
        *locateBuffer; u64 (*locateProtocol)(const Guid *, void *, void **);
} Boot;
typedef struct { u8 header[24]; u16 *vendor; u32 revision; void *inHandle, *in, *outHandle; Text *out; void *errHandle, *err, *runtime; Boot *boot; } System;
typedef struct Serial { u32 revision; void *reset, *attributes, *setControl, *getControl; u64 (*write)(struct Serial *, u64 *, const void *); } Serial;
typedef struct Tcg2 { void *capability, *eventLog, *extend; u64 (*submit)(struct Tcg2 *, u32, const u8 *, u32, u8 *); } Tcg2;
static const Guid serialId = {0xBB25CF6F, 0xF1D4, 0x11D2, {0x9A, 0x0C, 0, 0x90, 0x27, 0x3F, 0xC1, 0xFD}};
static const Guid tcgId = {0x607f766c, 0x7455, 0x42be, {0x93, 0x0b, 0xe4, 0xd7, 0x6d, 0xb2, 0x72, 0x0f}};
static Serial *serial;
static void say(const char *s) { u64 n = 0; while (s[n]) n++; if (serial) serial->write(serial, &n, s); }
static void hex(u8 v) { char t[3] = {"0123456789abcdef"[v >> 4], "0123456789abcdef"[v & 15], 0}; say(t); }

u64 efi_main(void *image, System *system) {
    Tcg2 *tcg = 0;
    system->boot->locateProtocol(&serialId, 0, (void **)&serial);
    say("PROBE start\r\n");
    if (system->boot->locateProtocol(&tcgId, 0, (void **)&tcg) || !tcg) { say("PROBE no TPM\r\n"); tcg = 0; }
    for (u32 pcr = 0; tcg && pcr < 12; pcr++) {
        // TPM2_PCR_Read of one SHA-256 register
        u8 ask[20] = {0x80, 1, 0, 0, 0, 20, 0, 0, 1, 0x7e, 0, 0, 0, 1, 0, 11, 3, 0, 0, 0}, answer[128] = {0};
        ask[17 + pcr / 8] = 1 << (pcr % 8);
        if (tcg->submit(tcg, sizeof ask, ask, sizeof answer, answer) || answer[6] | answer[7] | answer[8] | answer[9]) { say("PROBE TPM error\r\n"); break; }
        say("PROBE pcr "); hex(pcr); say(" ");
        for (int i = 0; i < 32; i++) hex(answer[30 + i]);
        say("\r\n");
    }
    say("PROBE done\r\n");
    system->out->print(system->out, L"\r\n  Stand-in for Windows' boot manager\r\n");
    for (;;) system->boot->stall(1000000);
}
