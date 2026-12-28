// Writes the boot options that the test laptop has: a stand-in for what Windows' setup and bcdedit do. See run.py, which
// puts the options, already encoded, after the marker below.
typedef unsigned char u8; typedef unsigned short u16; typedef unsigned int u32; typedef unsigned long long u64;
typedef struct { u32 a; u16 b, c; u8 d[8]; } Guid;
static const Guid global = {0x8BE4DF61, 0x93CA, 0x11D2, {0xAA, 0x0D, 0x00, 0xE0, 0x98, 0x03, 0x2B, 0x8C}};
// name (8 characters), size, data; ends with an empty name
__attribute__((section(".data"))) volatile u8 table[4096] = "BOOT-OPTIONS-GO-HERE";

u64 efi_main(void *image, u8 *system) {
    u8 *runtime = *(u8 **)(system + 88);
    u64 (*set)(u16 *, const Guid *, u32, u64, void *) = *(void **)(runtime + 24 + 8 * 8);
    for (u8 *at = (u8 *)table; *at;) {
        u16 name[10] = {0};
        for (int i = 0; i < 9 && at[i]; i++) name[i] = at[i];
        u32 size = at[10] | at[11] << 8;
        if (set(name, &global, 7, size, at + 12)) for (;;) ;    // no message: the test fails
        at += 12 + size;
    }
    struct Text { void *reset; u64 (*print)(struct Text *, const u16 *); } *out = *(void **)(system + 64);
    out->print(out, L"OPTIONS written\r\n");
    for (;;) ;
}
