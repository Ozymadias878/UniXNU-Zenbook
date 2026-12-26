// Emulator only: keeps 0xC0000000..0x140000000 from the system, so that memory is in two banks as on the laptop, then starts BOOTREAL.EFI.
typedef unsigned long long u64; typedef unsigned char u8; typedef unsigned short u16; typedef void *h; typedef struct {unsigned a; u16 b, c; u8 d[8];} guid;
typedef u64 (*fn)();
u64 efi_main(h image, u64 *st) {
  u64 *bs = (u64 *)st[12]; u64 *out = (u64 *)st[8];
  guid li = {0x5B1B31A1,0x9562,0x11d2,{0x8E,0x3F,0,0xA0,0xC9,0x69,0x72,0x3B}}, dp = {0x09576e91,0x6d3f,0x11d2,{0x8e,0x39,0,0xa0,0xc9,0x69,0x72,0x3b}};
  u64 at = 0xC0000000ull, r = ((fn)bs[5])(2, 0, 0x80000000ull / 4096, &at);
  at = 0x7ff00000ull; r |= ((fn)bs[5])(2, 0, 256, &at);   // the A14 device tree starts memory at 0x80000000
  ((fn)out[1])(out, r ? u"HOLE FAILED\r\n" : u"HOLE OK\r\n");
  u64 *loaded; ((fn)bs[19])(image, &li, &loaded);
  h dev = (h)loaded[3]; u8 *path; ((fn)bs[19])(dev, &dp, &path);
  static u8 full[1024]; unsigned n = 0;
  while (path[n] != 0x7f) {unsigned l = path[n + 2] | path[n + 3] << 8; for (unsigned i = 0; i < l; ++i) full[n + i] = path[n + i]; n += l;}
  static const u16 name[] = u"\\EFI\\BOOT\\BOOTREAL.EFI"; unsigned l = 4 + sizeof name;
  full[n] = 4; full[n + 1] = 4; full[n + 2] = l; full[n + 3] = l >> 8;
  for (unsigned i = 0; i < sizeof name; ++i) full[n + 4 + i] = ((const u8 *)name)[i];
  n += l; full[n] = 0x7f; full[n + 1] = 0xff; full[n + 2] = 4; full[n + 3] = 0;
  h child; r = ((fn)bs[25])(1, image, full, 0, 0ull, &child);
  if (r) {((fn)out[1])(out, u"LOAD FAILED\r\n"); return r;}
  return ((fn)bs[26])(child, 0, 0);
}
